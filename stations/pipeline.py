"""pipeline.py: Fixed 7-station de-judder pipeline orchestrator with stage caching & per-station timing.

Guarantees:
  - Stations execute strictly in fixed order 1 -> 2 -> 3 -> 4 -> 5 -> 6 -> 7.
  - Each station `k` caches its output keyed by switches in stations `1..k`.
  - Changing a switch in station `k` reuses stations `1..k-1` and recomputes ONLY `k..7`.
  - Preset `F` routes cleanly through the same runner interface to `frozen_plain` bit-for-bit.
"""
from __future__ import annotations

import time
from typing import Any, Dict, Optional, Set
import torch
import torch.nn.functional as Fn

from cache import StageCache, fingerprint_source_inputs
from contracts import FinalOutput, FrameSource
from settings import SettingsRegistry, load_registry
from stations.station1_time import build_effective_source, run_station1_time
from stations.station2_motion_in import run_station2_motion_in
from stations.station3_things_order import run_station3_things_order
from stations.station4_thing_motion import run_station4_thing_motion
from stations.station5_background import run_station5_background
from stations.station6_drawing import run_station6_drawing
from stations.station7_limits_checks import (
    UNIFIED_DOUBT_PARTS,
    compute_matcher_trust_low_mask4,
    compute_unified_fallback_doubt,
    run_station7_limits_checks,
)


