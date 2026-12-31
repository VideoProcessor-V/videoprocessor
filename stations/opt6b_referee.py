r"""opt6b_referee.py (dj-base): Option 6b — Evidence-clean piece referee (`opt6b=1`, `opt6b_scale`).

Implements all 5 rules of Claude's Option 6b specification (`2026-12-29_claude-answer-option-6.md`),
strictly decoupled from the rejected Option 6 baseline:

  Rule 1 — The piece's own motion gets a fair chance first:
    Cloth bends! A failing connected piece is tested with its smooth per-pixel motion field
    (`C.ma/mb` and gently smoothed per-pixel `C.P.va/vb` bounded around `ma/mb`, or `ba_smooth/bb_smooth`
    for background) PLUS a smooth local 2D offset search whose radius `r_search` is derived symmetrically
    across `(a, b)` from the containing thing's own measured motion spread (never a fixed clip constant,
    and bounded strictly inside the piece's current layer basin so a mislabeled post cannot jump across layers).
    If found again in AT LEAST ONE neighbour frame where it is VISIBLE (strictly excluding hidden
    and out-of-bounds pixels — hidden is NO evidence, neither for nor against), it belongs where
    it is: CHANGE NOTHING, however high the initial check-(a) residual was.

  Rule 2 — Only a piece NOT found again under Rule 1 may change owner (VISIBLE-UNDER-BOTH comparison):
    NO `2.0 * scale` hidden sentinel anywhere! Hidden pixels carry ZERO evidence.
    Each candidate (`scene`, touching foreground things) is compared against the piece's best
    present motion strictly on pixels VISIBLE (in-bounds and unoccluded) under BOTH the candidate
    and the present motion (requiring a non-trivial shared visible fraction `>= 0.20` and `>= 6`
    half-px, and requiring the candidate to pass check `a` across all of its own visible pixels).
    Clearly better on those shared visible places = take it for the WHOLE piece.

  Part 6n / Rule 3 (`opt6_borrow=1`, `opt6_borrow_thr` 0.35 / 0.50 / 0.65 — decoupled from 6b):
    Paper-honesty note: >50% covered borrowing follows expired US6625333 (Wang & Vincent 1999, expired
    2019-08-06, `LITERATURE-MOTION.md:74`); coplanar-only (`co`) vs occluding (`N > P`) boundary
    filtering (`2026-12-29_claude-answer-literature.md` item #2) is our own first-principles geometric
    reconstruction from per-pixel local contact normals, time-symmetric `(a, b)` normal + tangential
    relative-motion jump blocking (`|dv_n| > 2.2*scale` or `|dv_t| > 2.2*scale`), and same-polarity
    crossing-edge continuity (full PDFs of Kokaram 1995 / Yamaguchi 2014 / Lu 2016 were not opened).
    All borrowing checks run strictly BEHIND 6b Rule 1 so slightly bent/deforming cloth found in >=1
    visible frame is untouched.

  Rule 4 — Explicit visibility-evidence & per-piece accounting:
    Every tried piece records CPU-only metadata (`was_fg`, `area_4k_px`, `changed`, `decision_rule`,
    `visible_evidence_frac`, `E_init`, `E_own_vis`, `E_best_shared`), plus CPU-offloaded 4K old/new
    impact footprints so the evaluator reports exact `(tried / changed / better / worse / no_vis)`
    counts and 4K pixel areas split by `background` (`was_fg=False`) vs `things` (`was_fg=True`).
    A change with `visible_evidence_frac == 0.0` can occur ONLY via Rule 3 / Part 6n (`opt6_borrow=1`).

  Rule 5 — Whole pieces only; a cut inside a thing only where covering is seen:
    Decisions apply strictly to whole connected pieces. When `was_fg=True` and a piece `pm` is a
    proper sub-part of a larger connected foreground thing `thing_cc`, carving `pm` out of `thing_cc`
    is allowed ONLY when physical covering/occlusion is seen between `pm` (under the candidate motion)
    and the surrounding `rest_fg` (or neighbour-frame foreground) — and if `pm` is completely enclosed
    inside `thing_cc` (zero exterior contact), a real occlusion/contrast boundary must exist across the
    seam so uniform interior cloth is never carved open.
"""
import copy
import math
import cv2
import numpy as np
import torch
import torch.nn.functional as Fn
import ext_modules

_OPT1_MOD = None


def _opt1():
    global _OPT1_MOD
    if _OPT1_MOD is None:
        _OPT1_MOD = ext_modules.load_opt1()
    return _OPT1_MOD

# Physical / geometric constants (derived from contract constants, zero clip-fitting):
_BBOX_PAD = 14          # >= tol_bt 15x15 half-window (7) + 3-px rim ring + 4-px margin
_LB_HALF = 1.5          # owner.py P0['lb']: 1.5 half-px base block quantization tolerance
_MAX_DEFORM_HALF = 8.0  # 2 motion cells (8 half-px = 16 full-res px) physical non-rigid bend cap
_LAYER_BASIN_FRAC = 0.35  # Voronoi basin margin (< 0.5): search around v_own stays >=1.86x closer to v_own than v_opp
_MIN_VIS_FRAC_R1 = 0.25   # Rule 1: >= 1/4 of piece must be genuinely visible in a neighbour to count as "seen again"
_MIN_SHARED_FRAC_R2 = 0.20  # Rule 2: >= 1/5 of piece must be visible under BOTH candidate and present motion
_MAJ_FRAC = 0.60          # plain.py D0['most'] = 0.60 pixel majority fraction


def _u2(q):
    return q.repeat_interleave(2, -2).repeat_interleave(2, -1)


def _mx(m, r):
    if r <= 0:
        return m.bool()
    return Fn.max_pool2d(m[None, None].float(), 2 * r + 1, 1, r)[0, 0] > 0


def _erode(m, r):
    if r <= 0:
        return m.bool()
    return (-Fn.max_pool2d(-m[None, None].float(), 2 * r + 1, 1, r)[0, 0]) > 0


def _local_fill(v_sub, w_sub, least=1e-2):
    """Pull-push pyramid fill strictly inside a cropped `(C, h_s, w_s)` bounding box (pools to `1x1`)."""
    if v_sub.numel() == 0 or w_sub.numel() == 0:
        return torch.zeros_like(v_sub)
    w_valid = torch.isfinite(w_sub) & (w_sub > 0) & torch.isfinite(v_sub).all(dim=0)
    if not bool(w_valid.any()):
        return torch.zeros_like(v_sub)
    w_c = torch.where(w_valid, w_sub, torch.zeros_like(w_sub))
    vw = torch.where(w_valid[None], v_sub * w_c, torch.zeros_like(v_sub))
    least_eff = max(float(least), 1e-6) if float(least) <= 0.0 else least
    L = [(vw[None], w_c[None, None])]
    while max(L[-1][1].shape[-2:]) > 1:
        a_cur, n_cur = L[-1]
        ph = n_cur.shape[-2] % 2
        pw = n_cur.shape[-1] % 2
        if ph or pw:
            a_cur = Fn.pad(a_cur, (0, pw, 0, ph))
            n_cur = Fn.pad(n_cur, (0, pw, 0, ph))
        L.append((Fn.avg_pool2d(a_cur, 2) * 4.0, Fn.avg_pool2d(n_cur, 2) * 4.0))
    f = L[-1][0] / L[-1][1].clamp(min=1e-3)
    for a, n in L[::-1][1:]:
        f = Fn.interpolate(f, size=n.shape[-2:], mode="bilinear", align_corners=False)
        f = (a + f * least_eff) / (n + least_eff)
    return f[0]


def _blur_sub(v_sub, w_sub, sig=1.5):
    """Normalized Gaussian blur strictly inside a cropped sub-box `(C, h_s, w_s)`."""
    if v_sub.numel() == 0 or w_sub.numel() == 0:
        return torch.zeros_like(v_sub)
    w_raw = w_sub.float()
    v_f = v_sub.float()
    w_valid = torch.isfinite(w_raw) & (w_raw > 0.0) & torch.isfinite(v_f).all(dim=0)
    if not bool(w_valid.any()):
        return torch.zeros_like(v_f)
    w_f = torch.where(w_valid, w_raw, torch.zeros_like(w_raw))
    vw = torch.where(w_valid[None], v_f * w_f[None], torch.zeros_like(v_f))
    r = max(1, int(round(2.5 * sig)))
    k = torch.exp(-(torch.arange(-r, r + 1, device=v_sub.device, dtype=torch.float32) / float(sig)) ** 2 / 2.0)
    k = k / k.sum()
    sep = lambda z: Fn.conv2d(
        Fn.conv2d(Fn.pad(z[:, None], (r, r, r, r), mode="replicate"), k[None, None, None]),
        k[None, None, :, None],
    )[:, 0]
    num = sep(vw)
    den = sep(w_f[None]).clamp(min=1e-4)
    v_fin = torch.where(torch.isfinite(v_f), v_f, torch.zeros_like(v_f))
    return torch.where(w_valid[None], num / den, v_fin)


def _real_fg_dilated(C_nb, is_next):
    if C_nb is None:
        return None
    w_nb = C_nb.wb if is_next else C_nb.wa
    m_nb = C_nb.mb if is_next else C_nb.ma
    tol_nb = 3.0 + 0.03 * w_nb.norm(dim=0)
    real_fg_nb = C_nb.fg & ((m_nb - w_nb).norm(dim=0) > tol_nb)
    return _mx(real_fg_nb, 2)


def _rel_order_in_front_sym(P_own, is_next, X_sub, Y_sub, v_occ, v_cand, H, W):
    """Time-symmetric (`MUST-KEEP #1`) check whether `C_i.P`'s order matrix `D` explicitly proves
    `v_occ` stands IN FRONT OF `v_cand` (`D[n_occ, m_cand] > 0.5`), reading `P.a` for `next` and
    `P.b` for `prev` so `(A, B) -> (B, A)` via `Flip` is bit-for-bit identical.
    """
    if P_own is None or getattr(P_own, "D", None) is None:
        return torch.zeros_like(X_sub, dtype=torch.bool)
    M_side = getattr(P_own, "a" if is_next else "b", None)
    if M_side is None:
        return torch.zeros_like(X_sub, dtype=torch.bool)
    if P_own.D.dim() < 2:
        return torch.zeros_like(X_sub, dtype=torch.bool)
    n_raw = int(getattr(P_own, "n", 0) or M_side.shape[0])
    n_cands = min(n_raw, int(M_side.shape[0]), int(P_own.D.shape[0]), int(P_own.D.shape[1]))
    if n_cands <= 1:
        return torch.zeros_like(X_sub, dtype=torch.bool)
    M_side = M_side[:n_cands]
    D_mat = P_own.D[:n_cands, :n_cands]
    hc, wc = M_side.shape[-2:]
    cy = torch.div(Y_sub.floor().long().clamp(0, H - 1), 4, rounding_mode="floor").clamp(0, hc - 1)
    cx = torch.div(X_sub.floor().long().clamp(0, W - 1), 4, rounding_mode="floor").clamp(0, wc - 1)
    c_lin = (cy * wc + cx).reshape(-1)
    M_c = M_side.float().reshape(n_cands, 2, -1)[:, :, c_lin]
    v1_f = v_occ.float().reshape(2, -1)
    v2_f = v_cand.float().reshape(2, -1)
    d1 = (M_c - v1_f[None]).norm(dim=1)
    d2 = (M_c - v2_f[None]).norm(dim=1)
    n_idx = d1.argmin(dim=0)
    m_idx = d2.argmin(dim=0)
    ok = (
        (d1.gather(0, n_idx[None])[0] < (2.5 + 0.05 * v1_f.norm(dim=0)))
        & (d2.gather(0, m_idx[None])[0] < (2.5 + 0.05 * v2_f.norm(dim=0)))
        & (n_idx != m_idx)
    )
    D_flat = D_mat.float().reshape(n_cands * n_cands, -1)
    r_val = torch.where(ok, D_flat[n_idx * n_cands + m_idx, c_lin], torch.zeros_like(d1[0]))
    return (r_val > 0.5).reshape(X_sub.shape)


