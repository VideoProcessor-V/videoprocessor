"""contracts.py: Explicit Input/Output contracts for all 7 fixed stations and the unified FrameSource protocol.

Zero clip names, zero place IDs, and zero hardcoded image sizes belong here.
"""
from __future__ import annotations

from dataclasses import dataclass, field
from enum import IntEnum
from typing import Any, Dict, List, Optional, Protocol, Tuple, runtime_checkable
import torch


@runtime_checkable
class FrameSource(Protocol):
    """Unified generic video/sequence interface consumed by Station 2 (and mirrored by Station 1).

    Implemented externally in datasets.py for race cut-outs, film places, made figures, and
    synthetic unit-test tensors so stations/*.py never contain clip names or sizes.
    """

    lo: int
    hi: int
    source_id: str

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        """Return (Y_full [2H, 2W], UV_half [2, H, W], I_half [3, H, W]) on target device."""
        ...

    def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        """Return raw cell motion (F, G) each (3, HC, WC) in half-px for film pair k -> k+1, or None."""
        ...

    def matcher_trust(self, k: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        """Optional matcher trust maps (tf, tg) in [0, 1] for pair k -> k+1 (if provided by matcher)."""
        ...

    def camera_pair(self, k: int, hc: int, wc: int, device: torch.device) -> Optional[Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]]:
        """Optional stored camera motion (F_cam, G_cam) at (2, hc, wc) in half-px for pair k -> k+1."""
        ...

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0) -> Optional[Dict[str, Any]]:
        """Optional precomputed owner-map tensor dict for film frame i (read-only)."""
        ...

    def stored_repaired_motion(self, k: int) -> Optional[Dict[str, Any]]:
        """Optional precomputed soft\\repair\\frozen_M pair dict for pair k -> k+1 (read-only)."""
        ...

    def stored_thing_labels(self, i: int) -> Optional[torch.Tensor]:
        """Optional precomputed thing-number map T (H, W) for film frame i (read-only)."""
        ...


# ==============================================================================
# Station 1 — Time
# ==============================================================================
@dataclass
class TimeOutput:
    """Output of Station 1 (Time)."""

    pair_k: int                      # Original film pair index k (frames k and k+1)
    s_requested: float               # Requested shift in [0, 1]
    s_eff: float                     # Effective shift in [0, 0.5] after closest-frame mirroring
    mirrored: bool                   # True when s_requested > 0.5 (base = frame k+1, time reversed)
    base_frame_idx: int              # Closest film frame index (k or k+1)
    passthrough_frame_idx: Optional[int]  # Non-None when film frame passes through untouched bit-for-bit
    clock_state: str                 # "direct" | "locked" | "drifting" | "no rhythm"
    tolerance_ms: float              # Active tolerance in ms
    film_hz: float                   # Film rate used for tolerance check
    stencil_indices: Tuple[int, ...] # Effective stencil frame indices [k-1, k, k+1, k+2] inside [lo, hi]


# ==============================================================================
# Station 2 — Motion in
# ==============================================================================
@dataclass
class RepairedFrameMotion:
    """Repaired motion (frozen_M) unpacked per film frame i."""

    a: Optional[Tuple[torch.Tensor, torch.Tensor]]  # (v_half [2,H,W], on_mask [H,W]) towards i+1
    b: Optional[Tuple[torch.Tensor, torch.Tensor]]  # (v_half [2,H,W], on_mask [H,W]) towards i-1
    thing_map: torch.Tensor                         # (H, W) int64 thing number (0 = fixed scene)
    un_scene: torch.Tensor                          # (H, W) bool scene cells marked unknown
    source: str                                     # "disk_frozen_M" | "computed_rep_M"
    un_mark: Optional[torch.Tensor] = None          # (H, W) bool any layer (scene or thing) marked unknown (UNK=0)


@dataclass
class MotionInOutput:
    """Output of Station 2 (Motion in)."""

    motion_source: str                              # "raw" | "repaired"
    opt4_active: bool
    opt4_scale: float
    opt4_hold: bool
    raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]]       # eff pair idx -> (F, G)
    trust_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]]     # eff pair idx -> (tf, tg)
    walls: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]]  # eff frame i -> (wa, wb) cell
    camera_status: Dict[int, str]                                 # eff frame i -> "stored_cam" | "wall_pair_fit" | "none"
    repaired: Optional[Dict[int, RepairedFrameMotion]] = None     # eff frame i -> RepairedFrameMotion (when repaired)
    repaired_status: str = "raw_only"                             # diagnostic string (no silent fallback)


