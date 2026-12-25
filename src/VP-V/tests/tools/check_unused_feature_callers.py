#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""P0 Gate (Owner Test Rule 1): Player-rooted unused-feature caller gate.

Builds a lightweight transitive call graph rooted in real player entry points:
  - Bill's 4 host dirs + VP-V's DirectShow renderer filter
  - Non-test player entry roots (VpvHostAccess / VpvGuiHost / VpvConfigEditorAccess /
    LvrHostThunk.inl / VpvRenderer / CoreSegments / VideoProcessorApp)
Excludes all test dirs and non-player tool dirs (VideoProcessor-DvLoopback,
VideoProcessor-OutputProbe, VideoProcessor-StreamRecorder, VideoProcessor-FakeSpotread).

Because reachability is transitive from real player roots (BFS over parsed C++
function definitions), a dead-to-dead wrapper (e.g. MaybeAutoReport -> AllowAutomatic
or Adapter::LutDropped -> CalibrationLutDropped) CANNOT falsely pass as WIRED.

Allowlist policy (Claude Fix Answers 1, Q2b):
  - Every allowlisted symbol requires non-empty `symbol`, `f_number` (or "dead, prune"),
    `reason`, and `target_batch`.
  - Never invent `owner_decision` for lost connections (e.g. F20, F44).
  - Stale allowlist entries (symbols that ARE now reachable from the player) FAIL the check.
  - Pure stdlib, zero git CLI calls.

Usage:
  python -I -B check_unused_feature_callers.py --check [--root PATH] [--allowlist FILE] [--no-allowlist] [--unreachable-baseline FILE] [--no-unreachable-baseline] [--json]
  python -I -B check_unused_feature_callers.py --write-unreachable-baseline [--root PATH] [--unreachable-baseline FILE] [--base-commit SHA]
  python -I -B check_unused_feature_callers.py --selftest