def _eval_side_visibility_and_phot_box(
    is_fg_cand, V_sub, V_orig_fg_full, C_i, C_nb, I_nb, rfg_dil_nb, vback_nb, by0, by1, bx0, bx1, X_sub, Y_sub,
    cand_thing_full=None, is_next=True, healthy_fg_full=None, scale=1.0, own_thing_bbox=None, tol_mask=None,
):
    """Evaluate ONE neighbour frame on `[by0:by1, bx0:bx1]` with ZERO hidden sentinels!
    MUST-FIX #4 & Helium MUST-FIX #1/#2: Marks a foreground landing place `(xn, yn)` as hidden (`occ`)
    ONLY when occluded by a REALLY DIFFERENT thing (different connected thing ID or explicit covering-order
    dominance in `P.D`), or genuinely self-folded underneath another part of the thing that photometrically
    owns `(xn, yn)` while `V_sub` itself mismatches (`e_phot > 3.0 * scale`) — NEVER by a difference of
    return motion alone, and NEVER with row-major order-dependent splat overwrites!
    """
    I_i = C_i.I
    H, W = I_i.shape[-2:]
    I_sub = I_i[:, by0:by1, bx0:bx1]
    sc = float(C_i.sc)
    sc_val = max(sc, 1e-3)
    scale_f = float(scale)
    wt = torch.tensor([1.0, 0.7, 0.7], device=I_i.device, dtype=I_i.dtype)[:, None, None]

    xn = X_sub + V_sub[0]
    yn = Y_sub + V_sub[1]
    fin_xy = torch.isfinite(xn) & torch.isfinite(yn)
    xn_safe = torch.where(fin_xy, xn, X_sub)
    yn_safe = torch.where(fin_xy, yn, Y_sub)
    ins = fin_xy & (xn_safe >= 1.0) & (xn_safe <= W - 1.0) & (yn_safe >= 1.0) & (yn_safe <= H - 1.0)
    if C_nb is not None and hasattr(C_nb, "bar"):
        ins = ins & (~_opt1()._rd_bool(C_nb.bar, xn_safe, yn_safe))

    W_nb = _opt1().bil(I_nb, xn_safe, yn_safe)
    fin_img = torch.isfinite(W_nb).all(dim=0) & torch.isfinite(I_sub).all(dim=0)
    ins = ins & fin_img
    I_sub_safe = torch.where(torch.isfinite(I_sub), I_sub, torch.zeros_like(I_sub))
    W_nb_safe = torch.where(torch.isfinite(W_nb), W_nb, I_sub_safe)
    tol_valid = (ins & tol_mask) if tol_mask is not None else ins
    e_phot = _opt1().tol_bt(W_nb_safe, I_sub_safe, tol_valid, sc)

    if is_fg_cand:
        if C_nb is not None and vback_nb is not None:
            fg_nb_raw = _opt1()._rd_bool(C_nb.fg, xn_safe, yn_safe)
            v_ret = _opt1().bil(vback_nb, xn_safe, yn_safe)
            same_fit_ret = (v_ret + V_sub).norm(dim=0) <= (3.0 + 0.05 * V_sub.norm(dim=0))
            P_nb = getattr(C_nb, "P", None)
            vback_raw_nb = getattr(P_nb, "vb" if is_next else "va", None) if P_nb is not None else None
            if vback_raw_nb is not None:
                v_ret_raw = _opt1().bil(vback_raw_nb.float(), xn_safe, yn_safe)
                same_raw_ret = (v_ret_raw + V_sub).norm(dim=0) <= (3.0 + 0.05 * V_sub.norm(dim=0))
            else:
                same_raw_ret = torch.zeros_like(same_fit_ret)
            same_motion_ret = same_fit_ret | same_raw_ret

            xp = xn_safe + v_ret[0]
            yp = yn_safe + v_ret[1]
            fin_xp = torch.isfinite(xp) & torch.isfinite(yp)
            xp_safe = torch.where(fin_xp, xp, X_sub)
            yp_safe = torch.where(fin_xp, yp, Y_sub)
            in_xp = fin_xp & (xp_safe >= 0.5) & (xp_safe <= W - 0.5) & (yp_safe >= 0.5) & (yp_safe <= H - 0.5)
            v_fwd_at_xp = _opt1().bil(V_orig_fg_full, xp_safe, yp_safe)
            fb_occ = (
                in_xp
                & _opt1()._rd_bool(C_i.fg, xp_safe, yp_safe)
                & ((v_fwd_at_xp + v_ret).norm(dim=0) <= (3.0 + 0.05 * v_ret.norm(dim=0)))
            )
            own_thing_m = cand_thing_full if cand_thing_full is not None else C_i.fg
            diff_thing_id = ~_opt1()._rd_bool(own_thing_m, xp_safe, yp_safe)
            P_own = getattr(C_i, "P", None)
            order_occ_front = _rel_order_in_front_sym(P_own, is_next, X_sub, Y_sub, v_fwd_at_xp, V_sub, H, W)
            order_cand_front = _rel_order_in_front_sym(P_own, is_next, X_sub, Y_sub, V_sub, v_fwd_at_xp, H, W)
            really_different_thing = (diff_thing_id & (~order_cand_front)) | ((~diff_thing_id) & order_occ_front)

            # Genuine 2-to-1 self-collision onto `(xn, yn)` ONLY when `V_sub` itself fails BOTH the 5x5 `tol_bt`
            # check (`e_phot > 3.0 * scale_f`) AND unpooled 1x1 pixel error (`e_pt_1x1 > 2.5 * scale_f`, preventing
            # 5x5 spatial-pool bleed across a motion-sheet boundary from falsely hiding matching rim pixels!):
            e_pt_1x1 = ((W_nb_safe - I_sub_safe).abs() * wt).sum(0) / sc_val
            cand_phot_bad = torch.isfinite(e_phot) & (e_phot > 3.0 * scale_f) & (e_pt_1x1 > 2.5 * scale_f)
            healthy_xp_claims = torch.zeros_like(ins)
            if healthy_fg_full is not None and bool(cand_phot_bad.any()):
                I_at_xp = _opt1().bil(I_i, xp_safe.clamp(0.5, W - 0.5), yp_safe.clamp(0.5, H - 0.5))
                e_xp_pt = ((W_nb_safe - I_at_xp).abs() * wt).sum(0) / sc_val
                healthy_xp_claims = (
                    (~diff_thing_id)
                    & _opt1()._rd_bool(healthy_fg_full, xp_safe, yp_safe)
                    & (e_xp_pt <= 2.2 * scale_f)
                    & cand_phot_bad
                )

            self_fold_over = torch.zeros_like(ins)
            need_fold_chk = ins & fg_nb_raw & cand_phot_bad
            V_meas_full = getattr(P_own, "va" if is_next else "vb", None) if P_own is not None else None
            if V_meas_full is not None and bool(need_fold_chk.any()):
                tx0 = max(0, int(xn_safe[need_fold_chk].floor().min().item()))
                tx1 = min(W, int(xn_safe[need_fold_chk].floor().max().item()) + 1)
                ty0 = max(0, int(yn_safe[need_fold_chk].floor().min().item()))
                ty1 = min(H, int(yn_safe[need_fold_chk].floor().max().item()) + 1)
                tw, th = max(1, tx1 - tx0), max(1, ty1 - ty0)

                if own_thing_bbox is not None:
                    oy0, oy1, ox0, ox1 = own_thing_bbox
                else:
                    oy0, oy1, ox0, ox1 = 0, H, 0, W
                if oy1 > oy0 and ox1 > ox0:
                    vm_box = V_meas_full.float()[:, oy0:oy1, ox0:ox1]
                    fin_x = torch.isfinite(vm_box[0])
                    fin_y = torch.isfinite(vm_box[1])
                    if bool(fin_x.any()) and bool(fin_y.any()):
                        max_vx = int(np.ceil(float(vm_box[0][fin_x].abs().max().item()))) + 2
                        max_vy = int(np.ceil(float(vm_box[1][fin_y].abs().max().item()))) + 2
                        sy0 = max(oy0, ty0 - max_vy)
                        sy1 = min(oy1, ty1 + max_vy)
                        sx0 = max(ox0, tx0 - max_vx)
                        sx1 = min(ox1, tx1 + max_vx)
                    else:
                        sy0, sy1, sx0, sx1 = 0, 0, 0, 0
                else:
                    sy0, sy1, sx0, sx1 = 0, 0, 0, 0

                if sy1 > sy0 and sx1 > sx0:
                    own_crop = own_thing_m[sy0:sy1, sx0:sx1]
                    if bool(own_crop.any()):
                        ry_t, rx_t = torch.nonzero(own_crop, as_tuple=True)
                        sy_t = ry_t + sy0
                        sx_t = rx_t + sx0
                        vm_t = V_meas_full.float()[:, sy_t, sx_t]
                        qx_t = (sx_t.float() + 0.5) + vm_t[0]
                        qy_t = (sy_t.float() + 0.5) + vm_t[1]
                        fin_qt = torch.isfinite(qx_t) & torch.isfinite(qy_t)
                        qx_safe = torch.where(fin_qt, qx_t, torch.zeros_like(qx_t))
                        qy_safe = torch.where(fin_qt, qy_t, torch.zeros_like(qy_t))
                        ix_t = qx_safe.floor().long()
                        iy_t = qy_safe.floor().long()
                        in_qt = (
                            fin_qt
                            & (qx_safe >= 1.0) & (qx_safe <= W - 1.0) & (qy_safe >= 1.0) & (qy_safe <= H - 1.0)
                            & (ix_t >= tx0) & (ix_t < tx1) & (iy_t >= ty0) & (iy_t < ty1)
                        )
                        if bool(in_qt.any()):
                            sy_v, sx_v = sy_t[in_qt], sx_t[in_qt]
                            vm_v, qx_v, qy_v = vm_t[:, in_qt], qx_safe[in_qt], qy_safe[in_qt]
                            ix_v, iy_v = ix_t[in_qt], iy_t[in_qt]
                            I_src_v = I_i[:, sy_v, sx_v]
                            I_dst_v = _opt1().bil(I_nb, qx_v[None], qy_v[None])[:, 0, :]
                            e_splat = ((I_dst_v - I_src_v).abs() * wt[:, :, 0]).sum(0) / sc_val
                            good_sp = e_splat <= 2.2 * scale_f
                            if bool(good_sp.any()):
                                vm_g = vm_v[:, good_sp]
                                e_g = e_splat[good_sp]
                                loc_lin = ((iy_v[good_sp] - ty0) * tw + (ix_v[good_sp] - tx0)).long()
                                n_cells = th * tw
                                hit_loc = torch.zeros((n_cells,), dtype=torch.bool, device=I_i.device)

                                q_ix = (xn_safe.floor().long() - tx0).clamp(0, tw - 1)
                                q_iy = (yn_safe.floor().long() - ty0).clamp(0, th - 1)
                                q_loc_sub = (q_iy * tw + q_ix).reshape(-1)
                                in_win = (xn_safe.floor().long() >= tx0) & (xn_safe.floor().long() < tx1) & (yn_safe.floor().long() >= ty0) & (yn_safe.floor().long() < ty1)

                                # Deterministic, pixel-order-invariant, CUDA-race-free 8-directional extrema reduction:
                                # Sort with `loc_lin_np` as PRIMARY key and keep strictly the LAST (maximum) element
                                # of each unique `loc_lin_np` run so every `__setitem__` index is strictly unique!
                                loc_lin_np = loc_lin.detach().cpu().numpy()
                                vmx_np = vm_g[0].detach().cpu().numpy()
                                vmy_np = vm_g[1].detach().cpu().numpy()
                                neg_e_np = (-e_g).detach().cpu().numpy()
                                max_dv = torch.zeros_like(e_phot)
                                hit_filled = False
                                for ux, uy in ((1.0, 0.0), (0.0, 1.0), (1.0, 1.0), (1.0, -1.0)):
                                    proj_np = ux * vmx_np + uy * vmy_np
                                    for sgn in (1.0, -1.0):
                                        ord_idx = np.lexsort((vmy_np, vmx_np, neg_e_np, sgn * proj_np, loc_lin_np))
                                        lin_s = loc_lin_np[ord_idx]
                                        keep = np.empty(len(ord_idx), dtype=bool)
                                        keep[-1] = True
                                        keep[:-1] = lin_s[:-1] != lin_s[1:]
                                        win_t = torch.from_numpy(ord_idx[keep]).to(device=I_i.device, dtype=torch.long)
                                        lin_w = loc_lin[win_t]
                                        if not hit_filled:
                                            hit_loc[lin_w] = True
                                            hit_filled = True
                                        vx_c = torch.zeros((n_cells,), dtype=torch.float32, device=I_i.device)
                                        vy_c = torch.zeros((n_cells,), dtype=torch.float32, device=I_i.device)
                                        vx_c[lin_w] = vm_g[0, win_t]
                                        vy_c[lin_w] = vm_g[1, win_t]
                                        v_dir = torch.stack(
                                            [vx_c[q_loc_sub].reshape(ins.shape), vy_c[q_loc_sub].reshape(ins.shape)],
                                            dim=0,
                                        )
                                        max_dv = torch.maximum(max_dv, (v_dir - V_sub).norm(dim=0))

                                has_hit = in_win & hit_loc[q_loc_sub].reshape(ins.shape)
                                diff_fold_v = max_dv > (3.0 + 0.05 * V_sub.norm(dim=0)) * scale_f
                                self_fold_over = need_fold_chk & has_hit & diff_fold_v

            occ = ins & fg_nb_raw & (
                ((~same_motion_ret) & fb_occ & (really_different_thing | healthy_xp_claims))
                | self_fold_over
            )
        else:
            occ = torch.zeros_like(ins)
    else:
        occ = (ins & _opt1()._rd_bool(rfg_dil_nb, xn_safe, yn_safe)) if rfg_dil_nb is not None else torch.zeros_like(ins)

    finite = torch.isfinite(e_phot)
    vis = ins & (~occ) & finite
    return e_phot, vis, ins, occ


def _derive_local_thing_spread(was_fg, pm_sub, thing_sub, C_orig, ba_sub, bb_sub, by0, by1, bx0, bx1, scale):
    """Derive the local search radius `r_search` (in half-px) symmetrically across `(a, b)` from the
    containing thing's own measured flow dispersion / non-rigid bend — zero clip constants, strictly
    bounded inside the piece's current layer Voronoi basin (`<= 0.35 * ||v_own - v_opp||`).
    """
    P_va = C_orig.P.va[:, by0:by1, bx0:bx1].float()
    P_vb = C_orig.P.vb[:, by0:by1, bx0:bx1].float()
    if was_fg:
        fit_a = C_orig.ma[:, by0:by1, bx0:bx1].float()
        fit_b = C_orig.mb[:, by0:by1, bx0:bx1].float()
        ref_mask = thing_sub if int(thing_sub.sum()) >= 6 else pm_sub
    else:
        fit_a = ba_sub.float()
        fit_b = bb_sub.float()
        ref_mask = thing_sub if int(thing_sub.sum()) >= 6 else pm_sub

    nr_a_raw = (P_va - fit_a).norm(dim=0)[ref_mask]
    nr_b_raw = (P_vb - fit_b).norm(dim=0)[ref_mask]
    nr_a = nr_a_raw[torch.isfinite(nr_a_raw)]
    nr_b = nr_b_raw[torch.isfinite(nr_b_raw)]
    q75_nr = max(
        float(torch.quantile(nr_a, 0.75)) if nr_a.numel() > 0 else 0.0,
        float(torch.quantile(nr_b, 0.75)) if nr_b.numel() > 0 else 0.0,
    )

    # Time-symmetric `(a, b)` local spatial spread (`MUST-KEEP #1` when `vb != -va`):
    q75_sp = 0.0
    for v_fld in (P_va, fit_a, P_vb, fit_b):
        fin_v = ref_mask & torch.isfinite(v_fld).all(dim=0)
        if not bool(fin_v.any()):
            continue
        w_v = fin_v.float()[None, None]
        v_safe = torch.where(fin_v[None], v_fld, torch.zeros_like(v_fld))
        den9 = Fn.avg_pool2d(w_v, 9, 1, 4).clamp(min=1e-4)
        loc_m = Fn.avg_pool2d(v_safe[None] * w_v, 9, 1, 4)[0] / den9[0]
        sp_v = (v_safe - loc_m).norm(dim=0)[fin_v]
        sp_v = sp_v[torch.isfinite(sp_v)]
        if sp_v.numel() > 0:
            q75_sp = max(q75_sp, float(torch.quantile(sp_v, 0.75)))

    iqr_v = 0.0
    for Pv_s in (P_va, P_vb):
        fin_p = ref_mask & torch.isfinite(Pv_s).all(dim=0)
        if int(fin_p.sum()) >= 8:
            vx_vals = Pv_s[0][fin_p]
            vy_vals = Pv_s[1][fin_p]
            iqr_s = 0.5 * float(
                torch.hypot(
                    torch.quantile(vx_vals, 0.85) - torch.quantile(vx_vals, 0.15),
                    torch.quantile(vy_vals, 0.85) - torch.quantile(vy_vals, 0.15),
                )
            )
            iqr_v = max(iqr_v, iqr_s)

    # Also measure the piece's own internal measured spatial spread symmetrically across `(a, b)`:
    if int(pm_sub.sum()) >= 6:
        for v_fld in (P_va, P_vb):
            fin_pm = pm_sub & torch.isfinite(v_fld).all(dim=0)
            if not bool(fin_pm.any()):
                continue
            w_pm = fin_pm.float()[None, None]
            v_safe_pm = torch.where(fin_pm[None], v_fld, torch.zeros_like(v_fld))
            den9_pm = Fn.avg_pool2d(w_pm, 9, 1, 4).clamp(min=1e-4)
            loc_pm = Fn.avg_pool2d(v_safe_pm[None] * w_pm, 9, 1, 4)[0] / den9_pm[0]
            sp_pm = (v_safe_pm - loc_pm).norm(dim=0)[fin_pm]
            sp_pm = sp_pm[torch.isfinite(sp_pm)]
            if sp_pm.numel() > 0:
                q75_sp = max(q75_sp, float(torch.quantile(sp_pm, 0.75)))
        for Pv_s in (P_va, P_vb):
            fin_pm = pm_sub & torch.isfinite(Pv_s).all(dim=0)
            if int(fin_pm.sum()) >= 8:
                vx_p, vy_p = Pv_s[0][fin_pm], Pv_s[1][fin_pm]
                iqr_p = 0.5 * float(
                    torch.hypot(
                        torch.quantile(vx_p, 0.85) - torch.quantile(vx_p, 0.15),
                        torch.quantile(vy_p, 0.85) - torch.quantile(vy_p, 0.15),
                    )
                )
                iqr_v = max(iqr_v, iqr_p)

    scale_r = 0.75 + 0.25 * float(scale)
    spread_est = max(_LB_HALF, 1.25 * max(q75_nr, q75_sp), 0.60 * iqr_v)
    r_raw = min(max(spread_est, _LB_HALF * scale_r), _MAX_DEFORM_HALF * scale_r)

    # Time-symmetric `(a, b)` Voronoi basin separation cap:
    if was_fg:
        d_meds = []
        for fit_s, bg_s in ((fit_a, ba_sub), (fit_b, bb_sub)):
            d_opp = (fit_s[:, pm_sub] - bg_s[:, pm_sub]).norm(dim=0)
            d_opp = d_opp[torch.isfinite(d_opp)]
            dm = float(d_opp.median()) if d_opp.numel() > 0 else 0.0
            if dm > 3.0:
                d_meds.append(dm)
        if d_meds:
            r_raw = min(r_raw, max(1.0, _LAYER_BASIN_FRAC * min(d_meds)))
    else:
        if bool(C_orig.fg[by0:by1, bx0:bx1].any()):
            fg_box = C_orig.fg[by0:by1, bx0:bx1]
            d_meds = []
            for m_full, bg_s in ((C_orig.ma, ba_sub), (C_orig.mb, bb_sub)):
                fg_vals = m_full[:, by0:by1, bx0:bx1][:, fg_box]
                bg_vals = bg_s[:, pm_sub]
                fg_vals = fg_vals[:, torch.isfinite(fg_vals).all(dim=0)]
                bg_vals = bg_vals[:, torch.isfinite(bg_vals).all(dim=0)]
                if fg_vals.shape[1] == 0 or bg_vals.shape[1] == 0:
                    continue
                fg_med_v = fg_vals.median(dim=1).values
                sc_med_v = bg_vals.median(dim=1).values
                dm = float((fg_med_v - sc_med_v).norm())
                if dm > 3.0:
                    d_meds.append(dm)
            if d_meds:
                r_raw = min(r_raw, max(1.0, _LAYER_BASIN_FRAC * min(d_meds)))

    return float(r_raw)