# ==============================================================================
# Station 3 — Things and order
# ==============================================================================
@dataclass
class FrameCutState:
    """Per-film-frame owner map, pairwise order, and cut state produced by Station 3."""

    frame_idx: int
    owner_map: Any                    # OwnerData (va, vb, trust, S4, D, a, b, n, ej, ek, s, q, wa, wb, ...)
    fg: torch.Tensor                  # (H, W) bool half-res foreground mask
    fg4_pre_pull: torch.Tensor        # (2H, 2W) bool 4K foreground mask BEFORE Station 6 outline_pull
    zone: torch.Tensor                # (H, W) bool background exclusion zone
    un: torch.Tensor                  # (H, W) bool covered-by-thing-in-every-neighbour background mask
    bar: torch.Tensor                 # (H, W) bool L12 per-frame dark border mask
    barp: float                       # Percentage of frame covered by bar
    wa: torch.Tensor                  # (2, H, W) half-res background camera motion to i+1
    wb: torch.Tensor                  # (2, H, W) half-res background camera motion to i-1
    sc: float                         # Noise scale P.s
    unk: torch.Tensor                 # (H, W) bool neither neighbour match finite
    mats: Tuple[torch.Tensor, ...]    # (d_fp16, T_fp16, e_fp16, tr_fp16, va, vb) preserving L12 FP16 semantics
    low: str                          # Diagnostic string when camera covers < 40%
    off_pct: float = 0.0
    on_pct: float = 0.0
    hung_pct: float = 0.0
    unsure_pct: float = 0.0
    # Cached clean background from round-0 cut refinement (used strictly by Station 6 outline_pull)
    fix_Y0: Optional[torch.Tensor] = None
    fix_C0: Optional[torch.Tensor] = None
    fix_known: Optional[torch.Tensor] = None
    # Optional Station 2/3 auxiliary masks (opt4 unconfirmed, etc.)
    unconfirmed_fg: Optional[torch.Tensor] = None
    opt4_cut_stats: Optional[Dict[str, Any]] = None
    # Optional Station 3 -> Station 4 borrowed-motion handoff (never overwritten by Station 4)
    borrowed_ma: Optional[torch.Tensor] = None
    borrowed_mb: Optional[torch.Tensor] = None
    borrowed_mask: Optional[torch.Tensor] = None
    # Optional Station 3 refined background motion and piece-referee handoff masks (None in L12)
    override_ba: Optional[torch.Tensor] = None
    override_bb: Optional[torch.Tensor] = None
    opt6b_to_scene: Optional[torch.Tensor] = None
    opt6b_to_fg: Optional[torch.Tensor] = None
    hook_unsure: Optional[torch.Tensor] = None
    # Optional Station 3 focus/face connection handoffs (None when all 3 switches are OFF)
    face_scene_drop_scale: Optional[torch.Tensor] = None
    face_cut_suppression: Optional[torch.Tensor] = None
    edge_blur_order_vote4: Optional[torch.Tensor] = None
    edge_blur_dispute_mask: Optional[torch.Tensor] = None  # (H, W) bool: motion & focus both decided, opposite signs
    edge_blur_outline_points: Optional[Any] = None  # Point 6: per-outline-point measurements (OutlinePointMeasurements)
    focus_face_diag: Optional[Dict[str, Any]] = None


@dataclass
class ThingsOrderOutput:
    """Output of Station 3 (Things and order)."""

    cuts_final: Dict[int, FrameCutState]   # Final cuts for eff frames {k, k+1}
    cuts_round0: Dict[int, FrameCutState]  # Round-0 cuts for eff frames {k-1, k, k+1, k+2}
    water_mask_half: Optional[torch.Tensor] = None  # (H, W) bool when opt3_water_alone=True
    water_mode: str = "off"                         # "off" | "F" | "hold_film"
    water_stats: Dict[str, Any] = field(default_factory=dict)
    hook_diagnostics: Dict[str, Any] = field(default_factory=dict)


