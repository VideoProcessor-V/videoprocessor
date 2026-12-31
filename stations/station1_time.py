"""station1_time.py: Station 1 — Time.

Fixed invariants:
  - One absolute clock (nothing chained from frame to frame).
  - Closest film frame is the base (s > 0.5 mirrors time cleanly so one code path handles both halves).
  - Film frames landing inside time tolerance pass through untouched bit-for-bit.

Switch owned by Station 1 (and ONLY Station 1):
  - `time_tolerance_ms` (default 4.0 ms; 0.0 disables tolerance snapping while still passing exact s=0/1 through).
"""
from __future__ import annotations

import math
from typing import Any, Dict, Optional, Tuple
import torch

from contracts import FrameSource, TimeOutput


def effective_tolerance_frames(
    tol_ms: float,
    film_hz: float,
    grid_num: int = 0,
    display_hz: float = 0.0,
    locked_on_grid: bool = True,
) -> float:
    """Return film-frame passthrough tolerance in source frames (final 'Added 11:10' clock rule).

    - If `tol_ms <= 0` or `film_hz <= 0`: returns `0.0` (only exact `s < 1e-7` snaps).
    - Rhythm LOCKED on its grid (`locked_on_grid=True` and `grid_num > 0`):
      `min((tol_ms / 1000.0) * film_hz, 0.25 / grid_num)`.
    - Rhythm DRIFTING, unlocked, or none (`not locked_on_grid` or `grid_num <= 0`):
      `min((tol_ms / 1000.0) * film_hz, 0.02 * (film_hz / display_hz))` when `display_hz > 0`,
      else `0.0` (fail closed — never fall back to uncapped `tol_ms` pulling).
    """
    t_ms = max(0.0, float(tol_ms))
    fs = max(0.0, float(film_hz))
    if t_ms <= 0.0 or fs <= 0.0:
        return 0.0
    tol_f = (t_ms / 1000.0) * fs
    if locked_on_grid and int(grid_num) > 0:
        return min(tol_f, 0.25 / float(grid_num))
    if float(display_hz) > 0.0:
        ideal = fs / float(display_hz)
        return min(tol_f, 0.02 * ideal)
    return 0.0


class Clock:
    """Absolute rhythm clock (ported directly from frozen_L12/setL/clock.py with explicit tolerance_ms).

    refresh n is at T0 + n / display_hz, film frame k is at F0 + k / film_hz.
    TIME decides: a true moment within tolerance of a rhythm grid line locks to the grid.
    PIXELS only veto: moving toward the next grid line is bounded by `px` pixels at current motion.
    """

    def __init__(
        self,
        film_hz: float,
        display_hz: float,
        quick: float = 0.01,
        px: float = 0.5,
        most: int = 12,
        near: float = 2.5e-3,
        tolerance_ms: Optional[float] = None,
    ):
        self.fs = float(film_hz)
        self.ds = float(display_hz)
        self.quick = float(quick)
        self.px = float(px)
        self.ideal = self.fs / self.ds
        r = 1.0 / self.ideal
        self.grid = next(
            (
                (round(r * q), q)
                for q in range(1, most + 1)
                if round(r * q) > 0 and abs(round(r * q) / q / r - 1.0) < near
            ),
            None,
        )
        self.tolerance_ms = tolerance_ms
        self.pos: Optional[float] = None
        self.n: Optional[int] = None
        self.state = "no rhythm" if not self.grid else "locked"
        self.vetoed = 0

    def reset(self) -> None:
        self.pos = None

    def show(self, n: int, offset: float = 0.0, motion: float = 0.0) -> Tuple[int, float, str]:
        """Return (film_frame_k, shift_s_in_0_1, state). s == 0.0 exactly on a hit film frame."""
        true = n * self.ideal + offset * self.fs
        drift_veto_budget: Optional[float] = None
        if not self.grid or (self.tolerance_ms is not None and self.tolerance_ms <= 0.0):
            p = true
            self.state = "no rhythm" if not self.grid else "unlocked"
        else:
            h = 1.0 / self.grid[0]
            line = round(true / h)
            target = line * h
            if self.pos is None or n <= self.n:
                p = target
                self.state = "locked"
            else:
                a = self.pos + (n - self.n) * self.ideal
                soft = self.quick * self.ideal
                hard = self.px / max(motion, 1e-9)
                lim = min(soft, hard)
                d = target - a
                if abs(d) <= lim:
                    p = target
                    self.state = "locked"
                else:
                    p = a + math.copysign(lim, d)
                    self.state = "drifting"
                    self.vetoed += int(hard < soft)
                    if motion > 0.0:
                        drift_veto_budget = max(0.0, hard - lim)
        self.pos, self.n = p, n
        k = math.floor(p + 1e-9)
        s = p - k
        # Final 'Added 11:10' clock rule + drifting pixel-motion veto preservation:
        #   - Locked ON its grid: min(time_tolerance_ms, 0.25 / grid_num)
        #   - Drifting, unlocked, or no rhythm: min(time_tolerance_ms, 0.02 * ideal),
        #     further bounded by max(0, hard - lim) while drifting with motion > 0 so |adv - ideal| <= px / motion.
        if self.ds > 0.0 and self.tolerance_ms is not None and self.tolerance_ms > 0.0:
            grid_num = self.grid[0] if self.grid else 0
            on_grid = (
                self.state == "locked"
                and grid_num > 0
                and abs(p * grid_num - round(p * grid_num)) < 1e-6
            )
            tol_frames = effective_tolerance_frames(
                self.tolerance_ms,
                self.fs,
                grid_num=grid_num,
                display_hz=self.ds,
                locked_on_grid=on_grid,
            )
            if self.state == "drifting" and drift_veto_budget is not None:
                tol_frames = min(tol_frames, drift_veto_budget)
            if s <= tol_frames:
                return k, 0.0, self.state
            if (1.0 - s) <= tol_frames:
                return k + 1, 0.0, self.state
        return k, (0.0 if s < 1e-7 else s), self.state