def _smooth_local_search_one_side(
    is_fg_cand, v_fit_sub, v_meas_sub, r_search, V_orig_fg_full,
    C_i, C_nb, I_nb, rfg_dil_nb, vback_nb, by0, by1, bx0, bx1, X_sub, Y_sub, domain_mask,
    pm_mask=None, cand_thing_full=None, is_next=True, healthy_fg_full=None,
    scale=1.0, v_opp_sub=None, own_thing_bbox=None, v_meas_opp_dir=None,
):
    """Rule 1 smooth per-pixel local search on ONE neighbour frame.
    MUST-FIX #4: Tests BOTH the clamped whole-thing spread field AND the piece's own UNCUT
    measured field (`v_meas_sub` raw + smoothed strictly inside `pm_mask` + local sub-cell offset
    search around the uncut piece field) so strongly bending cloth (6-20+ half px off its thing)
    is never lost!
    """
    if I_nb is None:
        return None

    eval_mask = pm_mask if pm_mask is not None else domain_mask
    dv_m = v_meas_sub - v_fit_sub
    dv_norm = dv_m.norm(dim=0, keepdim=True).clamp(min=1e-6)
    v_meas_clamped = v_fit_sub + dv_m * (float(r_search) / dv_norm).clamp(max=1.0)
    v_meas_sm = _blur_sub(v_meas_clamped, domain_mask, sig=1.5)

    dirs8 = (
        (1.0, 0.0), (-1.0, 0.0), (0.0, 1.0), (0.0, -1.0),
        (0.70710678, 0.70710678), (-0.70710678, 0.70710678),
        (0.70710678, -0.70710678), (-0.70710678, -0.70710678),
    )
    offsets = [(0.0, 0.0)]
    if r_search >= 0.5:
        for frac in (0.5, 1.0):
            rad = frac * float(r_search)
            for ux, uy in dirs8:
                offsets.append((rad * ux, rad * uy))

    I_i = C_i.I
    H, W = I_i.shape[-2:]
    I_sub = I_i[:, by0:by1, bx0:bx1]
    sc = float(C_i.sc)
    h_s, w_s = X_sub.shape
    dev = I_i.device

    def _search_offsets_over_bases(bases, r_reg, smooth_mask, keep_outside_field=None):
        b_cost = torch.full((h_s, w_s), 1e6, device=dev, dtype=torch.float32)
        b_v = bases[0].clone()
        for v_base in bases:
            for dx, dy in offsets:
                cand_v = torch.stack([v_base[0] + dx, v_base[1] + dy], dim=0)
                xn = X_sub + cand_v[0]
                yn = Y_sub + cand_v[1]
                fin_xy = torch.isfinite(xn) & torch.isfinite(yn)
                xn_safe = torch.where(fin_xy, xn, X_sub)
                yn_safe = torch.where(fin_xy, yn, Y_sub)
                ins = fin_xy & (xn_safe >= 1.0) & (xn_safe <= W - 1.0) & (yn_safe >= 1.0) & (yn_safe <= H - 1.0)
                if C_nb is not None and hasattr(C_nb, "bar"):
                    ins = ins & (~_opt1()._rd_bool(C_nb.bar, xn_safe, yn_safe))
                W_nb = _opt1().bil(I_nb, xn_safe, yn_safe)
                fin_img = torch.isfinite(W_nb).all(dim=0) & torch.isfinite(I_sub).all(dim=0)
                ins_m = ins & fin_img & smooth_mask
                if not bool(ins_m.any()):
                    continue
                I_sub_safe = torch.where(torch.isfinite(I_sub), I_sub, torch.zeros_like(I_sub))
                W_nb_safe = torch.where(torch.isfinite(W_nb), W_nb, I_sub_safe)
                e_p = _opt1().tol_bt(W_nb_safe, I_sub_safe, ins_m, sc)
                valid_f = (ins_m & torch.isfinite(e_p)).float()
                e_clean = torch.where(valid_f > 0.0, e_p, torch.zeros_like(e_p))
                den5 = Fn.avg_pool2d(valid_f[None, None], 5, 1, 2)[0, 0]
                e_pool = torch.where(
                    den5 > 0.2,
                    Fn.avg_pool2d(e_clean[None, None], 5, 1, 2)[0, 0] / den5.clamp(min=0.2),
                    torch.full_like(e_clean, 1e6),
                )
                reg = 0.04 * (float(np.hypot(dx, dy)) / max(float(r_reg), 1.0))
                e_reg = e_pool + reg
                take = e_reg < b_cost
                if bool(take.any()):
                    b_cost = torch.where(take, e_reg, b_cost)
                    b_v = torch.where(take[None], cand_v, b_v)
        v_sm = _blur_sub(b_v, smooth_mask, sig=1.5 if keep_outside_field is None else 1.0)
        if keep_outside_field is not None:
            v_sm = torch.where(smooth_mask[None], v_sm, keep_outside_field)
        return v_sm

    base_fields = [v_fit_sub]
    if float((v_meas_sm - v_fit_sub).norm(dim=0)[domain_mask].max() if bool(domain_mask.any()) else 0.0) > 0.25:
        base_fields.append(v_meas_sm)
    v_smooth_found = _search_offsets_over_bases(base_fields, r_search, domain_mask)

    def _uncut_matches_scene(v_cand_sub):
        # Helium CRITICAL SF #2: If a mislabeled stationary post inside `fg` has raw `P.va / P.vb` matching
        # scene motion `ba_sub / bb_sub` (and closer to scene than to `C_orig.ma / mb`), NEVER let Rule 1 lock
        # it as "bending cloth kept at `C_orig.ma`" — exclude scene-matching uncut candidates so Rule 2 / 6n
        # can reclassify the post to `scene`!
        if v_opp_sub is None or not bool(eval_mask.any()):
            return False
        d_opp = (v_cand_sub - v_opp_sub.float()).norm(dim=0)[eval_mask]
        d_fit = (v_cand_sub - v_fit_sub.float()).norm(dim=0)[eval_mask]
        v_m_min = torch.minimum(v_cand_sub.norm(dim=0), v_opp_sub.float().norm(dim=0))[eval_mask]
        tau_opp = (2.2 + 0.04 * v_m_min) * float(scale)
        return float(((d_opp <= tau_opp) & (d_opp < d_fit)).float().mean()) >= 0.50

    cand_fields = [v_fit_sub, v_smooth_found]
    max_uncut_dep = float((v_meas_sub - v_fit_sub).norm(dim=0)[eval_mask].max()) if bool(eval_mask.any()) else 0.0
    added_meas_uncut = False
    if is_fg_cand and max_uncut_dep > 0.25 and (not _uncut_matches_scene(v_meas_sub)):
        # Uncut measured field directly + piece-isolated smooth uncut search (zero cross-boundary drag from thing_sub!):
        cand_fields.append(v_meas_sub)
        v_piece_sm = torch.where(eval_mask[None], _blur_sub(v_meas_sub, eval_mask, sig=1.0), v_meas_sub)
        v_uncut_found = _search_offsets_over_bases([v_meas_sub, v_piece_sm], r_search, eval_mask, keep_outside_field=v_meas_sub)
        cand_fields.append(v_uncut_found)
        added_meas_uncut = True

    if is_fg_cand and v_meas_opp_dir is not None and bool(eval_mask.any()):
        max_opp_fit_dep = float((v_meas_opp_dir - v_fit_sub).norm(dim=0)[eval_mask].max())
        max_opp_meas_dep = float((v_meas_opp_dir - v_meas_sub).norm(dim=0)[eval_mask].max())
        if max_opp_fit_dep > 0.25 and ((not added_meas_uncut) or max_opp_meas_dep > 0.25) and (not _uncut_matches_scene(v_meas_opp_dir)):
            # Time-symmetric opposite-side measured candidate (`-P.vb` for next, `-P.va` for prev)
            # under the exact same scene-exclusion guard so one-sided contaminated return flow cannot
            # falsely contradict genuine bending cloth while preserving 0.0-ULP `(A, B) <-> (B, A)` symmetry.
            cand_fields.append(v_meas_opp_dir)
            v_opp_piece_sm = torch.where(eval_mask[None], _blur_sub(v_meas_opp_dir, eval_mask, sig=1.0), v_meas_opp_dir)
            v_opp_uncut_found = _search_offsets_over_bases([v_meas_opp_dir, v_opp_piece_sm], r_search, eval_mask, keep_outside_field=v_meas_opp_dir)
            cand_fields.append(v_opp_uncut_found)

    fg_box = C_i.fg[by0:by1, bx0:bx1]
    tol_mask_r1 = (fg_box | eval_mask) if is_fg_cand else ((~fg_box) | eval_mask)
    bar_i_full = getattr(C_i, "bar", None)
    if bar_i_full is not None:
        tol_mask_r1 = tol_mask_r1 & (~bar_i_full[by0:by1, bx0:bx1])

    min_vis_px = max(6, int(round(_MIN_VIS_FRAC_R1 * max(1, int(eval_mask.sum())))))
    evaluated = []
    for idx_cf, v_cf in enumerate(cand_fields):
        e_c, vis_c, ins_c, occ_c = _eval_side_visibility_and_phot_box(
            is_fg_cand, v_cf, V_orig_fg_full, C_i, C_nb, I_nb, rfg_dil_nb, vback_nb,
            by0, by1, bx0, bx1, X_sub, Y_sub, cand_thing_full=cand_thing_full, is_next=is_next,
            healthy_fg_full=healthy_fg_full, scale=scale, own_thing_bbox=own_thing_bbox,
            tol_mask=tol_mask_r1,
        )
        m_v = eval_mask & vis_c
        n_v = int(m_v.sum())
        mean_c = float(e_c[m_v].mean()) if n_v > 0 else 1e6
        evaluated.append((n_v >= min_vis_px, mean_c, idx_cf, v_cf, e_c, vis_c, ins_c, occ_c))

    suff = [ev for ev in evaluated if ev[0]]
    pool = suff if suff else evaluated
    # Tie-break prefers `v_fit_sub` (`idx_cf == 0`) when equal (`<=`):
    pool.sort(key=lambda z: (z[1], z[2]))
    _, _, _, v_win, e_win, vis_win, ins_win, occ_win = pool[0]
    return v_win, e_win, vis_win, ins_win, occ_win


def _compare_candidate_visible_under_both(pm_clean, pres_sides, cand_sides, scale):
    """Rule 2 comparison strictly on pixels VISIBLE (in-bounds and unoccluded) under BOTH
    the candidate AND the present motion. Zero hidden sentinels!
    """
    n_px = int(pm_clean.sum())
    if n_px == 0 or not cand_sides or not pres_sides:
        return False, 99.0, 99.0, 0.0

    tau_pass = 3.0 * float(scale)
    min_margin = 2.5 * float(scale)
    rel_ratio = min(0.80, 0.60 * (0.75 + 0.25 * float(scale)))
    min_shared_px = max(6, int(round(_MIN_SHARED_FRAC_R2 * n_px)))

    shared_masks = []
    cand_errs = []
    pres_errs = []
    own_vis_masks = []

    for p_side, c_side in zip(pres_sides, cand_sides):
        if p_side is None or c_side is None:
            continue
        _, e_p, vis_p, _, _ = p_side
        e_c, vis_c, _, _ = c_side
        sh = pm_clean & vis_p & vis_c
        shared_masks.append(sh)
        cand_errs.append(torch.where(vis_c, e_c, torch.zeros_like(e_c)))
        pres_errs.append(torch.where(vis_p, e_p, torch.zeros_like(e_p)))
        own_vis_masks.append(pm_clean & vis_c)

    if not shared_masks:
        return False, 99.0, 99.0, 0.0

    if len(shared_masks) == 1:
        shared_any = shared_masks[0]
        e_c_comb = cand_errs[0]
        e_p_comb = pres_errs[0]
        vis_c_any = own_vis_masks[0]
        e_c_allvis = cand_errs[0]
    else:
        sh0, sh1 = shared_masks[0], shared_masks[1]
        shared_any = sh0 | sh1
        both_sh = sh0 & sh1
        e_c_comb = torch.where(
            both_sh,
            torch.maximum(cand_errs[0], cand_errs[1]),
            torch.where(sh0, cand_errs[0], cand_errs[1]),
        )
        e_p_comb = torch.where(
            both_sh,
            torch.maximum(pres_errs[0], pres_errs[1]),
            torch.where(sh0, pres_errs[0], pres_errs[1]),
        )
        vc0, vc1 = own_vis_masks[0], own_vis_masks[1]
        vis_c_any = vc0 | vc1
        e_c_allvis = torch.where(
            vc0 & vc1,
            torch.maximum(cand_errs[0], cand_errs[1]),
            torch.where(vc0, cand_errs[0], cand_errs[1]),
        )

    n_shared = int(shared_any.sum())
    shared_frac = float(n_shared) / float(n_px)
    if n_shared < min_shared_px or int(vis_c_any.sum()) < min_shared_px:
        return False, 99.0, 99.0, shared_frac

    E_cand_sh = float(e_c_comb[shared_any].mean())
    E_pres_sh = float(e_p_comb[shared_any].mean())
    E_cand_allvis = float(e_c_allvis[vis_c_any].mean())
    maj_cand_ok = float((e_c_allvis[vis_c_any] <= 3.5 * float(scale)).float().mean()) >= _MAJ_FRAC

    clearly_better = (
        (E_cand_sh <= tau_pass)
        and (E_cand_allvis <= tau_pass)
        and maj_cand_ok
        and (E_cand_sh <= rel_ratio * E_pres_sh)
        and ((E_pres_sh - E_cand_sh) >= min_margin)
    )
    return clearly_better, E_cand_sh, E_pres_sh, shared_frac