class DejudderPipeline:
    """Unified 7-station pipeline runner with stage caching and per-station timing."""

    def __init__(
        self,
        registry: Optional[SettingsRegistry] = None,
        cache: Optional[StageCache] = None,
        device: Optional[torch.device] = None,
    ):
        self.registry = registry or load_registry()
        self.cache = cache
        if device is None:
            self.device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
        else:
            self.device = torch.device(device)

    def _sync_if_cuda(self) -> None:
        if self.device.type == "cuda" and torch.cuda.is_available():
            torch.cuda.synchronize(self.device)

    def run(
        self,
        source: FrameSource,
        pair_k: int,
        s: float,
        preset: str = "L12",
        overrides: Optional[Dict[str, Any]] = None,
        switches: Optional[Dict[str, Any]] = None,
        engine: Optional[str] = None,
        case_key: Optional[str] = None,
        film_hz: float = 24000.0 / 1001.0,
        step: int = 1,
        rule_comparison: bool = False,
        clock_state: str = "direct",
        grid_num: int = 0,
        display_hz: float = 0.0,
        bypass_cache_read: bool = False,
        bypass_stages: Optional[Set[int]] = None,
    ) -> FinalOutput:
        """Execute preset or custom switches on `(source, pair_k, s)` and return FinalOutput."""
        if switches is not None:
            sw = self.registry.validate_switches(switches, rule_comparison=rule_comparison)
            eng = engine or "dj_base"
        else:
            eng, sw = self.registry.resolve_preset(
                preset, overrides=overrides, rule_comparison=rule_comparison
            )

        if eng == "frozen_plain":
            import ext_modules

            t0 = time.perf_counter()
            O, C, info = ext_modules.run_frozen_plain(source, pair_k, s, self.device)
            self._sync_if_cuda()
            dt_ms = (time.perf_counter() - t0) * 1000.0
            H4, W4 = O.shape[-2:]
            fr_raw = info.get("fr")
            fr = (
                fr_raw.to(self.device, dtype=torch.long)
                if torch.is_tensor(fr_raw)
                else torch.zeros((H4, W4), dtype=torch.long, device=self.device)
            )
            idx_raw = info.get("idx")
            idx = (
                idx_raw.to(self.device, dtype=torch.long)
                if torch.is_tensor(idx_raw)
                else torch.zeros((H4, W4), dtype=torch.long, device=self.device)
            )
            kind_t = info.get("kind")
            plate_t = info.get("plate")
            beside_t = info.get("beside_unseen")
            odd_t = info.get("odd_frame_disagree")
            undec_ord_t = info.get("undecided_order")
            bar4_f = torch.zeros((H4, W4), dtype=torch.bool, device=self.device)
            unfilled_pct_diag = 0.0
            beside_pct_diag = 0.0
            if torch.is_tensor(kind_t) and not bool(info.get("passthrough", False)):
                # Detect dark border black bars on base film frame so bars are excluded from both num & denom
                base_y = source.frame(pair_k if s <= 0.5 else pair_k + 1)[0].to(self.device)
                yh = Fn.avg_pool2d(base_y[None, None], 2)[0, 0]
                dark = lambda z: (z.amax(-1) - z.amin(-1) < 16) & (z.mean(-1) < 96)
                run_cum = lambda q: torch.cummin(q.int(), 0).values.bool()
                r_b = dark(yh)
                c_b = dark(yh.T)
                r_b = run_cum(r_b) | run_cum(r_b.flip(0)).flip(0)
                c_b = run_cum(c_b) | run_cum(c_b.flip(0)).flip(0)
                bar_h = r_b[:, None] | c_b[None]
                if float(bar_h.float().mean()) >= 0.6:
                    bar_h = torch.zeros_like(bar_h)
                bar4_f = bar_h.repeat_interleave(2, -2).repeat_interleave(2, -1)
                active4 = ~bar4_f

                unfilled_h = kind_t.to(self.device) == 2
                if torch.is_tensor(plate_t):
                    unfilled_h = unfilled_h & (plate_t.to(self.device) < 0.5)
                beside_h = (
                    beside_t.to(self.device).bool()
                    if torch.is_tensor(beside_t)
                    else torch.zeros_like(unfilled_h)
                )
                unfilled4 = unfilled_h.repeat_interleave(2, -2).repeat_interleave(2, -1) & active4
                beside4 = beside_h.repeat_interleave(2, -2).repeat_interleave(2, -1) & active4 & (~unfilled4)
                unseen_f4 = unfilled4 | beside4
                denom_f = max(float(active4.float().sum()), 1.0)
                unfilled_pct_diag = round(100.0 * float(unfilled4.float().sum()) / denom_f, 4)
                beside_pct_diag = round(100.0 * float(beside4.float().sum()) / denom_f, 4)

                # Build effective mirrored/unmirrored view strictly to query matcher_trust on identical slots
                t_out_f, eff_src_f = run_station1_time(
                    source, pair_k, s, sw, film_hz=film_hz, clock_state=clock_state, step=step,
                    grid_num=grid_num, display_hz=display_hz,
                )
                valid_idx4 = (idx >= 0) & (idx < H4 * W4)
                matcher_low_f4 = compute_matcher_trust_low_mask4(
                    eff_src_f, pair_k, None, fr, idx, H4, W4, valid_idx4, self.device
                )
                odd_f4 = (
                    odd_t.to(self.device).bool().repeat_interleave(2, -2).repeat_interleave(2, -1)
                    if torch.is_tensor(odd_t)
                    else None
                )
                undec_ord_f4 = (
                    undec_ord_t.to(self.device).bool().repeat_interleave(2, -2).repeat_interleave(2, -1)
                    if torch.is_tensor(undec_ord_t)
                    else None
                )
                unsure_f4, fb_pct_f, fb_breakdown, fb_parts4 = compute_unified_fallback_doubt(
                    H4=H4,
                    W4=W4,
                    bar4_eff=bar4_f,
                    device=self.device,
                    unseen4=unseen_f4,
                    matcher_trust_low4=matcher_low_f4,
                    odd_frame_disagree4=odd_f4,
                    undecided_order4=undec_ord_f4,
                )
            else:
                unsure_f4, fb_pct_f, fb_breakdown, fb_parts4 = compute_unified_fallback_doubt(
                    H4=H4,
                    W4=W4,
                    bar4_eff=bar4_f,
                    device=self.device,
                )
            v_f = info.get("v")
            st_ms_f = {1: 0.0, 2: 0.0, 3: 0.0, 4: 0.0, 5: 0.0, 6: dt_ms, 7: 0.0}
            return FinalOutput(
                O=O,
                C=C,
                fr=fr,
                idx=idx,
                passthrough=bool(info.get("passthrough", False)),
                would_need_fallback_pct=fb_pct_f,
                unsure_mask4=unsure_f4,
                unsure_breakdown=fb_breakdown,
                unsure_parts4=fb_parts4,
                bar4_eff=bar4_f,
                motion_a_half=v_f.to(self.device) if torch.is_tensor(v_f) else None,
                motion_b_half=(-v_f.to(self.device)) if torch.is_tensor(v_f) else None,
                motion_direct_shown=True,
                mirrored=bool(info.get("mirrored", False)),
                station_time_ms=st_ms_f,
                station_compute_ms=dict(st_ms_f),
                station_cache_hit={i: False for i in range(1, 8)},
                diagnostics={
                    "engine": "frozen_plain",
                    "frozen_plain_unfilled_pct": unfilled_pct_diag,
                    "frozen_plain_beside_pct": beside_pct_diag,
                    "info": {k_: v_ for k_, v_ in info.items() if not torch.is_tensor(v_)},
                },
            )

        ck = case_key or f"{source.source_id}_k{pair_k}_s{s:.6f}_step{step}"
        rt_key = {
            "source_id": str(source.source_id),
            "pair_k": int(pair_k),
            "s": round(float(s), 8),
            "film_hz": round(float(film_hz), 6),
            "step": int(step),
            "clock_state": str(clock_state),
            "grid_num": int(grid_num),
            "display_hz": round(float(display_hz), 6),
        }
        input_fps = fingerprint_source_inputs(source, pair_k, step, sw) if self.cache is not None else {}
        code_hashes = (
            {st_i: self.cache.code_hash_up_to_station(st_i, sw) for st_i in range(1, 8)}
            if self.cache is not None
            else {}
        )
        bypass_set = set(bypass_stages) if bypass_stages is not None else set()
        st_time: Dict[int, float] = {}
        st_compute: Dict[int, float] = {}
        st_hit: Dict[int, bool] = {}

        def _run_stage(stage_num: int, fn):
            t0 = time.perf_counter()
            skip_read = bypass_cache_read or (stage_num in bypass_set)
            if self.cache is not None and not skip_read:
                cached = self.cache.get(
                    ck,
                    stage_num,
                    sw,
                    self.device,
                    engine=eng,
                    runtime_key=rt_key,
                    input_key=input_fps.get(stage_num),
                    code_hash=code_hashes.get(stage_num),
                )
                if cached is not None:
                    self._sync_if_cuda()
                    st_time[stage_num] = (time.perf_counter() - t0) * 1000.0
                    st_hit[stage_num] = True
                    return cached
            val = fn()
            self._sync_if_cuda()
            elapsed_ms = (time.perf_counter() - t0) * 1000.0
            st_time[stage_num] = elapsed_ms
            st_compute[stage_num] = elapsed_ms
            st_hit[stage_num] = False
            if self.cache is not None:
                self.cache.put(
                    ck,
                    stage_num,
                    sw,
                    val,
                    engine=eng,
                    runtime_key=rt_key,
                    input_key=input_fps.get(stage_num),
                    code_hash=code_hashes.get(stage_num),
                )
            return val

        # Station 1 — Time
        time_out = _run_stage(
            1,
            lambda: run_station1_time(
                source,
                pair_k,
                s,
                sw,
                film_hz=film_hz,
                clock_state=clock_state,
                step=step,
                grid_num=grid_num,
                display_hz=display_hz,
            )[0],
        )
        if time_out.passthrough_frame_idx is not None:
            Y_raw, U_raw, _ = source.frame(time_out.passthrough_frame_idx)
            Y_raw, U_raw = Y_raw.to(self.device), U_raw.to(self.device)
            H4, W4 = Y_raw.shape[-2:]
            st_compute.setdefault(1, st_time.get(1, 0.0))
            for s_skip in range(2, 8):
                st_time[s_skip] = 0.0
                st_compute[s_skip] = 0.0
                st_hit[s_skip] = False
            zero4 = torch.zeros((H4, W4), dtype=torch.bool, device=self.device)
            return FinalOutput(
                O=Y_raw,
                C=U_raw,
                fr=torch.zeros((H4, W4), dtype=torch.long, device=self.device),
                idx=torch.arange(H4 * W4, dtype=torch.long, device=self.device).reshape(H4, W4),
                passthrough=True,
                would_need_fallback_pct=0.0,
                unsure_mask4=zero4,
                unsure_breakdown={f"{nm}_pct": 0.0 for nm in UNIFIED_DOUBT_PARTS},
                unsure_parts4={nm: zero4.clone() for nm in UNIFIED_DOUBT_PARTS},
                bar4_eff=zero4.clone(),
                station_time_ms=st_time,
                station_compute_ms=st_compute,
                station_cache_hit=st_hit,
                diagnostics={"passthrough_frame_idx": time_out.passthrough_frame_idx, "time": time_out.__dict__},
            )

        eff_source = build_effective_source(source, time_out, step=step)

        # Optional Step 1 (Depth-first, Change Log #54 Stage 2): strictly BEFORE motion, read-only in Stage 2
        step1_depth_out = None
        if bool(sw.get("depth_first", False)):
            from stations.step1_depth import run_step1_depth_frame

            Y_step1 = eff_source.frame(time_out.pair_k)[0]
            step1_depth_out = run_step1_depth_frame(Y_step1, cut_before=None)

        # Station 2 — Motion in
        motion_in = _run_stage(
            2,
            lambda: run_station2_motion_in(eff_source, time_out, sw, self.device),
        )

        # Station 3 — Things and order
        things_out = _run_stage(
            3,
            lambda: run_station3_things_order(eff_source, time_out, motion_in, sw, self.device),
        )

        # Station 4 — Motion of a thing
        thing_motion = _run_stage(
            4,
            lambda: run_station4_thing_motion(eff_source, time_out, motion_in, things_out, sw, self.device),
        )

        # Station 5 — Background
        bg_out = _run_stage(
            5,
            lambda: run_station5_background(eff_source, time_out, motion_in, things_out, sw, self.device),
        )

        # Station 6 — Drawing
        draw_out = _run_stage(
            6,
            lambda: run_station6_drawing(eff_source, time_out, motion_in, things_out, thing_motion, bg_out, sw, self.device),
        )

        # Station 7 — Picture limits and checks
        final_out = _run_stage(
            7,
            lambda: run_station7_limits_checks(
                eff_source, time_out, things_out, thing_motion, bg_out, draw_out, sw, self.device, motion_in=motion_in
            ),
        )

        final_out.station_time_ms = st_time
        final_out.station_compute_ms = st_compute
        final_out.station_cache_hit = st_hit
        if step1_depth_out is not None:
            final_out.diagnostics["step1_depth"] = step1_depth_out
        return final_out