class MirroredSource:
    """Symmetric time-reversed FrameSource view when s > 0.5 (exact frozen_L12 steps.py:Mirror).

    Maps effective frame i -> original frame (2*k + 1 - i) and swaps forward/backward directions
    so Stations 2..7 always run one identical code path with effective shift s_eff in [0, 0.5].
    """

    def __init__(self, base: FrameSource, k: int, step: int = 1):
        self.base = base
        self.k = int(k)
        self.step = int(step)
        # Match frozen_L12 steps.py:View(R, k, step) bounds before mirroring
        v_lo = base.lo if step < 3 else k
        v_hi = min(base.hi, k + 2 if step == 1 else k + 1)
        self.v_lo = v_lo
        self.v_hi = v_hi
        self.lo = 2 * self.k + 1 - v_hi
        self.hi = 2 * self.k + 1 - v_lo
        self.source_id = f"{base.source_id}__mirror_k{self.k}"
        self.mirrored = True
        self.V = base

    def map_frame(self, i: int) -> int:
        return 2 * self.k + 1 - i

    def map_pair(self, i: int) -> int:
        return 2 * self.k - i

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        return self.base.frame(self.map_frame(i))

    def raw_motion(self, i: int, opt4_unsure_no_vote: bool = False) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if not (self.lo <= i and i + 1 <= self.hi):
            return None
        r = self.base.raw_motion(self.map_pair(i), opt4_unsure_no_vote=opt4_unsure_no_vote)
        return None if r is None else (r[1], r[0])

    def matcher_trust(self, i: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if not (self.lo <= i and i + 1 <= self.hi):
            return None
        t = self.base.matcher_trust(self.map_pair(i))
        return None if t is None else (t[1], t[0])

    def camera_pair(
        self, i: int, hc: int, wc: int, device: torch.device
    ) -> Optional[Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]]:
        if not (self.lo <= i and i + 1 <= self.hi):
            return None
        c = self.base.camera_pair(self.map_pair(i), hc, wc, device)
        return None if c is None else (c[1], c[0])

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0) -> Optional[Dict[str, Any]]:
        if i < self.lo or i > self.hi:
            return None
        return self.base.stored_owner_map(self.map_frame(i), opt4_active=opt4_active, opt4_scale=opt4_scale)

    def stored_repaired_motion(self, i: int) -> Optional[Dict[str, Any]]:
        if not (self.lo <= i and i + 1 <= self.hi):
            return None
        return self.base.stored_repaired_motion(self.map_pair(i))

    def stored_thing_labels(self, i: int) -> Optional[torch.Tensor]:
        if i < self.lo or i > self.hi:
            return None
        return self.base.stored_thing_labels(self.map_frame(i))