def _rim_continues_into_target_not_veto_sub(
    pm_clean, target_adj_sub, veto_adj_sub, I_sub, sc, scale,
    dv_target_sub=None, dv_veto_sub=None, enforce_coplanar=True,
    v_min_target_sub=None, v_min_veto_sub=None,
):
    """Rule 3 / Part 6n coplanar-only (`co` vs occluding/shearing `N > P`) rim-continuation referee:
    Evaluates edge AND colour continuation strictly across side-by-side (`co`) boundaries using
    per-pixel local contact normals `(nx_c, ny_c)` (never averaged across the whole rim!), blocking
    both normal-convergence (`|dv . n_hat| > 2.2*scale`) and tangential-shear (`|dv . t_hat| > 2.2*scale`,
    symmetrically across `(a, b)` when a `(dv_a, dv_b)` pair is supplied) pixels individually unless a
    real same-polarity perpendicular structural edge crosses seamlessly through that boundary face.
    """
    adj_scene_sub, healthy_fg_sub = target_adj_sub, veto_adj_sub
    scale = float(scale)
    sc_val = max(float(sc), 1e-3)
    dev = I_sub.device
    h_s, w_s = pm_clean.shape
    if h_s < 5 or w_s < 5:
        return False

    min_cont_px = max(3, int(round(3.0 * scale)))
    step_out_sc = 2.0
    in_sc = pm_clean & _mx(adj_scene_sub, 2)
    out_sc = adj_scene_sub & _mx(pm_clean, 2)
    if int(in_sc.sum()) < min_cont_px or int(out_sc.sum()) < min_cont_px:
        step_out_sc = 3.0
        in_sc = pm_clean & _mx(adj_scene_sub, 3)
        out_sc = adj_scene_sub & _mx(pm_clean, 3)
    if int(in_sc.sum()) < min_cont_px or int(out_sc.sum()) < min_cont_px:
        return False

    step_out_fg = 2.0
    in_fg = pm_clean & _mx(healthy_fg_sub, 2)
    out_fg = healthy_fg_sub & _mx(pm_clean, 2)
    if int(in_fg.sum()) < min_cont_px or int(out_fg.sum()) < min_cont_px:
        step_out_fg = 3.0
        in_fg = pm_clean & _mx(healthy_fg_sub, 3)
        out_fg = healthy_fg_sub & _mx(pm_clean, 3)

    # Base local outward gradient `-grad(blur(pm_clean))`
    ones_s = torch.ones_like(pm_clean, dtype=torch.float32)
    pm_sm = _blur_sub(pm_clean.float()[None], ones_s, sig=1.5)[0]
    pm_pad = Fn.pad(pm_sm[None, None], (1, 1, 1, 1), mode="replicate")[0, 0]
    nx_raw = -0.5 * (pm_pad[1:-1, 2:] - pm_pad[1:-1, :-2])
    ny_raw = -0.5 * (pm_pad[2:, 1:-1] - pm_pad[:-2, 1:-1])
    n_len = torch.hypot(nx_raw, ny_raw).clamp(min=1e-5)
    nx_base = nx_raw / n_len
    ny_base = ny_raw / n_len

    # Half-res image gradient (Ix, Iy) on Luma channel `I_sub[0]`
    Y_pad = Fn.pad(I_sub[0:1, None], (1, 1, 1, 1), mode="replicate")[0, 0]
    Ix = 0.5 * (Y_pad[1:-1, 2:] - Y_pad[1:-1, :-2])
    Iy = 0.5 * (Y_pad[2:, 1:-1] - Y_pad[:-2, 1:-1])
    grad_2 = torch.stack([Ix, Iy], dim=0)

    y_loc, x_loc = torch.meshgrid(
        torch.arange(h_s, device=dev, dtype=torch.float32) + 0.5,
        torch.arange(w_s, device=dev, dtype=torch.float32) + 0.5,
        indexing="ij",
    )
    wt = torch.tensor([1.0, 0.7, 0.7], device=dev, dtype=I_sub.dtype)[:, None, None]

    # Physical/quantization derivation of `edge_thr`:
    # For independent pixel noise of std `1.0 * sc`, central difference `0.5 * (Y[x+1] - Y[x-1]) / sc`
    # has noise std `sigma_gt = 1 / sqrt(2) = 0.7071`. Requiring BOTH inward and outward sides individually
    # to exceed `1.15 / scale` (`1.63 * sigma_gt` at scale=1.0 -> `< 0.003` joint same-sign false-positive
    # rate across independent samples, floored at `1.2 * sigma_gt = 0.85` at scale=1.3) detects genuine
    # crossing structural edges while rejecting noise and one-sided occluder stripes.
    edge_thr = max(0.85, 1.15 / max(scale, 0.5))

    def _measure_rim_contact(in_mask, out_mask, step_out=2.0):
        if int(in_mask.sum()) == 0 or int(out_mask.sum()) == 0:
            return None
        # Per-pixel local contact normal `(nx_c, ny_c)` pointing directly from `pm_clean` toward `out_mask`
        # (never averaged across the whole rim, preventing left/right `+1` vs `-1` cancellation!).
        out_sm = _blur_sub(out_mask.float()[None], ones_s, sig=1.5)[0]
        out_pad = Fn.pad(out_sm[None, None], (1, 1, 1, 1), mode="replicate")[0, 0]
        ox_g = 0.5 * (out_pad[1:-1, 2:] - out_pad[1:-1, :-2])
        oy_g = 0.5 * (out_pad[2:, 1:-1] - out_pad[:-2, 1:-1])
        cx_raw = nx_raw + ox_g
        cy_raw = ny_raw + oy_g
        c_len = torch.hypot(cx_raw, cy_raw)
        nx_c = torch.where(c_len > 1e-4, cx_raw / c_len.clamp(min=1e-5), nx_base)
        ny_c = torch.where(c_len > 1e-4, cy_raw / c_len.clamp(min=1e-5), ny_base)

        xi_in = (x_loc - 1.0 * nx_c).clamp(0.5, w_s - 0.5)
        yi_in = (y_loc - 1.0 * ny_c).clamp(0.5, h_s - 0.5)
        xo_out = (x_loc + step_out * nx_c).clamp(0.5, w_s - 0.5)
        yo_out = (y_loc + step_out * ny_c).clamp(0.5, h_s - 0.5)

        lands_out = _opt1()._rd_bool(_mx(out_mask, 1), xo_out, yo_out)
        valid_rim = in_mask & lands_out
        if int(valid_rim.sum()) == 0:
            valid_rim = in_mask

        C_in = _opt1().bil(I_sub, xi_in, yi_in)
        C_out = _opt1().bil(I_sub, xo_out, yo_out)
        d_col = ((C_in - C_out).abs() * wt).sum(0) / sc_val

        g_across = (Ix * nx_c + Iy * ny_c).abs() / sc_val

        g_in = _opt1().bil(grad_2, xi_in, yi_in)
        g_out = _opt1().bil(grad_2, xo_out, yo_out)
        gt_in = (-g_in[0] * ny_c + g_in[1] * nx_c) / sc_val
        gt_out = (-g_out[0] * ny_c + g_out[1] * nx_c) / sc_val
        g_diff = (g_in - g_out).norm(dim=0) / sc_val
        return valid_rim, nx_c, ny_c, d_col, g_across, gt_in, gt_out, g_diff

    def _coplanar_rim_mask(valid_r, out_mask, nx_c, ny_c, d_col, g_acr, gt_i, gt_o, dv_sub, step_out=2.0, v_min_sub=None):
        same_face_cont = valid_r & (d_col <= 2.2 * scale) & (g_acr <= 1.8 * scale)
        if bool(same_face_cont.any()):
            w_sf = same_face_cont.float()[None, None]
            num_nf = Fn.avg_pool2d(torch.stack([nx_c, ny_c], dim=0)[None] * w_sf, 3, 1, 1)[0]
            den_nf = Fn.avg_pool2d(w_sf, 3, 1, 1)[0]
            n_face = torch.where(den_nf > 1e-4, num_nf / den_nf.clamp(min=1e-4), torch.stack([nx_c, ny_c], dim=0))
            nf_len = torch.hypot(n_face[0], n_face[1]).clamp(min=1e-5)
            nfx, nfy = n_face[0] / nf_len, n_face[1] / nf_len
            probe_img = _mx(same_face_cont, 2) & (~out_mask)
            probe_shaft = pm_clean & _mx(same_face_cont, 1)
            xi_p = (x_loc - 2.0 * nfx).clamp(0.5, w_s - 0.5)
            yi_p = (y_loc - 2.0 * nfy).clamp(0.5, h_s - 0.5)
            xo_p = (x_loc + step_out * nfx).clamp(0.5, w_s - 0.5)
            yo_p = (y_loc + step_out * nfy).clamp(0.5, h_s - 0.5)
            g_in_f = _opt1().bil(grad_2, xi_p, yi_p)
            g_out_f = _opt1().bil(grad_2, xo_p, yo_p)
            gt_if = (-g_in_f[0] * nfy + g_in_f[1] * nfx) / sc_val
            gt_of = (-g_out_f[0] * nfy + g_out_f[1] * nfx) / sc_val
            clean_inward = ~_opt1()._rd_bool(_mx(out_mask, 2), xi_p, yi_p)
            img_edge_cross = (
                probe_img
                & clean_inward
                & ((gt_if * gt_of) > 0.0)
                & (gt_if.abs() >= edge_thr)
                & (gt_of.abs() >= edge_thr)
            )
            # Collinear narrow-shaft continuation on `union_m = pm_clean | out_mask` (internal contact
            # seam vanishes identically on `union_m`, while shared exterior shaft walls persist with
            # aligned gradient vectors `(un_gi . un_go) >= 0.08` across the cut!):
            un_f_pad = Fn.pad((pm_clean | out_mask).float()[None, None], (1, 1, 1, 1), mode="replicate")[0, 0]
            un_grad = torch.stack(
                [0.5 * (un_f_pad[1:-1, 2:] - un_f_pad[1:-1, :-2]), 0.5 * (un_f_pad[2:, 1:-1] - un_f_pad[:-2, 1:-1])],
                dim=0,
            )
            xi_s = (x_loc - 1.5 * nfx).clamp(0.5, w_s - 0.5)
            yi_s = (y_loc - 1.5 * nfy).clamp(0.5, h_s - 0.5)
            un_gi = _opt1().bil(un_grad, xi_s, yi_s)
            un_go = _opt1().bil(un_grad, xo_p, yo_p)
            ut_if = -un_gi[0] * nfy + un_gi[1] * nfx
            ut_of = -un_go[0] * nfy + un_go[1] * nfx
            aligned_wall = probe_shaft & ((un_gi * un_go).sum(0) >= 0.08)
            pos_wall = aligned_wall & (ut_if >= 0.20) & (ut_of >= 0.20)
            neg_wall = aligned_wall & (ut_if <= -0.20) & (ut_of <= -0.20)
            has_pos = bool((pos_wall | (img_edge_cross & (gt_if > 0.0))).any())
            has_neg = bool((neg_wall | (img_edge_cross & (gt_if < 0.0))).any())
            shaft_cross = (pos_wall | neg_wall) if (has_pos and has_neg) else torch.zeros_like(valid_r)
            same_sign_cross = img_edge_cross | shaft_cross
        else:
            same_sign_cross = torch.zeros_like(valid_r)

        if (not enforce_coplanar) or (dv_sub is None) or int(valid_r.sum()) == 0:
            return valid_r, same_sign_cross

        if v_min_sub is not None:
            if isinstance(v_min_sub, (tuple, list)):
                vm_max = torch.zeros_like(nx_c)
                for vm_s in v_min_sub:
                    if vm_s is not None:
                        vm_max = torch.maximum(vm_max, vm_s)
            else:
                vm_max = v_min_sub
            tau_dv = (2.2 + 0.04 * vm_max) * scale
        else:
            tau_dv = 2.2 * scale
        if isinstance(dv_sub, (tuple, list)):
            dv_n = torch.zeros_like(nx_c)
            dv_t = torch.zeros_like(nx_c)
            for dv_s in dv_sub:
                if dv_s is not None:
                    dv_n = torch.maximum(dv_n, (dv_s[0] * nx_c + dv_s[1] * ny_c).abs())
                    dv_t = torch.maximum(dv_t, (-dv_s[0] * ny_c + dv_s[1] * nx_c).abs())
        else:
            dv_n = (dv_sub[0] * nx_c + dv_sub[1] * ny_c).abs()
            dv_t = (-dv_sub[0] * ny_c + dv_sub[1] * nx_c).abs()
        non_coplanar_motion = (dv_n > tau_dv) | (dv_t > tau_dv)

        cross_protected = same_face_cont & _mx(same_sign_cross, 3)
        occ_orient = valid_r & non_coplanar_motion & (~cross_protected)
        return valid_r & (~occ_orient), same_sign_cross

    sc_m = _measure_rim_contact(in_sc, out_sc, step_out_sc)
    if sc_m is None:
        return False
    v_sc_raw, nx_sc, ny_sc, d_col_sc, g_acr_sc, gt_in_sc, gt_out_sc, g_diff_sc = sc_m
    v_sc, cross_sc = _coplanar_rim_mask(
        v_sc_raw, adj_scene_sub, nx_sc, ny_sc, d_col_sc, g_acr_sc, gt_in_sc, gt_out_sc, dv_target_sub, step_out_sc, v_min_target_sub
    )
    if int(v_sc.sum()) < min_cont_px:
        return False

    # 1. Colour + no-step-outline continuation pixels across coplanar (`co`) contact into target:
    tau_col_sc = 2.2 * scale
    tau_acr_sc = 1.8 * scale
    cont_sc_mask = v_sc & (d_col_sc <= tau_col_sc) & (g_acr_sc <= tau_acr_sc)
    n_cont_sc = int(cont_sc_mask.sum())
    if n_cont_sc < min_cont_px:
        return False

    # Measure veto-layer contact & identify blocked occluding (`N > P`) perimeter pixels
    fg_m = _measure_rim_contact(in_fg, out_fg, step_out_fg)
    occ_blocked_rim = v_sc_raw & (~v_sc)
    if fg_m is not None:
        v_fg_raw, nx_fg, ny_fg, d_col_fg, g_acr_fg, gt_in_fg, gt_out_fg, _ = fg_m
        v_fg, _ = _coplanar_rim_mask(
            v_fg_raw, healthy_fg_sub, nx_fg, ny_fg, d_col_fg, g_acr_fg, gt_in_fg, gt_out_fg, dv_veto_sub, step_out_fg, v_min_veto_sub
        )
        occ_blocked_rim = occ_blocked_rim | (v_fg_raw & (~v_fg))
    else:
        v_fg = None

    # 2. Edge continuation across coplanar (`co`) boundary into target:
    near_cont_sc = _mx(cont_sc_mask, 2)
    has_crossing_edge = bool((cross_sc & near_cont_sc).any())

    perim_mask = pm_clean & (~_erode(pm_clean, 1))
    coplanar_perim = max(int((perim_mask & (~occ_blocked_rim)).sum()), min_cont_px)
    wide_seamless = (
        (float(n_cont_sc) / float(coplanar_perim) >= 0.35)
        and (float(n_cont_sc) / float(max(int(v_sc.sum()), 1)) >= 0.50)
        and (float(d_col_sc[cont_sc_mask].mean()) <= 1.6 * scale)
        and (float(g_diff_sc[cont_sc_mask].mean()) <= 1.2 * scale)
    )
    if not (has_crossing_edge or wide_seamless):
        return False

    # 3. "... AND NOT into the veto layer" (filtered per-pixel to coplanar `co` contacts):
    if v_fg is not None:
        n_v_fg = int(v_fg.sum())
        if n_v_fg >= min_cont_px:
            cont_fg_mask = v_fg & (d_col_fg <= 2.5 * scale) & (g_acr_fg <= 2.0 * scale)
            n_cont_fg = int(cont_fg_mask.sum())
            max_allowed_fg_cont = min(2, int(0.12 * n_v_fg))
            if n_cont_fg > max_allowed_fg_cont:
                return False

            med_sc_cont = float(d_col_sc[cont_sc_mask].median())
            med_fg_all = float(d_col_fg[v_fg].median())
            if (med_fg_all - med_sc_cont) < (1.5 / max(scale, 0.5)):
                return False

    return True