# ==============================================================================
# Station 4 — Motion of a thing
# ==============================================================================
@dataclass
class FrameThingMotion:
    """Smooth per-pixel bending motion inside things for one film frame."""

    frame_idx: int
    ma: torch.Tensor                  # (2, H, W) smooth thing motion towards i+1
    mb: torch.Tensor                  # (2, H, W) smooth thing motion towards i-1
    stiff_models: List[torch.Tensor]  # Fitted 4-DOF shift+turn+zoom models
    thrown_pct: float                 # Percentage of fg pixels rejected by outlier rule
    repaired_applied: bool = False
    unconfirmed_mask: Optional[torch.Tensor] = None


@dataclass
class ThingMotionOutput:
    """Output of Station 4 (Motion of a thing)."""

    motions: Dict[int, FrameThingMotion]  # eff frame idx {k, k+1} -> FrameThingMotion
    diagnostics: Dict[str, Any] = field(default_factory=dict)
    hook_diagnostics: Dict[str, Any] = field(default_factory=dict)


# ==============================================================================
# Station 5 — Background & Shared Single-Frame Fetch Contract (Added 11:40)
# ==============================================================================
FRAME_FETCH_THING_BG: int = 0


class FrameFetchVisibility(IntEnum):
    """Visibility of a queried place in a target film frame."""

    VISIBLE = 0  # Mapped inside frame bounds and unobstructed for the requested thing
    HIDDEN = 1   # Mapped inside frame bounds, occluded by another layer/thing
    OUTSIDE = 2  # Mapped outside frame bounds or requested frame_idx unavailable
    UNKNOWN = 3  # Mapped inside frame bounds on a thing, but no per-thing label map confirms its ID


@dataclass
class FrameFetchResult:
    """Output of the self-contained single-frame fetch unit `fetch_frame_place`.

    Shared contract for Station 5 (Background) and future Temporal Detail frame borrowing.
    Multi-frame agreement and choice of winning frame stay strictly OUTSIDE this unit.
    `whole_x4` and `whole_y4` are computed lazily from `flat_idx` and `width4` so no
    redundant full-res int64 coordinate buffers are retained in memory.
    """

    frame_idx: int
    position_x4: torch.Tensor              # Continuous full-res sub-pixel X coords (align_corners=False centers)
    position_y4: torch.Tensor              # Continuous full-res sub-pixel Y coords (align_corners=False centers)
    luma: Optional[torch.Tensor]           # Sampled luma (None when fetch_picture=False)
    chroma: Optional[torch.Tensor]         # Sampled chroma (None when fetch_picture=False)
    visibility: torch.Tensor               # uint8: 0=VISIBLE, 1=HIDDEN, 2=OUTSIDE, 3=UNKNOWN
    trust: torch.Tensor                    # float32 in [0.0, 1.0]: 0.0 outside/hidden/unknown, 0.5 uncertain, 1.0 clean
    flat_idx: torch.Tensor                 # int64 whole_y4 * width4 + whole_x4
    width4: int                            # Full-res frame width (used for lazy whole_x4/whole_y4)

    @property
    def whole_x4(self) -> torch.Tensor:
        return self.flat_idx % self.width4

    @property
    def whole_y4(self) -> torch.Tensor:
        return torch.div(self.flat_idx, self.width4, rounding_mode="floor")


@dataclass
class BackgroundOutput:
    """Output of Station 5 (Background)."""

    ba_k: torch.Tensor               # (2, H, W) clean bg motion of frame k -> k+1
    bb_k: torch.Tensor               # (2, H, W) clean bg motion of frame k -> k-1
    ba_k1: torch.Tensor              # (2, H, W) clean bg motion of frame k+1 -> k+2
    bb_k1: torch.Tensor              # (2, H, W) clean bg motion of frame k+1 -> k
    fb: torch.Tensor                 # (2H, 2W) int64 selected bg source frame {0,1,2,3}
    ib: torch.Tensor                 # (2H, 2W) int64 selected bg source flat pixel index
    seen: torch.Tensor               # (2H, 2W) bool pixel seen directly in at least one frame
    O_bg: torch.Tensor               # (2H, 2W) float32 fetched background luma
    C_bg: torch.Tensor               # (2, H, W) float32 fetched background chroma
    # Background at frame k's own moment (skipA=True) for Station 6 rim background exchange
    Wo_Y0: Optional[torch.Tensor] = None
    Wo_C0: Optional[torch.Tensor] = None
    Wo_seen: Optional[torch.Tensor] = None
    odd_frame_pct: float = 0.0
    odd_frame_mask: Optional[torch.Tensor] = None    # (H, W) bool pixels where >=3 bg frames disagreed
    repaired_bg_applied: bool = False
    diagnostics: Dict[str, Any] = field(default_factory=dict)


