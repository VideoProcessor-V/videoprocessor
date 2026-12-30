"""t4_detail.py: Station T4 — Add temporal detail to clean picture, then put present frame's own grain back.

HARD RULE (SHARED-PRODUCTS.md / Owner 2026-12-23 & Change #18):
  - Clean base (`clean_y`, optional `clean_uv`) and own grain (`grain_y`, optional `grain_uv`)
    MUST come ONLY from the shared grain separator's pre-separated input files (`GrainSplitFrame`).
  - NEVER calculate a grain separation anywhere inside `td/`.
  - Single-frame grain split is NEVER allowed anywhere in TD, not even as a fallback (Change #18).
  - If the shared separator's clean or grain input is absent, raise `MissingSharedProductError`
    visibly — NEVER fall back to a private split!

OWNER DECISION (CLAUDE-CHANGES.md #12, 2026-12-29 13:15):
  - Grain ALWAYS goes back BEFORE any de-judder warp.
  - T4 unconditionally hands over a complete film frame (own pre-separated grain included);
    the de-judder moves the finished picture and knows nothing of grain.
  - NO post-warp grain mode or variant exists.
"""
from __future__ import annotations

from typing import Any, Dict
import torch

from td.contracts_td import (
    MissingSharedProductError,
    T2AlignOutput,
    T3WeightsOutput,
    T4DetailOutput,
    TdFrameSource,
)
from td.inputs_td import (
    assert_entry37_chroma_detail_allowed,
    assert_not_single_frame_grain_split,
)

# Derived fp32 round-trip tolerance for (clean + (film - clean)) across 10/12-bit code range [0, 4095]:
# 1 ULP at 4095 is 2^-12 (~2.44e-4); 1e-3 (~4 ULP at 12-bit) distinguishes rounding from intentional edits.
_FP32_FILM_RECON_TOL: float = 1e-3