def _rim_continues_into_scene_not_fg_sub(pm_clean, adj_scene_sub, healthy_fg_sub, I_sub, sc, scale):
    return _rim_continues_into_target_not_veto_sub(pm_clean, adj_scene_sub, healthy_fg_sub, I_sub, sc, scale)


def _check_rule5_cut_inside_thing_allowed(
    pm_clean, thing_sub, fg_orig_sub, bar_sub, va_cand_sub, vb_cand_sub,
    sc_cov_sub, fg_occ_cand_sub, I_sub, C_orig, by0, by1, bx0, bx1, scale
):
    """Rule 5: 'Whole pieces only; a cut inside a thing only where covering is seen.'"""
    rest_fg = thing_sub & (~pm_clean) & (~bar_sub)
    n_pm = int(pm_clean.sum())
    n_rest = int(rest_fg.sum())
    if n_rest < 6 or n_pm >= int(0.85 * (n_pm + n_rest)):
        return True

    cut_seam = _mx(pm_clean, 1) & rest_fg
    if not bool(cut_seam.any()):
        return True

    cov_in_nb = False
    for cov_s in (fg_occ_cand_sub if fg_occ_cand_sub else sc_cov_sub):
        if cov_s is not None and float((pm_clean & cov_s).float().sum()) / max(n_pm, 1) >= 0.20:
            cov_in_nb = True
            break

    ma_sub = C_orig.ma[:, by0:by1, bx0:bx1].float()
    mb_sub = C_orig.mb[:, by0:by1, bx0:bx1].float()
    def _finite_med2(vec_2n: torch.Tensor) -> Optional[torch.Tensor]:
        fin = torch.isfinite(vec_2n).all(dim=0)
        if not bool(fin.any()):
            return None
        return vec_2n[:, fin].median(dim=1).values

    v_rest_a = _finite_med2(ma_sub[:, cut_seam])
    v_cand_a = _finite_med2(va_cand_sub[:, pm_clean])
    v_rest_b = _finite_med2(mb_sub[:, cut_seam])
    v_cand_b = _finite_med2(vb_cand_sub[:, pm_clean])

    h_s, w_s = pm_clean.shape
    y_l, x_l = torch.meshgrid(
        torch.arange(h_s, device=pm_clean.device, dtype=torch.float32) + 0.5,
        torch.arange(w_s, device=pm_clean.device, dtype=torch.float32) + 0.5,
        indexing="ij",
    )
    swept_overlap = False
    dvs = []
    if v_cand_a is not None and v_rest_a is not None:
        dvs.append(v_cand_a - v_rest_a)
    if v_cand_b is not None and v_rest_b is not None:
        dvs.append(v_cand_b - v_rest_b)
    for dv in dvs:
        if bool(torch.isfinite(dv).all()) and float(dv.norm()) > 3.0:
            xr = x_l + dv[0]
            yr = y_l + dv[1]
            in_b = (xr >= 0.0) & (xr < w_s) & (yr >= 0.0) & (yr < h_s)
            ov = pm_clean & in_b & _opt1()._rd_bool(_mx(rest_fg, 1), xr, yr)
            if float(ov.float().sum()) / max(n_pm, 1) >= 0.15:
                swept_overlap = True
                break

    if not (cov_in_nb or swept_overlap):
        return False

    ext_bg = (~fg_orig_sub) & (~bar_sub)
    touches_exterior = int((pm_clean & _mx(ext_bg, 1)).sum()) >= 2
    if not touches_exterior:
        sc_val = max(float(C_orig.sc), 1e-3)
        wt = torch.tensor([1.0, 0.7, 0.7], device=I_sub.device, dtype=I_sub.dtype)[:, None, None]
        pm_core = _erode(pm_clean, 1)
        pm_samp = pm_core if int(pm_core.sum()) >= 4 else pm_clean
        rest_outer = _mx(pm_clean, 3) & (~_mx(pm_clean, 1)) & rest_fg
        rest_samp = rest_outer if int(rest_outer.sum()) >= 4 else cut_seam
        c_pm = I_sub[:, pm_samp].median(dim=1).values
        c_rest = I_sub[:, rest_samp].median(dim=1).values
        seam_contrast = float(((c_pm - c_rest).abs() * wt[:, 0, 0]).sum()) / sc_val
        if seam_contrast < 2.2 * float(scale):
            return False

    return True


def _bridge_passes_inbounds_only(
    bridge_cand, va_fg_sub, vb_fg_sub, ba_sc_sub, bb_sc_sub,
    by0, by1, bx0, bx1, C_i, C_next, C_prev, X_sub, Y_sub, scale, cm_best_vis=None,
):
    """Evaluate `<= 2 px` `bridge_raw` strictly on in-bounds (`ins & ~bar`) pixels —
    NEVER using outside-the-picture (`~ins`) or black-bar pixels as evidence!
    """
    if not bool(bridge_cand.any()):
        return bridge_cand
    tau_pass = 3.0 * float(scale)
    ok_mask = bridge_cand
    if cm_best_vis is not None:
        ok_mask = ok_mask & torch.isfinite(cm_best_vis) & (cm_best_vis <= tau_pass)
        if not bool(ok_mask.any()):
            return ok_mask

    I_i = C_i.I
    H, W = I_i.shape[-2:]
    I_sub = I_i[:, by0:by1, bx0:bx1]
    sc_val = max(float(C_i.sc), 1e-3)
    wt = torch.tensor([1.0, 0.7, 0.7], device=I_i.device, dtype=I_i.dtype)[:, None, None]

    any_fg_in = torch.zeros_like(ok_mask)
    fg_all_in_ok = torch.ones_like(ok_mask)
    sh_list = []
    efg_list = []
    esc_list = []

    for C_nb, I_nb, V_fg_s, V_sc_s in (
        (C_next, C_i.nb[0], va_fg_sub, ba_sc_sub),
        (C_prev, C_i.nb[1], vb_fg_sub, bb_sc_sub),
    ):
        if I_nb is None:
            continue
        xf, yf = X_sub + V_fg_s[0], Y_sub + V_fg_s[1]
        xs, ys = X_sub + V_sc_s[0], Y_sub + V_sc_s[1]
        fin_f = torch.isfinite(xf) & torch.isfinite(yf)
        fin_s = torch.isfinite(xs) & torch.isfinite(ys)
        xf_safe = torch.where(fin_f, xf, X_sub)
        yf_safe = torch.where(fin_f, yf, Y_sub)
        xs_safe = torch.where(fin_s, xs, X_sub)
        ys_safe = torch.where(fin_s, ys, Y_sub)
        ins_f = fin_f & (xf_safe >= 1.0) & (xf_safe <= W - 1.0) & (yf_safe >= 1.0) & (yf_safe <= H - 1.0)
        ins_s = fin_s & (xs_safe >= 1.0) & (xs_safe <= W - 1.0) & (ys_safe >= 1.0) & (ys_safe <= H - 1.0)
        if C_nb is not None and hasattr(C_nb, "bar"):
            ins_f = ins_f & (~_opt1()._rd_bool(C_nb.bar, xf_safe, yf_safe))
            ins_s = ins_s & (~_opt1()._rd_bool(C_nb.bar, xs_safe, ys_safe))

        Wf = _opt1().bil(I_nb, xf_safe, yf_safe)
        Ws = _opt1().bil(I_nb, xs_safe, ys_safe)
        fin_I = torch.isfinite(I_sub).all(dim=0)
        ins_f = ins_f & fin_I & torch.isfinite(Wf).all(dim=0)
        ins_s = ins_s & fin_I & torch.isfinite(Ws).all(dim=0)
        I_sub_safe = torch.where(torch.isfinite(I_sub), I_sub, torch.zeros_like(I_sub))
        Wf_safe = torch.where(torch.isfinite(Wf), Wf, I_sub_safe)
        Ws_safe = torch.where(torch.isfinite(Ws), Ws, I_sub_safe)
        e_f = ((Wf_safe - I_sub_safe).abs() * wt).sum(0) / sc_val
        e_s = ((Ws_safe - I_sub_safe).abs() * wt).sum(0) / sc_val

        any_fg_in = any_fg_in | ins_f
        fg_all_in_ok = fg_all_in_ok & ((~ins_f) | (e_f <= tau_pass))
        sh_list.append(ins_f & ins_s)
        efg_list.append(e_f)
        esc_list.append(e_s)

    if not sh_list:
        return torch.zeros_like(ok_mask)
    if len(sh_list) == 1:
        any_sh = sh_list[0]
        e_fg_sh = efg_list[0]
        e_sc_sh = esc_list[0]
    else:
        sh0, sh1 = sh_list[0], sh_list[1]
        any_sh = sh0 | sh1
        both_sh = sh0 & sh1
        e_fg_sh = torch.where(both_sh, torch.maximum(efg_list[0], efg_list[1]), torch.where(sh0, efg_list[0], efg_list[1]))
        e_sc_sh = torch.where(both_sh, torch.maximum(esc_list[0], esc_list[1]), torch.where(sh0, esc_list[0], esc_list[1]))

    return ok_mask & any_fg_in & fg_all_in_ok & any_sh & (e_fg_sh <= tau_pass) & (e_fg_sh + 0.5 * float(scale) < e_sc_sh)


def _extract_touching_fg_candidates_sub(pm_sub, healthy_fg_sub, ma_sub, mb_sub, return_masks=False):
    """Build candidate `(va_sub, vb_sub[, mask_sub])` fields from adjacent `healthy_fg_sub` strictly on sub-box."""
    h_s, w_s = pm_sub.shape
    dev = pm_sub.device
    ring = _mx(pm_sub, 3) & (~pm_sub) & healthy_fg_sub
    if int(ring.sum()) < 6:
        ring = _mx(pm_sub, 8) & (~pm_sub) & healthy_fg_sub
    if int(ring.sum()) < 6:
        return []

    cands = []
    w_ring = ring.float()
    va_loc = _local_fill(ma_sub, w_ring, 1e-2)
    vb_loc = _local_fill(mb_sub, w_ring, 1e-2)
    cands.append((va_loc, vb_loc, healthy_fg_sub))

    ring_np = ring.detach().cpu().numpy().astype(np.uint8)
    n_rc, rc_lbl, rc_stats, _ = cv2.connectedComponentsWithStats(ring_np, connectivity=8)
    if n_rc > 2:
        for rcid in range(1, n_rc):
            if int(rc_stats[rcid, cv2.CC_STAT_AREA]) < 6:
                continue
            sub_m = torch.from_numpy(rc_lbl == rcid).to(dev)
            va_s = ma_sub[:, sub_m].median(dim=1).values[:, None, None].expand(2, h_s, w_s)
            vb_s = mb_sub[:, sub_m].median(dim=1).values[:, None, None].expand(2, h_s, w_s)
            if all(
                max(
                    float((va_s[:, pm_sub] - ca[:, pm_sub]).norm(dim=0).mean()),
                    float((vb_s[:, pm_sub] - cb[:, pm_sub]).norm(dim=0).mean()),
                ) > 2.0
                for ca, cb, _ in cands
            ):
                cands.append((va_s, vb_s, sub_m))
    if return_masks:
        return cands
    return [(ca, cb) for ca, cb, _ in cands]


def _unpooled_bt_comb_err(I_i, fg_i, ma_i, mb_i, ba_i, bb_i, sc_i, bar_i, nb_next, nb_prev, fg_next, fg_prev, bar_next, bar_prev, vback_next, vback_prev):
    """1-px subpixel Birchfield-Tomasi residual (WITHOUT tol_bt's 5x5 spatial box blur)."""
    H, W = I_i.shape[-2:]
    dev = I_i.device
    X_h, Y_h = _opt1()._grid_half(H, W, dev)
    Va = torch.where(fg_i[None], ma_i, ba_i)
    Vb = torch.where(fg_i[None], mb_i, bb_i)
    wt = torch.tensor([1.0, 0.7, 0.7], device=dev, dtype=I_i.dtype)[:, None, None]
    sc_val = max(float(sc_i), 1e-3)

    lo, hi = I_i, I_i
    for ej, ei in _opt1().N4:
        Jh = 0.5 * (I_i + _opt1().shift(I_i, ej, ei))
        lo = torch.minimum(lo, Jh)
        hi = torch.maximum(hi, Jh)

    errs = []
    avail = []
    for I_nb, fg_nb0, bar_nb0, V_ij, V_fg_ij, vback_nb in (
        (nb_next, fg_next, bar_next, Va, ma_i, vback_next),
        (nb_prev, fg_prev, bar_prev, Vb, mb_i, vback_prev),
    ):
        if I_nb is None:
            continue
        xn, yn = X_h + V_ij[0], Y_h + V_ij[1]
        fin_xy = torch.isfinite(xn) & torch.isfinite(yn)
        xn_safe = torch.where(fin_xy, xn, X_h)
        yn_safe = torch.where(fin_xy, yn, Y_h)
        ins = fin_xy & (xn_safe >= 0.5) & (xn_safe <= W - 0.5) & (yn_safe >= 0.5) & (yn_safe <= H - 0.5)
        if bar_nb0 is not None:
            ins = ins & (~_opt1()._rd_bool(bar_nb0, xn_safe, yn_safe))
        if fg_nb0 is not None:
            fg_nb_dil = _opt1()._rd_bool(_mx(fg_nb0, 2), xn_safe, yn_safe)
            unocc_bg = ins & (~fg_nb_dil)
            if vback_nb is not None:
                fg_nb_raw = _opt1()._rd_bool(fg_nb0, xn_safe, yn_safe)
                v_ret = _opt1().bil(vback_nb, xn_safe, yn_safe)
                same_obj = (v_ret + V_ij).norm(dim=0) <= (3.0 + 0.05 * V_ij.norm(dim=0))
                xp, yp = xn_safe + v_ret[0], yn_safe + v_ret[1]
                fin_xp = torch.isfinite(xp) & torch.isfinite(yp)
                xp_safe = torch.where(fin_xp, xp, X_h)
                yp_safe = torch.where(fin_xp, yp, Y_h)
                in_xp = fin_xp & (xp_safe >= 0.5) & (xp_safe <= W - 0.5) & (yp_safe >= 0.5) & (yp_safe <= H - 0.5)
                v_fwd_at_xp = _opt1().bil(V_fg_ij, xp_safe, yp_safe)
                fb_occ = in_xp & _opt1()._rd_bool(fg_i, xp_safe, yp_safe) & ((v_fwd_at_xp + v_ret).norm(dim=0) <= (3.0 + 0.05 * v_ret.norm(dim=0)))
                unocc_fg = ins & (~(fg_nb_raw & (~same_obj) & fb_occ))
            else:
                unocc_fg = ins
            unocc = torch.where(fg_i, unocc_fg, unocc_bg)
        else:
            unocc = ins
        unocc = unocc & (~bar_i)
        W_nb = _opt1().bil(I_nb, xn_safe, yn_safe)
        fin_img = torch.isfinite(W_nb).all(dim=0) & torch.isfinite(I_i).all(dim=0)
        unocc = unocc & fin_img
        I_i_safe = torch.where(torch.isfinite(I_i), I_i, torch.zeros_like(I_i))
        W_nb_safe = torch.where(torch.isfinite(W_nb), W_nb, I_i_safe)
        m_f = unocc.float()
        n15 = Fn.avg_pool2d(m_f[None, None], 15, 1, 7)[0]
        d0 = (Fn.avg_pool2d(((W_nb_safe - I_i_safe) * m_f[None])[None], 15, 1, 7)[0] / n15.clamp(min=0.05)).clamp(-12.0, 12.0)
        W_adj = W_nb_safe - d0
        diff0 = torch.where(W_adj < lo, lo - W_adj, torch.where(W_adj > hi, W_adj - hi, torch.zeros_like(W_adj)))
        e1 = ((diff0 * wt).sum(0) / sc_val) * m_f
        errs.append(e1)
        avail.append(unocc)

    if not errs:
        return torch.zeros((H, W), device=dev)
    if len(errs) == 1:
        return errs[0]
    both = avail[0] & avail[1]
    return torch.where(both, torch.maximum(errs[0], errs[1]), torch.where(avail[0], errs[0], errs[1]))


