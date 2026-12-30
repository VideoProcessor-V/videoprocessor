"""td: Temporal Detail (TD) skeleton inside dj-base (Stations T1..T5, Entries #16-#20).

ONE engine, three uses: "draw moment X from the frames around it".
De-judder / interpolator draws a moment between two film frames; TD draws moment 0
(on the film frame) from several neighbour frames through the SAME shared fetch unit
(`stations.frame_fetch.fetch_frame_place`).

SKELETON, SLOTS, TEST MATERIAL, AND MEASURING ONLY:
  - Fixed 8 component slots (`chooser`, `carry`, `band_max`, `motion_dial`, `protect`, `chroma`,
    `pulse`, `after`), all defaulting OFF; empty slots raise `EmptySlotError` when switched ON.
  - Declared shared input-file contracts; missing inputs raise `MissingSharedProductError`.
  - HARD RULE (T4 & Changes #12/#18): clean picture and grain come strictly from the shared
    multi-frame separator's pre-separated input files; ZERO grain separation is ever computed
    inside `td/`, single-frame split is NEVER used, and grain ALWAYS goes back BEFORE any
    de-judder warp.
"""
from __future__ import annotations

import os
import sys

# Ensure parent dj-base directory is importable when td/ sits inside dj-base/td/
_TD_DIR = os.path.dirname(os.path.abspath(__file__))
_DJ_ROOT = os.path.dirname(_TD_DIR)
if _DJ_ROOT not in sys.path and os.path.isfile(os.path.join(_DJ_ROOT, "contracts.py")):
    sys.path.insert(0, _DJ_ROOT)

from td.contracts_td import (
    AlignedDonorView,
    GrainSplitFrame,
    IllegalMidSceneToggleError,
    MissingSharedProductError,
    ShownPictureSample,
    T1FramesOutput,
    T2AlignOutput,
    T3WeightsOutput,
    T4DetailOutput,
    T5GuardsOutput,
    TdFinalOutput,
    TdFrameSource,
)
from td.inputs_td import (
    SHARED_INPUT_CONTRACTS,
    SHARED_INPUT_ORDER,
    SLOT_REQUIRED_INPUTS,
    SharedProductSpec,
    VPV_MULTIFRAME_SEPARATOR_COMMIT,
    VPV_MULTIFRAME_SEPARATOR_NAME,
    assert_multiframe_grain_split,
    assert_not_single_frame_grain_split,
    format_shared_inputs_markdown_table,
    validate_blur_width_cells,
    validate_slot_shared_inputs,
)
from td.settings_td import TdRuleSpec, TdSettingsRegistry, load_td_registry
from td.slots_td import (
    BAND_MAX_DEFAULT,
    BandLimitMap,
    CarryContext,
    CarryResult,
    CarryState,
    ChooserContext,
    ChooserResult,
    ChromaGridSpec,
    ChromaResult,
    ChromaSlotContext,
    EmptySlotError,
    MOTION_DIAL_CHOICES,
    MOTION_DIAL_COMBINABLE,
    PROTECT_FLAGS,
    PulseContext,
    PulseResult,
    SLOT_ORDER,
    SLOT_SPECS,
    AfterContext,
    AfterResult,
    MotionDialContext,
    ProtectContext,
    clear_slot_handlers,
    combine_band_limits_min,
    expand_motion_dial_modes,
    normalize_motion_dial_value,
    register_slot_handler,
    temporary_slot_handler,
    unregister_slot_handler,
)

__all__ = [
    "AfterContext",
    "AfterResult",
    "AlignedDonorView",
    "BAND_MAX_DEFAULT",
    "BandLimitMap",
    "CarryContext",
    "CarryResult",
    "CarryState",
    "ChooserContext",
    "ChooserResult",
    "ChromaGridSpec",
    "ChromaResult",
    "ChromaSlotContext",
    "EmptySlotError",
    "GrainSplitFrame",
    "IllegalMidSceneToggleError",
    "MOTION_DIAL_CHOICES",
    "MOTION_DIAL_COMBINABLE",
    "MissingSharedProductError",
    "MotionDialContext",
    "PROTECT_FLAGS",
    "ProtectContext",
    "PulseContext",
    "PulseResult",
    "SHARED_INPUT_CONTRACTS",
    "SHARED_INPUT_ORDER",
    "SLOT_ORDER",
    "SLOT_REQUIRED_INPUTS",
    "SLOT_SPECS",
    "SharedProductSpec",
    "ShownPictureSample",
    "T1FramesOutput",
    "T2AlignOutput",
    "T3WeightsOutput",
    "T4DetailOutput",
    "T5GuardsOutput",
    "TdFinalOutput",
    "TdFrameSource",
    "TdRuleSpec",
    "TdSettingsRegistry",
    "VPV_MULTIFRAME_SEPARATOR_COMMIT",
    "VPV_MULTIFRAME_SEPARATOR_NAME",
    "assert_multiframe_grain_split",
    "assert_not_single_frame_grain_split",
    "clear_slot_handlers",
    "combine_band_limits_min",
    "expand_motion_dial_modes",
    "format_shared_inputs_markdown_table",
    "load_td_registry",
    "normalize_motion_dial_value",
    "register_slot_handler",
    "temporary_slot_handler",
    "unregister_slot_handler",
    "validate_blur_width_cells",
    "validate_slot_shared_inputs",
]
