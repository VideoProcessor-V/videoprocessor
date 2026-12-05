# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Shared-unit duplicate-computation checker and ratchet (SU0).

Usage: python -I tools/check_shared_units.py [--json] [--root PATH] [--strict]
                                             [--write-baseline] [--baseline FILE]

Default run: report only, always exits 0. Every hit of a registered shared
computation (units U1..U28 of doc 62/72; U17 is undefined/reserved) gets a role:

  owner               inside the owning unit's folder (counted, not listed)
  declaration         catalogs, manifests, config, diagnostics, comment-only lines
  consumer            the line uses the unit's accessor (allow list)
  output_domain       LED / output code that deliberately keeps its own law
  bill                Bill's files (src/VideoProcessor-Lib non-VP code): reported, never blocking
  known_false_positive  listed in tools/shared_units_baseline.json with a reason
  duplicate           everything else: a private copy of a shared computation

--strict exits 1 when a blocking unit's duplicate count exceeds its baseline
(tools/shared_units_baseline.json). --write-baseline records the current
duplicate counts but refuses to raise the baseline of a blocking unit.
Baselines may only shrink (tools/test_check_shared_units.py asserts it).
"""
import argparse
import json
import os
import re
import sys

SCAN_ROOTS = ["src/VP-V", "src/VideoProcessor-Lib/vprenderer"]
SKIP_DIRS = {"tests", "VideoProcessor-Test", "3rdparty", "third_party", "x64"}
EXTS = (".h", ".hpp", ".cpp", ".cc", ".cxx", ".glsl", ".inl")
BASELINE_REL = "tools/shared_units_baseline.json"

_F = re.IGNORECASE


def _c(*patterns, flags=_F):
    return [re.compile(p, flags) for p in patterns]


# id, legacy name, owner folder(s), signatures, allow (consumer accessors).
REGISTRY = [
    {"id": "U1", "name": "grain_estimate",
     "owning_unit": ["src/VP-V/modules/repair/grain_split"],
     "signatures": _c(r"grain[_ ]?(rms|level|estimate|noise)", r"wiener",
                      r"noise[_ ]?(level|sigma|estimate)"),
     # P10G SHOULD-4: owner-header include, registration/product assembly calls, and published kP10gGrainLevel product-id reads.
     "allow": _c(r"vpu_grain_view\w*", r"GrainSplit::Gpu::ViewGlsl",
                 r"RegisterGrainLevelModule", r"AppendGrainLevelProduct",
                 r"#\s*include\s*[<\"].*repair/grain_split/GrainLevelGpu\.h",
                 r"\bkP10gGrainLevel\b")},
    {"id": "U2", "name": "gaussian_band_split",
     "owning_unit": ["src/VP-V/modules/repair/grain_split"],
     "signatures": _c(r"gauss(ian)?[_ ]?(blur|split|sigma|kernel)",
                      r"\bsigma\s*=\s*(1|2\.5|6)\b", r"band[_ ]?split",
                      r"exp\(\s*-0\.5", r"ceil\(\s*3(\.5)?(\.0)?\s*\*",
                      r"GAUSS_", r"HalfSigma", r"\bgp_w\b", r"LowWeightsGlsl",
                      r"GrainPreserve::kSplitSigma", r"separable\s+gauss",
                      r"#\s*include\s*[<\"].*GrainSplit\.h",
                      # near-dup survey ND03 (lead 8): constants and tap/radius wrappers of the same Gaussian bands
                      r"GaussTaps", r"Radius1\(", r"\bkSigma[123]\b", r"\bkSigma(Fine|Wide)\b"),
     "allow": _c(r"VpUnit::BandFromBase::\w+", r"vpu_band_from_base\w*",
                 r"BandFromBase\.h")},
    {"id": "U3", "name": "half_luma_downsample",
     "owning_unit": ["src/VP-V/modules/input/source_analysis/lane"],
     "signatures": _c(r"half[_ ]?luma", r"HalfLuma", r"LOW_HALF", r"downsample",
                      r"sum\s*>>\s*4", r"\+\s*2u?\)\s*>>\s*2",
                      r"2x2\s+box|box\s+average",
                      r"0\.25\s*\*\s*\(", r"\*\s*0\.25\b",
                      # near-dup survey ND02/ND08 (lead 8): output-luma tile and the (1,2,1)/4 structure luma
                      r"lq_tile_", r"\(\s*r\s*\+\s*2\s*\*\s*g\s*\+\s*b\s*\+\s*2\s*\)\s*>>\s*2"),
     # VpLaneProducts::HalfLuma*: the owner's own lane API (HalfLumaBytes / HalfLumaRows), called, not recomputed (C9 4a);
     # kP1HalfLuma: the catalog's product id, naming the published product to read it (C9 4a).
     "allow": _c(r"VpUnit::HalfLuma::\w+", r"vpu_half_luma\w*", r"vpu_quarter_luma\w*",
                 r"shared/HalfLuma\.h", r"VpLaneProducts::HalfLuma\w+", r"\bkP1HalfLuma\b")},
    {"id": "U4", "name": "block_statistics",
     "owning_unit": ["src/VP-V/modules/input/source_analysis/regions"],
     "signatures": _c(r"block[_ ]?(mean|var|stats|stat)", r"structure[_ ]?tensor"),
     # kP11RegionBlockStats: the catalog product id, naming the published product to Acquire/route it (same precedent as kP1HalfLuma);
     # allowed ONLY as the argument of skeleton access/routing calls or id comparisons, so a line that computes block statistics and merely mentions the id is still counted.
     "allow": _c(r"vpu_block_stats",
                 # P3-GATES-2 R5: LastCause is a skeleton call that may carry the id.
                 r"(Acquire|ReadOf|TexturesOf|KernelOf|AddConsume|LeaseFor|ReadPublishedBytes|CopyPublished|"
                 r"HasReadyCpu|HasOwnerFill|AheadAdmittedProduct|LastCause)\s*\([^)]*kP11RegionBlockStats",
                 r"==\s*(VpSkeleton::)?kP11RegionBlockStats",
                 r"\bAcquireP11BlockMeans\b")},
    {"id": "U5", "name": "laplacian_ringing",
     "owning_unit": ["src/VP-V/modules/input/source_analysis/regions"],
     "signatures": _c(r"laplac"),
     "allow": _c(r"vpu_band_energy")},
    {"id": "U6", "name": "histogram_apl",
     "owning_unit": ["src/VP-V/modules/input/source_analysis"],
     "signatures": _c(r"histogram", r"\bAPL\b", r"average[_ ]?picture[_ ]?level",
                      r"\bhist_bins_\b", r"\bhist_d\b"),   # the matcher's M3 GLSL histogram (SourceStats::CoarseHist*)
     "allow": _c(r"SourceStats::", r"shared/SourceStats\.h")},
    {"id": "U7", "name": "cut_fade_flash_judge",
     "owning_unit": ["src/VP-V/modules/input/source_analysis"],
     "signatures": _c(r"cut[_ ]?(fade|detect|judge)", r"FrameCutJudge",
                      # P3-GATES-2 R6/R14: the plural (sceneCuts, "scene_cuts") is classified in classify() (never dropped as a hit).
                      r"fade[_ ]?(detect|judge|gain)", r"scene[_ ]?cut",
                      # the GLSL / CPU laws of the matcher's M4 fade test, M3 trust cut and AdaptiveDownscale's mean-step cut
                      r"\bfade_on\b", r"f?abs\(1\.0f? - g\)", r"hist_d\s*>\s*cut_hist", r"luma_mean\s*-\s*prev",
                      # refs/126 s4 X2: DetailPulse's and TextureRestore's private tile-change cut / fade judges
                      r"kCutShare", r"kFadeStepShare"),
     # P3-GATES-2 R7: U7's own unavailability entry (same class as the product-id allows of U4/U10).
     "allow": _c(r"CutFadeJudge::", r"shared/CutFadeJudge\.h",
                 r"\bFallbackCatalog::SceneCutU7Unknown\b", r"\"input\.scene_cut_u7_unknown\"")},
    {"id": "U8", "name": "active_picture_rect",
     "owning_unit": ["src/VP-V/modules/input/source_analysis/picture"],
     "signatures": _c(r"\bPictureArea\b"),
     "allow": _c(r"vpu_in_picture", r"vpu_picture_coverage", r"PictureRect::\w+", r"shared/PictureRect\.h")},
    {"id": "U9", "name": "light_level",
     "owning_unit": ["src/VP-V/modules/input/source_analysis/light_level"],
     "signatures": [],
     "allow": _c(r"vpu_light_")},
    # refs/126 B0 / X1: owner scope by FILE. The matcher's own D1 global-motion search (DejudderWarp) sits inside the folder
    # since the structural move but is a second estimator (the owner is the engine global + the camera fit), so it is excluded.
    {"id": "U10", "name": "global_motion",
     "owning_unit": ["src/VP-V/modules/motion/estimation"],
     "owner_exclude": ["src/VP-V/modules/motion/estimation/matcher/DejudderWarp.cpp",
                       "src/VP-V/modules/motion/estimation/matcher/DejudderWarp.h"],
     "signatures": _c(r"global[_ ]?motion", r"FlowGlobal", r"engineGlobal"),
     "allow": _c(r"MotionValidity::")},
    {"id": "U11", "name": "camera_fit",
     "owning_unit": ["src/VP-V/modules/motion/estimation/global_model"],
     "signatures": [], "allow": []},
    {"id": "U12", "name": "source_quality",
     "owning_unit": ["src/VP-V/modules/input/source_analysis/identity"],
     "signatures": _c(r"snap(shot)?\.bitrateQuality", r"\.bitrateQuality.*(strength|allowance|tier)"),
     "allow": _c(r"SourceQuality::", r"shared/SourceQuality\.h")},
    # refs/126 B0 (2026-11-12): U13, U14, U16 and U18 of doc 72 s2 (lines 193-198), registered here. U17 was never defined (no doc 62 / 72
    # row, no code): RESERVED, unused; do not reuse the id. U14 / U16 / U18 are shared FUNCTIONS today whose only reader is TD (refs/126 s2),
    # so TD is a co-owner until a second module reads them; the day one does, the unit moves to a skeleton spot.
    {"id": "U13", "name": "coding_evidence",
     "owning_unit": ["src/VP-V/modules/input/source_analysis/regions"],
     "signatures": _c(r"blockiness", r"block[_ ]?hash", r"grid[_ ]?phase", r"copy[_ ]?share"),
     "allow": _c(r"vpu_coding_evidence\w*", r"VpUnit::CodingEvidence::\w+", r"\bkCodingEvidence\b")},
    {"id": "U14", "name": "trail_compose",
     "owning_unit": ["src/VP-V/modules/motion/estimation", "src/VP-V/modules/repair/temporal_detail"],
     "signatures": _c(r"compos\w*[_ ]?(motion|vector|field|trail)", r"ComposeField"),
     "allow": _c(r"vpu_trail_compose\w*")},
    {"id": "U16", "name": "lighting_fit",
     "owning_unit": ["src/VP-V/modules/repair/temporal_detail"],
     "signatures": _c(r"zncc", r"lighting[_ ]?(fit|layer)", r"gain[_ ]?offset"),
     "allow": _c(r"vpu_lighting_fit\w*")},
    {"id": "U18", "name": "codec_model",
     "owning_unit": ["src/VP-V/modules/repair/temporal_detail"],
     "signatures": _c(r"dead[_ ]?zone", r"quanti[sz]ation[_ ]?(bound|bin|interval)", r"\bqcs\b", r"\bpocs\b"),
     "allow": _c(r"vpu_codec_model\w*")},
    # U15 FieldRefine (doc 72 sections 2 and 9): the one DMVR / BDOF / PROF-style refinement of a motion field (error surface over a
    # small offset window). Blocking from birth, baseline 0. refined_field (product id 24) is declared by the W1-RES catalog: consumers
    # read it, they never redeclare it. Matching is case-insensitive (_F); only `prof` is word-bounded (it would hit profile/professional). A hit counts on a code
    # line only (a comment-only line is a declaration: Products.h notes on dropped BDOF/PROF offsets); test_u15_field_refine_signatures.
    {"id": "U15", "name": "field_refine",
     "owning_unit": ["src/VP-V/modules/motion/estimation/refine"],
     "signatures": _c(r"dmvr", r"bdof", r"\bprof\b", r"error[_ ]?surface"),
     "allow": _c(r"vpu_field_refine\w*")},
    # R1-W1-RES (doc 72): U19 TdMapsView, the one read API of td.maps (accessor only: no signatures). U13 CodingEvidence, U14 TrailCompose,
    # U16 LightingFit and U18 CodecModel of doc 72 are registered by their owners with their units.
    {"id": "U19", "name": "td_maps_view",
     "owning_unit": ["src/VP-V/modules/repair/temporal_detail/shared"],
     "signatures": [],
     "allow": _c(r"vpu_td_maps\w*", r"TdMapsView::\w+")},
    # R1-W1-RES: the basic polyphase chroma upsample (a stand-in for the hybrid CfL + MV chroma of reset 2). U20: U13-U19 are doc 72's.
    {"id": "U20", "name": "chroma_upsample_polyphase",
     "owning_unit": ["src/VP-V/modules/scaling/chroma_upscale/basic"],
     "signatures": _c(r"polyphase", r"\blanczos\w*\s*\(", r"chroma[_ ]?siting"),
     "allow": _c(r"BasicChroma::\w+")},
    # SID: U21 SourceGeometryView, the one read API of P14g source_geometry (U13-U19 are doc 72's; U20 is the basic chroma upsample).
    {"id": "U21", "name": "source_geometry",
     "owning_unit": ["src/VP-V/modules/input/source_analysis/identity"],
     "signatures": _c(r"\.(applied|measured)\s*\[[^\]]*\]\s*\.(n|N|ratio|kernelIndex)\b"),
     "allow": _c(r"Geometry::(Confident|ConfidentOf|Provisional)\b", r"SourceGeometryView")},
    # SK-W must-land check 2 (coordinator 2026-11-07, doc 83 section 5): the motion engine is ONE session per device. An NVOF engine
    # instantiated, or a VectorStore<...> created, outside the owning folder (the vector engine, its producer and the long-pair
    # service live in motion/estimation) is a second engine / a second vector store. Blocking; the baseline is today's one site
    # (DejudderWarp's own engine, MV2) and ratchets to 0 with SK-MV. The runtime one-engine guard lands with SK-MV.
    {"id": "U22", "name": "motion_engine_instance",
     "owning_unit": ["src/VP-V/modules/motion/estimation"],
     "signatures": _c(r"\bnew\s+NvOpticalFlow::",
                      r"make_(unique|shared)<\s*(\w+::)*NvOpticalFlow::\w*Engine",
                      r"\bNvOpticalFlow::(Hinted)?Engine\s+\w+\s*[;({=\[,)]",   # by value: a local, a member or a by-value parameter
                      r"using\s+namespace\s+(\w+::)*NvOpticalFlow\b",               # after this a bare Engine is the same type
                      r"using\s+(\w+::)*NvOpticalFlow::\w*Engine\s*;",
                      r"(using\s+\w+\s*=|typedef)\s*(\w+::)*NvOpticalFlow::\w*Engine",
                      r"VectorStore\s*<",
                      r"using\s+\w+\s*=\s*(\w+::)*VectorStore",
                      # SK-MV: a second P2 slot (the one store of the NVOF pairs) and a hand-made session count (the one-engine guard's table is
                      # written only by the engines in the owning folder).
                      r"make_(unique|shared)<\s*(\w+::)*P2Slot\b",
                      r"\b(\w+::)*P2Slot\s+\w+\s*[;({=\[,)]",
                      r"\bSessions::(Opened|Closed)\s*\("),
     "allow": []},
    # U23-U26 (near-dup survey ND05/ND06/ND07/ND02, lead 8): the owners are the future core headers; baselines are the
    # counts at introduction and only shrink.
    {"id": "U23", "name": "one_pole_alpha",
     "owning_unit": ["src/VP-V/core/OnePole"],
     "signatures": _c(r"1(\.0f?)?\s*-\s*(std::)?exp\s*\(\s*-"),
     "allow": []},
    {"id": "U24", "name": "robust_stats",
     # C6-2 U24: RobustStatsShaders.h holds the GPU twins (GLSL vpu_median_upper, HLSL VP_MAD_TO_SIGMA) of the same owner.
     "owning_unit": ["src/VP-V/core/RobustStats", "src/VP-V/core/RobustStatsShaders"],
     "signatures": _c(r"\bMedian\w*\s*\(", r"\bMedianOf\b", r"1\.4826", r"\bnth_element\b",
                      r"\bMad(Sigma)?\s*\(", r"\bPercentile\s*\(", r"\bQuantile\s*\(",
                      # C6-2 C8 (review MUST-1/SHOULD-2): the sorted[size() / 2] Upper-median idiom, and any vpu_median_ name
                      # (a call is allowed below; a pasted `float vpu_median_...(` definition outside the owner stays a duplicate).
                      r"\[\s*[\w.>()-]*\bsize\(\)\s*/\s*2u?\s*\]", r"\bvpu_median_\w*\s*\(",
                      # 102b U24-FLOORINDEX-QUANTILE-COPIES: the FloorIndex quantile idiom sorted[size_t(q * (size() - 1))]
                      # (either operand order) = RobustStats::Quantile(v, q, RankRule::FloorIndex).
                      r"\[[^\[\]]*\*[^\[\]]*\bsize\(\)\s*-\s*1\b[^\[\]]*\]",
                      r"\[[^\[\]]*\bsize\(\)\s*-\s*1\s*\)*\s*\*[^\[\]]*\]",
                      # C6-2 C11 (gate SHOULD-1): the same quantile with a local count, sorted[size_t(q * (n - 1))], either operand
                      # order. An index holding a '+' is excluded: the 2-D image form a[(y - 1) * w + x] is no hit.
                      r"\[[^\[\]+]*\*[^\[\]+]*\(\s*[A-Za-z_][\w.>-]*\s*-\s*1\s*\)[^\[\]+]*\]",
                      r"\[[^\[\]+]*\(\s*[A-Za-z_][\w.>-]*\s*-\s*1\s*\)\s*\)*\s*\*[^\[\]+]*\]"),
     "allow": _c(r"RobustStats::\w+", r"core/RobustStats(Shaders)?\.h", r"(?<!float )\bvpu_median_\w*\s*\(",
                 r"\bVP_MAD_TO_SIGMA\b")},
    {"id": "U25", "name": "ramp_clamp_smoothstep",
     "owning_unit": ["src/VP-V/core/Ramp"],
     # C6-1 U25 C8: an optional explicit template argument list (Smoothstep<T>(, Clamp01<double>() is the same call.
     "signatures": _c(r"\bClamp01\s*(?:<[^<>()]*>\s*)?\(", r"\bSmoothstep\s*(?:<[^<>()]*>\s*)?\(",
                      r"\bRamp\s*(?:<[^<>()]*>\s*)?\("),
     # C6-1 U25: calls of the owner's RampMath API are consumers (IGNORECASE like every allow; the alternation tries
     # the longer Clamp01NanToZero first). A private Clamp01/Smoothstep/Ramp or another namespace's copy stays a duplicate.
     "allow": _c(r"RampMath::(?:Clamp01NanToZero|Clamp01|Ramp|Smoothstep|SmoothRule::\w+)")},
    {"id": "U26", "name": "luma_from_rgb_weights",
     "owning_unit": ["src/VP-V/core/LumaWeights"],
     "signatures": _c(r"0\.2126", r"0\.7152", r"0\.0722", r"\bLumaOf\b", r"\bad_luma\b", r"\bvp_kr\b"),
     # C6-3 K1: the owner's API (LumaCoeff::LumaOf / kBt709* / ForSystem) and its GLSL text macros are consumers. U23 needs no
     # allow: OnePole::AlphaFor* calls carry no "1 - exp(-" signature, so they are not hits at all.
     "allow": _c(r"\bLumaCoeff::\w+", r"\bVP_LUMA_\w+_TEXT\b")},
    # W4-4 (near-dup D5, Rule 20): the ONE Catmull-Rom (Keys a = -0.5) bicubic sampler (WarpSampler.h: CubicWeights,
    # SampleBicubic, SampleBicubicClamped, CubicGlslClamped). ScalerKernels::CatmullRomTapWeights is the separate 1-D
    # resampling-filter tap table for output scaling; ChromaCfl delegates to VpComposed::; RenderedWarp consumes CubicGlslClamped().
    {"id": "U27", "name": "bicubic_catmull_rom",
     "owning_unit": ["src/VP-V/modules/motion/estimation/composed/WarpSampler"],
     "signatures": _c(r"\bCatmullRom\w*\s*\(", r"\bKeysWeights\s*\(", r"\bvec4\s+rw_cubic\s*\("),
     "allow": _c(r"\bVpComposed::\w+", r"\bScalerKernels::CatmullRomTapWeights\b", r"WarpSampler\.h")},
    # FS-7 (SID fix M4, review M5): U28 core/Radix2Fft.h is the ONE iterative radix-2 FFT of the CPU analysis code (Plan, Forward,
    # InverseScaled, WindowedSegmentSpectrum, AccumulatePower). A private bit-reversal table or twiddle builder is a copy.
    {"id": "U28", "name": "radix2_fft",
     "owning_unit": ["src/VP-V/core/Radix2Fft"],
     "signatures": _c(r"\bBitRev\w*\s*\(", r"\bBitReverse\w*\s*\(", r"\b(?:Fft|FFT)\w*\s*\(", r"\bTwiddle\w*\s*\(",
                    r"\bBuild\w*(?:BitRev|Twiddle)\w*\s*\("),
     "allow": _c(r"\bRadix2Fft::\w+", r"core/Radix2Fft\.h")},
]

DECLARATION_PATHS = _c(
    r"/core/[^/]*Catalog[^/]*$", r"/core/Products\.h$", r"FallbackCatalog",
    r"MANIFEST", r"/config/", r"/diagnostics?/", r"Diagnostics?[^/]*$",
    r"Settings?[^/]*Catalog",
    r"/products/[^/]*Contracts\.h$")   # refs/126 s3: product contract lists are declarations
OUTPUT_DOMAIN_PATHS = _c(r"^src/VP-V/modules/drive/led_", r"^src/VP-V/modules/output/")
# A line of switch case LABELS only (`case kP11RegionBlockStats: case kCodingEvidence:`) names catalog ids to branch on; it computes
# nothing, so it is a declaration (PREC2-S3A audit MUST 5). A label line with a statement after it is scanned as code.
CASE_LABEL_LINE = re.compile(r"^\s*(case\s+[A-Za-z_][\w:]*\s*:\s*)+(//.*)?$")
# P3-GATES-2 R2: a string-table row (only string literals, commas, braces; opens with `{`) names things, it computes nothing.
STRING_TABLE_ROW = re.compile(r'^\s*\{\s*"[^"]*"\s*(,\s*"[^"]*"\s*)*(\}\s*)?,?\s*(//.*)?$')
# P3-GATES-2 R3: a hub X-macro registration row (module id + register fn) is a declaration.
REGISTRATION_ROW = re.compile(r'^\s*X\(\s*"[\w.]+"\s*,\s*[\w:]+\s*\)\s*\\?\s*$')
# P3-GATES-2 R4: a line of only `ident.field` items separated by commas (optional closing `}` / `})`) computes nothing.
FIELD_NAME_LIST = re.compile(r"^\s*\w+\.\w+\s*(,\s*\w+\.\w+\s*)*,?\s*(\}\s*\)?\s*;?\s*)?(//.*)?$")
# P3-GATES-2 R14 B1 / L1: U7's plural `sceneCuts` is a count/line/label unless the line computes (compares, counts, stores, assigns, or branches on it).
U7_PLURAL = re.compile(r"scene[_ ]?cuts\b", re.IGNORECASE)
U7_TEMPLATE_ARGS = re.compile(r"\w<[\w:,\s*&]*>")
U7_COMPUTES = re.compile(r"[<>]=?|[!=]=|\+\+|--|[-+*/|&]=|\]\s*=|push_back\(|emplace_back\(|insert\(")
U7_PLURAL_ASSIGN = re.compile(r"scene_?cuts\b\s*=(?!=)\s*(?:(?!(?:[LuU]|u8)?\")\S)", re.IGNORECASE)
U7_PLURAL_BRANCH = re.compile(
    r"(?:\b(?:if|while)\s*\(|\|\||&&)\s*\(*\s*!?\s*(?:[\w.>-]*(?:\.|->))?\w*scene_?cuts\b\s*\)*(?:\)|&&|\|\|)"
    r"|\b(?:[\w.>-]*(?:\.|->))?\w*scene_?cuts\b\s*\?",
    re.IGNORECASE,
)
STRING_LITERAL = re.compile(r'"((?:[^"\\]|\\.)*)"')
# P3-GATES-2 R14 L2: control keywords, boolean connectives, or spaced comparisons in a string-table literal carry code.
ROW_CODE_EXPR = re.compile(r"\b(?:if|for|while|switch)\s*\(|\belse\s*(?:\{|if\b)|&&|\|\||\s[<>]\s")
ROLES = ("declaration", "consumer", "output_domain", "bill",
         "known_false_positive", "duplicate")

KNOWN_DUPLICATES = [
    "half/quarter luma built 6-8 times",
    "full-resolution band split implemented 7 times (grain_split, TD fallback "
    "split, CfL x3 planes, DetailPulse, TextureRestore, VpDebander, "
    "interpolator grain bands)",
    "grain/noise estimated in 7 places",
    "cut/fade decided in about 10 places",
    "block statistics 8",
    "histogram/APL/peak 6",
    "global motion 3",
    "source quality read straight from the snapshot (P14 SourceQualityView is the one read API; LVR call sites move with P11)",
]


def _iter_files(root):
    for sr in SCAN_ROOTS:
        base = os.path.join(root, *sr.split("/"))
        for dp, dns, fns in os.walk(base):
            dns[:] = [d for d in dns if d not in SKIP_DIRS]
            for fn in fns:
                if fn.lower().endswith(EXTS):
                    yield os.path.join(dp, fn)


def _inside(rel, unit):
    # An owner may be a folder ("src/VP-V/core/x/"), a file, or an extensionless unit stem ("src/VP-V/core/OnePole"), which
    # owns its header/source ("OnePole.h"): without that its own lines counted as outside hits (NDU 11-14).
    return (rel == unit or rel.startswith(unit.rstrip("/") + "/")
            or (not unit.endswith("/") and rel in [unit + e for e in (".h", ".hpp", ".inl", ".cpp")]))


def _comment_flags(lines):
    """Per line: True when the line is comment-only. A leading '*' counts only inside a /* ... */ block."""
    flags, in_block = [], False
    for line in lines:
        t = line.strip()
        if in_block:
            flags.append(True)
            if "*/" in t:
                in_block = False
        elif t.startswith("//"):
            flags.append(True)
        elif t.startswith("/*"):
            flags.append(True)
            in_block = "*/" not in t
        else:
            flags.append(False)
    return flags


def _is_bill(rel):
    if not rel.startswith("src/VideoProcessor-Lib/"):
        return False
    name = rel.rsplit("/", 1)[-1]
    return "/VP-V/" not in rel and not name.lower().startswith("vp")


def load_baseline(root, path=None):
    p = path or os.path.join(root, *BASELINE_REL.split("/"))
    try:
        with open(p, "r", encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return {"schema": 1, "units": {}}


def _kfp_reason(kfps, rel, text):
    """Return (kind, reason) when a baseline known_false_positive entry covers the hit."""
    for e in kfps:
        f = e.get("file", "")
        if not (rel == f or (f.endswith("/") and rel.startswith(f))):
            continue
        pat = e.get("pattern", "")
        if pat and not re.search(pat, text):
            continue
        return e.get("kind", "false_positive"), e.get("reason", "")
    return None, None


def _strip_allowed(entry, text):
    """(text with every allow-listed accessor removed, whether any was removed)."""
    out, hit = text, False
    for a in entry["allow"]:
        out, n = a.subn(" ", out)
        hit = hit or n > 0
    return out, hit


def _code_part(text):
    """P3-GATES-2 R1: the text before a `//` that lies outside a double-quoted string (even number of unescaped quotes)."""
    in_str, i = False, 0
    while i < len(text):
        c = text[i]
        if in_str and c == "\\":
            i += 2
            continue
        # P3-GATES-2 R14 L1: a character literal ('"', '\'', '\\') must not flip the string state.
        if not in_str and c == "'":
            k = text.find("'", i + 3, i + 8) if text[i + 1:i + 2] == "\\" else (i + 2 if text[i + 2:i + 3] == "'" else -1)
            if k > 0:
                i = k + 1
                continue
        if c == '"':
            in_str = not in_str
        elif not in_str and text.startswith("//", i):
            return text[:i]
        i += 1
    return text


def _row_has_code(text):
    """P3-GATES-2 R14 B2 / L2: a string-table row whose literal holds `;`, a lone `=`, or control/comparison code is not a name."""
    return any(";" in m or "=" in m.replace("==", "") or ROW_CODE_EXPR.search(m) for m in STRING_LITERAL.findall(text))


def _u7_plural_label(entry, code):
    """P3-GATES-2 R14 B1 / L1: every U7 match in `code` is the plural scene-cuts AND the line does not compute."""
    if entry["id"] != "U7":
        return False
    rest = U7_PLURAL.sub(" ", code)
    if any(sg.search(rest) for sg in entry["signatures"]):
        return False
    cleaned = U7_TEMPLATE_ARGS.sub(" ", code)
    return not (U7_COMPUTES.search(cleaned) or U7_PLURAL_ASSIGN.search(cleaned) or U7_PLURAL_BRANCH.search(cleaned))


def classify(entry, rel, text, kfps, comment=False):
    if _is_bill(rel):
        return "bill", ""
    if comment or any(p.search(rel) for p in DECLARATION_PATHS) or CASE_LABEL_LINE.match(text):
        return "declaration", ""
    if (STRING_TABLE_ROW.match(text) and not _row_has_code(text)) or REGISTRATION_ROW.match(text) or FIELD_NAME_LIST.match(text):
        return "declaration", ""
    stripped, used = _strip_allowed(entry, text)
    # P3-GATES-2 R1: the duplicate decision reads the code part; a signature only in a trailing comment is a declaration.
    code = _code_part(stripped)
    # A line that holds an accessor AND a private signature is still a duplicate.
    if not any(sg.search(code) for sg in entry["signatures"]):
        return ("consumer", "") if used else ("declaration", "")
    if _u7_plural_label(entry, code):
        return "declaration", ""
    if any(p.search(rel) for p in OUTPUT_DOMAIN_PATHS):
        return "output_domain", ""
    kind, reason = _kfp_reason(kfps, rel, text)
    if kind == "residual":
        return "duplicate", reason
    if kind is not None:
        return "known_false_positive", reason
    return "duplicate", ""


def scan(root, registry=None, baseline=None):
    """Return {computations:[...], total_outside, total_by_role, total_duplicates}."""
    registry = REGISTRY if registry is None else registry
    baseline = load_baseline(root) if baseline is None else baseline
    units = baseline.get("units", {})
    out = []
    for e in registry:
        b = units.get(e["id"], {})
        owners = e["owning_unit"] if isinstance(e["owning_unit"], list) else [e["owning_unit"]]
        out.append({"id": e["id"], "name": e["name"], "owner": ", ".join(owners),
                    "hits": [], "inside_owner": 0,
                    "blocking": bool(b.get("blocking", False)),
                    "baseline": b.get("baseline_duplicates"),
                    "roles": {r: 0 for r in ROLES}, "duplicates": 0})
    for path in _iter_files(root):
        rel = os.path.relpath(path, root).replace(os.sep, "/")
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                lines = f.read().splitlines()
        except OSError:
            continue
        cflags = _comment_flags(lines)
        for i, line in enumerate(lines, 1):
            for entry, res in zip(registry, out):
                if not any(s.search(line) for s in entry["signatures"]):
                    continue
                owners = entry["owning_unit"] if isinstance(entry["owning_unit"], list) \
                    else [entry["owning_unit"]]
                excl = entry.get("owner_exclude", [])
                if any(_inside(rel, o) for o in owners) and not any(_inside(rel, x) for x in excl):
                    res["inside_owner"] += 1
                    continue
                kfps = units.get(entry["id"], {}).get("known_false_positive", [])
                role, reason = classify(entry, rel, line, kfps, cflags[i - 1])
                hit = {"file": rel, "line": i, "text": line.strip()[:200], "role": role}
                if reason:
                    hit["reason"] = reason
                res["hits"].append(hit)
                res["roles"][role] += 1
                if role == "duplicate":
                    res["duplicates"] += 1
    by_role = {r: sum(c["roles"][r] for c in out) for r in ROLES}
    return {"computations": out,
            "total_outside": sum(len(c["hits"]) for c in out),
            "total_by_role": by_role,
            "total_duplicates": by_role["duplicate"]}


def strict_violations(result):
    """Blocking units whose duplicate count exceeds the baseline (missing baseline = 0)."""
    bad = []
    for c in result["computations"]:
        if c["blocking"]:
            base = c["baseline"] if c["baseline"] is not None else 0
            if c["duplicates"] > base:
                bad.append((c["id"], c["duplicates"], base))
    return bad


def build_baseline(result, old):
    """The new baseline document, or raise ValueError when a blocking baseline would rise."""
    new = {k: v for k, v in old.items() if k != "units"}
    new.setdefault("schema", 1)
    new["units"] = {}
    old_units = old.get("units", {})
    for c in result["computations"]:
        o = old_units.get(c["id"], {})
        blocking = bool(o.get("blocking", False))
        prev = o.get("baseline_duplicates")
        if blocking and prev is None:
            prev = 0
        if blocking and c["duplicates"] > prev:
            raise ValueError("refusing to raise blocking baseline of %s: %d -> %d" % (
                c["id"], prev, c["duplicates"]))
        new["units"][c["id"]] = {
            "name": c["name"], "blocking": blocking,
            "baseline_duplicates": c["duplicates"],
            "known_false_positive": o.get("known_false_positive", [])}
    return new


def format_text(result, strict_bad=None):
    L = ["Shared-unit duplicate-computation check "
         "(report only unless --strict; default exits 0)"]
    for c in result["computations"]:
        files = {h["file"] for h in c["hits"]}
        roles = ", ".join("%s %d" % (r, n) for r, n in c["roles"].items() if n)
        L.append("")
        L.append("== %s %s: %d hits outside owner in %d files (%d inside owner; "
                 "owner: %s) blocking=%s baseline=%s duplicates=%d" % (
                     c["id"], c["name"], len(c["hits"]), len(files), c["inside_owner"],
                     c["owner"], c["blocking"], c["baseline"], c["duplicates"]))
        if roles:
            L.append("   roles: " + roles)
        for h in c["hits"]:
            if h["role"] in ("duplicate", "bill", "known_false_positive"):
                L.append("%s:%d  [%s] %s  (owner: %s)" % (
                    h["file"], h["line"], h["role"], c["name"], c["owner"]))
    L.append("")
    L.append("Total hits outside owning units: %d (by role: %s)" % (
        result["total_outside"],
        ", ".join("%s %d" % (r, n) for r, n in result["total_by_role"].items())))
    L.append("Total duplicates: %d" % result["total_duplicates"])
    if strict_bad is not None:
        L.append("STRICT: %s" % ("FAIL " + ", ".join(
            "%s %d > baseline %d" % b for b in strict_bad) if strict_bad else "pass"))
    L.append("")
    L.append("Known duplicates (doc 51 section 2):")
    L.extend("  - " + k for k in KNOWN_DUPLICATES)
    return "\n".join(L)


def main(argv=None):
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--write-baseline", action="store_true")
    ap.add_argument("--baseline", default=None)
    ap.add_argument("--root", default=os.path.dirname(here))
    try:
        args = ap.parse_args(argv)
    except SystemExit:
        return 2 if "--strict" in (argv if argv is not None else sys.argv[1:]) else 0
    try:
        root = os.path.abspath(args.root)
        bpath = args.baseline or os.path.join(root, *BASELINE_REL.split("/"))
        old = load_baseline(root, bpath)
        result = scan(root, baseline=old)
        bad = strict_violations(result) if args.strict else None
        if args.write_baseline:
            try:
                new = build_baseline(result, old)
            except ValueError as ex:
                print("check_shared_units: %s" % ex)
                return 1
            with open(bpath, "w", encoding="utf-8", newline="\n") as f:
                json.dump(new, f, indent=1)
                f.write("\n")
        if args.json:
            print(json.dumps(result, indent=1))
        else:
            print(format_text(result, bad))
        if args.strict and bad:
            return 1
    except Exception as ex:
        print("check_shared_units: error: %s" % ex)
        return 2 if args.strict else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