class BoundedViewSource:
    """Non-mirrored FrameSource bounded to graceful step window (exact frozen_L12 steps.py:View)."""

    def __init__(self, base: FrameSource, k: int, step: int = 1):
        self.base = base
        self.k = int(k)
        self.step = int(step)
        self.lo = base.lo if step < 3 else k
        self.hi = min(base.hi, k + 2 if step == 1 else k + 1)
        self.source_id = base.source_id
        self.mirrored = False
        self.R = base

    def map_frame(self, i: int) -> int:
        return i

    def map_pair(self, i: int) -> int:
        return i

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        return self.base.frame(i)

    def raw_motion(self, i: int, opt4_unsure_no_vote: bool = False) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if not (self.lo <= i and i + 1 <= self.hi):
            return None
        return self.base.raw_motion(i, opt4_unsure_no_vote=opt4_unsure_no_vote)

    def matcher_trust(self, i: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if not (self.lo <= i and i + 1 <= self.hi):
            return None
        return self.base.matcher_trust(i)

    def camera_pair(
        self, i: int, hc: int, wc: int, device: torch.device
    ) -> Optional[Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]]:
        if not (self.lo <= i and i + 1 <= self.hi):
            return None
        return self.base.camera_pair(i, hc, wc, device)

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0) -> Optional[Dict[str, Any]]:
        if i < self.lo or i > self.hi:
            return None
        return self.base.stored_owner_map(i, opt4_active=opt4_active, opt4_scale=opt4_scale)

    def stored_repaired_motion(self, i: int) -> Optional[Dict[str, Any]]:
        if not (self.lo <= i and i + 1 <= self.hi):
            return None
        return self.base.stored_repaired_motion(i)

    def stored_thing_labels(self, i: int) -> Optional[torch.Tensor]:
        if i < self.lo or i > self.hi:
            return None
        return self.base.stored_thing_labels(i)


def build_effective_source(source: FrameSource, time_out: TimeOutput, step: int = 1) -> Any:
    """Wrap `source` in either BoundedViewSource or MirroredSource matching Station 1's decision."""
    if time_out.mirrored:
        return MirroredSource(source, time_out.pair_k, step=step)
    return BoundedViewSource(source, time_out.pair_k, step=step)


def run_station1_time(
    source: FrameSource,
    pair_k: int,
    s: float,
    switches: Dict[str, Any],
    film_hz: float = 24000.0 / 1001.0,
    clock_state: str = "direct",
    step: int = 1,
    grid_num: int = 0,
    display_hz: float = 0.0,
) -> Tuple[TimeOutput, Any]:
    """Station 1: resolve closest film frame, passthrough tolerance, and mirrored source view.

    Single decision point:
      - When `clock_state != "direct"`, `Clock.show` has ALREADY applied the effective rhythm-aware
        tolerance; do NOT snap a second time here (only exact `s <= 1e-7` or `s >= 1 - 1e-7` passes through).
      - When `clock_state == "direct"`, apply `effective_tolerance_frames(tol_ms, film_hz, grid_num, display_hz)`.
    """
    tol_ms = max(0.0, float(switches.get("time_tolerance_ms", 4.0)))
    s_req = float(s)
    if not math.isfinite(s_req):
        raise ValueError(f"Requested phase s must be finite, got {s!r}")

    passthrough: Optional[int] = None
    if clock_state != "direct":
        if s_req <= 1e-7:
            passthrough = int(pair_k)
        elif s_req >= 1.0 - 1e-7:
            passthrough = int(pair_k + 1)
    else:
        if s_req <= 0.0:
            passthrough = int(pair_k)
        elif s_req >= 1.0:
            passthrough = int(pair_k + 1)
        elif tol_ms > 0.0 and film_hz > 0.0:
            tol_frac = effective_tolerance_frames(
                tol_ms,
                film_hz,
                grid_num=grid_num,
                display_hz=display_hz,
                locked_on_grid=(int(grid_num) > 0),
            )
            if s_req <= tol_frac:
                passthrough = int(pair_k)
            elif (1.0 - s_req) <= tol_frac:
                passthrough = int(pair_k + 1)

    mirrored = s_req > 0.5
    s_eff = (1.0 - s_req) if mirrored else s_req
    base_idx = int(pair_k + 1) if mirrored else int(pair_k)

    # Compute effective stencil indices inside the bounded/mirrored view
    eff_src = MirroredSource(source, pair_k, step=step) if mirrored else BoundedViewSource(source, pair_k, step=step)
    stencil = tuple(i for i in (pair_k - 1, pair_k, pair_k + 1, pair_k + 2) if eff_src.lo <= i <= eff_src.hi)

    out = TimeOutput(
        pair_k=int(pair_k),
        s_requested=s_req,
        s_eff=float(s_eff),
        mirrored=bool(mirrored),
        base_frame_idx=base_idx,
        passthrough_frame_idx=passthrough,
        clock_state=str(clock_state),
        tolerance_ms=tol_ms,
        film_hz=float(film_hz),
        stencil_indices=stencil,
    )
    return out, eff_src