# ==============================================================================
# Station 6 — Drawing
# ==============================================================================
@dataclass
class DrawingOutput:
    """Output of Station 6 (Drawing)."""

    O: torch.Tensor                  # (2H, 2W) float32 drawn 10-bit luma
    C: torch.Tensor                  # (2, H, W) float32 drawn 10-bit chroma
    fr: torch.Tensor                 # (2H, 2W) int64 final source frame index {0,1,2,3}
    idx: torch.Tensor                # (2H, 2W) int64 final flat source pixel index
    fg4_P: torch.Tensor              # (2H, 2W) bool final 4K fg mask of closest frame P (post-pull)
    fg4_Q: torch.Tensor              # (2H, 2W) bool final 4K fg mask of other frame Q (post-pull)
    pasted_fg4: Optional[torch.Tensor] = None      # (2H, 2W) bool shown pixels pasted from foreground things
    opt4_unconf_mask4: Optional[torch.Tensor] = None  # (2H, 2W) bool unconfirmed fg mask from opt4 (if active)
    water_replaced4: Optional[torch.Tensor] = None    # (2H, 2W) bool pixels replaced by opt3 (F or hold_film)
    water_unsure4: Optional[torch.Tensor] = None      # (2H, 2W) bool unsure/beside pixels inside opt3-replaced region
    fold_undecided_order4: Optional[torch.Tensor] = None  # (2H, 2W) bool undecided fold collisions from opt6f
    diagnostics: Dict[str, Any] = field(default_factory=dict)


# ==============================================================================
# Station 7 — Picture limits and checks
# ==============================================================================
@dataclass
class FinalOutput:
    """Output of Station 7 (Picture limits and checks) — final pipeline return."""

    O: torch.Tensor                  # (2H, 2W) float32 final 10-bit luma
    C: torch.Tensor                  # (2, H, W) float32 final 10-bit chroma
    fr: torch.Tensor                 # (2H, 2W) int64 final source frame map
    idx: torch.Tensor                # (2H, 2W) int64 final flat source pixel index
    passthrough: bool                # True when Station 1 passed film frame through untouched
    bar_pct: float = 0.0
    bar_box4: Optional[Tuple[int, int, int, int]] = None
    would_need_fallback_pct: float = 0.0           # Share (%) of active picture still marked unsure post-decision
    unsure_mask4: Optional[torch.Tensor] = None    # (2H, 2W) bool post-decision unsure patch mask
    unsure_breakdown: Dict[str, float] = field(default_factory=dict)
    unsure_parts4: Dict[str, torch.Tensor] = field(default_factory=dict)
    bar4_eff: Optional[torch.Tensor] = None        # (2H, 2W) bool effective black-bar mask
    motion_a_half: Optional[torch.Tensor] = None   # (2, H, W) half-res motion A_eff -> B_eff (for A/B judging)
    motion_b_half: Optional[torch.Tensor] = None   # (2, H, W) half-res motion B_eff -> A_eff (for A/B judging)
    motion_direct_shown: bool = False              # True when motion_a_half is directly at shown coords (preset F)
    mirrored: bool = False                         # True when s_requested > 0.5 (base = frame k+1)
    checks: Dict[str, Any] = field(default_factory=dict)
    station_time_ms: Dict[int, float] = field(default_factory=dict)
    station_compute_ms: Dict[int, float] = field(default_factory=dict)
    station_cache_hit: Dict[int, bool] = field(default_factory=dict)
    diagnostics: Dict[str, Any] = field(default_factory=dict)