"""
import argparse
import collections
import json
import os
import re
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_ROOT = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))
DEFAULT_ALLOWLIST = os.path.join(HERE, "caller-gate-allowlist.json")
DEFAULT_UNREACHABLE_BASELINE = os.path.join(HERE, "unreachable-baseline.json")

SRC_EXTS = (".h", ".hpp", ".cpp", ".inl", ".inc", ".c")

# Real player host roots (Bill's 4 host dirs + VP-V's DirectShow filter).
PLAYER_HOST_DIRS = (
    "src/VideoProcessor-Lib",
    "src/VideoProcessor-GUI",
    "src/VideoProcessor-Config",
    "src/VideoProcessor-VPRenderer",
    "src/VideoProcessor-VPRendererFilter",
)

# Directories strictly excluded from production reachability (tests, 3rdparty, non-player tools).
SKIP_DIR_PARTS = {
    "tests",
    "3rdparty",
    "x64",
    "VideoProcessor-Test",
    "VideoProcessor-ConfigTests",
    "VideoProcessor-BetaTests",
    "VideoProcessor-DvLoopback",
    "VideoProcessor-OutputProbe",
    "VideoProcessor-StreamRecorder",
    "VideoProcessor-FakeSpotread",
}

# VP-V files that act as player-dispatched entry seams (their functions are seeded ONLY
# when referenced by a host root OR when explicitly registered via host bridge / DLL export).
CONTROL_KEYWORDS = {
    "if", "else", "for", "while", "switch", "case", "default", "do", "try", "catch",
    "return", "sizeof", "alignof", "decltype", "static_assert", "noexcept", "throw",
    "new", "delete", "operator", "namespace", "class", "struct", "union", "enum",
    "using", "typedef", "template", "typename", "constexpr", "consteval", "constinit",
    "inline", "virtual", "override", "final", "static", "const", "volatile", "mutable",
    "extern", "explicit", "friend", "public", "private", "protected", "true", "false",
    "nullptr", "this", "void", "bool", "char", "wchar_t", "short", "int", "long",
    "float", "double", "signed", "unsigned", "auto", "size_t", "uint8_t", "uint16_t",
    "uint32_t", "uint64_t", "int8_t", "int16_t", "int32_t", "int64_t", "std", "string",
    "vector", "map", "unordered_map", "set", "shared_ptr", "unique_ptr", "optional",
    "array", "pair", "tuple", "function", "mutex", "lock_guard", "unique_lock", "atomic",
    "move", "forward", "make_shared", "make_unique", "static_cast", "dynamic_cast",
    "reinterpret_cast", "const_cast", "min", "max", "clamp", "abs", "empty", "size",
    "data", "c_str", "begin", "end", "push_back", "emplace_back", "clear", "find",
    "insert", "erase", "reserve", "resize", "front", "back", "get", "reset", "release",
    "load", "store", "exchange", "value", "value_or", "has_value", "swap", "length",
    "substr", "append", "compare", "count", "contains", "at", "first", "second",
    "is_open", "close", "read", "write", "flush", "str", "n", "k", "x", "y", "w", "h",
}

IDENT_RE = re.compile(r"\b([A-Za-z_]\w*)\b")
QUAL_IDENT_RE = re.compile(r"\b([A-Za-z_]\w*)::([A-Za-z_]\w*)\b")
CLASS_HEADER_RE = re.compile(r"\b(?:class|struct)\s+(?:alignas\s*\([^)]*\)\s+)?([A-Za-z_]\w*)\b")

# Tracked user-facing & T2 §3.2 unwired feature entry points.
# Each entry:
#   symbol: unique display ID (used in reports and allowlist)
#   name: C++ function name to check reachability for
#   def_files: tuple of repo-relative path suffixes where this function is defined
#   owner: optional class/struct/namespace name to prevent unrelated name collisions
TRACKED_ENTRY_POINTS = [
    # --- LED look-ahead (F20 / R1 L1) ---
    {"symbol": "LookaheadObserver::BeginWalk", "name": "BeginWalk", "def_files": ("LedLookahead.h", "LedLookahead.cpp"), "owner": "LookaheadObserver"},
    {"symbol": "LookaheadObserver::ObserveFrame", "name": "ObserveFrame", "def_files": ("LedLookahead.h", "LedLookahead.cpp"), "owner": "LookaheadObserver"},
    {"symbol": "LookaheadObserver::WantsFrame", "name": "WantsFrame", "def_files": ("LedLookahead.h", "LedLookahead.cpp"), "owner": "LookaheadObserver"},
    {"symbol": "SetLookaheadDepth", "name": "SetLookaheadDepth", "def_files": ("LedDriveModule.h", "LedDriveModule.cpp", "LedLookahead.h", "LedLookahead.cpp")},
    {"symbol": "SubmitPrediction", "name": "SubmitPrediction", "def_files": ("LedDriveModule.h", "LedDriveModule.cpp", "LedLookahead.h", "LedLookahead.cpp")},
    {"symbol": "PredictionFor", "name": "PredictionFor", "def_files": ("LedDriveModule.h", "LedDriveModule.cpp")},
    {"symbol": "ResetLookahead", "name": "ResetLookahead", "def_files": ("LedDriveModule.h", "LedDriveModule.cpp", "LedLookahead.h")},
    {"symbol": "WantedLookaheadFrames", "name": "WantedLookaheadFrames", "def_files": ("DynamicDriveFrame.h", "DynamicDriveHost.h", "DynamicDriveHost.cpp", "LedDriveConfig.h", "LedDriveModule.h", "LedDriveModule.cpp")},
    {"symbol": "ReadP11Blocks", "name": "ReadP11Blocks", "def_files": ("LedDriveModule.h", "LedDriveModule.cpp", "LedLookahead.h", "LedLookahead.cpp")},
    {"symbol": "MeasureRawFrame", "name": "MeasureRawFrame", "def_files": ("LedLookahead.h", "LedLookahead.cpp")},
    {"symbol": "MeasureFromP11Blocks", "name": "MeasureFromP11Blocks", "def_files": ("LedLookahead.h", "LedLookahead.cpp")},
    {"symbol": "FullCoveragePeak", "name": "FullCoveragePeak", "def_files": ("LedLookahead.h", "LedLookahead.cpp")},
    {"symbol": "SelectWalk", "name": "SelectWalk", "def_files": ("QueueLookaheadWalk.h",)},
    {"symbol": "SelectLookaheadWalk", "name": "SelectLookaheadWalk", "def_files": ("VpQueueRules.h",)},

    # --- Content & shot intent observers ---
    {"symbol": "ContentIntentObserver::ObserveFrame", "name": "ObserveFrame", "def_files": ("ContentIntentObserver.h",), "owner": "ContentIntentObserver"},
    {"symbol": "ContentIntentObserver::BeginWalk", "name": "BeginWalk", "def_files": ("ContentIntentObserver.h",), "owner": "ContentIntentObserver"},
    {"symbol": "ContentIntentObserver::SetFrameContext", "name": "SetFrameContext", "def_files": ("ContentIntentObserver.h",), "owner": "ContentIntentObserver"},
    {"symbol": "ContentIntentObserver::WantsFrame", "name": "WantsFrame", "def_files": ("ContentIntentObserver.h",), "owner": "ContentIntentObserver"},
    {"symbol": "IntentInterpreterObserver::ObserveFrame", "name": "ObserveFrame", "def_files": ("IntentInterpreterObserver.h",), "owner": "IntentInterpreterObserver"},
    {"symbol": "IntentInterpreterObserver::BeginWalk", "name": "BeginWalk", "def_files": ("IntentInterpreterObserver.h",), "owner": "IntentInterpreterObserver"},
    {"symbol": "IntentInterpreterObserver::SetFrameContext", "name": "SetFrameContext", "def_files": ("IntentInterpreterObserver.h",), "owner": "IntentInterpreterObserver"},
    {"symbol": "IntentInterpreterObserver::WantsFrame", "name": "WantsFrame", "def_files": ("IntentInterpreterObserver.h",), "owner": "IntentInterpreterObserver"},

    # --- VP-V status rows / Ctrl+I (F3 / R1 L4) ---
    {"symbol": "FillDialogCtrlIRows", "name": "FillDialogCtrlIRows", "def_files": ("VpvGuiController.h", "VpvKeyOverrides.cpp")},
    {"symbol": "FillCtrlIRows", "name": "FillCtrlIRows", "def_files": ("VpStatusAdapter.h", "VpvKeyOverrides.cpp")},
    {"symbol": "BuildCtrlIRows", "name": "BuildCtrlIRows", "def_files": ("StatusText.h", "StatusExtension.cpp")},
    {"symbol": "StatusExtension::CtrlIRows", "name": "CtrlIRows", "def_files": ("StatusExtension.h", "StatusExtension.cpp"), "owner": "StatusExtension"},
    {"symbol": "PopulateQueueTargetStats", "name": "PopulateQueueTargetStats", "def_files": ("VpvGuiController.h", "VpvQueuePolicyBridge.cpp")},
    {"symbol": "AmbientLine", "name": "AmbientLine", "def_files": ("StatusText.h", "VpStatusAdapter.h", "VpvAmbientIntent.cpp")},
    {"symbol": "AmbientOverlayLine", "name": "AmbientOverlayLine", "def_files": ("VpStatusAdapter.h", "VpvAmbientIntent.cpp", "VpvGuiController.h", "VpvKeyOverrides.cpp")},
    {"symbol": "DialogExtension::StatsRows", "name": "StatsRows", "def_files": ("DialogExtension.h",), "owner": "DialogExtension"},
    {"symbol": "RendererExtension::WithStatusLines", "name": "WithStatusLines", "def_files": ("RendererExtension.h",), "owner": "RendererExtension"},

    # --- Retry & automatic problem report (F5 / F110) ---
    {"symbol": "HandleRendererFailureFullscreen", "name": "HandleRendererFailureFullscreen", "def_files": ("VpvGuiController.h", "VpvShutdownAndRetry.cpp")},
    {"symbol": "DialogExtension::OnRendererFailure", "name": "OnRendererFailure", "def_files": ("DialogExtension.h",), "owner": "DialogExtension"},
    {"symbol": "MaybeAutoReport", "name": "MaybeAutoReport", "def_files": ("VpvGuiController.h", "VpvStateReport.cpp", "DiagnosticsReportRun.h")},
    {"symbol": "AllowAutomatic", "name": "AllowAutomatic", "def_files": ("DiagnosticsReportRun.h", "VpvStateReport.cpp")},

    # --- Frame history & capture telemetry in problem report (F61 / R1 L9) ---
    {"symbol": "RecordPresented", "name": "RecordPresented", "def_files": ("DiagnosticsAdapter.h",)},
    {"symbol": "RecordRendererFrame", "name": "RecordRendererFrame", "def_files": ("DiagnosticsAdapter.h",)},
    {"symbol": "RecordCadenceRepeat", "name": "RecordCadenceRepeat", "def_files": ("DiagnosticsAdapter.h",)},
    {"symbol": "RecordCaptureRejectedFrame", "name": "RecordCaptureRejectedFrame", "def_files": ("VpvCaptureTelemetry.cpp",)},
    {"symbol": "RecordCaptureEvent", "name": "RecordCaptureEvent", "def_files": ("VpvCaptureTelemetry.cpp",)},
    {"symbol": "RecordDecisionEvent", "name": "RecordDecisionEvent", "def_files": ("VpvCaptureTelemetry.cpp",)},

    # --- Spare-time motion estimate (F44) ---
    {"symbol": "SetQueueWindowBoard", "name": "SetQueueWindowBoard", "def_files": ("VectorEngine.h", "VectorEngine.cpp")},
    {"symbol": "NoteAheadField", "name": "NoteAheadField", "def_files": ("VectorEngine.h", "VectorEngine.cpp")},

    # --- Fast objects in picture steps ---
    {"symbol": "SampleObjectWarp", "name": "SampleObjectWarp", "def_files": ("FastObjectOverlay.h", "FastObjectTrajectory.cpp")},
    {"symbol": "SampleObjectVector", "name": "SampleObjectVector", "def_files": ("FastObjectOverlay.h",)},
    {"symbol": "BuildTinyMoverRois", "name": "BuildTinyMoverRois", "def_files": ("FastObjectOverlay.h",)},
    {"symbol": "MicroRoiDeblurHint", "name": "MicroRoiDeblurHint", "def_files": ("FastObjectOverlay.h",)},
    {"symbol": "TdSweptMaskSrvForFrame", "name": "TdSweptMaskSrvForFrame", "def_files": ("FastObjectHostConnection.h", "FastObjectHostConnection.cpp")},

    # --- Skeleton / regulator ---
    {"symbol": "NoteRenderOnlyMs", "name": "NoteRenderOnlyMs", "def_files": ("SkeletonModule.h", "SkeletonModuleAccessors.cpp", "SkeletonModulePhases.cpp")},
    {"symbol": "SetRegulatorGate", "name": "SetRegulatorGate", "def_files": ("SkeletonModule.h", "SkeletonModuleAccessors.cpp")},

    # --- Calibration LUT dropped notice (F164 / R1 L12) ---
    {"symbol": "LutDropped", "name": "LutDropped", "def_files": ("CalibrationLutHost.h", "CalibrationLutHost.cpp")},
    {"symbol": "CalibrationLutDropped", "name": "CalibrationLutDropped", "def_files": ("FallbackCatalog.h", "FallbackCatalog.cpp", "CalibrationLutHost.cpp")},

    # --- Config & misc T2 §3.2 ---
    {"symbol": "SplitMixedConfigText", "name": "SplitMixedConfigText", "def_files": ("VpvSidecarConfig.h", "VpvSidecarConfig.cpp")},
    {"symbol": "SetSourceIdSafetyRules", "name": "SetSourceIdSafetyRules", "def_files": ("SourceResolutionMonitor.h", "SourceResolutionMonitor.cpp")},
    {"symbol": "SubmitLongPairPlanes", "name": "SubmitLongPairPlanes", "def_files": ("LongPairService.h", "VectorEngine.h", "VectorEngine.cpp")},
    {"symbol": "DejudderCameraState::RunStages", "name": "RunStages", "def_files": ("DejudderCameraBindings.h", "DejudderCameraBindings.cpp"), "owner": "DejudderCameraState"},
    {"symbol": "ResolveUnsavedEdits", "name": "ResolveUnsavedEdits", "def_files": ("VpvConfigEditorAccess.h", "VpvEditorLifecycle.cpp")},
    {"symbol": "ApplyExtraCommandLineOption", "name": "ApplyExtraCommandLineOption", "def_files": ("VpvAppBootstrap.cpp",)},
    {"symbol": "BuildCommandLineHelp", "name": "BuildCommandLineHelp", "def_files": ("VpvAppBootstrap.cpp",)},
    {"symbol": "ApplyStartupActivePictureLookahead", "name": "ApplyStartupActivePictureLookahead", "def_files": ("VpvAmbientIntent.cpp", "VpvGuiController.h")},
    {"symbol": "LogLldvDecisionAndRecordNote", "name": "LogLldvDecisionAndRecordNote", "def_files": ("VpvGuiController.h", "VpvHdrInference.cpp")},

    # --- Pruning list Group B9-B14 (AUDIT-BATCH-1-PROD S6) ---
    {"symbol": "WaitForShutdownWorkers", "name": "WaitForShutdownWorkers", "def_files": ("VpvShutdownAndRetry.cpp", "VpvGuiController.h")},
    {"symbol": "ShutdownAttachedPlugins", "name": "ShutdownAttachedPlugins", "def_files": ("VpvPluginGuard.cpp", "VpvPluginGuard.h")},
    {"symbol": "MigrateRefreshKeys", "name": "MigrateRefreshKeys", "def_files": ("Migrations.cpp", "VpvConfigEditorAccess.h"), "owner": "VpvConfigEditorAccess"},
    {"symbol": "AddLiveToggle", "name": "AddLiveToggle", "def_files": ("VpvProfileLiveToggle.cpp", "VpvConfigEditorAccess.h"), "owner": "VpvConfigEditorAccess"},
    {"symbol": "ResolveTargetShaderKeyWithSource", "name": "ResolveTargetShaderKeyWithSource", "def_files": ("TargetShaderPolicy.cpp", "TargetShaderPolicy.h")},
    {"symbol": "OutputStampEnabled", "name": "OutputStampEnabled", "def_files": ("FrameStampShader.h",)},
    {"symbol": "BuildShaderText", "name": "BuildShaderText", "def_files": ("FrameStampShader.h",)},
    {"symbol": "AbandonGpuResources", "name": "AbandonGpuResources", "def_files": ("FastObjectHostConnection.cpp", "FastObjectHostConnection.h"), "owner": "FastObjectHostConnection"},
]


def strip_comments_and_strings(text):
    """Replace C++ comments and string/char literals with spaces, preserving newlines."""
    out = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            out.append("  ")
            i += 2
            while i < n and text[i] != "\n":
                out.append(" ")
                i += 1
        elif ch == "/" and nxt == "*":
            out.append("  ")
            i += 2
            while i < n and not (text[i] == "*" and i + 1 < n and text[i + 1] == "/"):
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
            if i < n:
                out.append("  ")
                i += 2
        elif ch == "R" and nxt == '"':
            j = i + 2
            while j < n and text[j] not in "(\n":
                j += 1
            if j < n and text[j] == "(":
                delim = text[i + 2:j]
                end_tok = ")" + delim + '"'
                out.extend(" " * (j + 1 - i))
                i = j + 1
                end_idx = text.find(end_tok, i)
                end_idx = n if end_idx == -1 else end_idx + len(end_tok)
                for k in range(i, end_idx):
                    out.append("\n" if text[k] == "\n" else " ")
                i = end_idx
            else:
                out.append(ch)
                i += 1
        elif ch == '"':
            out.append(" ")
            i += 1
            while i < n:
                c = text[i]
                if c == "\\" and i + 1 < n:
                    out.append(" ")
                    out.append("\n" if text[i + 1] == "\n" else " ")
                    i += 2
                elif c == '"':
                    out.append(" ")
                    i += 1
                    break
                else:
                    out.append("\n" if c == "\n" else " ")
                    i += 1
        elif ch == "'":
            out.append(" ")
            i += 1
            while i < n:
                c = text[i]
                if c == "\\" and i + 1 < n:
                    out.append(" ")
                    out.append("\n" if text[i + 1] == "\n" else " ")
                    i += 2
                elif c == "'":
                    out.append(" ")
                    i += 1
                    break
                else:
                    out.append("\n" if c == "\n" else " ")
                    i += 1
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def _is_player_host_file(rel):
    return any(rel.startswith(prefix + "/") for prefix in PLAYER_HOST_DIRS)


def iter_production_files(root):
    src_root = os.path.join(root, "src")
    if not os.path.isdir(src_root):
        return
    for dp, dn, fn in os.walk(src_root):
        dn[:] = sorted(d for d in dn if d not in SKIP_DIR_PARTS)
        for fname in sorted(fn):
            if not fname.endswith(SRC_EXTS):
                continue
            if fname.endswith(("Tests.cpp", "Test.cpp")):
                continue
            full = os.path.join(dp, fname)
            rel = os.path.relpath(full, root).replace(os.sep, "/")
            yield rel, fname, full


def _find_matching(code, start_idx, open_ch, close_ch):
    depth = 0
    i = start_idx
    n = len(code)
    while i < n:
        c = code[i]
        if c == open_ch:
            depth += 1
        elif c == close_ch:
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def _extract_tokens(text):
    return {t for t in IDENT_RE.findall(text) if t not in CONTROL_KEYWORDS and len(t) >= 3}


def _extract_qual_calls(text):
    return set(QUAL_IDENT_RE.findall(text))


def _parse_cpp_functions(rel, code):
    """Lightweight brace-balanced C++ function definition extractor.

    Returns list of dicts:
      {"file": rel, "name": bare_name, "qual": qualifier_or_empty,
       "enclosing": class_or_struct_stack, "tokens": set_of_idents,
       "qual_calls": set_of_(qual, name)}
    Skips preprocessor lines and namespaces/classes as function defs while
    preserving enclosing class/struct names for header-inline methods.
    """
    funcs = []
    n = len(code)
    # Track brace stack: entries are ("class", name) | ("ns", name) | ("other", "")
    stack = []
    i = 0

    def current_class():
        for kind, nm in reversed(stack):
            if kind == "class" and nm:
                return nm
        return ""

    # Quick regex to match a function header ending right at '{' (possibly after const/noexcept/override/: init-list)
    def _parse_header(hdr_text):
        # Remove preprocessor directives lines
        lines = [ln for ln in hdr_text.splitlines() if not ln.lstrip().startswith("#")]
        hdr = " ".join(lines).strip()
        if not hdr:
            return None
        # Strip trailing attributes/qualifiers/initializer list AFTER last top-level ')'
        # Walk backwards from end to check if this is a class/struct/enum/namespace opener.
        m_cls = re.search(r"\b(class|struct|union|namespace)\b", hdr)
        if m_cls:
            # Make sure it's not `struct Foo f(...)` or a return type `struct Foo bar(...)`
            before_brace = hdr[m_cls.end():]
            if "(" not in before_brace:
                if m_cls.group(1) == "namespace":
                    mn = re.match(r"\s*([A-Za-z_]\w*)", before_brace)
                    return ("ns", mn.group(1) if mn else "", "")
                # class / struct / union
                mn = re.search(r"(?:alignas\s*\([^)]*\)\s*)?([A-Za-z_]\w*)", before_brace)
                return ("class", mn.group(1) if mn else "", "")
        if re.search(r"\benum\b", hdr) and "(" not in hdr:
            return ("other", "", "")
        if re.search(r"=\s*\{?\s*$", hdr) or hdr.endswith("="):
            return ("other", "", "")
        if re.match(r"^(?:extern|template)\b", hdr) and "(" not in hdr:
            return ("other", "", "")
        # Find the parameter list '(' that belongs to a function name (handle constructor `: m(a)`).
        # Scan left-to-right at paren depth 0 for `name(` where `name` is not a control keyword
        # and stop before a standalone `:` (constructor member-initializer list).
        candidates = []
        pd = 0
        ad = 0
        j = 0
        lh = len(hdr)
        while j < lh:
            c = hdr[j]
            if c == "<":
                ad += 1
            elif c == ">" and ad > 0:
                ad -= 1
            elif c == "(":
                if pd == 0 and ad == 0:
                    # Capture identifier immediately before '('
                    k = j - 1
                    while k >= 0 and hdr[k].isspace():
                        k -= 1
                    end_id = k + 1
                    while k >= 0 and (hdr[k].isalnum() or hdr[k] in "_:~"):
                        k -= 1
                    raw_id = hdr[k + 1:end_id]
                    if raw_id:
                        parts = raw_id.split("::")
                        bare = parts[-1]
                        if bare and not bare.startswith("~") and bare not in CONTROL_KEYWORDS and bare != "if" and bare != "for" and bare != "while" and bare != "switch" and bare != "catch":
                            qual = parts[-2] if len(parts) >= 2 else ""
                            # Skip `return func(` or `std::function<...>` or `operator`
                            if bare != "operator":
                                candidates.append((qual, bare, j))
                pd += 1
            elif c == ")":
                if pd > 0:
                    pd -= 1
            elif c == ":" and pd == 0 and ad == 0:
                # Single ':' (not '::') marks start of constructor member-initializer list
                nxt = hdr[j + 1] if j + 1 < lh else ""
                prv = hdr[j - 1] if j > 0 else ""
                if nxt != ":" and prv != ":":
                    break
            j += 1
        if not candidates:
            return None
        qual, bare, _ = candidates[-1]
        # Reject macros / control statements masquerading as definitions
        if bare in CONTROL_KEYWORDS:
            return None
        return ("func", qual, bare)

    seg_start = 0
    while i < n:
        ch = code[i]
        if ch == ";":
            i += 1
            seg_start = i
            continue
        if ch == "{":
            hdr = code[seg_start:i]
            parsed = _parse_header(hdr)
            if parsed and parsed[0] == "func":
                _, qual, bare = parsed
                close_i = _find_matching(code, i, "{", "}")
                if close_i == -1:
                    break
                # Include constructor initializer list (text after ':') in body tokens too.
                init_idx = -1
                pd = 0
                for k, c in enumerate(hdr):
                    if c == "(":
                        pd += 1
                    elif c == ")":
                        pd = max(0, pd - 1)
                    elif c == ":" and pd == 0:
                        prv = hdr[k - 1] if k > 0 else ""
                        nxt = hdr[k + 1] if k + 1 < len(hdr) else ""
                        if prv != ":" and nxt != ":":
                            init_idx = k
                init_part = hdr[init_idx:] if init_idx != -1 else ""
                body_text = init_part + "\n" + code[i + 1:close_i]
                encl = current_class()
                funcs.append({
                    "file": rel,
                    "name": bare,
                    "qual": qual or encl,
                    "enclosing": encl,
                    "tokens": _extract_tokens(body_text),
                    "qual_calls": _extract_qual_calls(body_text),
                })
                i = close_i + 1
                seg_start = i
                continue
            elif parsed and parsed[0] in ("class", "ns", "other"):
                stack.append((parsed[0], parsed[1]))
            else:
                stack.append(("other", ""))
            i += 1
            seg_start = i
            continue
        if ch == "}":
            if stack:
                stack.pop()
            i += 1
            seg_start = i
            continue
        i += 1
    return funcs


def build_reachability(root):
    """Build player-rooted transitive reachability across production C++ files.

    Returns dict:
      "reachable_names": set of reachable bare function names
      "reachable_funcs": list of reachable function dicts (incl. host roots)
      "all_funcs": list of all parsed VP-V function dicts
      "host_tokens": set of all tokens appearing directly in player host dirs
      "host_qual_calls": set of all (qual, name) appearing directly in player host dirs
    """
    host_tokens = set()
    host_qual_calls = set()
    all_funcs = []
    # Map bare name -> list of func indices in all_funcs
    funcs_by_name = collections.defaultdict(list)
    funcs_by_file_qual = collections.defaultdict(list)
    # File-scope tokens outside functions in VP-V (for static registrations like `RegisterCoreSegments`)
    vpv_global_tokens = set()

    for rel, fname, full in iter_production_files(root):
        with open(full, "r", encoding="utf-8", errors="replace") as fh:
            raw = fh.read()
        code = strip_comments_and_strings(raw)

        if _is_player_host_file(rel):
            host_tokens.update(_extract_tokens(code))
            host_qual_calls.update(_extract_qual_calls(code))
            # Parse host file functions? No need: everything in host dirs is already a live root!
            continue

        # VP-V production file: extract individual functions so dead-to-dead chains stay unreachable.
        parsed = _parse_cpp_functions(rel, code)
        for fn in parsed:
            idx = len(all_funcs)
            all_funcs.append(fn)
            funcs_by_name[fn["name"]].append(idx)
            if fn["qual"]:
                funcs_by_file_qual[(fn["qual"], fn["name"])].append(idx)

    # Seed BFS from player host roots.
    # For names appearing in host dirs, only seed VP-V functions matching that name (and qualifier if qualified).
    reachable_idx = set()
    queue = collections.deque()

    def _enqueue_idx(idx):
        if idx not in reachable_idx:
            reachable_idx.add(idx)
            queue.append(idx)

    # 1. Exact qualified calls from host dirs (`VpvHostAccess::OnEntrance`, `VpvGuiHost::OnInitDialog`, etc.)
    for q, nm in host_qual_calls:
        for idx in funcs_by_file_qual.get((q, nm), ()):
            _enqueue_idx(idx)
        # Also enqueue by bare name if the qualifier is a namespace/alias matching a free func in that file
        if q in ("Vpv", "VpvHostAccess", "VpvGuiHost", "VpvConfigEditorAccess", "VpvCalls", "CrashState"):
            for idx in funcs_by_name.get(nm, ()):
                _enqueue_idx(idx)

    # 2. Unqualified / virtual / member calls from host dirs (e.g. `ActiveShaders`, `OnVideoFrame`, `CreateRenderer`)
    #    ONLY for names longer than 3 chars and not generic collisions, OR exact matches in host_tokens.
    for tok in host_tokens:
        if tok in funcs_by_name:
            for idx in funcs_by_name[tok]:
                _enqueue_idx(idx)

    # 3. Transitive BFS over VP-V function bodies.
    #    Be careful: inside a reachable function body, a token `T` may invoke:
    #      - a qualified call `Q::T` -> enqueue matching `(Q, T)` functions
    #      - a bare call `T` -> enqueue matching `T` functions (ignoring self-recursion naturally via reachable_idx)
    while queue:
        cur = all_funcs[queue.popleft()]
        qual_names_seen = set()
        for q, nm in cur["qual_calls"]:
            qual_names_seen.add(nm)
            if (q, nm) in funcs_by_file_qual:
                for nxt in funcs_by_file_qual[(q, nm)]:
                    _enqueue_idx(nxt)
            elif nm in funcs_by_name:
                for nxt in funcs_by_name[nm]:
                    _enqueue_idx(nxt)
        for tok in cur["tokens"]:
            if tok in qual_names_seen:
                continue
            if tok in funcs_by_name:
                for nxt in funcs_by_name[tok]:
                    _enqueue_idx(nxt)

    reachable_funcs = [all_funcs[i] for i in sorted(reachable_idx)]
    # Synthetic root node representing all host files directly.
    host_root_node = {
        "file": "<player-host-dirs>",
        "name": "<host-root>",
        "qual": "",
        "enclosing": "",
        "tokens": host_tokens,
        "qual_calls": host_qual_calls,
    }
    reachable_funcs.append(host_root_node)

    return {
        "reachable_funcs": reachable_funcs,
        "reachable_idx": reachable_idx,
        "all_funcs": all_funcs,
        "host_tokens": host_tokens,
        "host_qual_calls": host_qual_calls,
    }


def _func_key(fn):
    qual = fn.get("qual") or ""
    if qual:
        return f"{fn['file']}::{qual}::{fn['name']}"
    return f"{fn['file']}::{fn['name']}"


def collect_unreachable_keys(reach):
    """Return sorted unique canonical keys for every unreachable parsed VP-V function."""
    ridx = reach["reachable_idx"]
    return sorted({_func_key(fn) for i, fn in enumerate(reach["all_funcs"]) if i not in ridx})


def load_unreachable_baseline(path):
    """Load and validate whole-set unreachable VP-V function baseline JSON."""
    if not path:
        return None, []
    if not os.path.isfile(path):
        return None, [f"ERROR: unreachable baseline not found: {path}"]
    try:
        with open(path, "r", encoding="utf-8") as fh:
            doc = json.load(fh)
    except (OSError, json.JSONDecodeError) as exc:
        return None, [f"ERROR: failed to read unreachable baseline {path}: {exc}"]
    if not isinstance(doc, dict) or doc.get("schema") != 1:
        return None, [f"ERROR: unreachable baseline schema must be 1: {path}"]
    items = doc.get("unreachable")
    if not isinstance(items, list) or not all(isinstance(x, str) and x.strip() for x in items):
        return None, [f"ERROR: unreachable baseline 'unreachable' must be a list of non-empty strings: {path}"]
    return set(items), []


def write_unreachable_baseline(root, out_path, base_commit="96ab32773"):
    """Compute and write the whole-set unreachable VP-V function baseline JSON."""
    reach = build_reachability(root)
    keys = collect_unreachable_keys(reach)
    doc = {
        "schema": 1,
        "base_commit": base_commit,
        "policy": (
            "Whole-set unreachable VP-V function baseline (AUDIT-BATCH-1-PROD S7 / "
            "AUDIT-BATCH-1-TESTS Item 9). Any NEW uncalled VP-V function added after "
            "this baseline FAILS --check. Entries may shrink as functions are wired or "
            "removed; regenerate only via --write-unreachable-baseline with review."
        ),
        "total_parsed_vpv_funcs": len(reach["all_funcs"]),
        "total_reachable_vpv_funcs": len(reach["reachable_idx"]),
        "count": len(keys),
        "unreachable": keys,
    }
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w", encoding="utf-8", newline="\n") as fh:
        json.dump(doc, fh, indent=2)
        fh.write("\n")
    return doc


def _is_entry_called_by_reachable(entry, reach):
    """Return list of reachable callers (file::func strings) invoking entry."""
    name = entry["name"]
    def_files = entry["def_files"]
    owner = entry.get("owner", "")
    callers = []

    for fn in reach["reachable_funcs"]:
        # Do not count a function calling itself (or recursive self-definition) as an external caller.
        is_def_file = any(fn["file"].endswith(suf) for suf in def_files)
        if is_def_file and fn["name"] == name:
            if not owner or fn["qual"] == owner or fn["enclosing"] == owner:
                continue

        # Check explicit qualified call first.
        hit_qual = any(nm == name and (not owner or q == owner) for q, nm in fn["qual_calls"])
        hit_bare = False
        if not hit_qual and name in fn["tokens"]:
            if not owner:
                hit_bare = True
            else:
                # Owner-scoped check: count only if caller is inside `owner`, mentions `owner`,
                # or is the host root with `owner` in scope.
                if fn["qual"] == owner or fn["enclosing"] == owner or owner in fn["tokens"]:
                    hit_bare = True

        if hit_qual or hit_bare:
            # Skip unowned host-root matches ONLY if it's purely a coincidence? No, host dir IS real player code!
            callers.append(f"{fn['file']}::{fn['name']}")

    return sorted(set(callers))


def load_allowlist(path):
    """Load and strictly validate caller-gate allowlist (Claude Q2b)."""
    if not path:
        return {}, []
    if not os.path.isfile(path):
        return {}, [f"ERROR: allowlist not found: {path}"]
    with open(path, "r", encoding="utf-8") as fh:
        doc = json.load(fh)
    entries = doc.get("entries", [])
    allowed = {}
    errors = []
    seen = set()
    for i, row in enumerate(entries):
        sym = str(row.get("symbol", "")).strip()
        fnum = str(row.get("f_number", "")).strip()
        reason = str(row.get("reason", "")).strip()
        batch = str(row.get("target_batch", "")).strip()
        if not (sym and fnum and reason and batch):
            errors.append(f"INCOMPLETE allowlist row {i} ({sym or '?'}): symbol, f_number, reason, and target_batch are required")
            continue
        if sym in seen:
            errors.append(f"DUPLICATE allowlist entry: {sym}")
            continue
        # Claude Q2b: never write owner_decision for lost connections (F20 / F44)
        if fnum in ("F20", "F44") and row.get("owner_decision"):
            errors.append(f"INVALID allowlist entry {sym}: lost connection {fnum} must NOT claim owner_decision")
            continue
        seen.add(sym)
        allowed[sym] = row
    return allowed, errors


def check_callers(root, tracked=None, allowlist=None, unreachable_baseline=None):
    tracked = tracked if tracked is not None else TRACKED_ENTRY_POINTS
    allowlist = allowlist or {}
    reach = build_reachability(root)

    unwired = []
    allowlisted = []
    wired = {}
    stale_allowlist = []

    tracked_syms = {e["symbol"] for e in tracked}
    for entry in sorted(tracked, key=lambda e: e["symbol"]):
        sym = entry["symbol"]
        callers = _is_entry_called_by_reachable(entry, reach)
        if callers:
            wired[sym] = callers[:5]
            if sym in allowlist:
                stale_allowlist.append(sym)
        elif sym in allowlist:
            allowlisted.append(sym)
        else:
            unwired.append(sym)

    for sym in sorted(allowlist):
        if sym not in tracked_syms:
            stale_allowlist.append(sym)

    current_unreachable = collect_unreachable_keys(reach)
    new_unreachable = []
    resolved_unreachable = []
    if unreachable_baseline is not None:
        current_set = set(current_unreachable)
        new_unreachable = sorted(current_set - unreachable_baseline)
        resolved_unreachable = sorted(unreachable_baseline - current_set)

    ok = (len(unwired) == 0) and (len(stale_allowlist) == 0) and (len(new_unreachable) == 0)
    return {
        "ok": ok,
        "unwired": unwired,
        "allowlisted": allowlisted,
        "stale_allowlist": sorted(set(stale_allowlist)),
        "new_unreachable": new_unreachable,
        "resolved_unreachable": resolved_unreachable,
        "unreachable_count": len(current_unreachable),
        "unreachable_baseline_checked": unreachable_baseline is not None,
        "wired": wired,
        "total_tracked": len(tracked),
        "total_parsed_vpv_funcs": len(reach["all_funcs"]),
        "total_reachable_vpv_funcs": len(reach["reachable_idx"]),
    }


def _write(root, rel, text):
    full = os.path.join(root, *rel.split("/"))
    os.makedirs(os.path.dirname(full), exist_ok=True)
    with open(full, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)


def run_selftest():
    """Rule 3 red-green self-test proving dead-to-dead, test-only, comments, non-player tools, and stale allowlist FAIL."""
    tmp = tempfile.mkdtemp(prefix="vpv_caller_gate_test_")
    try:
        tracked = [
            {"symbol": "AllowAutomatic", "name": "AllowAutomatic", "def_files": ("Report.h", "Report.cpp")},
            {"symbol": "ObserverA::ObserveFrame", "name": "ObserveFrame", "def_files": ("ObserverA.h",), "owner": "ObserverA"},
        ]
        _write(tmp, "src/VP-V/diag/Report.h", "bool AllowAutomatic();\n")
        _write(tmp, "src/VP-V/diag/Report.cpp",
               "bool AllowAutomatic() { return true; }\n"
               "void MaybeAutoReport() { if (AllowAutomatic()) {} }\n")
        _write(tmp, "src/VP-V/obs/ObserverA.h", "struct ObserverA { void ObserveFrame() {} };\n")
        _write(tmp, "src/VP-V/obs/ObserverB.h", "struct ObserverB { void ObserveFrame() {} };\n")
        _write(tmp, "src/VideoProcessor-Lib/Host.cpp",
               "void Run() { ObserverB b; b.ObserveFrame(); }\n")

        # 1. Dead-to-dead wrapper (MaybeAutoReport -> AllowAutomatic) + unrelated ObserverB::ObserveFrame -> BOTH RED
        res = check_callers(tmp, tracked)
        assert not res["ok"], res
        assert res["unwired"] == ["AllowAutomatic", "ObserverA::ObserveFrame"], res

        # 2. Test-only caller -> still RED
        _write(tmp, "src/VP-V/tests/ReportTests.cpp", "void T() { AllowAutomatic(); ObserverA a; a.ObserveFrame(); }\n")
        res = check_callers(tmp, tracked)
        assert not res["ok"] and res["unwired"] == ["AllowAutomatic", "ObserverA::ObserveFrame"], res

        # 3. Non-player tool dir caller (DvLoopback) -> still RED
        _write(tmp, "src/VideoProcessor-DvLoopback/Main.cpp", "int main() { AllowAutomatic(); return 0; }\n")
        res = check_callers(tmp, tracked)
        assert not res["ok"] and "AllowAutomatic" in res["unwired"], res

        # 4. Commented-out host caller -> still RED
        _write(tmp, "src/VideoProcessor-GUI/Dlg.cpp", "// MaybeAutoReport();\n")
        res = check_callers(tmp, tracked)
        assert not res["ok"] and "AllowAutomatic" in res["unwired"], res

        # 5. Valid allowlist covers both -> GREEN
        allow_path = os.path.join(tmp, "allow.json")
        with open(allow_path, "w", encoding="utf-8") as fh:
            json.dump({"entries": [
                {"symbol": "AllowAutomatic", "f_number": "F110", "reason": "Unwired", "target_batch": "Batch 2"},
                {"symbol": "ObserverA::ObserveFrame", "f_number": "F20", "reason": "Lost connection", "target_batch": "Batch 2"},
            ]}, fh)
        allowed, errs = load_allowlist(allow_path)
        assert not errs, errs
        res = check_callers(tmp, tracked, allowed)
        assert res["ok"] and len(res["allowlisted"]) == 2, res

        # 6. owner_decision on F20/F44 -> allowlist validation ERROR
        bad_allow = os.path.join(tmp, "bad_allow.json")
        with open(bad_allow, "w", encoding="utf-8") as fh:
            json.dump({"entries": [
                {"symbol": "ObserverA::ObserveFrame", "f_number": "F20", "reason": "Lost", "target_batch": "Batch 2", "owner_decision": "fake"},
            ]}, fh)
        _, errs = load_allowlist(bad_allow)
        assert errs, "owner_decision on F20 must fail"

        # 7. Real host calls MaybeAutoReport (transitive!) -> AllowAutomatic becomes WIRED; stale allowlist entry FAILS!
        _write(tmp, "src/VideoProcessor-GUI/Dlg.cpp", "void OnTick() { MaybeAutoReport(); }\n")
        res = check_callers(tmp, tracked, allowed)
        assert not res["ok"] and res["stale_allowlist"] == ["AllowAutomatic"], res

        # 8. Real host calls ObserverA::ObserveFrame and allowlist emptied -> GREEN
        _write(tmp, "src/VideoProcessor-GUI/Dlg.cpp", "void OnTick() { MaybeAutoReport(); ObserverA a; a.ObserveFrame(); }\n")
        res = check_callers(tmp, tracked, {})
        assert res["ok"] and not res["unwired"] and not res["stale_allowlist"], res

        # 9. Whole-set unreachable baseline: write baseline, verify GREEN on unchanged tree
        base_path = os.path.join(tmp, "unreachable-baseline.json")
        doc = write_unreachable_baseline(tmp, base_path, base_commit="selftest")
        assert doc["count"] == 0, doc
        baseline, errs = load_unreachable_baseline(base_path)
        assert not errs and baseline == set(), (errs, baseline)
        res = check_callers(tmp, tracked, {}, unreachable_baseline=baseline)
        assert res["ok"] and res["new_unreachable"] == [], res

        # 10. Brand-new UNTRACKED uncalled VP-V function -> MUST FAIL --check!
        _write(tmp, "src/VP-V/diag/NewFeature.cpp", "void BrandNewUncalledFeature() {}\n")
        res = check_callers(tmp, tracked, {}, unreachable_baseline=baseline)
        assert not res["ok"] and res["new_unreachable"] == ["src/VP-V/diag/NewFeature.cpp::BrandNewUncalledFeature"], res

        # 11. Wire the new function from a player root -> GREEN again (and baseline shrink allowed)
        _write(tmp, "src/VideoProcessor-GUI/Dlg.cpp",
               "void OnTick() { MaybeAutoReport(); ObserverA a; a.ObserveFrame(); BrandNewUncalledFeature(); }\n")
        res = check_callers(tmp, tracked, {}, unreachable_baseline={"src/VP-V/diag/NewFeature.cpp::BrandNewUncalledFeature"})
        assert res["ok"] and res["new_unreachable"] == [] and res["resolved_unreachable"] == ["src/VP-V/diag/NewFeature.cpp::BrandNewUncalledFeature"], res

        print("SELFTEST OK: 11/11 suites passed (dead-to-dead, owner collision, test-only, tool-dir, comment, allowlist, F20 policy, stale-entry red, transitive green, unreachable-baseline write/red/shrink)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main(argv=None):
    ap = argparse.ArgumentParser(description="Owner Test Rule 1: player-rooted unused-feature caller gate.")
    mode = ap.add_mutually_exclusive_group(required=False)
    mode.add_argument("--check", action="store_true", help="Check reachability from player roots (default).")
    mode.add_argument("--write-unreachable-baseline", action="store_true",
                      help="Generate whole-set unreachable VP-V function baseline JSON.")
    mode.add_argument("--selftest", action="store_true", help="Run built-in red-green self-test.")
    ap.add_argument("--root", default=DEFAULT_ROOT, help="Repository root path.")
    ap.add_argument("--allowlist", default=DEFAULT_ALLOWLIST, help="JSON allowlist path.")
    ap.add_argument("--no-allowlist", action="store_true", help="Ignore allowlist to report full raw unwired baseline.")
    ap.add_argument("--unreachable-baseline", default=DEFAULT_UNREACHABLE_BASELINE,
                    help="JSON whole-set unreachable VP-V function baseline path.")
    ap.add_argument("--no-unreachable-baseline", action="store_true",
                    help="Skip whole-set unreachable VP-V function baseline check.")
    ap.add_argument("--base-commit", default="96ab32773",
                    help="Commit label recorded when writing unreachable baseline JSON.")
    ap.add_argument("--json", action="store_true", help="Emit JSON output.")
    args = ap.parse_args(argv)

    if args.selftest:
        return run_selftest()

    if args.write_unreachable_baseline:
        doc = write_unreachable_baseline(
            os.path.abspath(args.root),
            os.path.abspath(args.unreachable_baseline),
            base_commit=args.base_commit,
        )
        print(f"unreachable baseline written: {doc['count']} unique unreachable VP-V funcs "
              f"(parsed {doc['total_parsed_vpv_funcs']}, reachable {doc['total_reachable_vpv_funcs']}) "
              f"-> {args.unreachable_baseline}")
        return 0

    if args.no_allowlist:
        allowed, errs = {}, []
    else:
        allowed, errs = load_allowlist(args.allowlist)
        if errs:
            for e in errs:
                print("  FAIL: " + e, file=sys.stderr)
            return 1

    if args.no_unreachable_baseline:
        baseline = None
    else:
        baseline, b_errs = load_unreachable_baseline(args.unreachable_baseline)
        if b_errs:
            for e in b_errs:
                print("  FAIL: " + e, file=sys.stderr)
            return 1

    res = check_callers(os.path.abspath(args.root), allowlist=allowed, unreachable_baseline=baseline)
    if args.json:
        print(json.dumps(res, indent=2))
    else:
        for sym in res["unwired"]:
            print(f"  FAIL (no player-rooted caller): {sym}")
        for sym in res["stale_allowlist"]:
            print(f"  FAIL (stale allowlist entry - now wired or unknown): {sym}")
        for key in res["new_unreachable"]:
            print(f"  FAIL (new unreachable VP-V function not in baseline): {key}")
        status = "OK" if res["ok"] else "FAIL"
        ub_summary = ""
        if res["unreachable_baseline_checked"]:
            ub_summary = (f", unreachable {res['unreachable_count']} "
                          f"(+{len(res['new_unreachable'])} new, -{len(res['resolved_unreachable'])} resolved)")
        print(f"caller gate: {len(res['unwired'])} unwired, {len(res['allowlisted'])} allowlisted, "
              f"{len(res['wired'])} wired, {len(res['stale_allowlist'])} stale "
              f"(parsed {res['total_parsed_vpv_funcs']} VP-V funcs, {res['total_reachable_vpv_funcs']} reachable"
              f"{ub_summary}); {status}")
    return 0 if res["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