def _refine_one_cut_6b(
    side_label, pid_start, C_orig, C_next, C_prev, o_base, scale, fill_fn, blur_fn, calm_fn,
    do_rule2=True, do_borrow=False, borrow_thr=0.50,
):
    """Run Option 6b evidence-clean piece referee (+ optional decoupled Part 6n borrowing when `do_borrow=True`)."""
    borrow_thr = float(borrow_thr)
    scale = float(scale)
    I_i = C_orig.I
    H, W = I_i.shape[-2:]
    dev = I_i.device
    X_h, Y_h = _opt1()._grid_half(H, W, dev)
    bar_i = getattr(C_orig, "bar", torch.zeros((H, W), dtype=torch.bool, device=dev))
    fg_next = C_next.fg if C_next is not None else None
    fg_prev = C_prev.fg if C_prev is not None else None
    bar_next = getattr(C_next, "bar", None) if C_next is not None else None
    bar_prev = getattr(C_prev, "bar", None) if C_prev is not None else None
    vback_next = C_next.mb if (C_next is not None and hasattr(C_next, "mb")) else None
    vback_prev = C_prev.ma if (C_prev is not None and hasattr(C_prev, "ma")) else None

    tau_pix = 3.0 * scale
    tau_piece_fail = 4.0 * scale
    tau_found = 3.0 * scale
    tau_pass = 3.0 * scale
    opp_sep_min = 0.75 * scale
    min_piece = max(6, int(round(16.0 * scale)))

    d, T_cut, e_mat, tr_mat, va_j, vb_j = [q.float() for q in C_orig.mats]
    bg_clean = (~C_orig.zone) & (~bar_i)
    o_smooth = {**o_base, "even": max(float(o_base.get("even", 2.0)) * 2.0, 4.0)}
    ba_smooth = C_orig.wa + calm_fn(
        C_orig.P.va - C_orig.wa,
        bg_clean.float() * ((C_orig.P.va - C_orig.wa).norm(dim=0) < T_cut * 1.5),
        o_smooth,
    )
    bb_smooth = C_orig.wb + calm_fn(
        C_orig.P.vb - C_orig.wb,
        bg_clean.float() * ((C_orig.P.vb - C_orig.wb).norm(dim=0) < T_cut * 1.5),
        o_smooth,
    )

    min_err, any_avail = _opt1().eval_check_a_map(
        I_i, C_orig.fg, C_orig.ma, C_orig.mb, ba_smooth, bb_smooth, C_orig.sc, bar_i,
        C_orig.nb[0], C_orig.nb[1], fg_next, fg_prev, bar_next, bar_prev,
        vback_next=vback_next, vback_prev=vback_prev,
    )
    bad_pix = any_avail & (min_err > tau_pix) & (~bar_i)
    if bool(bad_pix.any()):
        e1_comb = _unpooled_bt_comb_err(
            I_i, C_orig.fg, C_orig.ma, C_orig.mb, ba_smooth, bb_smooth, C_orig.sc, bar_i,
            C_orig.nb[0], C_orig.nb[1], fg_next, fg_prev, bar_next, bar_prev, vback_next, vback_prev,
        )
        for _ in range(2):
            rim_b = bad_pix & (~_erode(bad_pix, 1))
            bad_pix = bad_pix & (~(rim_b & (e1_comb <= tau_pix)))
    bad_closed = _erode(_mx(bad_pix, 1), 1) | bad_pix

    C_out = copy.copy(C_orig)
    C_out.ba = ba_smooth
    C_out.bb = bb_smooth
    z_empty = torch.zeros((H, W), dtype=torch.bool, device=dev)
    z_pid = torch.zeros((H, W), dtype=torch.int32, device=dev)
    if not bool(bad_closed.any()):
        return C_out, z_empty, z_empty.clone(), z_empty.clone(), [], z_pid, pid_start, z_empty.clone()

    rfg_dil_next = _real_fg_dilated(C_next, True)
    rfg_dil_prev = _real_fg_dilated(C_prev, False)

    fg_np = (C_orig.fg & (~bar_i)).detach().cpu().numpy().astype(np.uint8)
    _, fg_cc_labels, fg_cc_stats, _ = cv2.connectedComponentsWithStats(fg_np, connectivity=8)
    fg_cc_full_t = torch.from_numpy(fg_cc_labels).to(device=dev, dtype=torch.int32)

    sc_sides_full = []
    for C_nb, I_nb, V_sc_full, rfg_nb, vback_nb, is_nx in (
        (C_next, C_orig.nb[0], ba_smooth, rfg_dil_next, vback_next, True),
        (C_prev, C_orig.nb[1], bb_smooth, rfg_dil_prev, vback_prev, False),
    ):
        if I_nb is None:
            sc_sides_full.append(None)
        else:
            sc_sides_full.append(
                _eval_side_visibility_and_phot_box(
                    False, V_sc_full, C_orig.ma, C_orig, C_nb, I_nb, rfg_nb, vback_nb, 0, H, 0, W, X_h, Y_h,
                    is_next=is_nx, scale=scale,
                )
            )

    new_fg = C_orig.fg.clone()
    new_ma = C_orig.ma.clone()
    new_mb = C_orig.mb.clone()
    unresolved_h = torch.zeros((H, W), dtype=torch.bool, device=dev)
    borrow_unres_h = torch.zeros((H, W), dtype=torch.bool, device=dev)
    to_scene_h = torch.zeros((H, W), dtype=torch.bool, device=dev)
    to_fg_h = torch.zeros((H, W), dtype=torch.bool, device=dev)
    changed_pid_h = torch.zeros((H, W), dtype=torch.int32, device=dev)

    healthy_fg = C_orig.fg & (~bad_closed) & (~bar_i)
    healthy_scene = (~C_orig.fg) & (~bad_closed) & (~bar_i)

    piece_records = []
    next_pid = int(pid_start)

    for was_fg in (True, False):
        layer_bad = (bad_closed & C_orig.fg) if was_fg else (bad_closed & (~C_orig.fg))
        if not bool(layer_bad.any()):
            continue
        arr = layer_bad.detach().cpu().numpy().astype(np.uint8)
        n_cc, labels, stats, _ = cv2.connectedComponentsWithStats(arr, connectivity=8)

        for cid in range(1, n_cc):
            area = int(stats[cid, cv2.CC_STAT_AREA])
            if area < min_piece:
                continue

            x0_b = int(stats[cid, cv2.CC_STAT_LEFT])
            y0_b = int(stats[cid, cv2.CC_STAT_TOP])
            w_b = int(stats[cid, cv2.CC_STAT_WIDTH])
            h_b = int(stats[cid, cv2.CC_STAT_HEIGHT])
            by0 = max(0, y0_b - _BBOX_PAD)
            by1 = min(H, y0_b + h_b + _BBOX_PAD)
            bx0 = max(0, x0_b - _BBOX_PAD)
            bx1 = min(W, x0_b + w_b + _BBOX_PAD)

            pm_sub = torch.from_numpy(labels[by0:by1, bx0:bx1] == cid).to(dev)
            bar_sub = bar_i[by0:by1, bx0:bx1]
            fg_orig_sub = C_orig.fg[by0:by1, bx0:bx1]

            pm_clean = pm_sub & (~bar_sub)
            n_px = int(pm_clean.sum())
            if n_px < min_piece:
                continue

            avail_sub = any_avail[by0:by1, bx0:bx1] & pm_clean
            if int(avail_sub.sum()) == 0:
                continue
            E_init = float(min_err[by0:by1, bx0:bx1][avail_sub].mean())
            if E_init <= tau_piece_fail:
                continue

            pid = next_pid
            next_pid += 1

            if was_fg:
                pm_np_loc = pm_clean.detach().cpu().numpy()
                cc_ids = fg_cc_labels[by0:by1, bx0:bx1][pm_np_loc]
                cc_ids = cc_ids[cc_ids > 0]
                main_fg_cc = int(np.bincount(cc_ids).argmax()) if cc_ids.size > 0 else 0
                own_thing_full = (fg_cc_full_t == main_fg_cc) if main_fg_cc > 0 else C_orig.fg
                if main_fg_cc > 0:
                    ox_l = int(fg_cc_stats[main_fg_cc, cv2.CC_STAT_LEFT])
                    oy_t = int(fg_cc_stats[main_fg_cc, cv2.CC_STAT_TOP])
                    ow_b = int(fg_cc_stats[main_fg_cc, cv2.CC_STAT_WIDTH])
                    oh_b = int(fg_cc_stats[main_fg_cc, cv2.CC_STAT_HEIGHT])
                    own_thing_bbox = (max(0, oy_t), min(H, oy_t + oh_b), max(0, ox_l), min(W, ox_l + ow_b))
                else:
                    own_thing_bbox = (0, H, 0, W)
                thing_sub = own_thing_full[by0:by1, bx0:bx1]
            else:
                main_fg_cc = 0
                own_thing_full = None
                own_thing_bbox = None
                thing_sub = (~fg_orig_sub) & (~bar_sub)

            ba_sub = ba_smooth[:, by0:by1, bx0:bx1]
            bb_sub = bb_smooth[:, by0:by1, bx0:bx1]
            ma_sub = C_orig.ma[:, by0:by1, bx0:bx1]
            mb_sub = C_orig.mb[:, by0:by1, bx0:bx1]
            P_va_sub = C_orig.P.va[:, by0:by1, bx0:bx1].float()
            P_vb_sub = C_orig.P.vb[:, by0:by1, bx0:bx1].float()
            X_sub = X_h[by0:by1, bx0:bx1]
            Y_sub = Y_h[by0:by1, bx0:bx1]
            I_sub = I_i[:, by0:by1, bx0:bx1]

            # ------------------------------------------------------------------
            # RULE 1: Give the piece's own motion a fair chance first (cloth bends!)
            # ------------------------------------------------------------------
            r_search = _derive_local_thing_spread(
                was_fg, pm_clean, thing_sub, C_orig, ba_sub, bb_sub, by0, by1, bx0, bx1, scale
            )
            own_fit_a = ma_sub if was_fg else ba_sub
            own_fit_b = mb_sub if was_fg else bb_sub
            opp_fit_a = ba_sub if was_fg else ma_sub
            opp_fit_b = bb_sub if was_fg else mb_sub
            domain_sub = thing_sub | pm_clean

            pres_next = _smooth_local_search_one_side(
                was_fg, own_fit_a, P_va_sub, r_search, C_orig.ma,
                C_orig, C_next, C_orig.nb[0], rfg_dil_next, vback_next,
                by0, by1, bx0, bx1, X_sub, Y_sub, domain_sub,
                pm_mask=pm_clean, cand_thing_full=own_thing_full, is_next=True, healthy_fg_full=healthy_fg,
                scale=scale, v_opp_sub=opp_fit_a, own_thing_bbox=own_thing_bbox,
                v_meas_opp_dir=-P_vb_sub,
            )
            pres_prev = _smooth_local_search_one_side(
                was_fg, own_fit_b, P_vb_sub, r_search, C_orig.mb,
                C_orig, C_prev, C_orig.nb[1], rfg_dil_prev, vback_prev,
                by0, by1, bx0, bx1, X_sub, Y_sub, domain_sub,
                pm_mask=pm_clean, cand_thing_full=own_thing_full, is_next=False, healthy_fg_full=healthy_fg,
                scale=scale, v_opp_sub=opp_fit_b, own_thing_bbox=own_thing_bbox,
                v_meas_opp_dir=-P_va_sub,
            )

            min_vis_r1_px = max(6, int(round(_MIN_VIS_FRAC_R1 * n_px)))
            min_contra_r1_px = max(min_vis_r1_px, int(round(0.35 * n_px)))
            any_pass_r1 = False
            any_contradict_r1 = False
            best_own_vis_err = None
            best_own_vis_frac = 0.0

            for p_side in (pres_next, pres_prev):
                if p_side is None:
                    continue
                _, e_own_s, vis_own_s, _, _ = p_side
                m_vis = pm_clean & vis_own_s
                n_vis = int(m_vis.sum())
                v_frac = float(n_vis) / float(n_px)
                if n_vis >= min_vis_r1_px:
                    e_mean = float(e_own_s[m_vis].mean())
                    maj_ok = float((e_own_s[m_vis] <= 3.5 * scale).float().mean()) >= _MAJ_FRAC
                    if best_own_vis_err is None or e_mean < best_own_vis_err:
                        best_own_vis_err = e_mean
                        best_own_vis_frac = v_frac
                    if e_mean <= tau_found and maj_ok:
                        any_pass_r1 = True
                    if n_vis >= min_contra_r1_px and e_mean > 3.5 * scale:
                        any_contradict_r1 = True
            found_rule1 = bool(any_pass_r1 and (not any_contradict_r1))

            if found_rule1:
                piece_records.append(
                    dict(
                        pid=pid,
                        side=side_label,
                        cid=int(cid),
                        was_fg=bool(was_fg),
                        layer_group="things" if was_fg else "background",
                        area_half_px=int(n_px),
                        area_4k_px=int(4 * n_px),
                        bbox_half=[int(bx0), int(by0), int(bx1), int(by1)],
                        r_search_half=round(r_search, 3),
                        E_init=round(E_init, 3),
                        E_own_vis=round(best_own_vis_err, 3) if best_own_vis_err is not None else None,
                        changed=False,
                        new_owner="fg" if was_fg else "scene",
                        decision_rule="kept_rule1_found",
                        visible_evidence_frac=round(best_own_vis_frac, 4),
                    )
                )
                continue

            # ------------------------------------------------------------------
            # RULE 2: Compare candidates (`scene`, touching things) strictly on VISIBLE-UNDER-BOTH pixels
            # ------------------------------------------------------------------
            pres_sides = [s_ for s_ in (pres_next, pres_prev) if s_ is not None]
            sc_sides_sub = []
            sc_ins_sub = []
            sc_cov_sub = []
            for s_full in sc_sides_full:
                if s_full is not None:
                    e_f, vis_f, ins_f, occ_f = s_full
                    sub_t = (
                        e_f[by0:by1, bx0:bx1],
                        vis_f[by0:by1, bx0:bx1],
                        ins_f[by0:by1, bx0:bx1],
                        occ_f[by0:by1, bx0:bx1],
                    )
                    sc_sides_sub.append(sub_t)
                    sc_ins_sub.append(sub_t[2])
                    sc_cov_sub.append(sub_t[3])

            cur_va_sub = ma_sub if was_fg else ba_sub
            cur_vb_sub = mb_sub if was_fg else bb_sub
            touch_cands_m = _extract_touching_fg_candidates_sub(
                pm_clean, healthy_fg[by0:by1, bx0:bx1], ma_sub, mb_sub, return_masks=True
            )
            rest_thing_px = int((thing_sub & (~pm_clean) & (~bar_sub)).sum()) if was_fg else 0
            would_cut_thing_into_two_fg = bool(was_fg and rest_thing_px >= 6 and n_px < int(0.85 * (n_px + rest_thing_px)))

            eval_touch_list = []
            for idx_t, (va_t_sub, vb_t_sub, mask_t_sub) in enumerate(touch_cands_m):
                if was_fg and max(
                    float((va_t_sub[:, pm_clean] - cur_va_sub[:, pm_clean]).norm(dim=0).mean()),
                    float((vb_t_sub[:, pm_clean] - cur_vb_sub[:, pm_clean]).norm(dim=0).mean()),
                ) < 1.5:
                    continue
                if would_cut_thing_into_two_fg:
                    continue
                t_cc_ids = fg_cc_full_t[by0:by1, bx0:bx1][mask_t_sub].unique()
                t_cc_ids = t_cc_ids[t_cc_ids > 0]
                cand_t_full = torch.isin(fg_cc_full_t, t_cc_ids) if t_cc_ids.numel() > 0 else C_orig.fg
                fg_t_sides = []
                fg_t_occ = []
                for C_nb, I_nb, V_t_s, V_orig_f, rfg_nb, vback_nb, is_nx in (
                    (C_next, C_orig.nb[0], va_t_sub, C_orig.ma, rfg_dil_next, vback_next, True),
                    (C_prev, C_orig.nb[1], vb_t_sub, C_orig.mb, rfg_dil_prev, vback_prev, False),
                ):
                    if I_nb is not None:
                        st_t = _eval_side_visibility_and_phot_box(
                            True, V_t_s, V_orig_f, C_orig, C_nb, I_nb, rfg_nb, vback_nb,
                            by0, by1, bx0, bx1, X_sub, Y_sub,
                            cand_thing_full=cand_t_full, is_next=is_nx, healthy_fg_full=healthy_fg,
                            scale=scale, tol_mask=(fg_orig_sub | pm_clean) & (~bar_sub),
                        )
                        fg_t_sides.append(st_t)
                        fg_t_occ.append(st_t[3])
                eval_touch_list.append((idx_t, va_t_sub, vb_t_sub, mask_t_sub, fg_t_sides, fg_t_occ))

            rule2_cands = []
            if do_rule2:
                if was_fg and sc_sides_sub:
                    ok_sc, E_sc_sh, E_pr_sh, sh_frac_sc = _compare_candidate_visible_under_both(
                        pm_clean, pres_sides, sc_sides_sub, scale
                    )
                    if ok_sc:
                        allowed_r5 = _check_rule5_cut_inside_thing_allowed(
                            pm_clean, thing_sub, fg_orig_sub, bar_sub, ba_sub, bb_sub,
                            sc_cov_sub, None, I_sub, C_orig, by0, by1, bx0, bx1, scale,
                        )
                        if allowed_r5:
                            rule2_cands.append((E_sc_sh, E_pr_sh, sh_frac_sc, "scene", False, ba_sub, bb_sub, None))

                for idx_t, va_t_sub, vb_t_sub, _, fg_t_sides, fg_t_occ in eval_touch_list:
                    ok_t, E_t_sh, E_pr_t, sh_frac_t = _compare_candidate_visible_under_both(
                        pm_clean, pres_sides, fg_t_sides, scale
                    )
                    if ok_t:
                        if was_fg:
                            allowed_r5_t = _check_rule5_cut_inside_thing_allowed(
                                pm_clean, thing_sub, fg_orig_sub, bar_sub, va_t_sub, vb_t_sub,
                                sc_cov_sub, fg_t_occ, I_sub, C_orig, by0, by1, bx0, bx1, scale,
                            )
                            if not allowed_r5_t:
                                continue
                        if len(fg_t_sides) == 1:
                            cm_t_vis = torch.where(fg_t_sides[0][1], fg_t_sides[0][0], torch.full_like(fg_t_sides[0][0], torch.nan))
                        else:
                            e_s0, v_s0 = fg_t_sides[0][0], fg_t_sides[0][1]
                            e_s1, v_s1 = fg_t_sides[1][0], fg_t_sides[1][1]
                            cm_t_vis = torch.where(
                                v_s0 & v_s1,
                                torch.maximum(e_s0, e_s1),
                                torch.where(v_s0, e_s0, torch.where(v_s1, e_s1, torch.full_like(e_s0, torch.nan))),
                            )
                        if math.isfinite(float(E_t_sh)):
                            rule2_cands.append((E_t_sh, E_pr_t, sh_frac_t, f"fg_{idx_t}", True, va_t_sub, vb_t_sub, cm_t_vis))

            if rule2_cands:
                rule2_cands.sort(key=lambda x: x[0])
                E_best, E_pr_best, sh_frac_best, nm_best, fg_best, va_best, vb_best, cm_best_vis = rule2_cands[0]
                opp_cands = [rc[0] for rc in rule2_cands[1:] if rc[4] != fg_best]
                if (not opp_cands) or (min(opp_cands) - E_best >= opp_sep_min):
                    if not fg_best:
                        new_fg[by0:by1, bx0:bx1][pm_clean] = False
                        to_scene_h[by0:by1, bx0:bx1] |= pm_clean
                        changed_pid_h[by0:by1, bx0:bx1][pm_clean] = pid
                    else:
                        pm_apply = pm_clean
                        if not was_fg:
                            bridge_raw = (
                                _mx(pm_clean, 2)
                                & _mx(healthy_fg[by0:by1, bx0:bx1], 2)
                                & (~fg_orig_sub)
                                & (~pm_clean)
                                & (~bar_sub)
                            )
                            if bool(bridge_raw.any()):
                                bridge_raw = _bridge_passes_inbounds_only(
                                    bridge_raw, va_best, vb_best, ba_sub, bb_sub,
                                    by0, by1, bx0, bx1, C_orig, C_next, C_prev, X_sub, Y_sub, scale,
                                    cm_best_vis=cm_best_vis,
                                )
                            pm_apply = pm_clean | bridge_raw
                        new_fg[by0:by1, bx0:bx1][pm_apply] = True
                        new_ma[:, by0:by1, bx0:bx1] = torch.where(pm_apply[None], va_best, new_ma[:, by0:by1, bx0:bx1])
                        new_mb[:, by0:by1, bx0:bx1] = torch.where(pm_apply[None], vb_best, new_mb[:, by0:by1, bx0:bx1])
                        to_fg_h[by0:by1, bx0:bx1] |= pm_apply
                        changed_pid_h[by0:by1, bx0:bx1][pm_apply] = pid

                    piece_records.append(
                        dict(
                            pid=pid,
                            side=side_label,
                            cid=int(cid),
                            was_fg=bool(was_fg),
                            layer_group="things" if was_fg else "background",
                            area_half_px=int(n_px),
                            area_4k_px=int(4 * n_px),
                            bbox_half=[int(bx0), int(by0), int(bx1), int(by1)],
                            r_search_half=round(r_search, 3),
                            E_init=round(E_init, 3),
                            E_own_vis=round(best_own_vis_err, 3) if best_own_vis_err is not None else None,
                            E_best_shared=round(E_best, 3),
                            E_pres_shared=round(E_pr_best, 3),
                            changed=True,
                            new_owner="fg" if fg_best else "scene",
                            decision_rule="changed_rule2_visible",
                            visible_evidence_frac=round(max(sh_frac_best, 1e-4), 4),
                        )
                    )
                    continue

            # ------------------------------------------------------------------
            # PART 6n / RULE 3 (`opt6_borrow=1`, `opt6_borrow_thr`):
            # Decoupled strictly behind `do_borrow` so `6b` alone and `6b + 6n` are judged apart!
            # ------------------------------------------------------------------
            switched_borrow = False
            borrow_triggered = False
            in_bounds_cov_pres = 0.0
            in_bounds_cov_sc = 0.0

            if pres_sides:
                cov_p_vals = [
                    float((pm_clean & ps[3] & ps[4]).float().sum()) / float(n_px)
                    for ps in pres_sides
                ]
                in_bounds_cov_pres = float(max(cov_p_vals))

            if sc_sides_sub:
                cov_sc_vals = [
                    float((pm_clean & ss[2] & ss[3]).float().sum()) / float(n_px)
                    for ss in sc_sides_sub
                ]
                vis_sc_vals = [
                    float((pm_clean & ss[1]).float().sum()) / float(n_px)
                    for ss in sc_sides_sub
                ]
                in_bounds_cov_sc = float(np.mean(cov_sc_vals))
            else:
                cov_sc_vals, vis_sc_vals = [], []

            if do_borrow:
                trig_pres = in_bounds_cov_pres > borrow_thr
                trig_sc_r3 = bool(was_fg and len(sc_sides_sub) >= 1 and (in_bounds_cov_sc > borrow_thr))
                borrow_triggered = bool(trig_pres or trig_sc_r3)

            if borrow_triggered:
                avail_box = any_avail[by0:by1, bx0:bx1]
                not_bt_rim = ~_mx(bad_closed[by0:by1, bx0:bx1], 1)
                if was_fg:
                    adj_scene_sub = healthy_scene[by0:by1, bx0:bx1]
                    h_fg_sub = healthy_fg[by0:by1, bx0:bx1] & avail_box & not_bt_rim
                else:
                    adj_scene_sub = healthy_scene[by0:by1, bx0:bx1] & avail_box & not_bt_rim
                    h_fg_sub = healthy_fg[by0:by1, bx0:bx1]

                def _visibly_contradicts(sides_list):
                    for sd in sides_list:
                        e_sd, vis_sd = sd[0], sd[1]
                        m_v = pm_clean & vis_sd
                        if float(m_v.float().sum()) / float(n_px) >= 0.25:
                            if float(e_sd[m_v].mean()) > 3.5 * scale:
                                return True
                    return False

                def _any_vis_frac(sides_list):
                    if not sides_list:
                        return 0.0
                    vis_u = torch.zeros_like(pm_clean)
                    for sd in sides_list:
                        vis_u |= (pm_clean & sd[1])
                    return float(vis_u.float().sum()) / float(n_px)

                # Test coplanar (`co`) rim continuation into `scene` (when `was_fg=True`),
                # symmetrized across `(a, b)` (`MUST-KEEP #1` when `vb != -va`):
                can_borrow_scene = False
                if was_fg and (not _visibly_contradicts(sc_sides_sub)):
                    allowed_r5_r3 = _check_rule5_cut_inside_thing_allowed(
                        pm_clean, thing_sub, fg_orig_sub, bar_sub, ba_sub, bb_sub,
                        sc_cov_sub, None, I_sub, C_orig, by0, by1, bx0, bx1, scale,
                    )
                    if bool(h_fg_sub.any()):
                        v_hfg_ext_a = _local_fill(ma_sub.float(), h_fg_sub.float(), 1e-2)
                        v_hfg_ext_b = _local_fill(mb_sub.float(), h_fg_sub.float(), 1e-2)
                    else:
                        v_hfg_ext_a = ma_sub.float()
                        v_hfg_ext_b = mb_sub.float()
                    dv_target_sc = (ma_sub.float() - ba_sub.float(), mb_sub.float() - bb_sub.float())
                    vmin_target_sc = (
                        torch.minimum(ma_sub.float().norm(dim=0), ba_sub.float().norm(dim=0)),
                        torch.minimum(mb_sub.float().norm(dim=0), bb_sub.float().norm(dim=0)),
                    )
                    # MUST-FIX #5: Judge contact between the piece and its OWN thing strictly PIECE AGAINST THING
                    # (`v_piece - v_thing`, NEVER against scene motion `ba_sub/bb_sub`!):
                    dv_veto_fg = (ma_sub.float() - v_hfg_ext_a, mb_sub.float() - v_hfg_ext_b)
                    vmin_veto_fg = (
                        torch.minimum(ma_sub.float().norm(dim=0), v_hfg_ext_a.norm(dim=0)),
                        torch.minimum(mb_sub.float().norm(dim=0), v_hfg_ext_b.norm(dim=0)),
                    )
                    if allowed_r5_r3 and _rim_continues_into_target_not_veto_sub(
                        pm_clean, adj_scene_sub, h_fg_sub, I_sub, C_orig.sc, scale,
                        dv_target_sub=dv_target_sc, dv_veto_sub=dv_veto_fg, enforce_coplanar=True,
                        v_min_target_sub=vmin_target_sc, v_min_veto_sub=vmin_veto_fg,
                    ):
                        can_borrow_scene = True

                # Test coplanar (`co`) rim continuation into touching `healthy_fg` thing(s),
                # symmetrized across `(a, b)` (`MUST-KEEP #1` when `vb != -va`):
                winning_fg_borrow = []
                own_va_f = ma_sub.float() if was_fg else ba_sub.float()
                own_vb_f = mb_sub.float() if was_fg else bb_sub.float()
                for idx_t, va_t_sub, vb_t_sub, mask_t_sub, fg_t_sides, _ in eval_touch_list:
                    if _visibly_contradicts(fg_t_sides):
                        continue
                    other_hfg = h_fg_sub & (~_mx(mask_t_sub, 2))
                    veto_m = adj_scene_sub | other_hfg
                    dv_target_fg = (va_t_sub.float() - own_va_f, vb_t_sub.float() - own_vb_f)
                    vmin_target_fg = (
                        torch.minimum(va_t_sub.float().norm(dim=0), own_va_f.norm(dim=0)),
                        torch.minimum(vb_t_sub.float().norm(dim=0), own_vb_f.norm(dim=0)),
                    )
                    if bool(other_hfg.any()):
                        v_other_ext_a = _local_fill(ma_sub.float(), other_hfg.float(), 1e-2)
                        v_other_ext_b = _local_fill(mb_sub.float(), other_hfg.float(), 1e-2)
                        dv_other_own_a = v_other_ext_a - own_va_f
                        dv_other_own_b = v_other_ext_b - own_vb_f
                        vmin_other_a = torch.minimum(v_other_ext_a.norm(dim=0), own_va_f.norm(dim=0))
                        vmin_other_b = torch.minimum(v_other_ext_b.norm(dim=0), own_vb_f.norm(dim=0))
                        near_other = _mx(other_hfg, 3) & (~_mx(adj_scene_sub, 1))
                        dv_veto_own = (
                            torch.where(near_other[None], dv_other_own_a, torch.zeros_like(dv_other_own_a)),
                            torch.where(near_other[None], dv_other_own_b, torch.zeros_like(dv_other_own_b)),
                        )
                        vmin_veto_own = (
                            torch.where(near_other, vmin_other_a, own_va_f.norm(dim=0)),
                            torch.where(near_other, vmin_other_b, own_vb_f.norm(dim=0)),
                        )
                    else:
                        z_dv = torch.zeros_like(ba_sub, dtype=torch.float32)
                        dv_veto_own = (z_dv, z_dv)
                        vmin_veto_own = (own_va_f.norm(dim=0), own_vb_f.norm(dim=0))

                    if _rim_continues_into_target_not_veto_sub(
                        pm_clean, mask_t_sub, veto_m, I_sub, C_orig.sc, scale,
                        dv_target_sub=dv_target_fg, dv_veto_sub=dv_veto_own, enforce_coplanar=True,
                        v_min_target_sub=vmin_target_fg, v_min_veto_sub=vmin_veto_own,
                    ):
                        winning_fg_borrow.append((idx_t, va_t_sub, vb_t_sub, fg_t_sides))

                if can_borrow_scene and (len(winning_fg_borrow) == 0):
                    new_fg[by0:by1, bx0:bx1][pm_clean] = False
                    to_scene_h[by0:by1, bx0:bx1] |= pm_clean
                    changed_pid_h[by0:by1, bx0:bx1][pm_clean] = pid
                    switched_borrow = True
                    vis_ev_sc = 0.0 if all(v_v < _MIN_SHARED_FRAC_R2 for v_v in vis_sc_vals) else _any_vis_frac(sc_sides_sub)
                    piece_records.append(
                        dict(
                            pid=pid,
                            side=side_label,
                            cid=int(cid),
                            was_fg=True,
                            layer_group="things",
                            area_half_px=int(n_px),
                            area_4k_px=int(4 * n_px),
                            bbox_half=[int(bx0), int(by0), int(bx1), int(by1)],
                            r_search_half=round(r_search, 3),
                            E_init=round(E_init, 3),
                            E_own_vis=round(best_own_vis_err, 3) if best_own_vis_err is not None else None,
                            in_bounds_cov_pres=round(in_bounds_cov_pres, 4),
                            in_bounds_cov_scene=round(in_bounds_cov_sc, 4),
                            changed=True,
                            new_owner="scene",
                            decision_rule="changed_rule3_rim_continuation",
                            visible_evidence_frac=round(vis_ev_sc, 4),
                        )
                    )
                elif (not can_borrow_scene) and (len(winning_fg_borrow) == 1):
                    idx_t, va_b, vb_b, fg_b_sides = winning_fg_borrow[0]
                    pm_apply_b = pm_clean
                    if not was_fg:
                        bridge_b = (
                            _mx(pm_clean, 2)
                            & _mx(healthy_fg[by0:by1, bx0:bx1], 2)
                            & (~fg_orig_sub)
                            & (~pm_clean)
                            & (~bar_sub)
                        )
                        if bool(bridge_b.any()):
                            bridge_b = _bridge_passes_inbounds_only(
                                bridge_b, va_b, vb_b, ba_sub, bb_sub,
                                by0, by1, bx0, bx1, C_orig, C_next, C_prev, X_sub, Y_sub, scale,
                            )
                        pm_apply_b = pm_clean | bridge_b
                    new_fg[by0:by1, bx0:bx1][pm_apply_b] = True
                    new_ma[:, by0:by1, bx0:bx1] = torch.where(pm_apply_b[None], va_b, new_ma[:, by0:by1, bx0:bx1])
                    new_mb[:, by0:by1, bx0:bx1] = torch.where(pm_apply_b[None], vb_b, new_mb[:, by0:by1, bx0:bx1])
                    to_fg_h[by0:by1, bx0:bx1] |= pm_apply_b
                    changed_pid_h[by0:by1, bx0:bx1][pm_apply_b] = pid
                    switched_borrow = True
                    vis_ev_fg = _any_vis_frac(fg_b_sides)
                    if vis_ev_fg < _MIN_SHARED_FRAC_R2:
                        vis_ev_fg = 0.0
                    piece_records.append(
                        dict(
                            pid=pid,
                            side=side_label,
                            cid=int(cid),
                            was_fg=bool(was_fg),
                            layer_group="things" if was_fg else "background",
                            area_half_px=int(n_px),
                            area_4k_px=int(4 * n_px),
                            bbox_half=[int(bx0), int(by0), int(bx1), int(by1)],
                            r_search_half=round(r_search, 3),
                            E_init=round(E_init, 3),
                            E_own_vis=round(best_own_vis_err, 3) if best_own_vis_err is not None else None,
                            in_bounds_cov_pres=round(in_bounds_cov_pres, 4),
                            in_bounds_cov_scene=round(in_bounds_cov_sc, 4),
                            changed=True,
                            new_owner="fg",
                            decision_rule="changed_rule3_borrow_fg",
                            visible_evidence_frac=round(vis_ev_fg, 4),
                        )
                    )
                else:
                    borrow_unres_h[by0:by1, bx0:bx1] |= pm_clean

            if not switched_borrow:
                unresolved_h[by0:by1, bx0:bx1] |= pm_clean
                piece_records.append(
                    dict(
                        pid=pid,
                        side=side_label,
                        cid=int(cid),
                        was_fg=bool(was_fg),
                        layer_group="things" if was_fg else "background",
                        area_half_px=int(n_px),
                        area_4k_px=int(4 * n_px),
                        bbox_half=[int(bx0), int(by0), int(bx1), int(by1)],
                        r_search_half=round(r_search, 3),
                        E_init=round(E_init, 3),
                        E_own_vis=round(best_own_vis_err, 3) if best_own_vis_err is not None else None,
                        in_bounds_cov_pres=round(in_bounds_cov_pres, 4),
                        in_bounds_cov_scene=round(in_bounds_cov_sc, 4),
                        changed=False,
                        new_owner="fg" if was_fg else "scene",
                        decision_rule="marked_borrow_undecided" if borrow_triggered else "marked_unresolved",
                        visible_evidence_frac=0.0,
                    )
                )

    changed = bool(to_scene_h.any()) or bool(to_fg_h.any())
    if changed:
        C_out.fg = new_fg
        ch4 = _u2(new_fg != C_orig.fg)
        C_out.fg4 = torch.where(ch4, _u2(new_fg), C_orig.fg4)
        z = _mx(new_fg, o_base["zone"])
        bad_e = (e_mat > 1.5) & (~to_scene_h)
        for _ in range(o_base["far"]):
            z = z | (_mx(z, 1) & bad_e)
        if getattr(C_out, "barp", 0):
            z = z | _mx(bar_i, 2)
        z = z & (~(to_scene_h & (~_mx(new_fg, 1))))
        C_out.zone = z
        if hasattr(C_out, "un"):
            C_out.un = C_out.un & (~to_scene_h)

        if bool(new_fg.any()):
            C_out.ma = torch.where(new_fg[None], new_ma, fill_fn(new_ma, new_fg.float(), 1e-3))
            C_out.mb = torch.where(new_fg[None], new_mb, fill_fn(new_mb, new_fg.float(), 1e-3))
        else:
            C_out.ma, C_out.mb = new_ma, new_mb

        bg_upd = (~C_out.zone) & (~bar_i)
        C_out.ba = C_out.wa + calm_fn(
            C_out.P.va - C_out.wa,
            bg_upd.float() * ((C_out.P.va - C_out.wa).norm(dim=0) < T_cut * 1.5),
            o_smooth,
        )
        C_out.bb = C_out.wb + calm_fn(
            C_out.P.vb - C_out.wb,
            bg_upd.float() * ((C_out.P.vb - C_out.wb).norm(dim=0) < T_cut * 1.5),
            o_smooth,
        )

    return C_out, unresolved_h, to_scene_h, to_fg_h, piece_records, changed_pid_h, next_pid, borrow_unres_h