def run_station_t4_detail(
    source: TdFrameSource,
    t2_out: T2AlignOutput,
    t3_out: T3WeightsOutput,
    switches: Dict[str, Any],
    device: torch.device,
) -> T4DetailOutput:
    """Station T4: apply weighted clean detail delta and re-attach present frame's own pre-separated grain."""
    cur_idx = int(t3_out.cur_idx)
    detail_apply = bool(switches.get("detail_apply", True))
    chroma_detail = bool(switches.get("chroma_detail", False))

    # HARD RULE: read pre-separated clean + grain strictly from the shared separator input product.
    cur_split = source.grain_split(cur_idx)
    if cur_split is None:
        raise MissingSharedProductError(
            f"Station T4 HARD RULE violation prevented: no shared grain-separator input for frame {cur_idx}. "
            "TD never computes grain separation privately."
        )
    assert_not_single_frame_grain_split(cur_split, frame_idx=cur_idx)
    if cur_split.clean_y is None:
        raise MissingSharedProductError(
            f"Station T4 missing required pre-separated `clean_y` for frame {cur_idx}."
        )
    if cur_split.grain_y is None:
        raise MissingSharedProductError(
            f"Station T4 missing required pre-separated `grain_y` for frame {cur_idx} "
            "(Owner Change #12: T4 always returns a complete film frame with own grain included)."
        )

    cur_clean_y = cur_split.clean_y.to(device=device, dtype=torch.float32)
    cur_grain_y = cur_split.grain_y.to(device=device, dtype=torch.float32)

    has_clean_uv = cur_split.clean_uv is not None
    if has_clean_uv and cur_split.grain_uv is None:
        raise MissingSharedProductError(
            f"Station T4 received pre-separated `clean_uv` without matching `grain_uv` for frame {cur_idx}. "
            "Never drop chroma grain silently (Owner Change #12 / Rule 4)."
        )
    if (not has_clean_uv) and (cur_split.grain_uv is not None):
        raise MissingSharedProductError(
            f"Station T4 received `grain_uv` without pre-separated `clean_uv` for frame {cur_idx}. "
            "Never double-add chroma grain onto raw unseparated `film_uv` (Rule 4)."
        )
    if chroma_detail:
        # H5: Close legacy chroma_detail=True raw / known_paired bypass completely.
        assert_entry37_chroma_detail_allowed(source, cur_idx)
    if chroma_detail and (not has_clean_uv or cur_split.grain_uv is None):
        raise MissingSharedProductError(
            f"Station T4 requires pre-separated `clean_uv` and `grain_uv` for frame {cur_idx} when chroma_detail=True; "
            "falling back to raw unseparated `film_uv` is forbidden (Entry #23 / Rule 4)."
        )
    cur_clean_uv = (
        cur_split.clean_uv.to(device=device, dtype=torch.float32)
        if has_clean_uv
        else cur_split.film_uv.to(device=device, dtype=torch.float32)
    )
    cur_grain_uv = (
        cur_split.grain_uv.to(device=device, dtype=torch.float32)
        if cur_split.grain_uv is not None
        else None
    )

    source_bits = int(getattr(source, "source_bits", 10))
    peak_code = float((1 << source_bits) - 1)

    K = len(t2_out.donors)
    if detail_apply and K > 0:
        # Recall diff_bands stores (cur_clean - donor_clean) per band [L, M, H].
        # Exact ApplyBand convention (TdV2UnifiedDecision.h:1022):
        #   delta = sum_{b, k} w[b, k] * (donor_clean - cur_clean) = sum_{b, k} w[b, k] * (-diff_bands[b, k])
        w_band = t3_out.weights_band.to(device=device, dtype=torch.float32)
        d_band = t3_out.diff_bands.to(device=device, dtype=torch.float32)
        nz = w_band != 0.0
        terms = torch.where(nz, w_band * (-d_band), torch.zeros_like(w_band))
        delta_bands_y = terms.sum(dim=1)  # (3, 2H, 2W) [0=L, 1=M, 2=H]
        delta_bands_y = torch.where(torch.isfinite(delta_bands_y), delta_bands_y, torch.zeros_like(delta_bands_y))
        delta_y = terms.sum(dim=(0, 1))
        delta_y = torch.where(torch.isfinite(delta_y), delta_y, torch.zeros_like(delta_y))
        clean_out_y = cur_clean_y + delta_y
    else:
        delta_bands_y = torch.zeros((3,) + tuple(cur_clean_y.shape), dtype=torch.float32, device=device)
        delta_y = torch.zeros_like(cur_clean_y)
        clean_out_y = cur_clean_y.clone()

    if detail_apply and chroma_detail and K > 0:
        w_uv = t3_out.chroma_weights.to(device=device, dtype=torch.float32)  # (K, H, W)
        delta_uv = torch.zeros_like(cur_clean_uv)
        for k, d in enumerate(t2_out.donors):
            if d.chroma_clean is None:
                raise MissingSharedProductError(
                    f"Station T4 requires pre-separated donor `chroma_clean` for donor {d.donor_idx} when chroma_detail=True; "
                    "raw unseparated `film_uv` blending is forbidden (Entry #23 / Rule 4)."
                )
            wk = w_uv[k]
            nz_k = wk != 0.0
            d_uv = d.chroma_clean.to(device=device, dtype=torch.float32)
            diff_uv = d_uv - cur_clean_uv
            delta_uv = delta_uv + torch.where(nz_k[None], wk[None] * diff_uv, torch.zeros_like(diff_uv))
        delta_uv = torch.where(torch.isfinite(delta_uv), delta_uv, torch.zeros_like(delta_uv))
        clean_out_uv = cur_clean_uv + delta_uv
    else:
        delta_uv = torch.zeros_like(cur_clean_uv)
        clean_out_uv = cur_clean_uv.clone()

    # Unconditionally re-attach present frame's own pre-separated grain (Owner Change #12:
    # complete film frame output BEFORE any de-judder warp; zero private separation).
    # M8: Clamp continuously across delta==0 -> delta!=0 (no asymmetric boundary step near [0, peak])
    # while preserving film_y/film_uv bit-for-bit (0.0 ULP vs OFF) whenever it matches within fp32 rounding.
    raw_out_y = clean_out_y + cur_grain_y
    clamped_out_y = raw_out_y.clamp(0.0, peak_code)
    changed_y = delta_y != 0.0
    film_y_t = cur_split.film_y.to(device=device, dtype=torch.float32) if cur_split.film_y is not None else None
    if film_y_t is not None and film_y_t.shape == raw_out_y.shape:
        use_film_y = (~changed_y) & (torch.abs(film_y_t - clamped_out_y) <= _FP32_FILM_RECON_TOL)
        out_y = torch.where(use_film_y, film_y_t, clamped_out_y)
    else:
        out_y = clamped_out_y

    film_uv_t = cur_split.film_uv.to(device=device, dtype=torch.float32) if cur_split.film_uv is not None else None
    if (not chroma_detail) or (not detail_apply) or (K == 0):
        # Entry #23 hard invariant: when chroma_detail is False (default), out_uv is bit-exact 0.0 ULP film_uv!
        out_uv = film_uv_t if film_uv_t is not None else cur_clean_uv.clone()
    else:
        raw_out_uv = (clean_out_uv + cur_grain_uv) if cur_grain_uv is not None else clean_out_uv
        clamped_out_uv = raw_out_uv.clamp(0.0, peak_code)
        changed_uv = delta_uv != 0.0
        if film_uv_t is not None and film_uv_t.shape == raw_out_uv.shape:
            use_film_uv = (~changed_uv) & (torch.abs(film_uv_t - clamped_out_uv) <= _FP32_FILM_RECON_TOL)
            out_uv = torch.where(use_film_uv, film_uv_t, clamped_out_uv)
        else:
            out_uv = clamped_out_uv

    return T4DetailOutput(
        cur_idx=cur_idx,
        out_y=out_y,
        out_uv=out_uv,
        clean_out_y=clean_out_y,
        clean_out_uv=clean_out_uv,
        detail_delta_y=delta_y,
        detail_delta_uv=delta_uv,
        grain_source_files=dict(cur_split.source_files),
        diagnostics={
            "detail_apply": detail_apply,
            "grain_policy": "present_own_before_dejudder",
            "chroma_detail": chroma_detail,
            "has_preseparated_chroma": has_clean_uv and (cur_grain_uv is not None),
            "separator_tag": cur_split.separator_tag,
            "delta_y_rms": float(torch.sqrt((delta_y * delta_y).mean())),
            "delta_uv_rms": float(torch.sqrt((delta_uv * delta_uv).mean())),
        },
        detail_delta_bands_y=delta_bands_y,
    )