def _project_pid_map_to_shown_cpu(pid_h, C_cut, t_shift):
    """Project a half-res integer `pid_h` map from a film frame onto the shown 4K frame at shift `t_shift`,
    returning a CPU `int16` tensor (`0` = none) so 0 bytes of GPU VRAM are retained!
    """
    H, W = pid_h.shape
    if not bool((pid_h > 0).any()):
        return None
    dev = pid_h.device
    X_h, Y_h = _opt1()._grid_half(H, W, dev)
    v_fg = C_cut.ma if t_shift >= 0.0 else C_cut.mb
    v_bg = C_cut.ba if t_shift >= 0.0 else C_cut.bb
    t_abs = abs(float(t_shift))

    xf, yf = _opt1()._back_half(v_fg, t_abs, X_h, Y_h)
    xb, yb = _opt1()._back_half(v_bg, t_abs, X_h, Y_h)
    fin_f = torch.isfinite(xf) & torch.isfinite(yf)
    fin_b = torch.isfinite(xb) & torch.isfinite(yb)
    xf_safe = torch.where(fin_f, xf, X_h)
    yf_safe = torch.where(fin_f, yf, Y_h)
    xb_safe = torch.where(fin_b, xb, X_h)
    yb_safe = torch.where(fin_b, yb, Y_h)
    ins_f = fin_f & (xf_safe >= 0.0) & (xf_safe < W) & (yf_safe >= 0.0) & (yf_safe < H)
    ins_b = fin_b & (xb_safe >= 0.0) & (xb_safe < W) & (yb_safe >= 0.0) & (yb_safe < H)

    ix_f = xf_safe.floor().long().clamp(0, W - 1)
    iy_f = yf_safe.floor().long().clamp(0, H - 1)
    ix_b = xb_safe.floor().long().clamp(0, W - 1)
    iy_b = yb_safe.floor().long().clamp(0, H - 1)

    pid_from_fg = torch.where(ins_f & C_cut.fg[iy_f, ix_f], pid_h[iy_f, ix_f], torch.zeros_like(pid_h))
    pid_from_bg = torch.where(ins_b & (~C_cut.fg[iy_b, ix_b]), pid_h[iy_b, ix_b], torch.zeros_like(pid_h))
    out_h = torch.where(pid_from_fg > 0, pid_from_fg, pid_from_bg)
    if not bool((out_h > 0).any()):
        return None
    out_h = out_h.clamp(min=0)
    max_pid = int(out_h.max().item())
    if max_pid > 32767:
        raise OverflowError(f"_project_pid_map_to_shown_cpu: max_pid={max_pid} exceeds int16 range (32767)")
    return _u2(out_h.to(torch.int16)).detach().cpu()


_RULE3_BORROW_RULES = ("changed_rule3_rim_continuation", "changed_rule3_borrow_fg")


def summarize_opt6b_records(piece_records, do_borrow=True):
    """Build CPU-only Rule-4 piece & 4K-area summary split by `background` vs `things`."""
    groups = {}
    for grp, flag in (("background", False), ("things", True)):
        sub = [p for p in piece_records if bool(p["was_fg"]) == flag]
        ch = [p for p in sub if p["changed"]]
        no_vis = [p for p in ch if p["visible_evidence_frac"] == 0.0]
        for p in no_vis:
            if not (do_borrow and (p["decision_rule"] in _RULE3_BORROW_RULES)):
                raise RuntimeError(
                    f"Rule 4 / 6n decoupling violation (do_borrow={do_borrow}): changed piece {p} had 0 visible evidence!"
                )
        groups[grp] = dict(
            tried=len(sub),
            changed=len(ch),
            kept_rule1=sum(1 for p in sub if p["decision_rule"] == "kept_rule1_found"),
            changed_rule2=sum(1 for p in ch if p["decision_rule"] == "changed_rule2_visible"),
            changed_rule3_borrow=sum(1 for p in ch if p["decision_rule"] in _RULE3_BORROW_RULES),
            changed_rule3_no_vis=len(no_vis),
            marked_unresolved=sum(1 for p in sub if p["decision_rule"] in ("marked_unresolved", "marked_borrow_undecided")),
            marked_borrow_undecided=sum(1 for p in sub if p["decision_rule"] == "marked_borrow_undecided"),
            tried_area_4k_px=sum(int(p["area_4k_px"]) for p in sub),
            changed_area_4k_px=sum(int(p["area_4k_px"]) for p in ch),
        )
    return groups


def apply_opt6b(V, k, s, P, Q, F4, o_base, opts, cut_fn, fill_fn, blur_fn, calm_fn, mx_fn):
    """Entry point called by `setL_v5c/plain.py` when `opt6b=1` and/or `opt6_borrow=1`."""
    scale = float(opts.get("opt6b_scale", 1.0))
    do_rule2 = bool(opts.get("opt6b", 0))
    do_borrow = bool(opts.get("opt6_borrow", 0))
    borrow_thr = float(opts.get("opt6_borrow_thr", 0.50))

    o_cut = {**o_base, **{k_: opts[k_] for k_ in ("opt2", "opt2_scale", "opt4", "opt4_scale", "opt4_hold") if opts.get(k_)}}
    K_cut = cut_fn(V, k - 1, o_cut, 0) if (V is not None and k - 1 >= V.lo) else None
    N_cut = cut_fn(V, k + 2, o_cut, 0) if (V is not None and k + 2 <= V.hi) else None

    P_new, unres_A, sc_A, fg_A, recs_A, pid_A, next_pid, bunres_A = _refine_one_cut_6b(
        "A", 1, P, Q, K_cut, o_base, scale, fill_fn, blur_fn, calm_fn,
        do_rule2=do_rule2, do_borrow=do_borrow, borrow_thr=borrow_thr,
    )
    # MUST-KEEP #1 mirror symmetry: pass unmodified `P` (NOT `P_new`) as `C_prev` when refining `Q`!
    Q_new, unres_B, sc_B, fg_B, recs_B, pid_B, _, bunres_B = _refine_one_cut_6b(
        "B", next_pid, Q, N_cut, P, o_base, scale, fill_fn, blur_fn, calm_fn,
        do_rule2=do_rule2, do_borrow=do_borrow, borrow_thr=borrow_thr,
    )

    all_recs = recs_A + recs_B
    grp_summary = summarize_opt6b_records(all_recs, do_borrow=do_borrow)

    cuts_ov = {k: P_new, k + 1: Q_new}
    mark_unres4 = _opt1()._project_frame_marks_to_shown(unres_A, unres_B, P_new, Q_new, s, None, None)
    mark_borrow4 = _opt1()._project_frame_marks_to_shown(bunres_A, bunres_B, P_new, Q_new, s, None, None)
    mark_fixed4 = _opt1()._project_frame_marks_to_shown(sc_A | fg_A, sc_B | fg_B, P_new, Q_new, s, None, None)

    old_A_cpu = _project_pid_map_to_shown_cpu(pid_A, P, float(s))
    new_A_cpu = _project_pid_map_to_shown_cpu(pid_A, P_new, float(s))
    old_B_cpu = _project_pid_map_to_shown_cpu(pid_B, Q, -float(1.0 - s))
    new_B_cpu = _project_pid_map_to_shown_cpu(pid_B, Q_new, -float(1.0 - s))

    pct = lambda m: 100.0 * float(m.float().mean())
    res = dict(
        mark_opt6b=mark_unres4,
        mark_opt6_borrow=mark_borrow4,
        mark_opt6b_fixed=mark_fixed4,
        opt6b_piece_records=all_recs,
        opt6b_impact_cpu=dict(old_A=old_A_cpu, new_A=new_A_cpu, old_B=old_B_cpu, new_B=new_B_cpu),
        _opt6b_masks=dict(to_scene_A=sc_A, to_scene_B=sc_B, to_fg_A=fg_A, to_fg_B=fg_B),
        opt6b_stats=dict(
            scale=scale,
            opt6_borrow=int(do_borrow),
            opt6_borrow_thr=round(borrow_thr, 3),
            pct_to_scene_A=round(pct(sc_A), 4),
            pct_to_scene_B=round(pct(sc_B), 4),
            pct_to_fg_A=round(pct(fg_A), 4),
            pct_to_fg_B=round(pct(fg_B), 4),
            pct_unresolved_marked=round(pct(mark_unres4), 4),
            pct_borrow_undecided_marked=round(pct(mark_borrow4), 4),
            tried_bg=grp_summary["background"]["tried"],
            changed_bg=grp_summary["background"]["changed"],
            tried_things=grp_summary["things"]["tried"],
            changed_things=grp_summary["things"]["changed"],
            kept_rule1_things=grp_summary["things"]["kept_rule1"],
            changed_rule2_total=grp_summary["background"]["changed_rule2"] + grp_summary["things"]["changed_rule2"],
            changed_rule3_borrow_total=grp_summary["background"]["changed_rule3_borrow"] + grp_summary["things"]["changed_rule3_borrow"],
            changed_rule3_no_vis=grp_summary["background"]["changed_rule3_no_vis"] + grp_summary["things"]["changed_rule3_no_vis"],
            groups=grp_summary,
        ),
    )
    return P_new, Q_new, cuts_ov, res
