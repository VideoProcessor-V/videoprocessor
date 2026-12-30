#!/usr/bin/env python3
"""
Soak V3 Stage 1b — F2 Restart & Executable Lifecycle Suite (`test_exe_lifecycle.py`).

Launches the real `VideoProcessor.exe` with `VP_VIRTUAL_CAPTURE_CONFIG` set ONLY
in the child process environment dictionary (never modifying system/user env),
selects the virtual capture device unattended via:
    /capture_device "VP-V Virtual Test Capture [VIRTUAL CAPTURE]"
tails `vp.log` incrementally from per-launch byte offsets + prefix SHA-256 so
prior runs never pollute counts and truncate-on-launch never hides new entries,
and enforces strictly PID-only process management (targeted main-window close ->
PID-scoped `proc.terminate()` / `proc.kill()` only after timeout).
NEVER kills by process name.

Stdlib-only Python 3 (compatible with C:\\Program Files\\KiCad\\9.0\\bin\\python.exe).

Key Stage 1b Audit Gates Enforced:
  - M2 / S14: Close tests with virtual capture feeder selected BOTH before playback
    starts AND while frames are actively flowing, in BOTH VP-V and Original modes,
    across distinct close routes (WM_CLOSE/X, Alt+F4/SC_CLOSE, Escape on VP-V).
  - M3 / S11: Mandatory proof of life in every active scenario: capture running,
    real frames shown (frames_shown >= min_frames_shown > 0), and renderer generation
    counted directly from vp.log (exact expected generation, NEVER 0).
  - M4: Strict mode ON by default: ANY UNVERIFIED scenario yields
    overall_status="INCOMPLETE" and a non-zero exit code (2). Never PASS/exit 0
    when anything is unverified (use --allow-unverified-dev for dev only).
    Default --cycles is 20.
  - M10: Source-change scenario requires strict chronological ordered evidence:
    (1) first format shown (frames > 0) < (2) format switch delivered <
    (3) second format shown (frames > 0). Ordinary startup can never pass.
  - S13: Fails if built EXE/DLL pair is dirty (dirty=1 / VERSION_DIRTY) or has a
    host/renderer build-identity mismatch or refused renderer DLL.

Scratch-Tree Product-Breaking Negative Control Recipe (ZERO debug switches in prod):
  1. Create a temporary scratch copy of the repo (separate worktree/directory).
  2. In the scratch copy ONLY, inside src/VP-V/gui/VpvGuiHost.cpp (after renderer
     starts), trigger a one-shot renderer restart (`dlg.OnCommandRendererRestart()`).
  3. Build VideoProcessor.exe from the scratch copy ONLY (never commit or ship).
  4. Run run_exe_lifecycle.ps1 with -ExePath pointing to the scratch build.
  5. Confirm 1_shipped_default_clean_start_stop FAILS with max_renderer_generation >= 2
     (extra_restarts >= 1) and non-zero exit code, proving F2 detection is live and
     counts real renderer generations (S11), not fragile log phrases.
  6. Delete the scratch copy after confirming RED.
"""

from __future__ import annotations

import argparse
import ctypes
import dataclasses
import datetime as _dt
import fnmatch
import hashlib
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from typing import Dict, List, Optional, Sequence, Set, Tuple, Union

_THIS_DIR = os.path.dirname(os.path.abspath(__file__))
if _THIS_DIR not in sys.path:
    sys.path.insert(0, _THIS_DIR)

import soak_v3_stamp_live as _stamp_live

# ---------------------------------------------------------------------------
# Verified live vp.log patterns
# ---------------------------------------------------------------------------

DEFAULT_VIRTUAL_CAPTURE_DEVICE = "VP-V Virtual Test Capture [VIRTUAL CAPTURE]"
VIRTUAL_CAPTURE_TITLE_MARKER = "[VIRTUAL CAPTURE]"
LOG_PREFIX_WINDOW_BYTES = 4096

STATUS_PASS = "PASS"
STATUS_FAIL = "FAIL"
STATUS_TOO_SLOW_TO_JUDGE = "TOO_SLOW_TO_JUDGE"
STATUS_UNVERIFIED = "UNVERIFIED"
STATUS_SKIPPED = "SKIPPED"
STATUS_NOT_JUDGED = "NOT_JUDGED"
STATUS_INCOMPLETE = "INCOMPLETE"
STATUS_INCOMPLETE_DEV_ALLOWED = "INCOMPLETE_DEV_ALLOWED"

FULLSCREEN_WINDOW_CLASS = "Fullscreen Window"
FATAL_ERROR_WINDOW_TITLE = "fatal error"
FATAL_DIALOG_TITLE_PATTERNS = (
    "fatal error",
    "microsoft visual c++ runtime library",
    "has stopped working",
    "application error",
)
DEPLOYED_PROTECTED_ROOTS: Tuple[str, ...] = (
    r"c:\program files",
    r"c:\program files (x86)",
    r"c:\programdata",
    r"c:\videoprocessor\vp",
    r"c:\videoprocessor",
)

# Diagnostic restart-reason log patterns (recorded alongside numeric renderer generation count).
RESTART_PATTERNS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    (
        "lldv_exit_promotion_cancelled",
        re.compile(
            r"New LLDV exit: promotion cancelled before PQ graph restart;.*"
            r"restarting renderer for rejected menu state"
        ),
    ),
    (
        "lldv_exit_pq_to_sdr",
        re.compile(
            r"New LLDV exit: effective PQ -> SDR,.*"
            r"restarting renderer to clear madVR HDR state"
        ),
    ),
    (
        "capture_video_state_rejected",
        re.compile(
            r"Capture video state update was rejected by renderer; restarting renderer"
        ),
    ),
    (
        "renderer_rejected_capture_video_state",
        re.compile(
            r"Renderer rejected capture video state update; action=restart renderer"
        ),
    ),
    (
        "shader_rule_aspect_changed",
        re.compile(
            r"Shader rule aspect ratio changed; restarting renderer to renegotiate media type"
        ),
    ),
    (
        "unified_viewport_aspect_changed",
        re.compile(r"Unified viewport output aspect changed; restarting renderer"),
    ),
    (
        "aspect_negotiation_restart",
        re.compile(r"restarting renderer for aspect negotiation"),
    ),
    (
        "lldv_heuristic_confirmed_pq",
        re.compile(
            r"New LLDV heuristic confirmed: restarting renderer for effective PQ transition"
        ),
    ),
    (
        "vpv_live_config_restart_required",
        re.compile(r"VP-V live config apply \(.*\): renderer restart required \(.*\)"),
    ),
    (
        "manual_renderer_retry",
        re.compile(r"DirectShow queue lifecycle manual retry requested: generation=(\d+)"),
    ),
)

LIVE_CONFIG_APPLY_PATTERNS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    (
        "vpv_live_config_not_applied",
        re.compile(r"VP-V live config apply \(.*\): renderer did not apply update \(.*\)"),
    ),
    (
        "vpv_live_config_restart_required",
        re.compile(r"VP-V live config apply \(.*\): renderer restart required \(.*\)"),
    ),
    (
        "vpv_live_config_queue_reset",
        re.compile(r"VP-V live config apply \(.*\): live queue reset requested \(.*\)"),
    ),
    (
        "vpv_live_config_applied_live",
        re.compile(r"VP-V live config apply \(.*\): applied live to renderer \(.*\)"),
    ),
)

FALLBACK_FORBIDDEN_PATTERNS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    (
        "vpv_cfg_fallback_original_pathway",
        re.compile(r"falling back to Original pathway"),
    ),
)

KEYBOARD_CLOSE_PATTERNS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    ("keyboard_close_enter", re.compile(r"Keyboard close handler: phase=enter")),
    (
        "keyboard_close_exit_termination_requested",
        re.compile(r"Keyboard close handler: phase=exit result=termination-requested"),
    ),
    (
        "application_close_routed",
        re.compile(r"Application close routed: message=0x[0-9a-fA-F]+"),
    ),
)

RENDERER_FAILURE_RETRY_PATTERNS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    ("renderer_failure_retry_scheduled", re.compile(r"Renderer failure retry scheduled:")),
    ("renderer_failure_automatic_retry", re.compile(r"Renderer failure automatic retry:")),
    ("renderer_failure_retry_stopped", re.compile(r"Renderer failure retry stopped:")),
    (
        "renderer_failure_fullscreen_suspended",
        re.compile(r"Renderer failure fullscreen suspended:"),
    ),
    ("renderer_failure_policy", re.compile(r"Renderer failure policy:")),
    ("renderer_state_failed", re.compile(r"RENDERSTATE_FAILED|renderer.*fail", re.IGNORECASE)),
)

# S11: Exact renderer-generation patterns (strictly excluding profile_generation / source_generation).
RENDERER_GENERATION_PATTERNS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    (
        "renderer_handoff_successor",
        re.compile(r"Renderer handoff audit: phase=successor-selected generation=(\d+)"),
    ),
    (
        "display_state_transition",
        re.compile(r"DISPLAY_STATE transition renderer=.*?generation=(\d+)"),
    ),
    (
        "renderer_startup_geometry",
        re.compile(r"Renderer startup geometry: generation=(\d+)"),
    ),
    (
        "renderer_first_live_frame_reveal",
        re.compile(r"Renderer transition: process=\d+ generation=(\d+) event=first-live-frame-reveal"),
    ),
    (
        "renderer_accepted_fallback",
        re.compile(r"Renderer accepted for configuration fallback: renderer=.*?generation=(\d+)"),
    ),
    (
        "renderer_stop_dispatch",
        re.compile(r"Renderer stop dispatch: phase=before-stop generation=(\d+)"),
    ),
    (
        "renderer_retirement_queued",
        re.compile(r"Renderer retirement queued: process=\d+ generation=(\d+)"),
    ),
    (
        "renderer_manual_retry",
        re.compile(r"DirectShow queue lifecycle manual retry requested: generation=(\d+)"),
    ),
    (
        "keyboard_close_generation",
        re.compile(r"Keyboard close handler:.*?\bgeneration=(\d+)"),
    ),
    (
        "alpha_presentation_telemetry",
        re.compile(r"Alpha presentation telemetry: generation=(\d+)"),
    ),
    (
        "fresh_construction_satisfied",
        re.compile(r"action=fresh-construction-satisfied renderer_generation=(\d+)"),
    ),
)

# M3: Proof-of-life capture-running patterns.
CAPTURE_RUNNING_PATTERNS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    (
        "capture_state_capturing",
        re.compile(
            r"OnMessageCaptureDeviceStateChange\(\):.*->\s*Capturing|CAPTUREDEVICESTATE_CAPTURING",
            re.IGNORECASE,
        ),
    ),
    (
        "capture_start",
        re.compile(r"CVideoProcessorDlg::CaptureStart\(\)"),
    ),
    (
        "capture_video_state_ack",
        re.compile(r"Capture video-state acknowledgement:"),
    ),
    (
        "virtual_capture_running",
        re.compile(
            r"VirtualCaptureDevice:.*(?:"
            r"CAPTURING|prepared sequence playback armed|"
            r"delivery stats phase=\w+ delivered=[1-9]\d*|"
            r"frames_delivered=[1-9])",
            re.IGNORECASE,
        ),
    ),
    (
        "osd_vframes_baseline",
        re.compile(r"OSD VFrames: renderer-start baseline set to (\d+) captured frames"),
    ),
    (
        "alpha_telemetry_source_frames",
        re.compile(r"Alpha presentation telemetry:.*?\bsource=([1-9]\d*)"),
    ),
)

# M3 / N1 / N3: Real frames presented — strictly from product SoakV3PresentSummary hook
# emitted once per renderer teardown in BOTH VP-V and Original pathways.
# NEVER uses source_seq=, OSD cadence/placement, Early upload, or delivered-48 pigeonhole.
FIRST_LIVE_FRAME_REVEAL_RX = re.compile(
    r"Renderer transition: process=\d+ generation=(\d+) event=first-live-frame-reveal"
)
# R3 / R7: Extended summary line with player final drop total, queue depth at stop, and repeats.
SOAK_PRESENT_SUMMARY_RX = re.compile(
    r"SoakV3PresentSummary:\s+presented_frames=(\d+)\s+pathway=(vpv|original)\s+generation=(\d+)"
    r"(?:\s+dropped_total=(\d+)\s+queue_depth=(\d+)\s+repeated_frames=(\d+)"
    r"(?:\s+scene_repeats=(\d+))?"
    r"(?:\s+snapshot_valid=([01])(?:\s+post_join=([01]))?)?)?"
)
VP_ENHANCED_LOGGING_RX = re.compile(r"\benhanced_logging=([01])\b")
SOAK_OUTPUT_CAPTURE_CLOSED_RX = re.compile(
    r"SoakV3OutputCapture:\s+closed\s+path=(.+?)\s+frames_captured=(\d+)\s+errors=(\d+)(?:\s+session=(\d+))?"
)
SOAK_OUTPUT_CAPTURE_NO_SESSION_RX = re.compile(
    r"SoakV3OutputCapture:\s+closed\s+\(no_session\)\s+path=(.+?)\s+frames_captured=(\d+)\s+errors=(\d+)(?:\s+session=(\d+))?"
)
INGRESS_REJECTED_RX = re.compile(
    r"Capture frame ingress rejected:\s+ordinal=(\d+)\s+streak=(\d+)\s+counter=(\d+)"
)
INGRESS_RECOVERED_RX = re.compile(
    r"Capture frame ingress recovered:\s+rejected=(\d+)\s+first_counter=(\d+)\s+"
    r"last_counter=(\d+)\s+total_rejected=(\d+)"
)
ALPHA_TELEMETRY_RX = re.compile(
    r"Alpha presentation telemetry: generation=(\d+).*?\bsource=(\d+)\s+presented=(\d+)(?:.*?\bsession_frames=(\d+))?"
)
# N2 / N9 / R3: Player drops, held-backlog sheds, hard overflow, render stalls, bound GPU adapter, and feeder delivery stats.
DXGI_ADAPTER_RX = re.compile(
    r"libplacebo DXGI adapter:\s+name=(.+?)\s+luid="
)
BACKLOG_RECOVERY_RX = re.compile(
    r"Alpha backlog recovery:.*?generation=(\d+).*?trigger=(\S+).*?render_cycle_ms=([0-9.]+).*?dropped=(\d+)\s+dropped_total=(\d+)"
)
HELD_BACKLOG_SHED_RX = re.compile(
    r"VP held backlog shed:\s+dropped=(\d+)\s+queueBefore=(\d+)\s+target=(\d+)"
)
LOG_TIMESTAMP_RX = re.compile(
    r"^\s*\[?(?:(\d{4}-\d{2}-\d{2})[T\s])?(\d{2}):(\d{2}):(\d{2})(?:\.(\d{1,6}))?\]?"
)
SHADER_COMPILE_RX = re.compile(
    r"Shader compile while playing:\s+\+([1-9]\d*)\s+objects\s+at\s+source\s+seq\s+\d+|"
    r"Shader compile between frames:\s+\+([1-9]\d*)\s+objects\s+before\s+source\s+seq\s+\d+|"
    r"Shader compile while playing:\s+further events are counted, not logged\s+\(([1-9]\d*)\s+so far\)|"
    r"\btranslating\s+(?:GLSL\s+to\s+SPIR-V|HLSL\s+to\s+DXBC)\b",
    re.IGNORECASE,
)
AMBIGUOUS_SHADER_COMPILE_RX = re.compile(
    r"Shader compile ambiguous\b.*?\+([1-9]\d*)\s+objects",
    re.IGNORECASE,
)
FATAL_ERROR_LOG_RX = re.compile(
    r"Fatal termination deferred through renderer stop/retirement state machine|"
    r"configuration has unknown section \[vpv\]",
    re.IGNORECASE,
)
VIRTUAL_FEEDER_ARMED_RX = re.compile(
    r"VP-V virtual capture feeder ARMED",
    re.IGNORECASE,
)
HARD_OVERFLOW_RX = re.compile(r"\bhard overflow\b", re.IGNORECASE)
VC_STATS_RX = re.compile(
    r"VirtualCaptureDevice:\s+delivery stats phase=(\w+)\s+delivered=(\d+)\s+"
    r"achieved_fps=([0-9.]+)\s+expected_fps=([0-9.]+)\s+window_s=([0-9.]+)\s+"
    r"missed=(\d+)\s+injected_drops=(\d+)\s+pool_exhausted_drops=(\d+)\s+"
    r"late=(\d+)\s+behind_frames=(\d+)"
    r"(?:.*?max_held_buffers=(\d+))?"
    r"(?:.*?ring_size=(\d+))?"
    r"(?:.*?\brun=(\d+))?"
)
OSD_PLACEMENT_PANEL_RX = re.compile(
    r"Alpha native profile OSD placement:.*?output_panel=([0-9.]+),([0-9.]+)-([0-9.]+),([0-9.]+).*?screen=([0-9.]+),([0-9.]+)-([0-9.]+),([0-9.]+)"
)
IDCANCEL_ROUTED_RX = re.compile(
    r"Dialog cancel \(IDCANCEL\) routed through the close path"
)
CLEAN_SHUTDOWN_COMPLETE_RX = re.compile(
    r"Application shutdown owned surface cleanup complete"
)
FORCED_SHUTDOWN_RX = re.compile(r"Forced shutdown:")
POOL_EXHAUSTED_RX = re.compile(
    r"pool_exhausted(?:_drops)?=([1-9]\d*)|VirtualCaptureDevice:\s*POOL EXHAUSTED drop",
    re.IGNORECASE,
)
DELIVERY_FAULT_RX = re.compile(
    r"VirtualCaptureDevice:\s*(?:delivery thread fault:|sequence config validation failed:|failed to load prepared sequence)",
    re.IGNORECASE,
)

# S13: Build identity & DLL refusal patterns.
BUILD_IDENTITY_RX = re.compile(
    r"VP build identity: module=(host|renderer)\s+commit=(\S+)\s+branch=(\S+)\s+dirty=(\d+)\s+build=(\S+)"
)
DLL_REFUSED_RX = re.compile(r"VP Renderer DLL refused:.*")

# S14: Original pathway confirmation (explicitly excluding forbidden fallback line).
ORIGINAL_PATHWAY_ACTIVE_RX = re.compile(
    r"Original pathway|pipeline_original_pathway\s*[:=]\s*on", re.IGNORECASE
)
ORIGINAL_FALLBACK_LINE_RX = re.compile(r"falling back to Original pathway", re.IGNORECASE)


# ---------------------------------------------------------------------------
# Win32 ctypes helpers (PID-only window discovery and targeted close routes)
# ---------------------------------------------------------------------------

WM_CLOSE = 0x0010
WM_KEYDOWN = 0x0100
WM_KEYUP = 0x0101
WM_COMMAND = 0x0111
WM_SYSCOMMAND = 0x0112
IDCANCEL = 2
SC_CLOSE = 0xF060
VK_SHIFT = 0x10
VK_ESCAPE = 0x1B
INPUT_KEYBOARD = 1
KEYEVENTF_KEYUP = 0x0002
SW_RESTORE = 9
MAPVK_VK_TO_VSC = 0
VK_RETURN = 0x0D
VK_MENU = 0x12
GWL_STYLE = -16
WS_CAPTION = 0x00C00000

IS_WINDOWS = sys.platform == "win32"

if IS_WINDOWS:
    from ctypes import wintypes

    _user32 = ctypes.WinDLL("user32", use_last_error=True)
    _kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _WNDENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    _user32.EnumWindows.argtypes = [_WNDENUMPROC, wintypes.LPARAM]
    _user32.EnumWindows.restype = wintypes.BOOL

    _user32.GetWindowThreadProcessId.argtypes = [
        wintypes.HWND,
        ctypes.POINTER(wintypes.DWORD),
    ]
    _user32.GetWindowThreadProcessId.restype = wintypes.DWORD

    _user32.GetWindowTextLengthW.argtypes = [wintypes.HWND]
    _user32.GetWindowTextLengthW.restype = ctypes.c_int

    _user32.GetWindowTextW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
    _user32.GetWindowTextW.restype = ctypes.c_int

    _user32.GetClassNameW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
    _user32.GetClassNameW.restype = ctypes.c_int

    _user32.EnumChildWindows.argtypes = [wintypes.HWND, _WNDENUMPROC, wintypes.LPARAM]
    _user32.EnumChildWindows.restype = wintypes.BOOL

    _user32.IsWindowVisible.argtypes = [wintypes.HWND]
    _user32.IsWindowVisible.restype = wintypes.BOOL

    _user32.GetWindowLongW.argtypes = [wintypes.HWND, ctypes.c_int]
    _user32.GetWindowLongW.restype = wintypes.LONG

    _user32.IsIconic.argtypes = [wintypes.HWND]
    _user32.IsIconic.restype = wintypes.BOOL

    _user32.ShowWindow.argtypes = [wintypes.HWND, ctypes.c_int]
    _user32.ShowWindow.restype = wintypes.BOOL

    _user32.GetForegroundWindow.argtypes = []
    _user32.GetForegroundWindow.restype = wintypes.HWND

    _user32.SetForegroundWindow.argtypes = [wintypes.HWND]
    _user32.SetForegroundWindow.restype = wintypes.BOOL

    _user32.BringWindowToTop.argtypes = [wintypes.HWND]
    _user32.BringWindowToTop.restype = wintypes.BOOL

    _user32.AttachThreadInput.argtypes = [wintypes.DWORD, wintypes.DWORD, wintypes.BOOL]
    _user32.AttachThreadInput.restype = wintypes.BOOL

    _user32.MapVirtualKeyW.argtypes = [wintypes.UINT, wintypes.UINT]
    _user32.MapVirtualKeyW.restype = wintypes.UINT

    _kernel32.GetCurrentThreadId.argtypes = []
    _kernel32.GetCurrentThreadId.restype = wintypes.DWORD

    class _KEYBDINPUT(ctypes.Structure):
        _fields_ = [
            ("wVk", wintypes.WORD),
            ("wScan", wintypes.WORD),
            ("dwFlags", wintypes.DWORD),
            ("time", wintypes.DWORD),
            ("dwExtraInfo", ctypes.c_size_t),
        ]

    class _MOUSEINPUT(ctypes.Structure):
        _fields_ = [
            ("dx", wintypes.LONG),
            ("dy", wintypes.LONG),
            ("mouseData", wintypes.DWORD),
            ("dwFlags", wintypes.DWORD),
            ("time", wintypes.DWORD),
            ("dwExtraInfo", ctypes.c_size_t),
        ]

    class _HARDWAREINPUT(ctypes.Structure):
        _fields_ = [
            ("uMsg", wintypes.DWORD),
            ("wParamL", wintypes.WORD),
            ("wParamH", wintypes.WORD),
        ]

    class _INPUT_UNION(ctypes.Union):
        _fields_ = [
            ("ki", _KEYBDINPUT),
            ("mi", _MOUSEINPUT),
            ("hi", _HARDWAREINPUT),
        ]

    class _INPUT(ctypes.Structure):
        _fields_ = [
            ("type", wintypes.DWORD),
            ("u", _INPUT_UNION),
        ]

    _user32.SendInput.argtypes = [wintypes.UINT, ctypes.POINTER(_INPUT), ctypes.c_int]
    _user32.SendInput.restype = wintypes.UINT

    _user32.PostMessageW.argtypes = [
        wintypes.HWND,
        wintypes.UINT,
        wintypes.WPARAM,
        wintypes.LPARAM,
    ]
    _user32.PostMessageW.restype = wintypes.BOOL


@dataclasses.dataclass
class WindowInfo:
    hwnd: int
    pid: int
    title: str
    visible: bool
    class_name: str = ""


def enum_windows_for_pid(target_pid: int) -> List[WindowInfo]:
    """Return top-level windows owned by `target_pid` (PID-scoped only)."""
    if not IS_WINDOWS:
        raise RuntimeError("Win32 EnumWindows is only available on Windows.")
    matches: List[WindowInfo] = []

    def _callback(hwnd: int, _lparam: int) -> bool:
        owner_pid = wintypes.DWORD(0)
        _user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner_pid))
        if int(owner_pid.value) == int(target_pid):
            length = _user32.GetWindowTextLengthW(hwnd)
            if length > 0:
                buf = ctypes.create_unicode_buffer(length + 1)
                _user32.GetWindowTextW(hwnd, buf, length + 1)
                title = buf.value
            else:
                title = ""
            cbuf = ctypes.create_unicode_buffer(256)
            clen = _user32.GetClassNameW(hwnd, cbuf, 256)
            class_name = cbuf.value if clen > 0 else ""
            visible = bool(_user32.IsWindowVisible(hwnd))
            matches.append(
                WindowInfo(
                    hwnd=int(hwnd),
                    pid=int(owner_pid.value),
                    title=title,
                    visible=visible,
                    class_name=class_name,
                )
            )
        return True

    enum_proc = _WNDENUMPROC(_callback)
    _user32.EnumWindows(enum_proc, 0)
    return matches


def _read_child_window_texts(hwnd: int) -> List[str]:
    if not IS_WINDOWS or not hwnd:
        return []
    texts: List[str] = []

    def _child_cb(child_hwnd: int, _lparam: int) -> bool:
        length = _user32.GetWindowTextLengthW(child_hwnd)
        if length > 0:
            buf = ctypes.create_unicode_buffer(length + 1)
            _user32.GetWindowTextW(child_hwnd, buf, length + 1)
            txt = buf.value.strip()
            if txt and txt.upper() not in ("OK", "CANCEL", "YES", "NO"):
                texts.append(txt)
        return True

    _user32.EnumChildWindows(hwnd, _WNDENUMPROC(_child_cb), 0)
    return texts


def sample_process_metrics(
    target_pid: int,
    vp_log_path: str = "",
    hwnd: int = 0,
) -> Dict[str, object]:
    """M16: Sample process RAM working set, handle count, GDI objects, vp.log size,
    and target window minimized/cloaked state."""
    out: Dict[str, object] = {
        "ts": round(time.monotonic(), 3),
        "pid": int(target_pid),
        "working_set_bytes": 0,
        "handle_count": 0,
        "gdi_objects": 0,
        "log_size_bytes": 0,
        "is_iconic": None,
        "dwm_cloaked": None,
    }
    if vp_log_path and os.path.isfile(vp_log_path):
        try:
            out["log_size_bytes"] = int(os.path.getsize(vp_log_path))
        except OSError:
            pass
    if not IS_WINDOWS or target_pid <= 0:
        return out
    try:
        PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
        PROCESS_VM_READ = 0x0010
        hproc = _kernel32.OpenProcess(
            PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, False, int(target_pid)
        )
        if hproc:
            try:
                class _PROCESS_MEMORY_COUNTERS(ctypes.Structure):
                    _fields_ = [
                        ("cb", wintypes.DWORD),
                        ("PageFaultCount", wintypes.DWORD),
                        ("PeakWorkingSetSize", ctypes.c_size_t),
                        ("WorkingSetSize", ctypes.c_size_t),
                        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                        ("QuotaPagedPoolUsage", ctypes.c_size_t),
                        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                        ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                        ("PagefileUsage", ctypes.c_size_t),
                        ("PeakPagefileUsage", ctypes.c_size_t),
                    ]
                pmc = _PROCESS_MEMORY_COUNTERS()
                pmc.cb = ctypes.sizeof(_PROCESS_MEMORY_COUNTERS)
                psapi = ctypes.WinDLL("psapi", use_last_error=True)
                if psapi.GetProcessMemoryInfo(hproc, ctypes.byref(pmc), pmc.cb):
                    out["working_set_bytes"] = int(pmc.WorkingSetSize)
                hcount = wintypes.DWORD(0)
                if _kernel32.GetProcessHandleCount(hproc, ctypes.byref(hcount)):
                    out["handle_count"] = int(hcount.value)
                gdi = _user32.GetGuiResources(hproc, 0)  # GR_GDIOBJECTS
                out["gdi_objects"] = int(gdi)
            finally:
                _kernel32.CloseHandle(hproc)
    except Exception:
        pass
    if hwnd:
        try:
            out["is_iconic"] = bool(_user32.IsIconic(hwnd))
        except Exception:
            pass
        try:
            dwmapi = ctypes.WinDLL("dwmapi", use_last_error=True)
            cloaked = wintypes.DWORD(0)
            DWMWA_CLOAKED = 14
            hr = dwmapi.DwmGetWindowAttribute(
                hwnd, DWMWA_CLOAKED, ctypes.byref(cloaked), ctypes.sizeof(cloaked)
            )
            if hr == 0:
                out["dwm_cloaked"] = bool(cloaked.value != 0)
        except Exception:
            pass
    return out


def find_fatal_error_windows(target_pid: int, dismiss: bool = False) -> List[str]:
    """R12 / Must-Fix #6 / M16: Detect any fatal/assert/crash dialog owned by `target_pid`
    (Fatal error, CRT assert, WER 'has stopped working', Application Error) and capture body text."""
    if not IS_WINDOWS or target_pid <= 0:
        return []
    found: List[str] = []
    for win in enum_windows_for_pid(target_pid):
        low_title = win.title.strip().lower()
        title_hit = any(pat in low_title for pat in FATAL_DIALOG_TITLE_PATTERNS)
        dialog_hit = False
        body_parts: List[str] = []
        if title_hit or win.class_name == "#32770":
            body_parts = _read_child_window_texts(win.hwnd)
            low_body = " ".join(body_parts).lower()
            if win.class_name == "#32770" and any(pat in low_body for pat in FATAL_DIALOG_TITLE_PATTERNS):
                dialog_hit = True
        if title_hit or dialog_hit:
            detail = " | ".join(body_parts) if body_parts else "(no dialog body text)"
            found.append(f"Fatal error dialog [{win.title}] (hwnd={win.hwnd}): {detail}")
            if dismiss:
                try:
                    _user32.PostMessageW(win.hwnd, WM_CLOSE, 0, 0)
                except Exception:
                    pass
    return found


def find_wer_fault_windows() -> List[str]:
    """F4-07: Scan visible top-level WerFault.exe windows referencing VideoProcessor."""
    if not IS_WINDOWS:
        return []
    found: List[str] = []
    try:
        top_windows: List[Tuple[int, str]] = []

        def _cb(hwnd: int, _lp: int) -> bool:
            try:
                if not _user32.IsWindowVisible(hwnd):
                    return True
                length = _user32.GetWindowTextLengthW(hwnd)
                title = ""
                if length > 0:
                    buf = ctypes.create_unicode_buffer(length + 1)
                    _user32.GetWindowTextW(hwnd, buf, length + 1)
                    title = buf.value
                top_windows.append((int(hwnd), title))
            except Exception:
                pass
            return True

        _user32.EnumWindows(_WNDENUMPROC(_cb), 0)
        for hwnd, title in top_windows:
            low_title = title.lower()
            if "werfault" in low_title or "stopped working" in low_title or "application error" in low_title:
                pid_val = ctypes.c_ulong(0)
                _user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid_val))
                body = " | ".join(_read_child_window_texts(hwnd))
                if "videoprocessor" in low_title or "videoprocessor" in body.lower():
                    found.append(
                        f"WerFault/Crash dialog [{title}] (pid={pid_val.value}, hwnd={hwnd}): {body or '(no body)'}"
                    )
    except Exception:
        pass
    return found


def sleep_watching_for_fatal(
    pid: int,
    duration_sec: float,
    fatal_out: Optional[List[str]] = None,
    poll_sec: float = 1.0,
    vp_log_path: str = "",
    metrics_out: Optional[List[Dict[str, object]]] = None,
    metrics_interval_sec: float = 5.0,
) -> bool:
    """Sleep up to `duration_sec` while polling for any fatal/assert/crash dialog every `poll_sec`
    (1.0 s derived poll interval balances prompt abort vs minimal EnumWindows overhead) and
    optionally sampling process RAM/handle/GDI/log/window metrics every `metrics_interval_sec`.
    Returns True if a fatal error dialog was detected (exiting sleep early)."""
    deadline = time.monotonic() + max(0.0, float(duration_sec))
    next_sample = time.monotonic()
    while True:
        hits = find_fatal_error_windows(pid, dismiss=True)
        if hits:
            if fatal_out is not None:
                fatal_out.extend(hits)
            return True
        now = time.monotonic()
        if metrics_out is not None and now >= next_sample:
            hwnd = 0
            try:
                main_win = select_main_window(enum_windows_for_pid(pid))
                hwnd = main_win.hwnd if main_win else 0
            except Exception:
                hwnd = 0
            metrics_out.append(sample_process_metrics(pid, vp_log_path=vp_log_path, hwnd=hwnd))
            next_sample = now + max(1.0, float(metrics_interval_sec))
        remaining = deadline - now
        if remaining <= 0.0:
            return False
        time.sleep(min(max(0.1, float(poll_sec)), remaining))


def select_main_window(windows: Sequence[WindowInfo]) -> Optional[WindowInfo]:
    """Pick the primary application window owned by the child PID (avoiding helper windows)."""
    for win in windows:
        if win.visible and (
            VIRTUAL_CAPTURE_TITLE_MARKER in win.title or "VideoProcessor" in win.title
        ):
            return win
    for win in windows:
        if win.visible and win.title:
            return win
    for win in windows:
        if win.title:
            return win
    return windows[0] if windows else None


def _focus_window_for_real_input(hwnd: int) -> Tuple[bool, str]:
    """Focus `hwnd` so real Win32 SendInput keyboard input reaches ONLY the VP window."""
    if not IS_WINDOWS:
        return False, "not windows"
    if _user32.IsIconic(hwnd):
        _user32.ShowWindow(hwnd, SW_RESTORE)
    fg = _user32.GetForegroundWindow()
    if int(fg) == int(hwnd):
        return True, "already_foreground"
    cur_tid = _kernel32.GetCurrentThreadId()
    fg_tid = _user32.GetWindowThreadProcessId(fg, None) if fg else 0
    target_tid = _user32.GetWindowThreadProcessId(hwnd, None)
    attached_fg = False
    attached_target = False
    try:
        if fg_tid and fg_tid != cur_tid:
            attached_fg = bool(_user32.AttachThreadInput(cur_tid, fg_tid, True))
        if target_tid and target_tid != cur_tid:
            attached_target = bool(_user32.AttachThreadInput(cur_tid, target_tid, True))
        _user32.BringWindowToTop(hwnd)
        _user32.SetForegroundWindow(hwnd)
    finally:
        if attached_target:
            _user32.AttachThreadInput(cur_tid, target_tid, False)
        if attached_fg:
            _user32.AttachThreadInput(cur_tid, fg_tid, False)
    time.sleep(0.15)
    actual_fg = _user32.GetForegroundWindow()
    if int(actual_fg) == int(hwnd):
        return True, "foreground_focused"
    # Verify whether foreground belongs to same PID (e.g. child/owned dialog).
    fg_pid = wintypes.DWORD(0)
    target_pid = wintypes.DWORD(0)
    if actual_fg:
        _user32.GetWindowThreadProcessId(actual_fg, ctypes.byref(fg_pid))
    _user32.GetWindowThreadProcessId(hwnd, ctypes.byref(target_pid))
    if actual_fg and int(fg_pid.value) == int(target_pid.value):
        return True, "same_pid_foreground"
    return False, f"foreground_mismatch(actual={actual_fg}, target={hwnd})"


def is_window_fullscreen(hwnd: int) -> bool:
    """Return True when the top-level VP window is borderless fullscreen (WS_CAPTION stripped)."""
    if not IS_WINDOWS or not hwnd:
        return False
    style = int(_user32.GetWindowLongW(hwnd, GWL_STYLE))
    return (style & WS_CAPTION) == 0


def is_fullscreen_active_for_windows(windows: Sequence[WindowInfo]) -> bool:
    """R8: Pure helper — True when any visible owned window is Bill's separate 'Fullscreen Window'."""
    for win in windows:
        if win.visible and win.class_name == FULLSCREEN_WINDOW_CLASS:
            return True
    return False


def is_fullscreen_active_for_pid(target_pid: int) -> bool:
    """R8: Detect fullscreen via either Bill's separate 'Fullscreen Window' class OR borderless main window."""
    windows = enum_windows_for_pid(target_pid)
    if is_fullscreen_active_for_windows(windows):
        return True
    main_win = select_main_window(windows)
    return main_win is not None and is_window_fullscreen(main_win.hwnd)


def wait_for_fullscreen_state(target_pid: int, want_fullscreen: bool, timeout_sec: float = 3.0) -> bool:
    """Wait until the child PID enters or exits fullscreen (checking separate Fullscreen Window too)."""
    deadline = time.monotonic() + max(0.2, timeout_sec)
    while time.monotonic() < deadline:
        if is_fullscreen_active_for_pid(target_pid) == want_fullscreen:
            return True
        time.sleep(0.1)
    return False


def send_real_focused_key_to_pid(
    target_pid: int,
    vk: int,
    with_shift: bool = False,
    with_alt: bool = False,
) -> Tuple[int, str]:
    """N7: Send real Win32 SendInput keyboard press (with verified foreground focus) to `target_pid`."""
    if not IS_WINDOWS:
        raise RuntimeError("Win32 SendInput is only available on Windows.")
    windows = enum_windows_for_pid(target_pid)
    main_win = select_main_window(windows)
    if main_win is None:
        return 0, "no_window"

    focused, focus_detail = _focus_window_for_real_input(main_win.hwnd)
    if not focused:
        return 0, f"focus_failed:{focus_detail}"

    def make_key(key_vk: int, key_up: bool) -> _INPUT:
        inp = _INPUT()
        inp.type = INPUT_KEYBOARD
        inp.u.ki.wVk = key_vk
        inp.u.ki.wScan = _user32.MapVirtualKeyW(key_vk, MAPVK_VK_TO_VSC)
        inp.u.ki.dwFlags = KEYEVENTF_KEYUP if key_up else 0
        inp.u.ki.time = 0
        inp.u.ki.dwExtraInfo = 0
        return inp

    events: List[_INPUT] = []
    if with_shift:
        events.append(make_key(VK_SHIFT, False))
    if with_alt:
        events.append(make_key(VK_MENU, False))
    events.append(make_key(vk, False))
    events.append(make_key(vk, True))
    if with_alt:
        events.append(make_key(VK_MENU, True))
    if with_shift:
        events.append(make_key(VK_SHIFT, True))

    arr = (_INPUT * len(events))(*events)
    sent = _user32.SendInput(len(events), arr, ctypes.sizeof(_INPUT))
    if int(sent) != len(events):
        return 0, f"sendinput_partial({sent}/{len(events)})"
    return 1, f"sendinput_ok({focus_detail})"


def post_close_route_to_pid(target_pid: int, route: str = "wm_close") -> int:
    """Send a targeted close signal (`wm_close`, `sc_close`, `shift_escape`, `escape_command`) to the PID's main window."""
    if not IS_WINDOWS:
        raise RuntimeError("Win32 PostMessageW is only available on Windows.")
    if route == "shift_escape":
        sent, _ = send_real_focused_key_to_pid(target_pid, VK_ESCAPE, with_shift=True)
        return sent
    windows = enum_windows_for_pid(target_pid)
    main_win = select_main_window(windows)
    if main_win is None:
        return 0

    if route == "sc_close":
        return 1 if _user32.PostMessageW(main_win.hwnd, WM_SYSCOMMAND, SC_CLOSE, 0) else 0
    # Default: wm_close (X button)
    return 1 if _user32.PostMessageW(main_win.hwnd, WM_CLOSE, 0, 0) else 0


# ---------------------------------------------------------------------------
# File / log utilities & structured log parsers
# ---------------------------------------------------------------------------

def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def file_signature(path: str) -> Dict[str, object]:
    if not os.path.exists(path):
        return {"exists": False, "size": None, "mtime_ns": None, "sha256": None}
    st = os.stat(path)
    return {
        "exists": True,
        "size": st.st_size,
        "mtime_ns": st.st_mtime_ns,
        "sha256": sha256_file(path),
    }


def atomic_write_bytes(target_path: str, data: bytes) -> None:
    target_dir = os.path.dirname(os.path.abspath(target_path)) or "."
    os.makedirs(target_dir, exist_ok=True)
    fd, tmp_path = tempfile.mkstemp(prefix=".vp_soak_tmp_", dir=target_dir)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp_path, target_path)
    except Exception:
        try:
            if os.path.exists(tmp_path):
                os.unlink(tmp_path)
        except OSError:
            pass
        raise


@dataclasses.dataclass(frozen=True)
class LogSnapshot:
    offset: int
    window_start: int
    window_sha256: str


def snapshot_log_state(log_path: str) -> LogSnapshot:
    """Capture byte offset + SHA-256 of trailing prefix window (up to 4096 B) before launch."""
    if not os.path.exists(log_path):
        return LogSnapshot(offset=0, window_start=0, window_sha256="")
    size = os.path.getsize(log_path)
    if size <= 0:
        return LogSnapshot(offset=0, window_start=0, window_sha256="")
    win_start = max(0, size - LOG_PREFIX_WINDOW_BYTES)
    with open(log_path, "rb") as f:
        f.seek(win_start)
        prefix = f.read(size - win_start)
    digest = hashlib.sha256(prefix).hexdigest()
    return LogSnapshot(offset=size, window_start=win_start, window_sha256=digest)


def read_log_delta(
    log_path: str, start: Union[LogSnapshot, int]
) -> Tuple[str, int, int]:
    """Read new bytes written to `log_path` since `start`."""
    snap = (
        start
        if isinstance(start, LogSnapshot)
        else LogSnapshot(offset=int(start), window_start=0, window_sha256="")
    )
    if not os.path.exists(log_path):
        return "", 0, 0
    current_size = os.path.getsize(log_path)
    effective_start = snap.offset
    if current_size < snap.offset:
        effective_start = 0
    elif snap.offset > 0 and snap.window_sha256:
        with open(log_path, "rb") as f:
            f.seek(snap.window_start)
            prefix = f.read(snap.offset - snap.window_start)
        if hashlib.sha256(prefix).hexdigest() != snap.window_sha256:
            effective_start = 0

    with open(log_path, "rb") as f:
        f.seek(effective_start)
        raw = f.read()
    new_offset = effective_start + len(raw)
    return raw.decode("utf-8", errors="replace"), new_offset, len(raw)


def scan_patterns(
    log_text: str, patterns: Sequence[Tuple[str, re.Pattern[str]]]
) -> List[Dict[str, str]]:
    hits: List[Dict[str, str]] = []
    for line in log_text.splitlines():
        for label, rx in patterns:
            if rx.search(line):
                hits.append({"label": label, "line": line.strip()})
    return hits


def parse_build_identity(log_text: str, require_renderer: bool = False) -> Dict[str, object]:
    """S13: Extract host/renderer build identity, dirty flag, missing lines, and any DLL refusal."""
    host: Optional[Dict[str, object]] = None
    renderer: Optional[Dict[str, object]] = None
    dll_refused: List[str] = []

    for line in log_text.splitlines():
        m = BUILD_IDENTITY_RX.search(line)
        if m:
            entry = {
                "module": m.group(1),
                "commit": m.group(2),
                "branch": m.group(3),
                "dirty": int(m.group(4)) != 0,
                "build": m.group(5),
            }
            if entry["module"] == "host":
                host = entry
            else:
                renderer = entry
        if DLL_REFUSED_RX.search(line):
            dll_refused.append(line.strip())

    issues: List[str] = []
    if host is None:
        issues.append("missing 'VP build identity: module=host' line in vp.log")
    elif host["dirty"]:
        issues.append(f"host binary is dirty (dirty=1, build={host['build']})")

    if require_renderer and renderer is None:
        issues.append("missing 'VP build identity: module=renderer' line in vp.log")
    elif renderer is not None and renderer["dirty"]:
        issues.append(f"renderer DLL is dirty (dirty=1, build={renderer['build']})")

    if dll_refused:
        issues.append(f"renderer DLL refused ({len(dll_refused)} hit(s)): {dll_refused[0]}")
    if host is not None and renderer is not None:
        if host["commit"] != renderer["commit"] or host["build"] != renderer["build"]:
            issues.append(
                f"host/renderer build identity mismatch: host={host['commit']}/{host['build']} "
                f"vs renderer={renderer['commit']}/{renderer['build']}"
            )

    return {
        "host": host,
        "renderer": renderer,
        "require_renderer": require_renderer,
        "dll_refused_hits": dll_refused,
        "issues": issues,
        "ok": len(issues) == 0,
    }


def has_original_pathway_confirmation(log_text: str) -> Tuple[bool, List[str]]:
    """S14: Confirm Original pathway actually ran (ignoring forbidden fallback lines)."""
    hits: List[str] = []
    for line in log_text.splitlines():
        if ORIGINAL_FALLBACK_LINE_RX.search(line):
            continue
        if ORIGINAL_PATHWAY_ACTIVE_RX.search(line):
            hits.append(line.strip())
    return bool(hits), hits


def parse_renderer_generations(log_text: str) -> Tuple[int, List[int], List[Dict[str, object]]]:
    """S11: Count real renderer generations from vp.log (not fragile log phrases)."""
    gens = set()
    events: List[Dict[str, object]] = []
    for line_idx, line in enumerate(log_text.splitlines()):
        for label, rx in RENDERER_GENERATION_PATTERNS:
            m = rx.search(line)
            if m:
                g = int(m.group(1))
                if g > 0:
                    gens.add(g)
                events.append(
                    {"line_idx": line_idx, "label": label, "generation": g, "line": line.strip()}
                )
    sorted_gens = sorted(gens)
    max_gen = sorted_gens[-1] if sorted_gens else 0
    return max_gen, sorted_gens, events


def _parse_log_timestamp_sec(line: str) -> Optional[float]:
    m = LOG_TIMESTAMP_RX.match(line)
    if not m:
        return None
    hh = int(m.group(2))
    mm = int(m.group(3))
    ss = int(m.group(4))
    frac_s = m.group(5) or ""
    frac = float(f"0.{frac_s}") if frac_s else 0.0
    return float(hh * 3600 + mm * 60 + ss) + frac


def parse_startup_vs_steady_metrics(
    log_text: str,
    startup_grace_sec: float = 1.0,
) -> Dict[str, object]:
    """Must-Fix #5: Split run metrics strictly at `first-live-frame-reveal` + `startup_grace_sec`.

    Start-up and steady play are always reported separately so warm-start / cold-cache stalls
    never hide inside steady play and steady drops/stalls are never excused as start-up.
    """
    lines = log_text.splitlines()
    start_ts: Optional[float] = None
    reveal_line_idx: Optional[int] = None
    reveal_ts: Optional[float] = None
    last_ts: Optional[float] = None
    split_line_idx: Optional[int] = None

    for idx, line in enumerate(lines):
        ts = _parse_log_timestamp_sec(line)
        if ts is not None:
            if start_ts is None:
                start_ts = ts
            if last_ts is not None and ts < last_ts - 43200.0:
                ts += 86400.0
            last_ts = ts
        if reveal_line_idx is None and FIRST_LIVE_FRAME_REVEAL_RX.search(line):
            reveal_line_idx = idx
            reveal_ts = ts

    split_basis = "no_reveal"
    split_ts: Optional[float] = None
    if reveal_line_idx is not None:
        if reveal_ts is not None:
            split_ts = reveal_ts + max(0.0, float(startup_grace_sec))
            split_basis = f"first_live_frame_reveal+{startup_grace_sec:.2f}s"
            for idx in range(reveal_line_idx + 1, len(lines)):
                ts = _parse_log_timestamp_sec(lines[idx])
                if ts is not None:
                    if reveal_ts is not None and ts < reveal_ts - 43200.0:
                        ts += 86400.0
                    if ts >= split_ts:
                        split_line_idx = idx
                        break
            if split_line_idx is None:
                split_line_idx = len(lines)
        else:
            split_line_idx = reveal_line_idx + 1
            split_basis = "first_live_frame_reveal_line_only(no_timestamps)"

    startup_stats = {
        "time_to_first_picture_ms": (
            round((reveal_ts - start_ts) * 1000.0, 2)
            if (reveal_ts is not None and start_ts is not None and reveal_ts >= start_ts)
            else None
        ),
        "max_stall_ms": 0.0,
        "stall_count": 0,
        "backlog_recovery_drops": 0,
        "held_backlog_shed_frames": 0,
        "drops": 0,
        "shader_compile_events": 0,
        "ambiguous_compile_events": 0,
    }
    steady_stats = {
        "duration_sec": (
            round(max(0.0, last_ts - split_ts), 3)
            if (last_ts is not None and split_ts is not None)
            else 0.0
        ),
        "max_stall_ms": 0.0,
        "stall_count": 0,
        "backlog_recovery_drops": 0,
        "held_backlog_shed_frames": 0,
        "drops": 0,
        "shader_compile_events": 0,
        "ambiguous_compile_events": 0,
    }

    for idx, line in enumerate(lines):
        in_steady = (split_line_idx is not None) and (idx >= split_line_idx)
        bucket = steady_stats if in_steady else startup_stats

        m_br = BACKLOG_RECOVERY_RX.search(line)
        if m_br:
            trigger = m_br.group(2)
            rc_ms = float(m_br.group(3))
            drp = int(m_br.group(4))
            bucket["backlog_recovery_drops"] += drp
            bucket["drops"] += drp
            if rc_ms > bucket["max_stall_ms"]:
                bucket["max_stall_ms"] = rc_ms
            if trigger == "render_stall":
                bucket["stall_count"] += 1

        m_shed = HELD_BACKLOG_SHED_RX.search(line)
        if m_shed:
            s_drp = int(m_shed.group(1))
            bucket["held_backlog_shed_frames"] += s_drp
            bucket["drops"] += s_drp

        if SHADER_COMPILE_RX.search(line):
            bucket["shader_compile_events"] += 1
        if AMBIGUOUS_SHADER_COMPILE_RX.search(line):
            bucket["ambiguous_compile_events"] += 1

    startup_stats["max_stall_ms"] = round(float(startup_stats["max_stall_ms"]), 3)
    steady_stats["max_stall_ms"] = round(float(steady_stats["max_stall_ms"]), 3)
    return {
        "split_basis": split_basis,
        "reveal_line_idx": reveal_line_idx,
        "split_line_idx": split_line_idx,
        "startup": startup_stats,
        "steady": steady_stats,
    }


def parse_proof_of_life(log_text: str) -> Dict[str, object]:
    """M3 / N1 / N2 / N3 / N9 / R3 / R7: Extract real presented frames (strictly from SoakV3PresentSummary),
    player final drop total, queue depth at stop, repeats, held-backlog sheds, fatal log lines,
    bound DXGI adapter, feeder stats, and max_held_buffers."""
    capture_hits = scan_patterns(log_text, CAPTURE_RUNNING_PATTERNS)
    reveals: List[Dict[str, object]] = []
    present_summaries: List[Dict[str, object]] = []
    telemetry_samples: List[Dict[str, object]] = []
    pool_exhausted_hits: List[str] = []
    delivery_fault_hits: List[str] = []
    fatal_error_log_hits: List[str] = []
    hard_overflow_hits: List[str] = []
    osd_panels: List[Dict[str, float]] = []

    gpu_adapter = ""
    player_drops_by_gen: Dict[int, int] = {}
    summary_drops_by_gen: Dict[int, int] = {}
    summary_queue_depth_by_gen: Dict[int, int] = {}
    summary_repeats_by_gen: Dict[int, int] = {}
    summary_scene_repeats_by_gen: Dict[int, int] = {}
    summary_has_accounting = False
    summary_queue_depth = 0
    summary_repeated_frames = 0
    backlog_recovery_events = 0
    backlog_recovery_drops = 0
    held_backlog_shed_events = 0
    held_backlog_shed_frames = 0
    render_stall_count = 0
    max_render_cycle_ms = 0.0
    max_vc_delivered = 0
    vc_delivered_by_run: Dict[str, int] = {}
    vc_has_run_tags = False
    vc_achieved_fps = 0.0
    vc_min_window_fps: Optional[float] = None
    vc_periodic_samples: List[Dict[str, object]] = []
    vc_expected_fps = 0.0
    vc_window_s = 0.0
    vc_behind_frames = 0
    vc_max_held_buffers = 0
    vc_ring_size = 0
    vc_pool_exhausted = 0
    output_capture_closed_count = 0
    output_capture_frames = 0
    output_capture_errors = 0
    ingress_rejected_total = 0
    ingress_rejected_open_streak = 0
    enhanced_logging_enabled: Optional[bool] = None
    idcancel_routed = False

    for line_idx, line in enumerate(log_text.splitlines()):
        m_enh = VP_ENHANCED_LOGGING_RX.search(line)
        if m_enh:
            enhanced_logging_enabled = (m_enh.group(1) == "1")

        m_gpu = DXGI_ADAPTER_RX.search(line)
        if m_gpu:
            gpu_adapter = m_gpu.group(1).strip()

        m_rev = FIRST_LIVE_FRAME_REVEAL_RX.search(line)
        if m_rev:
            reveals.append(
                {
                    "line_idx": line_idx,
                    "generation": int(m_rev.group(1)),
                    "line": line.strip(),
                }
            )

        m_sum = SOAK_PRESENT_SUMMARY_RX.search(line)
        if m_sum:
            s_gen = int(m_sum.group(3))
            entry: Dict[str, object] = {
                "line_idx": line_idx,
                "presented_frames": int(m_sum.group(1)),
                "pathway": m_sum.group(2),
                "generation": s_gen,
                "line": line.strip(),
            }
            if m_sum.group(4) is not None:
                summary_has_accounting = True
                s_drop = int(m_sum.group(4))
                s_qd = int(m_sum.group(5))
                s_rep = int(m_sum.group(6))
                s_sc_rep = int(m_sum.group(7)) if m_sum.group(7) is not None else 0
                entry["dropped_total"] = s_drop
                entry["queue_depth"] = s_qd
                entry["repeated_frames"] = s_rep
                entry["scene_repeats"] = s_sc_rep
                if m_sum.group(8) is not None:
                    entry["snapshot_valid"] = (m_sum.group(8) == "1")
                if m_sum.group(9) is not None:
                    entry["post_join"] = (m_sum.group(9) == "1")
                if s_drop >= summary_drops_by_gen.get(s_gen, 0):
                    summary_drops_by_gen[s_gen] = s_drop
                if s_sc_rep >= summary_scene_repeats_by_gen.get(s_gen, 0):
                    summary_scene_repeats_by_gen[s_gen] = s_sc_rep
                # Track queue_depth & repeated_frames per generation (sum final queue_depth across gens).
                summary_queue_depth_by_gen[s_gen] = s_qd
                summary_repeats_by_gen[s_gen] = summary_repeats_by_gen.get(s_gen, 0) + s_rep
                summary_repeated_frames = sum(summary_repeats_by_gen.values())
                summary_queue_depth = sum(summary_queue_depth_by_gen.values())
            present_summaries.append(entry)

        m_cap = SOAK_OUTPUT_CAPTURE_CLOSED_RX.search(line)
        if m_cap:
            output_capture_closed_count += 1
            output_capture_frames += int(m_cap.group(2))
            output_capture_errors += int(m_cap.group(3))
        else:
            m_cap_nosess = SOAK_OUTPUT_CAPTURE_NO_SESSION_RX.search(line)
            if m_cap_nosess:
                output_capture_errors += int(m_cap_nosess.group(3))

        m_ing_rej = INGRESS_REJECTED_RX.search(line)
        if m_ing_rej:
            ingress_rejected_open_streak = max(ingress_rejected_open_streak, int(m_ing_rej.group(2)))

        m_ing_rec = INGRESS_RECOVERED_RX.search(line)
        if m_ing_rec:
            tot_rej = int(m_ing_rec.group(4))
            if tot_rej > ingress_rejected_total:
                ingress_rejected_total = tot_rej
            ingress_rejected_open_streak = 0

        m_tel = ALPHA_TELEMETRY_RX.search(line)
        if m_tel:
            gen = int(m_tel.group(1))
            src_cnt = int(m_tel.group(2))
            pres_cnt = int(m_tel.group(3))
            sess_cnt = int(m_tel.group(4)) if m_tel.group(4) is not None else pres_cnt
            telemetry_samples.append(
                {
                    "line_idx": line_idx,
                    "generation": gen,
                    "source": src_cnt,
                    "presented": pres_cnt,
                    "session_frames": sess_cnt,
                }
            )

        m_br = BACKLOG_RECOVERY_RX.search(line)
        if m_br:
            backlog_recovery_events += 1
            br_gen = int(m_br.group(1))
            trigger = m_br.group(2)
            rc_ms = float(m_br.group(3))
            dropped_now = int(m_br.group(4))
            dropped_total = int(m_br.group(5))
            backlog_recovery_drops += dropped_now
            if trigger == "render_stall":
                render_stall_count += 1
            if rc_ms > max_render_cycle_ms:
                max_render_cycle_ms = rc_ms
            if dropped_total > player_drops_by_gen.get(br_gen, 0):
                player_drops_by_gen[br_gen] = dropped_total

        m_shed = HELD_BACKLOG_SHED_RX.search(line)
        if m_shed:
            held_backlog_shed_events += 1
            held_backlog_shed_frames += int(m_shed.group(1))

        if HARD_OVERFLOW_RX.search(line):
            hard_overflow_hits.append(line.strip())

        if FATAL_ERROR_LOG_RX.search(line):
            fatal_error_log_hits.append(line.strip())

        m_vc = VC_STATS_RX.search(line)
        if m_vc:
            vc_phase = m_vc.group(1)
            vc_deliv = int(m_vc.group(2))
            vc_fps_sample = float(m_vc.group(3))
            vc_exp_sample = float(m_vc.group(4))
            vc_win_sample = float(m_vc.group(5))
            vc_run_tag = m_vc.group(13)
            if vc_run_tag is not None:
                vc_has_run_tags = True
                if vc_deliv >= vc_delivered_by_run.get(vc_run_tag, 0):
                    vc_delivered_by_run[vc_run_tag] = vc_deliv
            if vc_phase == "periodic" and vc_win_sample >= 0.5:
                vc_periodic_samples.append({
                    "delivered": vc_deliv,
                    "achieved_fps": vc_fps_sample,
                    "expected_fps": vc_exp_sample,
                    "window_s": vc_win_sample,
                    "run": vc_run_tag,
                })
                if vc_min_window_fps is None or vc_fps_sample < vc_min_window_fps:
                    vc_min_window_fps = vc_fps_sample
            if vc_deliv >= max_vc_delivered:
                max_vc_delivered = vc_deliv
                vc_achieved_fps = vc_fps_sample
                vc_expected_fps = vc_exp_sample
                vc_window_s = vc_win_sample
            vc_pool_exhausted = max(vc_pool_exhausted, int(m_vc.group(8)))
            vc_behind_frames = max(vc_behind_frames, int(m_vc.group(10)))
            if m_vc.group(11) is not None:
                vc_max_held_buffers = max(vc_max_held_buffers, int(m_vc.group(11)))
            if m_vc.group(12) is not None:
                vc_ring_size = max(vc_ring_size, int(m_vc.group(12)))

        m_osd = OSD_PLACEMENT_PANEL_RX.search(line)
        if m_osd:
            osd_panels.append(
                {
                    "x0": float(m_osd.group(1)),
                    "y0": float(m_osd.group(2)),
                    "x1": float(m_osd.group(3)),
                    "y1": float(m_osd.group(4)),
                    "screen_x0": float(m_osd.group(5)),
                    "screen_y0": float(m_osd.group(6)),
                    "screen_x1": float(m_osd.group(7)),
                    "screen_y1": float(m_osd.group(8)),
                }
            )

        if IDCANCEL_ROUTED_RX.search(line):
            idcancel_routed = True
        if POOL_EXHAUSTED_RX.search(line):
            pool_exhausted_hits.append(line.strip())
        if DELIVERY_FAULT_RX.search(line):
            delivery_fault_hits.append(line.strip())

    # N1 + N3 + R3: Authoritative count of real presented frames & drops STRICTLY from
    # SoakV3PresentSummary, cross-checked against BOTH Alpha backlog recovery AND VP held backlog shed.
    frames_shown = sum(int(s["presented_frames"]) for s in present_summaries)
    summary_dropped_total = sum(summary_drops_by_gen.values())
    summary_scene_repeats = sum(summary_scene_repeats_by_gen.values())
    log_drop_floor = max(sum(player_drops_by_gen.values()), backlog_recovery_drops) + held_backlog_shed_frames
    player_dropped_total = max(summary_dropped_total, log_drop_floor) if summary_has_accounting else log_drop_floor
    total_vc_delivered = sum(vc_delivered_by_run.values()) if vc_has_run_tags else max_vc_delivered
    capture_running = bool(capture_hits) or (total_vc_delivered > 0) or (len(reveals) > 0)
    clean_shutdown_complete = bool(CLEAN_SHUTDOWN_COMPLETE_RX.search(log_text)) and not bool(
        FORCED_SHUTDOWN_RX.search(log_text)
    )
    startup_steady = parse_startup_vs_steady_metrics(log_text)
    return {
        "capture_running": capture_running,
        "capture_hits": capture_hits,
        "frames_shown": frames_shown,
        "present_summaries": present_summaries,
        "summary_has_accounting": summary_has_accounting,
        "summary_dropped_total": summary_dropped_total,
        "summary_queue_depth": summary_queue_depth,
        "summary_queue_depth_by_gen": summary_queue_depth_by_gen,
        "summary_repeated_frames": summary_repeated_frames,
        "summary_repeats_by_gen": summary_repeats_by_gen,
        "summary_scene_repeats": summary_scene_repeats,
        "backlog_log_drop_floor": log_drop_floor,
        "first_live_frame_reveals": reveals,
        "telemetry_sample_count": len(telemetry_samples),
        "gpu_adapter": gpu_adapter,
        "player_dropped_total": player_dropped_total,
        "backlog_recovery_events": backlog_recovery_events,
        "backlog_recovery_drops": backlog_recovery_drops,
        "held_backlog_shed_events": held_backlog_shed_events,
        "held_backlog_shed_frames": held_backlog_shed_frames,
        "render_stall_count": render_stall_count,
        "max_render_cycle_ms": round(max_render_cycle_ms, 3),
        "hard_overflow_hits": hard_overflow_hits,
        "fatal_error_log_hits": fatal_error_log_hits,
        "vc_delivered": total_vc_delivered,
        "vc_delivered_by_run": vc_delivered_by_run,
        "vc_achieved_fps": round(vc_achieved_fps, 3),
        "vc_min_window_fps": round(vc_min_window_fps, 3) if vc_min_window_fps is not None else None,
        "vc_periodic_samples": vc_periodic_samples,
        "vc_expected_fps": round(vc_expected_fps, 3),
        "vc_window_s": round(vc_window_s, 3),
        "vc_behind_frames": vc_behind_frames,
        "vc_max_held_buffers": vc_max_held_buffers,
        "vc_ring_size": vc_ring_size,
        "vc_pool_exhausted": vc_pool_exhausted,
        "output_capture_closed_count": output_capture_closed_count,
        "output_capture_frames": output_capture_frames,
        "output_capture_errors": output_capture_errors,
        "ingress_rejected_total": ingress_rejected_total,
        "ingress_rejected_open_streak": ingress_rejected_open_streak,
        "enhanced_logging_enabled": enhanced_logging_enabled,
        "idcancel_routed": idcancel_routed,
        "osd_panels": osd_panels,
        "pool_exhausted_hits": pool_exhausted_hits,
        "delivery_fault_hits": delivery_fault_hits,
        "clean_shutdown_complete": clean_shutdown_complete,
        "startup_steady": startup_steady,
    }


def verify_source_change_chronology(
    log_text: str,
    init_w: int,
    init_h: int,
    switch_w: int,
    switch_h: int,
) -> Dict[str, object]:
    """M10: Strictly verify chronological order:
      (1) initial format {init_w}x{init_h} logged AND first format shown (frames > 0)
      (2) THEN renderer-side acknowledgement / reconfigure / new generation for {switch_w}x{switch_h}
          (never satisfied by sender-only VirtualCaptureDevice log line alone)
      (3) THEN second format shown (frames > 0) strictly on post-switch generation (or after
          live renderer-side ack without restart — never an old-format frame on step1_gen)
    Ordinary startup can NEVER satisfy all three in strict line order.
    """
    lines = log_text.splitlines()
    init_res_rx = re.compile(rf"\b{int(init_w)}x{int(init_h)}\b")
    switch_res_rx = re.compile(rf"\b{int(switch_w)}x{int(switch_h)}\b")

    init_format_line: Optional[int] = None
    init_format_evidence = ""
    step1_line: Optional[int] = None
    step1_gen = 0
    step1_evidence = ""
    max_presented_before_switch = 0

    # Phase 1: Find initial format evidence AND first live frame shown BEFORE any switch.
    for idx, line in enumerate(lines):
        if init_format_line is None and init_res_rx.search(line):
            init_format_line = idx
            init_format_evidence = line.strip()
        if step1_line is None:
            m_rev = FIRST_LIVE_FRAME_REVEAL_RX.search(line)
            if m_rev:
                step1_line = idx
                step1_gen = int(m_rev.group(1))
                step1_evidence = line.strip()
            else:
                m_tel = ALPHA_TELEMETRY_RX.search(line)
                if m_tel:
                    pres = max(
                        int(m_tel.group(3)),
                        int(m_tel.group(4)) if m_tel.group(4) is not None else 0,
                    )
                    if pres > 0:
                        step1_line = idx
                        step1_gen = int(m_tel.group(1))
                        max_presented_before_switch = pres
                        step1_evidence = line.strip()
        if init_format_line is not None and step1_line is not None:
            break

    if step1_line is None:
        return {
            "ordered_verified": False,
            "reason": "Phase 1 missing: first format never showed a live frame (frames_shown == 0)",
            "init_format_line": init_format_line,
            "step1_first_format_shown_line": None,
            "step2_format_switch_line": None,
            "step3_second_format_shown_line": None,
        }

    # Phase 2: Strictly AFTER step1_line, require renderer-side ack/reconfig/new-gen AND target switch resolution.
    ack_seq2_rx = re.compile(r"Capture video-state acknowledgement:.*?\bsequence=([2-9]\d*|\d{2,})")
    reject_restart_rx = re.compile(
        r"Renderer rejected capture video state update; action=restart renderer|"
        r"Capture video state update was rejected by renderer; restarting renderer"
    )
    virtual_switch_rx = re.compile(
        rf"VirtualCaptureDevice:\s*format switch at frame=\d+ segment=\d+ -> {int(switch_w)}x{int(switch_h)}\b|"
        rf"VirtualCaptureDevice.*(?:format.?switch|switched format).*{int(switch_w)}x{int(switch_h)}\b",
        re.IGNORECASE,
    )
    next_gen_rx = re.compile(
        r"(?:DISPLAY_STATE transition renderer=.*?generation=|Renderer handoff audit: phase=successor-selected generation=)(\d+)"
    )

    sender_switch_line: Optional[int] = None
    sender_switch_evidence = ""
    step2_line: Optional[int] = None
    step2_evidence = ""
    switch_res_seen_after_step1 = False
    switch_triggered_restart = False

    for idx in range(step1_line + 1, len(lines)):
        line = lines[idx]
        if init_format_line is None and init_res_rx.search(line):
            init_format_line = idx
            init_format_evidence = line.strip()

        m_tel = ALPHA_TELEMETRY_RX.search(line)
        if m_tel and int(m_tel.group(1)) == step1_gen:
            pres = max(
                int(m_tel.group(3)),
                int(m_tel.group(4)) if m_tel.group(4) is not None else 0,
            )
            if pres > max_presented_before_switch:
                max_presented_before_switch = pres

        # Track sender switch line (supporting evidence, NOT sufficient alone for Step 2).
        if virtual_switch_rx.search(line):
            if sender_switch_line is None:
                sender_switch_line = idx
                sender_switch_evidence = line.strip()
            switch_res_seen_after_step1 = True
            continue

        is_sender_only = "VirtualCaptureDevice:" in line
        if switch_res_rx.search(line):
            switch_res_seen_after_step1 = True

        # Renderer-side Step 2 evidence (strictly non-sender):
        if not is_sender_only:
            if reject_restart_rx.search(line):
                step2_line = idx
                step2_evidence = line.strip()
                switch_triggered_restart = True
                break
            m_ng = next_gen_rx.search(line)
            if m_ng and int(m_ng.group(1)) > step1_gen:
                step2_line = idx
                step2_evidence = line.strip()
                switch_triggered_restart = True
                break
            if ack_seq2_rx.search(line):
                step2_line = idx
                step2_evidence = line.strip()
                break
            if switch_res_rx.search(line) and re.search(
                r"video.?state|display.?mode|reconfig|renderer|resolution|DISPLAY_STATE",
                line,
                re.IGNORECASE,
            ):
                step2_line = idx
                step2_evidence = line.strip()
                break

    if init_format_line is None or (step2_line is not None and init_format_line >= step2_line):
        return {
            "ordered_verified": False,
            "reason": (
                f"Phase 1 incomplete: initial format {init_w}x{init_h} was not evidenced before format switch"
            ),
            "init_format_line": init_format_line,
            "step1_first_format_shown_line": step1_line,
            "step2_format_switch_line": step2_line,
            "step3_second_format_shown_line": None,
        }

    if step2_line is None:
        return {
            "ordered_verified": False,
            "reason": (
                f"Phase 2 missing: first format ({init_w}x{init_h}) showed at line {step1_line}, "
                f"but no renderer-side acknowledgement/reconfigure/new-generation for {switch_w}x{switch_h} appeared afterward"
            ),
            "init_format_line": init_format_line,
            "step1_first_format_shown_line": step1_line,
            "step1_evidence": step1_evidence,
            "sender_switch_line": sender_switch_line,
            "step2_format_switch_line": None,
            "step3_second_format_shown_line": None,
        }

    # Check if target switch resolution {switch_w}x{switch_h} was logged around the switch
    # (either before/at step2_line or shortly after on the new generation's video-state log).
    if not switch_res_seen_after_step1:
        for idx in range(step2_line, len(lines)):
            if switch_res_rx.search(lines[idx]):
                switch_res_seen_after_step1 = True
                break
    if not switch_res_seen_after_step1:
        return {
            "ordered_verified": False,
            "reason": (
                f"Phase 2 incomplete: renderer event at line {step2_line} had no target {switch_w}x{switch_h} evidence"
            ),
            "init_format_line": init_format_line,
            "step1_first_format_shown_line": step1_line,
            "step2_format_switch_line": step2_line,
            "step2_evidence": step2_evidence,
            "step3_second_format_shown_line": None,
        }

    # Phase 3: Strictly AFTER step2_line, find proof that the NEW format showed real frames (> 0).
    # If Step 2 triggered a restart/new generation, NEVER accept an old-format frame on step1_gen.
    step3_line: Optional[int] = None
    step3_evidence = ""
    for idx in range(step2_line + 1, len(lines)):
        line = lines[idx]
        m_ng = next_gen_rx.search(line)
        if m_ng and int(m_ng.group(1)) > step1_gen:
            switch_triggered_restart = True

        m_rev = FIRST_LIVE_FRAME_REVEAL_RX.search(line)
        if m_rev and int(m_rev.group(1)) > step1_gen:
            step3_line = idx
            step3_evidence = line.strip()
            break

        m_sum = SOAK_PRESENT_SUMMARY_RX.search(line)
        if m_sum and int(m_sum.group(3)) > step1_gen and int(m_sum.group(1)) > 0:
            step3_line = idx
            step3_evidence = line.strip()
            break

        m_tel = ALPHA_TELEMETRY_RX.search(line)
        if m_tel:
            tel_gen = int(m_tel.group(1))
            pres = max(
                int(m_tel.group(3)),
                int(m_tel.group(4)) if m_tel.group(4) is not None else 0,
            )
            if tel_gen > step1_gen and pres > 0:
                step3_line = idx
                step3_evidence = line.strip()
                break
            if not switch_triggered_restart and tel_gen == step1_gen and pres > max_presented_before_switch:
                step3_line = idx
                step3_evidence = line.strip()
                break

    if step3_line is None:
        return {
            "ordered_verified": False,
            "reason": (
                f"Phase 3 missing: renderer switch logged at line {step2_line}, "
                f"but no post-switch frame presentation appeared afterward "
                f"(restart_expected_new_gen={switch_triggered_restart})"
            ),
            "init_format_line": init_format_line,
            "step1_first_format_shown_line": step1_line,
            "step1_evidence": step1_evidence,
            "sender_switch_line": sender_switch_line,
            "step2_format_switch_line": step2_line,
            "step2_evidence": step2_evidence,
            "step3_second_format_shown_line": None,
        }

    ordered_ok = (init_format_line < step2_line) and (step1_line < step2_line < step3_line)
    return {
        "ordered_verified": ordered_ok,
        "reason": "ok" if ordered_ok else "chronological order violation",
        "init_format_line": init_format_line,
        "init_format_evidence": init_format_evidence,
        "step1_first_format_shown_line": step1_line,
        "step1_evidence": step1_evidence,
        "sender_switch_line": sender_switch_line,
        "sender_switch_evidence": sender_switch_evidence,
        "step2_format_switch_line": step2_line,
        "step2_evidence": step2_evidence,
        "step3_second_format_shown_line": step3_line,
        "step3_evidence": step3_evidence,
        "switch_triggered_restart": switch_triggered_restart,
    }


# ---------------------------------------------------------------------------
# Process lifecycle (strictly PID-only)
# ---------------------------------------------------------------------------

@dataclasses.dataclass
class RunResult:
    pid: int
    exit_code: Optional[int]
    closed_method: str
    close_posted: int
    hung: bool
    marker_found: bool
    window_titles: List[str]
    log_offset_start: int
    log_offset_end: int
    log_delta_bytes: int
    capture_running: bool
    frames_shown: int
    present_summaries: List[Dict[str, object]]
    gpu_adapter: str
    player_dropped_total: int
    backlog_recovery_events: int
    render_stall_count: int
    max_render_cycle_ms: float
    hard_overflow_hits: List[str]
    vc_delivered: int
    vc_achieved_fps: float
    vc_expected_fps: float
    vc_window_s: float
    vc_behind_frames: int
    vc_max_held_buffers: int
    vc_ring_size: int
    output_capture_closed_count: int
    output_capture_frames: int
    output_capture_errors: int
    new_crash_files: List[str]
    idcancel_routed: bool
    max_renderer_generation: int
    renderer_generations_seen: List[int]
    extra_restarts: int
    build_identity: Dict[str, object]
    pool_exhausted_hits: List[str]
    delivery_fault_hits: List[str]
    restart_hits: List[Dict[str, str]]
    live_config_hits: List[Dict[str, str]]
    fallback_hits: List[Dict[str, str]]
    keyboard_close_hits: List[Dict[str, str]]
    duration_sec: float
    clean_shutdown_complete: bool = False
    summary_has_accounting: bool = False
    summary_dropped_total: int = 0
    summary_queue_depth: int = 0
    summary_queue_depth_by_gen: Dict[int, int] = dataclasses.field(default_factory=dict)
    summary_repeated_frames: int = 0
    summary_scene_repeats: int = 0
    backlog_recovery_drops: int = 0
    held_backlog_shed_events: int = 0
    held_backlog_shed_frames: int = 0
    ingress_rejected_total: int = 0
    ingress_rejected_open_streak: int = 0
    enhanced_logging_enabled: Optional[bool] = None
    vc_min_window_fps: Optional[float] = None
    fatal_error_dialogs: List[str] = dataclasses.field(default_factory=list)
    fatal_error_log_hits: List[str] = dataclasses.field(default_factory=list)
    startup_steady: Dict[str, object] = dataclasses.field(default_factory=dict)
    archived_log_path: str = ""


def build_child_env(
    virtual_capture_cfg: Optional[str],
    gpu_adapter: str = "",
    output_capture_path: Optional[str] = None,
    output_capture_max_frames: Optional[int] = None,
    shader_cache_dir: Optional[str] = None,
) -> Dict[str, str]:
    env = dict(os.environ)
    if virtual_capture_cfg:
        env["VP_VIRTUAL_CAPTURE_CONFIG"] = os.path.abspath(virtual_capture_cfg)
    else:
        env.pop("VP_VIRTUAL_CAPTURE_CONFIG", None)
    if gpu_adapter:
        env["VP_TEST_ADAPTER"] = gpu_adapter
    else:
        env.pop("VP_TEST_ADAPTER", None)
    if output_capture_path:
        env["VP_VPV_SOAK_OUTPUT_CAPTURE_PATH"] = os.path.abspath(output_capture_path)
        if output_capture_max_frames is not None and output_capture_max_frames > 0:
            env["VP_VPV_SOAK_OUTPUT_CAPTURE_MAX_FRAMES"] = str(int(output_capture_max_frames))
    else:
        env.pop("VP_VPV_SOAK_OUTPUT_CAPTURE_PATH", None)
        env.pop("VP_VPV_SOAK_OUTPUT_CAPTURE_MAX_FRAMES", None)
    if shader_cache_dir:
        env["VP_TEST_SHADER_CACHE_DIR"] = os.path.abspath(shader_cache_dir)
    else:
        env.pop("VP_TEST_SHADER_CACHE_DIR", None)
    return env


def launch_exe(
    exe_path: str,
    virtual_capture_cfg: Optional[str],
    capture_device_name: Optional[str] = None,
    extra_args: Optional[Sequence[str]] = None,
    cwd: Optional[str] = None,
    gpu_adapter: str = "",
    output_capture_path: Optional[str] = None,
    output_capture_max_frames: Optional[int] = None,
    shader_cache_dir: Optional[str] = None,
) -> subprocess.Popen[bytes]:
    env = build_child_env(
        virtual_capture_cfg,
        gpu_adapter=gpu_adapter,
        output_capture_path=output_capture_path,
        output_capture_max_frames=output_capture_max_frames,
        shader_cache_dir=shader_cache_dir,
    )
    work_dir = cwd if cwd else os.path.dirname(os.path.abspath(exe_path))
    cmd = [os.path.abspath(exe_path)]
    if virtual_capture_cfg and capture_device_name:
        cmd.extend(["/capture_device", capture_device_name])
    if extra_args:
        cmd.extend(extra_args)
    return subprocess.Popen(
        cmd,
        env=env,
        cwd=work_dir,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def wait_for_virtual_capture_window(
    pid: int, startup_wait_sec: float, fatal_out: Optional[List[str]] = None
) -> Tuple[bool, List[str]]:
    deadline = time.monotonic() + max(0.5, startup_wait_sec)
    last_titles: List[str] = []
    while time.monotonic() < deadline:
        fatal_hits = find_fatal_error_windows(pid, dismiss=True)
        if fatal_hits:
            if fatal_out is not None:
                fatal_out.extend(fatal_hits)
            return False, last_titles
        windows = enum_windows_for_pid(pid)
        titles = [w.title for w in windows if w.visible and w.title]
        if titles:
            last_titles = titles
        if any(VIRTUAL_CAPTURE_TITLE_MARKER in t for t in titles):
            return True, titles
        time.sleep(0.2)
    return False, last_titles


def wait_for_proof_of_life(
    proc: subprocess.Popen[bytes],
    vp_log_path: str,
    log_snap: LogSnapshot,
    timeout_sec: float,
    min_frames_shown: int,
    fatal_out: Optional[List[str]] = None,
) -> Tuple[bool, List[str]]:
    """Wait until the virtual capture window is visible AND first live frame reveal has fired.
    Authoritative presented_frames count is emitted by SoakV3PresentSummary on renderer stop
    and verified after process exit."""
    _ = min_frames_shown
    deadline = time.monotonic() + max(1.0, timeout_sec)
    marker_found = False
    last_titles: List[str] = []
    while time.monotonic() < deadline:
        fatal_hits = find_fatal_error_windows(proc.pid, dismiss=True)
        if fatal_hits:
            if fatal_out is not None:
                fatal_out.extend(fatal_hits)
            return marker_found, last_titles
        if proc.poll() is not None:
            break
        windows = enum_windows_for_pid(proc.pid)
        titles = [w.title for w in windows if w.visible and w.title]
        if titles:
            last_titles = titles
        if any(VIRTUAL_CAPTURE_TITLE_MARKER in t for t in titles):
            marker_found = True

        log_text, _, _ = read_log_delta(vp_log_path, log_snap)
        pol = parse_proof_of_life(log_text)
        max_gen, _, _ = parse_renderer_generations(log_text)
        if (
            marker_found
            and bool(pol["capture_running"])
            and len(pol["first_live_frame_reveals"]) >= 1  # type: ignore[arg-type]
            and max_gen >= 1
        ):
            return True, last_titles
        time.sleep(0.25)
    return marker_found, last_titles


def close_pid_gracefully(
    proc: subprocess.Popen[bytes],
    close_timeout_sec: float,
    route: str = "wm_close",
    fatal_out: Optional[List[str]] = None,
) -> Tuple[str, bool, int]:
    """Close `proc` by PID only via `route` (`wm_close`, `sc_close`, `shift_escape`) -> terminate -> kill.
    Always checks for and dismisses any 'Fatal error' MessageBox so the run never hangs silently."""
    if proc.poll() is not None:
        return "exited_before_close", False, 0

    fatal_hits = find_fatal_error_windows(proc.pid, dismiss=True)
    if fatal_hits and fatal_out is not None:
        fatal_out.extend(fatal_hits)

    posted = post_close_route_to_pid(proc.pid, route=route)
    deadline = time.monotonic() + max(1.0, close_timeout_sec)
    while time.monotonic() < deadline:
        fatal_hits = find_fatal_error_windows(proc.pid, dismiss=True)
        if fatal_hits and fatal_out is not None:
            fatal_out.extend(fatal_hits)
        if proc.poll() is not None:
            return f"{route}(posted={posted})", False, posted
        time.sleep(0.2)

    hung = True
    wer_hits = find_wer_fault_windows()
    if wer_hits and fatal_out is not None:
        fatal_out.extend(wer_hits)
    try:
        proc.terminate()
    except OSError:
        pass
    term_deadline = time.monotonic() + 5.0
    while time.monotonic() < term_deadline:
        if proc.poll() is not None:
            return f"forced_terminate({route}_posted={posted})", hung, posted
        time.sleep(0.2)

    try:
        proc.kill()
    except OSError:
        pass
    try:
        proc.wait(timeout=5.0)
    except subprocess.TimeoutExpired:
        pass
    return f"forced_kill({route}_posted={posted})", hung, posted


def run_hook_command(
    hook_cmd: str,
    pid: int,
    exe_path: str,
    vp_log_path: str,
    cfg_path: str,
    virtual_capture_cfg: str,
    timeout_sec: float = 60.0,
) -> Dict[str, object]:
    env = build_child_env(virtual_capture_cfg)
    env["VP_SOAK_PID"] = str(pid)
    env["VP_SOAK_EXE_PATH"] = os.path.abspath(exe_path)
    env["VP_SOAK_VP_LOG_PATH"] = os.path.abspath(vp_log_path)
    env["VP_SOAK_CFG_PATH"] = os.path.abspath(cfg_path)
    started = time.monotonic()
    completed = subprocess.run(
        hook_cmd,
        shell=True,
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout_sec,
    )
    elapsed = round(time.monotonic() - started, 3)
    return {
        "cmd": hook_cmd,
        "returncode": completed.returncode,
        "duration_sec": elapsed,
        "stdout_tail": completed.stdout[-1000:],
        "stderr_tail": completed.stderr[-1000:],
    }


def snapshot_crash_artifacts(vp_log_path: str) -> Set[str]:
    """N6: Snapshot existing crash-state text files and .dmp minidumps in the log directory."""
    log_dir = os.path.dirname(os.path.abspath(vp_log_path))
    found: Set[str] = set()
    if not os.path.isdir(log_dir):
        return found
    try:
        for name in os.listdir(log_dir):
            low = name.lower()
            if (
                fnmatch.fnmatch(low, "crash state*.txt")
                or fnmatch.fnmatch(low, "crash-state-*.txt")
                or low.endswith(".dmp")
            ):
                found.add(name)
    except OSError:
        pass
    return found


def archive_leg_log(
    report_path: str,
    scenario_name: str,
    leg_name: str,
    log_text: str,
) -> str:
    """Should-Fix: Copy every cycle / scenario / leg log beside the report so the 10-file
    vp.log rotation never erases audit evidence."""
    if not report_path:
        return ""
    try:
        abs_rep = os.path.abspath(report_path)
        rep_dir = os.path.dirname(abs_rep) or "."
        rep_stem = os.path.splitext(os.path.basename(abs_rep))[0]
        log_dir = os.path.join(rep_dir, f"{rep_stem}_logs")
        os.makedirs(log_dir, exist_ok=True)
        safe_sc = re.sub(r"[^a-zA-Z0-9_.-]", "_", scenario_name)
        safe_leg = re.sub(r"[^a-zA-Z0-9_.-]", "_", leg_name)
        out_path = os.path.join(log_dir, f"{safe_sc}__{safe_leg}.log")
        atomic_write_bytes(out_path, log_text.encode("utf-8", errors="replace"))
        return out_path
    except OSError as exc:
        # Rule 4: never swallow log-archiving failures silently.
        sys.stderr.write(
            f"WARNING: archive_leg_log failed for {scenario_name}/{leg_name} -> {report_path}: {exc}\n"
        )
        return ""


def collect_run_result(
    proc: subprocess.Popen[bytes],
    vp_log_path: str,
    log_snapshot_start: LogSnapshot,
    marker_found: bool,
    window_titles: List[str],
    closed_method: str,
    hung: bool,
    started_monotonic: float,
    close_posted: int = 1,
    require_renderer_identity: bool = True,
    crash_artifacts_before: Optional[Set[str]] = None,
    fatal_error_dialogs: Optional[List[str]] = None,
    report_path: str = "",
    scenario_name: str = "",
    leg_name: str = "",
) -> Tuple[RunResult, str]:
    log_text, log_offset_end, delta_bytes = read_log_delta(
        vp_log_path, log_snapshot_start
    )
    max_gen, gens_seen, _ = parse_renderer_generations(log_text)
    pol = parse_proof_of_life(log_text)
    build_id = parse_build_identity(log_text, require_renderer=require_renderer_identity)
    extra_restarts = max(0, max_gen - 1)
    crash_after = snapshot_crash_artifacts(vp_log_path)
    before_set = crash_artifacts_before if crash_artifacts_before is not None else set()
    new_crash_files = sorted(crash_after - before_set)
    archived = (
        archive_leg_log(report_path, scenario_name, leg_name, log_text)
        if (report_path and scenario_name)
        else ""
    )

    res = RunResult(
        pid=proc.pid,
        exit_code=proc.returncode,
        closed_method=closed_method,
        close_posted=close_posted,
        hung=hung,
        marker_found=marker_found,
        window_titles=window_titles,
        log_offset_start=log_snapshot_start.offset,
        log_offset_end=log_offset_end,
        log_delta_bytes=delta_bytes,
        capture_running=bool(pol["capture_running"]),
        frames_shown=int(pol["frames_shown"]),
        present_summaries=list(pol["present_summaries"]),  # type: ignore[arg-type]
        gpu_adapter=str(pol["gpu_adapter"]),
        player_dropped_total=int(pol["player_dropped_total"]),
        backlog_recovery_events=int(pol["backlog_recovery_events"]),
        render_stall_count=int(pol["render_stall_count"]),
        max_render_cycle_ms=float(pol["max_render_cycle_ms"]),
        hard_overflow_hits=list(pol["hard_overflow_hits"]),  # type: ignore[arg-type]
        vc_delivered=int(pol["vc_delivered"]),
        vc_achieved_fps=float(pol["vc_achieved_fps"]),
        vc_expected_fps=float(pol["vc_expected_fps"]),
        vc_window_s=float(pol["vc_window_s"]),
        vc_behind_frames=int(pol["vc_behind_frames"]),
        vc_max_held_buffers=int(pol["vc_max_held_buffers"]),
        vc_ring_size=int(pol["vc_ring_size"]),
        output_capture_closed_count=int(pol["output_capture_closed_count"]),
        output_capture_frames=int(pol["output_capture_frames"]),
        output_capture_errors=int(pol["output_capture_errors"]),
        new_crash_files=new_crash_files,
        idcancel_routed=bool(pol["idcancel_routed"]),
        max_renderer_generation=max_gen,
        renderer_generations_seen=gens_seen,
        extra_restarts=extra_restarts,
        build_identity=build_id,
        pool_exhausted_hits=list(pol["pool_exhausted_hits"]),  # type: ignore[arg-type]
        delivery_fault_hits=list(pol["delivery_fault_hits"]),  # type: ignore[arg-type]
        restart_hits=scan_patterns(log_text, RESTART_PATTERNS),
        live_config_hits=scan_patterns(log_text, LIVE_CONFIG_APPLY_PATTERNS),
        fallback_hits=scan_patterns(log_text, FALLBACK_FORBIDDEN_PATTERNS),
        keyboard_close_hits=scan_patterns(log_text, KEYBOARD_CLOSE_PATTERNS),
        duration_sec=round(time.monotonic() - started_monotonic, 3),
        clean_shutdown_complete=bool(pol.get("clean_shutdown_complete", False)),
        summary_has_accounting=bool(pol.get("summary_has_accounting", False)),
        summary_dropped_total=int(pol.get("summary_dropped_total", 0)),
        summary_queue_depth=int(pol.get("summary_queue_depth", 0)),
        summary_queue_depth_by_gen=dict(pol.get("summary_queue_depth_by_gen", {})),  # type: ignore[arg-type]
        summary_repeated_frames=int(pol.get("summary_repeated_frames", 0)),
        summary_scene_repeats=int(pol.get("summary_scene_repeats", 0)),
        backlog_recovery_drops=int(pol.get("backlog_recovery_drops", 0)),
        held_backlog_shed_events=int(pol.get("held_backlog_shed_events", 0)),
        held_backlog_shed_frames=int(pol.get("held_backlog_shed_frames", 0)),
        ingress_rejected_total=int(pol.get("ingress_rejected_total", 0)),
        ingress_rejected_open_streak=int(pol.get("ingress_rejected_open_streak", 0)),
        enhanced_logging_enabled=pol.get("enhanced_logging_enabled"),  # type: ignore[arg-type]
        vc_min_window_fps=(
            float(pol["vc_min_window_fps"])
            if pol.get("vc_min_window_fps") is not None
            else None
        ),
        fatal_error_dialogs=list(fatal_error_dialogs or []),
        fatal_error_log_hits=list(pol.get("fatal_error_log_hits", [])),  # type: ignore[arg-type]
        startup_steady=dict(pol.get("startup_steady", {})),  # type: ignore[arg-type]
        archived_log_path=archived,
    )
    return res, log_text


def check_common_run_health(
    res: RunResult,
    args: argparse.Namespace,
    require_marker: bool = True,
    require_no_fallback: bool = True,
) -> List[str]:
    errs: List[str] = []
    if res.fatal_error_dialogs:
        for dlg_msg in res.fatal_error_dialogs:
            errs.append(f"R12/FATAL ERROR WINDOW: {dlg_msg}")
    if res.fatal_error_log_hits:
        errs.append(
            f"R12/FATAL ERROR LOG ({len(res.fatal_error_log_hits)} hit(s)): {res.fatal_error_log_hits[0]}"
        )
    if res.log_delta_bytes <= 0:
        errs.append("vp.log did not grow (log_delta_bytes=0)")
    if res.closed_method == "exited_before_close":
        errs.append("S14 FAILED: process exited prematurely before close signal (exited_before_close)")
    elif res.close_posted < 1:
        errs.append(f"S14 FAILED: close signal posted to 0 windows ({res.closed_method})")
    # N6: Strict clean exit code 0 required (no 0..32 loophole) AND zero new crash state / .dmp files.
    if res.exit_code != 0:
        errs.append(f"N6 FAILED: exit_code={res.exit_code} (expected strictly 0 on clean close)")
    if res.new_crash_files:
        errs.append(f"N6 FAILED: newly created crash artifact(s): {res.new_crash_files}")
    if res.hung:
        errs.append(f"hung=True ({res.closed_method})")
    if require_marker and not res.marker_found:
        errs.append(
            f"missing title marker {VIRTUAL_CAPTURE_TITLE_MARKER!r}; saw {res.window_titles}"
        )
    if require_no_fallback and res.fallback_hits:
        errs.append(f"forbidden fallback hit(s): {len(res.fallback_hits)}")
    if not args.allow_dirty_dev and not bool(res.build_identity.get("ok", False)):
        for issue in res.build_identity.get("issues", []):
            errs.append(f"S13 build identity failure: {issue}")
    if res.pool_exhausted_hits:
        errs.append(f"S9 virtual capture pool exhausted ({len(res.pool_exhausted_hits)} hit(s))")
    if res.delivery_fault_hits:
        errs.append(f"VirtualCaptureDevice delivery fault ({len(res.delivery_fault_hits)} hit(s)): {res.delivery_fault_hits[0]}")
    if res.enhanced_logging_enabled is False:
        errs.append("M9 FAILED: enhanced logging is DISABLED in vp.log (enhanced_logging=0); !ingressLease rejections would be invisible")
    return errs


def check_delivery_accounting(
    res: RunResult,
    max_allowed_ingress_rejects: int = 0,
) -> List[str]:
    """R3 / R7 / M9: Fail when shown (unique submits excluding repeats) + dropped + queued differs from
    delivered, when repeated_frames > frames_shown, when summary_dropped_total omits logged drops/sheds,
    when present_summaries exist with vc_delivered == 0, when an unrecovered !ingressLease rejection
    streak remains open, or when ingress_rejected_total exceeds max_allowed_ingress_rejects."""
    errs: List[str] = []
    if res.ingress_rejected_open_streak > 0:
        errs.append(
            f"M9 FAILED: unrecovered !ingressLease rejection streak open "
            f"(ingress_rejected_open_streak={res.ingress_rejected_open_streak})"
        )
    if res.ingress_rejected_total > max_allowed_ingress_rejects:
        errs.append(
            f"M9 FAILED: ingress_rejected_total={res.ingress_rejected_total} exceeded cap "
            f"{max_allowed_ingress_rejects} (unexpected host !ingressLease rejections)"
        )
    if res.present_summaries and not res.summary_has_accounting:
        errs.append(
            "R3/R7 FAILED: SoakV3PresentSummary is missing dropped_total/queue_depth/repeated_frames fields"
        )
        return errs
    if not res.summary_has_accounting:
        return errs

    log_drop_floor = res.backlog_recovery_drops + res.held_backlog_shed_frames
    if res.summary_dropped_total < log_drop_floor:
        errs.append(
            f"R3/R7 FAILED: summary dropped_total({res.summary_dropped_total}) < "
            f"logged drop floor({log_drop_floor} = backlog {res.backlog_recovery_drops} + shed {res.held_backlog_shed_frames})"
        )
    if res.summary_repeated_frames > res.frames_shown:
        errs.append(
            f"R7 FAILED: repeated_frames({res.summary_repeated_frames}) > presented_frames({res.frames_shown})"
        )
        return errs
    if res.present_summaries and res.vc_delivered <= 0:
        errs.append(
            "R7 FAILED: cannot verify delivery accounting because vc_delivered=0 while present_summaries exist"
        )
        return errs
    if res.vc_delivered > 0:
        if res.summary_queue_depth_by_gen:
            effective_queue_depth = sum(int(v) for v in res.summary_queue_depth_by_gen.values())
        elif res.present_summaries:
            qd_by_gen: Dict[int, int] = {}
            for s in res.present_summaries:
                if "queue_depth" in s and "generation" in s:
                    qd_by_gen[int(s["generation"])] = int(s["queue_depth"])
            effective_queue_depth = sum(qd_by_gen.values()) if len(qd_by_gen) > 1 else res.summary_queue_depth
        else:
            effective_queue_depth = res.summary_queue_depth
        shown_unique = res.frames_shown - res.summary_repeated_frames
        accounted = (
            shown_unique
            + res.summary_dropped_total
            + effective_queue_depth
            + res.ingress_rejected_total
        )
        diff = accounted - res.vc_delivered
        if diff != 0:
            open_note = (
                f", unrecovered_ingress_streak={res.ingress_rejected_open_streak}"
                if res.ingress_rejected_open_streak > 0
                else ""
            )
            errs.append(
                f"R7 FAILED: frame accounting mismatch: "
                f"shown_unique({res.frames_shown}-{res.summary_repeated_frames}={shown_unique}) + "
                f"dropped({res.summary_dropped_total}) + queued({effective_queue_depth}) + "
                f"ingress_rejected({res.ingress_rejected_total}) = {accounted} "
                f"!= delivered({res.vc_delivered}) (diff={diff:+d}{open_note})"
            )
    return errs


def is_slow_integrated_or_software_gpu(adapter_name: str) -> bool:
    low = (adapter_name or "").lower()
    return ("intel" in low) or ("basic render driver" in low) or ("warp" in low)


def check_drop_and_rate_health(
    res: RunResult,
    max_drop_ratio: float = 0.01,
    allow_too_slow_classification: bool = True,
) -> Tuple[List[str], bool, List[str]]:
    """N2: Check player drops, hard overflow, render stalls, and feeder achieved rate / behind frames.

    Returns `(hard_failures, is_too_slow_to_judge, too_slow_reasons)`.
    Never returns clean PASS when drops exceed the derived limit (max(1, ceil(delivered * max_drop_ratio))).
    """
    hard_errs: List[str] = []
    too_slow_reasons: List[str] = []

    # Feeder rate & behind-frame check (independent of GPU speed; always a hard failure if broken).
    if res.vc_delivered >= 15 and res.vc_expected_fps > 0.0 and res.vc_window_s >= 0.5:
        min_fps = 0.90 * res.vc_expected_fps
        if res.vc_achieved_fps < min_fps:
            hard_errs.append(
                f"N2 feeder rate too low: achieved_fps={res.vc_achieved_fps:.3f} < "
                f"90% of expected_fps={res.vc_expected_fps:.3f}"
            )
        if res.vc_min_window_fps is not None and res.vc_min_window_fps < min_fps:
            hard_errs.append(
                f"M17 feeder periodic window dip: min_window_fps={res.vc_min_window_fps:.3f} < "
                f"90% of expected_fps={res.vc_expected_fps:.3f}"
            )
        max_behind = max(2, int(math.ceil(0.02 * res.vc_delivered)))
        if res.vc_behind_frames > max_behind:
            hard_errs.append(
                f"N2 feeder fell behind schedule: behind_frames={res.vc_behind_frames} > {max_behind}"
            )
    if res.ingress_rejected_open_streak > 0:
        hard_errs.append(
            f"M9 FAILED: unrecovered !ingressLease rejection streak open "
            f"(ingress_rejected_open_streak={res.ingress_rejected_open_streak})"
        )

    # Player drop / hard overflow / render stall check.
    denom = max(1, res.vc_delivered, res.frames_shown + res.player_dropped_total)
    drop_limit = max(1, int(math.ceil(denom * max_drop_ratio)))
    drop_ratio = float(res.player_dropped_total) / float(denom)

    player_perf_issues: List[str] = []
    if res.player_dropped_total > drop_limit:
        player_perf_issues.append(
            f"player dropped_total={res.player_dropped_total}/{denom} ({drop_ratio * 100.0:.1f}%) "
            f"> limit {drop_limit} ({max_drop_ratio * 100.0:.1f}%)"
        )
    if res.hard_overflow_hits:
        player_perf_issues.append(f"hard overflow ({len(res.hard_overflow_hits)} hit(s))")
    if res.render_stall_count > 1:
        player_perf_issues.append(
            f"render_stalls={res.render_stall_count} (max_render_cycle_ms={res.max_render_cycle_ms:.1f} ms)"
        )

    if player_perf_issues:
        if (
            allow_too_slow_classification
            and is_slow_integrated_or_software_gpu(res.gpu_adapter)
            and res.max_render_cycle_ms > 50.0
        ):
            too_slow_reasons.append(
                f"TOO_SLOW_TO_JUDGE on GPU '{res.gpu_adapter}': " + "; ".join(player_perf_issues)
            )
        else:
            for issue in player_perf_issues:
                hard_errs.append(f"N2 FAILED (gpu='{res.gpu_adapter}'): {issue}")

    return hard_errs, bool(too_slow_reasons) and not hard_errs, too_slow_reasons


def check_startup_and_steady_health(
    res: RunResult,
    max_drop_ratio: float = 0.01,
    startup_max_first_frame_ms: float = 0.0,
    startup_max_stall_ms: float = 0.0,
    startup_max_drops: int = -1,
    min_steady_sec: float = 0.0,
    require_cold_shader_compile: bool = False,
) -> List[str]:
    """Must-Fix #5: Enforce separate limits on steady play (0 stalls, <= max_drop_ratio against
    steady-window frames, duration >= min_steady_sec) and start-up (always printed)."""
    errs: List[str] = []
    ss = res.startup_steady or {}
    split_basis = str(ss.get("split_basis", "no_reveal")) if isinstance(ss, dict) else "no_reveal"
    startup = ss.get("startup", {}) if isinstance(ss, dict) else {}
    steady = ss.get("steady", {}) if isinstance(ss, dict) else {}

    # Start-up limits (provisional until calibrated from ~20 warm starts on a sound build).
    first_ms = startup.get("time_to_first_picture_ms")
    if startup_max_first_frame_ms > 0.0:
        if first_ms is None:
            errs.append(
                f"STARTUP FAILED: time_to_first_picture_ms missing (no reveal/timestamp; limit={startup_max_first_frame_ms:.1f}ms)"
            )
        elif float(first_ms) > startup_max_first_frame_ms:
            errs.append(
                f"STARTUP FAILED: time_to_first_picture_ms={first_ms:.1f} > limit {startup_max_first_frame_ms:.1f}"
            )
    s_stall = float(startup.get("max_stall_ms", 0.0))
    if startup_max_stall_ms > 0.0 and s_stall > startup_max_stall_ms:
        errs.append(f"STARTUP FAILED: max_stall_ms={s_stall:.1f} > limit {startup_max_stall_ms:.1f}")
    s_drops = int(startup.get("drops", 0))
    if startup_max_drops >= 0 and s_drops > startup_max_drops:
        errs.append(f"STARTUP FAILED: drops={s_drops} > limit {startup_max_drops}")
    if require_cold_shader_compile and int(startup.get("shader_compile_events", 0)) <= 0:
        ambig = int(startup.get("ambiguous_compile_events", 0))
        if ambig > 0:
            errs.append(
                f"COLD CACHE AMBIGUOUS: shader_compile_events=0 but ambiguous_compile_events={ambig} "
                "(Frame 1 cache growth overlapped a worker job or generation change; see ShaderCompileCounter)"
            )
        else:
            errs.append(
                "COLD CACHE FAILED: expected startup shader_compile_events > 0 with empty VP_TEST_SHADER_CACHE_DIR"
            )

    # Steady play: require real reveal split & minimum steady duration when requested.
    st_dur = float(steady.get("duration_sec", 0.0))
    if min_steady_sec > 0.0:
        if split_basis == "no_reveal":
            errs.append(
                f"STEADY FAILED: missing first-live-frame-reveal split (required steady duration >= {min_steady_sec:.1f}s)"
            )
        elif st_dur < min_steady_sec:
            errs.append(
                f"STEADY FAILED: steady duration_sec={st_dur:.2f}s < required {min_steady_sec:.2f}s"
            )

    # Steady play: zero stalls, <= max_drop_ratio drops computed against steady-window frames.
    st_stalls = int(steady.get("stall_count", 0))
    st_drops = int(steady.get("drops", 0))
    if st_stalls > 0:
        errs.append(
            f"STEADY FAILED: stall_count={st_stalls} (max_stall_ms={steady.get('max_stall_ms', 0.0):.1f})"
        )
    if res.vc_expected_fps > 0.0 and st_dur > 0.0:
        steady_denom = max(1, int(round(st_dur * res.vc_expected_fps)), st_drops)
    else:
        steady_denom = max(1, res.frames_shown + st_drops - s_drops)
    drop_limit = max(1, int(math.ceil(steady_denom * max_drop_ratio)))
    if st_drops > drop_limit:
        errs.append(
            f"STEADY FAILED: steady_drops={st_drops}/{steady_denom} > limit {drop_limit} "
            f"(shed={steady.get('held_backlog_shed_frames', 0)}, backlog={steady.get('backlog_recovery_drops', 0)})"
        )
    return errs


def check_proof_of_life_assertions(
    res: RunResult,
    min_frames_shown: int,
    expected_generation: Optional[int] = 1,
    max_allowed_generation: Optional[int] = None,
) -> List[str]:
    """M3 / N1 / N3 / S11 / R3 / R7: Enforce real capture, authoritative SoakV3PresentSummary
    frames_shown (> 0), delivery accounting, and renderer generation count."""
    errs: List[str] = []
    if not res.capture_running:
        errs.append("M3 proof-of-life FAILED: capture never reached CAPTURING / active state")
    if not res.present_summaries:
        errs.append("N1/N3 proof-of-life FAILED: missing SoakV3PresentSummary line in vp.log")
    if res.frames_shown < max(1, min_frames_shown):
        errs.append(
            f"M3/N1 proof-of-life FAILED: presented_frames={res.frames_shown} (required >= {max(1, min_frames_shown)})"
        )
    errs.extend(check_delivery_accounting(res))
    if expected_generation is not None:
        if res.max_renderer_generation != expected_generation:
            errs.append(
                f"M3/S11 FAILED: renderer_generation={res.max_renderer_generation} "
                f"(expected exactly {expected_generation}; seen={res.renderer_generations_seen})"
            )
    else:
        if res.max_renderer_generation < 1:
            errs.append(
                f"M3/S11 FAILED: renderer_generation={res.max_renderer_generation} (expected >= 1; renderer never started)"
            )
        if max_allowed_generation is not None and res.max_renderer_generation > max_allowed_generation:
            errs.append(
                f"S11 FAILED: renderer_generation={res.max_renderer_generation} exceeded bound {max_allowed_generation} "
                f"(extra_restarts={res.extra_restarts})"
            )
    return errs


# ---------------------------------------------------------------------------
# N8: Deployed-folder guard & persistent disk-backed config backup / recovery
# ---------------------------------------------------------------------------

def validate_vpv_cfg_path(cfg_path: str) -> None:
    """R1 / R2 (Must-Fix #1): Strictly accept ONLY `vpv.cfg` for --cfg-path (checking both
    the literal basename and the symlink-resolved realpath basename). Never allow writing
    `[vpv]` into Bill's `VideoProcessor.cfg` or any other file."""
    if not cfg_path or not cfg_path.strip():
        raise RuntimeError("R1/R2 SAFETY REFUSAL: --cfg-path is empty or whitespace.")
    abs_path = os.path.abspath(cfg_path.strip())
    real_path = os.path.realpath(abs_path)
    base = os.path.basename(abs_path).lower()
    real_base = os.path.basename(real_path).lower()
    if base != "vpv.cfg" or real_base != "vpv.cfg":
        raise RuntimeError(
            f"R1/R2 SAFETY REFUSAL: --cfg-path must be named 'vpv.cfg' (and resolve to 'vpv.cfg'), "
            f"got {cfg_path!r} (basename={base!r}, real_basename={real_base!r}). "
            f"Refusing to touch Bill's VideoProcessor.cfg or any other file."
        )


def refuse_deployed_install_folder(*paths: str) -> None:
    """N8 / R13: Refuse to run against a deployed install folder (Program Files / ProgramData / AppData / C:\\Videoprocessor\\vp)."""
    forbidden_roots: List[str] = list(DEPLOYED_PROTECTED_ROOTS)
    for env_key in ("ProgramFiles", "ProgramFiles(x86)", "ProgramData", "LOCALAPPDATA", "APPDATA"):
        val = os.environ.get(env_key, "")
        if val:
            norm = os.path.normcase(os.path.abspath(val))
            if env_key in ("LOCALAPPDATA", "APPDATA"):
                forbidden_roots.append(os.path.join(norm, "programs"))
                forbidden_roots.append(os.path.join(norm, "videoprocessor"))
            else:
                forbidden_roots.append(norm)

    for raw_p in paths:
        if not raw_p:
            continue
        norm_p = os.path.normcase(os.path.realpath(os.path.abspath(raw_p)))
        for root in forbidden_roots:
            root_sep = root.rstrip("\\/") + os.sep
            if norm_p == root or norm_p.startswith(root_sep):
                raise RuntimeError(
                    f"N8 SAFETY REFUSAL: refusing to run against deployed install path {raw_p!r} "
                    f"(matched protected root {root!r}). Run against a local build tree only."
                )


def _backup_sidecar_paths(target_path: str, scope: str = "scenario") -> Tuple[str, str]:
    abs_target = os.path.abspath(target_path)
    tag = re.sub(r"[^a-zA-Z0-9_-]", "_", scope or "scenario")
    return (
        f"{abs_target}.soak_v3_backup.{tag}.meta.json",
        f"{abs_target}.soak_v3_backup.{tag}.orig",
    )


def _recover_single_sidecar(target_path: str, meta_path: str, orig_path: str, label: str) -> Optional[str]:
    if not os.path.isfile(meta_path):
        return None
    with open(meta_path, "r", encoding="utf-8") as f:
        meta = json.load(f)
    existed = bool(meta.get("existed", False))
    if existed:
        if not os.path.isfile(orig_path):
            raise RuntimeError(
                f"N8 backup recovery error ({label}): {meta_path} indicates original existed, "
                f"but {orig_path} is missing"
            )
        with open(orig_path, "rb") as f:
            orig_bytes = f.read()
        atomic_write_bytes(target_path, orig_bytes)
        msg = f"N8 auto-restored stale {label} backup for {os.path.abspath(target_path)} ({len(orig_bytes)} bytes)"
    else:
        if os.path.exists(target_path):
            os.unlink(target_path)
        msg = f"N8 auto-removed stale temp config {os.path.abspath(target_path)} ({label}; did not exist before crash)"
    for p in (orig_path, meta_path):
        try:
            if os.path.exists(p):
                os.unlink(p)
        except OSError:
            pass
    return msg


def recover_stale_disk_backup(target_path: str, scopes: Sequence[str] = ("scenario", "default")) -> Optional[str]:
    """N8: Auto-restore persisted on-disk config backups in LIFO scope order (innermost first, then outer)
    if an earlier harness run crashed/was killed."""
    messages: List[str] = []
    for scope in scopes:
        meta_path, orig_path = _backup_sidecar_paths(target_path, scope=scope)
        msg = _recover_single_sidecar(target_path, meta_path, orig_path, label=scope)
        if msg:
            messages.append(msg)
    # Also clean up legacy unsuffixed sidecar if left by an older harness version.
    abs_target = os.path.abspath(target_path)
    legacy_msg = _recover_single_sidecar(
        target_path,
        abs_target + ".soak_v3_backup.meta.json",
        abs_target + ".soak_v3_backup.orig",
        label="legacy",
    )
    if legacy_msg:
        messages.append(legacy_msg)
    return "; ".join(messages) if messages else None


class DiskBackedFileGuard:
    """N8: Persists original file bytes + metadata to disk beside the target BEFORE any mutation,
    using distinct sidecar names per scope (`default` vs `scenario`) so nested guards never
    collide or clobber an active outer `--default-cfg` guard."""

    def __init__(self, target_path: str, scope: str = "scenario") -> None:
        self.target_path = os.path.abspath(target_path)
        self.scope = scope
        self.meta_path, self.orig_path = _backup_sidecar_paths(self.target_path, scope=scope)
        self.existed = False
        self.original_bytes: Optional[bytes] = None
        self._active = False

    def __enter__(self) -> "DiskBackedFileGuard":
        self.save()
        return self

    def __exit__(self, exc_type, exc_val, exc_tb) -> None:
        self.restore()

    def save(self) -> None:
        if os.path.isfile(self.meta_path):
            _recover_single_sidecar(self.target_path, self.meta_path, self.orig_path, label=self.scope)
        if os.path.exists(self.target_path):
            self.existed = True
            with open(self.target_path, "rb") as f:
                self.original_bytes = f.read()
            atomic_write_bytes(self.orig_path, self.original_bytes)
            sha = hashlib.sha256(self.original_bytes).hexdigest()
        else:
            self.existed = False
            self.original_bytes = None
            sha = None
        meta = {
            "target": self.target_path,
            "scope": self.scope,
            "existed": self.existed,
            "sha256": sha,
            "saved_utc": _dt.datetime.now(_dt.timezone.utc).isoformat(),
        }
        atomic_write_bytes(self.meta_path, (json.dumps(meta, indent=2) + "\n").encode("utf-8"))
        self._active = True

    def restore(self) -> None:
        if not self._active:
            return
        try:
            if self.existed and self.original_bytes is not None:
                atomic_write_bytes(self.target_path, self.original_bytes)
            elif not self.existed and os.path.exists(self.target_path):
                try:
                    os.unlink(self.target_path)
                except OSError:
                    pass
        finally:
            for p in (self.orig_path, self.meta_path):
                try:
                    if os.path.exists(p):
                        os.unlink(p)
                except OSError:
                    pass
            self._active = False


def _backup_file_state(path: str) -> Tuple[bool, Optional[bytes]]:
    if os.path.exists(path):
        with open(path, "rb") as f:
            return True, f.read()
    return False, None


def _restore_file_state(path: str, existed: bool, original_bytes: Optional[bytes]) -> None:
    if existed and original_bytes is not None:
        atomic_write_bytes(path, original_bytes)
    elif not existed and os.path.exists(path):
        try:
            os.unlink(path)
        except OSError:
            pass


def _set_vpv_cfg_original_pathway(original_bytes: Optional[bytes], enabled: bool) -> bytes:
    """S14: Set `[vpv] pipeline_original_pathway: on|off` in vpv.cfg preserving other settings."""
    val = "on" if enabled else "off"
    if not original_bytes:
        return f"[vpv]\npipeline_original_pathway: {val}\n".encode("utf-8")

    text = original_bytes.decode("utf-8", errors="replace")
    lines = text.splitlines()
    out_lines: List[str] = []
    in_vpv = False
    saw_vpv = False
    replaced = False

    for line in lines:
        stripped = line.strip()
        if stripped.startswith("[") and stripped.endswith("]"):
            if in_vpv and not replaced:
                out_lines.append(f"pipeline_original_pathway: {val}")
                replaced = True
            section = stripped[1:-1].strip().lower()
            in_vpv = section == "vpv"
            if in_vpv:
                saw_vpv = True
            out_lines.append(line)
            continue

        if in_vpv and not stripped.startswith("#") and not stripped.startswith(";"):
            sep_idx = -1
            for ch in (":", "="):
                pos = stripped.find(ch)
                if pos >= 0 and (sep_idx < 0 or pos < sep_idx):
                    sep_idx = pos
            if sep_idx >= 0:
                key = stripped[:sep_idx].strip().lower()
                if key == "pipeline_original_pathway":
                    if not replaced:
                        out_lines.append(f"pipeline_original_pathway: {val}")
                        replaced = True
                    continue
        out_lines.append(line)

    if in_vpv and not replaced:
        out_lines.append(f"pipeline_original_pathway: {val}")
        replaced = True
    if not saw_vpv:
        if out_lines and out_lines[-1].strip() != "":
            out_lines.append("")
        out_lines.append("[vpv]")
        out_lines.append(f"pipeline_original_pathway: {val}")

    return ("\n".join(out_lines) + "\n").encode("utf-8")


def _build_custom_virtual_capture_cfg(
    base_bytes: bytes,
    overrides: Dict[str, object],
    strip_keys: Sequence[str] = (),
) -> bytes:
    """Build a virtual capture config (JSON or key=value) with specified overrides & stripped keys."""
    text = base_bytes.decode("utf-8", errors="replace")
    strip_set = {k.lower() for k in strip_keys}
    try:
        parsed = json.loads(text)
    except json.JSONDecodeError:
        parsed = None

    if isinstance(parsed, dict):
        out = {k: v for k, v in parsed.items() if k.lower() not in strip_set}
        for k, v in overrides.items():
            out[k] = v
        return (json.dumps(out, indent=2) + "\n").encode("utf-8")

    override_str = {
        k.lower(): (
            ("true" if v else "false") if isinstance(v, bool) else str(v)
        )
        for k, v in overrides.items()
    }
    seen: Set[str] = set()
    out_lines: List[str] = []
    for line in text.splitlines():
        stripped = line.strip()
        if stripped and not stripped.startswith("#") and ("=" in stripped or ":" in stripped):
            sep = stripped.find("=")
            if sep < 0:
                sep = stripped.find(":")
            key = stripped[:sep].strip().lower()
            if key in strip_set:
                continue
            if key in override_str:
                out_lines.append(f"{key}={override_str[key]}")
                seen.add(key)
                continue
        out_lines.append(line)
    for k, v in override_str.items():
        if k not in seen:
            out_lines.append(f"{k}={v}")
    return ("\n".join(out_lines) + "\n").encode("utf-8")


# ---------------------------------------------------------------------------
# Scenarios
# ---------------------------------------------------------------------------

def wait_for_any_window(
    pid: int, startup_wait_sec: float, fatal_out: Optional[List[str]] = None
) -> List[str]:
    deadline = time.monotonic() + max(0.5, startup_wait_sec)
    while time.monotonic() < deadline:
        fatal_hits = find_fatal_error_windows(pid, dismiss=True)
        if fatal_hits:
            if fatal_out is not None:
                fatal_out.extend(fatal_hits)
            return []
        windows = enum_windows_for_pid(pid)
        titles = [w.title for w in windows if w.visible and w.title]
        if titles:
            return titles
        time.sleep(0.2)
    return []


def _format_startup_steady_note(res: RunResult) -> str:
    ss = res.startup_steady or {}
    if not isinstance(ss, dict):
        return ""
    st = ss.get("startup", {}) or {}
    sd = ss.get("steady", {}) or {}
    first_ms = st.get("time_to_first_picture_ms")
    first_s = f"{first_ms:.0f}ms" if isinstance(first_ms, (int, float)) else "n/a"
    return (
        f"startup(first={first_s}, max_stall={st.get('max_stall_ms', 0.0):.1f}ms, "
        f"drops={st.get('drops', 0)}, compiles={st.get('shader_compile_events', 0)}) "
        f"steady(dur={sd.get('duration_sec', 0.0):.1f}s, stalls={sd.get('stall_count', 0)}, "
        f"drops={sd.get('drops', 0)}, shed={sd.get('held_backlog_shed_frames', 0)})"
    )


def scenario_0_normal_start_no_feeder(args: argparse.Namespace) -> Dict[str, object]:
    """Normal launch without VP_VIRTUAL_CAPTURE_CONFIG must never arm or load the feeder."""
    failures: List[str] = []
    fatal_dialogs: List[str] = []
    process_metrics: List[Dict[str, object]] = []
    crash_before = snapshot_crash_artifacts(args.vp_log)
    log_snap = snapshot_log_state(args.vp_log)
    t0 = time.monotonic()
    proc: Optional[subprocess.Popen[bytes]] = None
    titles: List[str] = []
    closed_method = "not_started"
    close_posted = 0
    hung = False
    try:
        proc = launch_exe(
            args.exe,
            None,
            capture_device_name=None,
            gpu_adapter=args.gpu_adapter,
        )
        titles = wait_for_any_window(proc.pid, args.startup_wait_sec, fatal_out=fatal_dialogs)
        sleep_watching_for_fatal(proc.pid, max(0.5, args.settle_sec), fatal_out=fatal_dialogs)
        after_windows = enum_windows_for_pid(proc.pid)
        after_titles = [w.title for w in after_windows if w.visible and w.title]
        if after_titles:
            titles = after_titles
    except Exception as exc:
        failures.append(f"exception: {exc}")
    finally:
        if proc is not None:
            closed_method, hung, close_posted = close_pid_gracefully(
                proc, args.close_timeout_sec, fatal_out=fatal_dialogs
            )

    if proc is None:
        return {
            "name": "0_normal_start_no_feeder",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": failures or ["process failed to launch"],
            "details": {},
        }

    marker_found = any(VIRTUAL_CAPTURE_TITLE_MARKER in t for t in titles)
    res, delta_text = collect_run_result(
        proc,
        args.vp_log,
        log_snap,
        marker_found,
        titles,
        closed_method,
        hung,
        t0,
        close_posted=close_posted,
        require_renderer_identity=False,
        crash_artifacts_before=crash_before,
        fatal_error_dialogs=fatal_dialogs,
        report_path=args.report,
        scenario_name="0_normal_start_no_feeder",
        leg_name="default",
    )
    feeder_log_hits = scan_patterns(
        delta_text,
        [
            (
                "virtual_capture_armed",
                re.compile(
                    r"VirtualCaptureDevice|VP_VIRTUAL_CAPTURE_CONFIG|\[VIRTUAL CAPTURE\]",
                    re.IGNORECASE,
                ),
            ),
        ],
    )
    failures.extend(check_common_run_health(res, args, require_marker=False, require_no_fallback=True))
    if not titles:
        failures.append("normal start produced no visible window (vacuous check guard)")
    if marker_found:
        failures.append(f"unexpected {VIRTUAL_CAPTURE_TITLE_MARKER} in normal-start title: {titles}")
    if feeder_log_hits:
        failures.append(f"normal start emitted virtual-capture log line(s): {feeder_log_hits}")

    return {
        "name": "0_normal_start_no_feeder",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {"feeder_log_hits": feeder_log_hits, "run": dataclasses.asdict(res)},
    }


def scenario_1_shipped_default_clean_start_stop(args: argparse.Namespace) -> Dict[str, object]:
    """M3 / N1 / N2 / S11: Repeated clean starts/stops (default 20 cycles) with real present count & drop checks."""
    cycles: List[Dict[str, object]] = []
    failures: List[str] = []
    too_slow_notes: List[str] = []
    total_restarts = 0

    for idx in range(1, args.cycles + 1):
        fatal_dialogs: List[str] = []
        crash_before = snapshot_crash_artifacts(args.vp_log)
        log_snap = snapshot_log_state(args.vp_log)
        t0 = time.monotonic()
        proc: Optional[subprocess.Popen[bytes]] = None
        marker_found = False
        titles: List[str] = []
        closed_method = "not_started"
        close_posted = 0
        hung = False
        cycle_failures: List[str] = []
        # Must-Fix #5: Run full steady-play window on cycle 1 (+1.0 s grace matching
        # first-live-frame-reveal+1.0s startup split boundary so steady duration >= args.steady_sec).
        play_sec = max(0.5, args.settle_sec)
        cycle_min_steady_sec = 0.0
        if idx == 1 and args.steady_sec > play_sec:
            play_sec = args.steady_sec + 1.0
            cycle_min_steady_sec = float(args.steady_sec)
        try:
            proc = launch_exe(
                args.exe,
                args.virtual_capture_cfg,
                capture_device_name=args.capture_device,
                gpu_adapter=args.gpu_adapter,
            )
            marker_found, titles = wait_for_proof_of_life(
                proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown,
                fatal_out=fatal_dialogs,
            )
            sleep_watching_for_fatal(proc.pid, play_sec, fatal_out=fatal_dialogs)
        except Exception as exc:
            cycle_failures.append(f"exception: {exc}")
        finally:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(
                    proc, args.close_timeout_sec, route="wm_close", fatal_out=fatal_dialogs
                )

        if proc is None:
            cycle_failures.append("process failed to launch")
            for msg in cycle_failures:
                failures.append(f"cycle {idx}: {msg}")
            cycles.append(
                {
                    "cycle": idx,
                    "extra_restarts": 0,
                    "passed": False,
                    "status": STATUS_FAIL,
                    "failures": cycle_failures,
                    "run": {},
                }
            )
            continue

        res, _ = collect_run_result(
            proc,
            args.vp_log,
            log_snap,
            marker_found,
            titles,
            closed_method,
            hung,
            t0,
            close_posted=close_posted,
            require_renderer_identity=True,
            crash_artifacts_before=crash_before,
            fatal_error_dialogs=fatal_dialogs,
            report_path=args.report,
            scenario_name="1_shipped_default_clean_start_stop",
            leg_name=f"cycle_{idx:02d}",
        )
        total_restarts += res.extra_restarts

        cycle_failures.extend(check_common_run_health(res, args, require_marker=True, require_no_fallback=True))
        cycle_failures.extend(
            check_proof_of_life_assertions(
                res, min_frames_shown=args.min_frames_shown, expected_generation=1
            )
        )
        if res.restart_hits:
            cycle_failures.append(f"unexpected restart log hit(s): {len(res.restart_hits)}")

        drop_hard, cycle_too_slow, cycle_ts_reasons = check_drop_and_rate_health(
            res,
            max_drop_ratio=args.max_drop_ratio,
            allow_too_slow_classification=True,
        )
        cycle_failures.extend(drop_hard)
        cycle_failures.extend(
            check_startup_and_steady_health(
                res,
                max_drop_ratio=args.max_drop_ratio,
                startup_max_first_frame_ms=args.startup_max_first_frame_ms,
                startup_max_stall_ms=args.startup_max_stall_ms,
                startup_max_drops=args.startup_max_drops,
                min_steady_sec=cycle_min_steady_sec,
            )
        )
        if cycle_too_slow:
            for note in cycle_ts_reasons:
                too_slow_notes.append(f"cycle {idx}: {note}")

        for msg in cycle_failures:
            failures.append(f"cycle {idx}: {msg}")

        cycle_status = (
            STATUS_FAIL
            if cycle_failures
            else (STATUS_TOO_SLOW_TO_JUDGE if cycle_too_slow else STATUS_PASS)
        )
        print(f"  [1_clean cycle {idx}/{args.cycles}] {cycle_status} | {_format_startup_steady_note(res)}")
        cycles.append(
            {
                "cycle": idx,
                "extra_restarts": res.extra_restarts,
                "renderer_generation": res.max_renderer_generation,
                "frames_shown": res.frames_shown,
                "player_dropped_total": res.player_dropped_total,
                "held_backlog_shed_frames": res.held_backlog_shed_frames,
                "summary_dropped_total": res.summary_dropped_total,
                "summary_queue_depth": res.summary_queue_depth,
                "summary_repeated_frames": res.summary_repeated_frames,
                "gpu_adapter": res.gpu_adapter,
                "startup_steady": res.startup_steady,
                "status": cycle_status,
                "passed": cycle_status == STATUS_PASS,
                "failures": cycle_failures,
                "too_slow_reasons": cycle_ts_reasons,
                "run": dataclasses.asdict(res),
            }
        )

    if failures:
        status = STATUS_FAIL
    elif too_slow_notes:
        status = STATUS_TOO_SLOW_TO_JUDGE
    else:
        status = STATUS_PASS

    return {
        "name": "1_shipped_default_clean_start_stop",
        "required": True,
        "status": status,
        "extra_restarts": total_restarts,
        "failures": failures,
        "details": {
            "cycles_requested": args.cycles,
            "steady_sec_requested": args.steady_sec,
            "startup_limits_provisional_pending_20_warm_start_baseline": (
                args.startup_max_first_frame_ms <= 0.0
                and args.startup_max_stall_ms <= 0.0
                and args.startup_max_drops < 0
            ),
            "too_slow_reasons": too_slow_notes,
            "reason": too_slow_notes[0] if (status == STATUS_TOO_SLOW_TO_JUDGE and too_slow_notes) else "ok",
            "cycles": cycles,
        },
    }


def scenario_1a_feeder_close_before_capture_starts(args: argparse.Namespace) -> Dict[str, object]:
    """N11: Genuine close BEFORE capture starts (feeder armed & discovered, NO /capture_device, 0 frames delivered)."""
    legs = (
        ("vpv_before_capture_starts_wm_close", False, "wm_close"),
        ("original_before_capture_starts_wm_close", True, "wm_close"),
    )
    leg_results: List[Dict[str, object]] = []
    failures: List[str] = []
    total_restarts = 0

    for leg_name, use_original_pathway, route in legs:
        fatal_dialogs: List[str] = []
        crash_before = snapshot_crash_artifacts(args.vp_log)
        log_snap = snapshot_log_state(args.vp_log)
        t0 = time.monotonic()
        proc: Optional[subprocess.Popen[bytes]] = None
        titles: List[str] = []
        closed_method = "not_started"
        close_posted = 0
        hung = False
        leg_failures: List[str] = []
        with DiskBackedFileGuard(args.cfg_path) as cfg_guard:
            try:
                if use_original_pathway:
                    atomic_write_bytes(
                        args.cfg_path,
                        _set_vpv_cfg_original_pathway(cfg_guard.original_bytes, True),
                    )
                # Arm VP_VIRTUAL_CAPTURE_CONFIG but omit /capture_device so capture NEVER starts.
                proc = launch_exe(
                    args.exe,
                    args.virtual_capture_cfg,
                    capture_device_name=None,
                    gpu_adapter=args.gpu_adapter,
                )
                titles = wait_for_any_window(proc.pid, args.startup_wait_sec, fatal_out=fatal_dialogs)
                time.sleep(0.5)
            except Exception as exc:
                leg_failures.append(f"exception: {exc}")
            finally:
                if proc is not None:
                    closed_method, hung, close_posted = close_pid_gracefully(
                        proc, args.close_timeout_sec, route=route, fatal_out=fatal_dialogs
                    )

        if proc is None:
            leg_failures.append("process failed to launch")
            for msg in leg_failures:
                failures.append(f"{leg_name}: {msg}")
            leg_results.append({"leg": leg_name, "passed": False, "failures": leg_failures})
            continue

        marker_found = any(VIRTUAL_CAPTURE_TITLE_MARKER in t for t in titles)
        res, log_text = collect_run_result(
            proc,
            args.vp_log,
            log_snap,
            marker_found,
            titles,
            closed_method,
            hung,
            t0,
            close_posted=close_posted,
            require_renderer_identity=False,
            crash_artifacts_before=crash_before,
            fatal_error_dialogs=fatal_dialogs,
            report_path=args.report,
            scenario_name="1a_feeder_close_before_capture_starts",
            leg_name=leg_name,
        )
        total_restarts += res.extra_restarts
        leg_failures.extend(
            check_common_run_health(
                res, args, require_marker=False, require_no_fallback=not use_original_pathway
            )
        )
        if not titles:
            leg_failures.append("no visible window appeared before close")
        # R9: Match the exact log line emitted at VpvGuiHost.cpp:2296.
        discoverer_armed = bool(VIRTUAL_FEEDER_ARMED_RX.search(log_text))
        if not discoverer_armed:
            leg_failures.append(
                "N11/R9 FAILED: missing 'VP-V virtual capture feeder ARMED' log line while waiting before capture starts"
            )
        if res.vc_delivered != 0:
            leg_failures.append(
                f"N11 FAILED: expected 0 delivered frames before capture starts, got vc_delivered={res.vc_delivered}"
            )
        if res.frames_shown != 0:
            leg_failures.append(
                f"N11 FAILED: expected 0 presented frames before capture starts, got frames_shown={res.frames_shown}"
            )
        for msg in leg_failures:
            failures.append(f"{leg_name}: {msg}")
        leg_results.append(
            {
                "leg": leg_name,
                "pathway": "original" if use_original_pathway else "vpv",
                "route": route,
                "discoverer_armed": discoverer_armed,
                "passed": len(leg_failures) == 0,
                "failures": leg_failures,
                "run": dataclasses.asdict(res),
            }
        )

    return {
        "name": "1a_feeder_close_before_capture_starts",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": total_restarts,
        "failures": failures,
        "details": {"legs": leg_results},
    }


def scenario_1b_feeder_close_during_startup(args: argparse.Namespace) -> Dict[str, object]:
    """M2 / N11 / S14: Close during early startup right after window appears while capture is starting (VP-V & Original)."""
    legs = (
        ("vpv_during_startup_wm_close", False, "wm_close"),
        ("original_during_startup_wm_close", True, "wm_close"),
    )
    leg_results: List[Dict[str, object]] = []
    failures: List[str] = []
    total_restarts = 0

    for leg_name, use_original_pathway, route in legs:
        fatal_dialogs: List[str] = []
        crash_before = snapshot_crash_artifacts(args.vp_log)
        log_snap = snapshot_log_state(args.vp_log)
        t0 = time.monotonic()
        proc: Optional[subprocess.Popen[bytes]] = None
        marker_found = False
        titles: List[str] = []
        closed_method = "not_started"
        close_posted = 0
        hung = False
        leg_failures: List[str] = []
        with DiskBackedFileGuard(args.cfg_path) as cfg_guard:
            try:
                if use_original_pathway:
                    atomic_write_bytes(
                        args.cfg_path,
                        _set_vpv_cfg_original_pathway(cfg_guard.original_bytes, True),
                    )
                proc = launch_exe(
                    args.exe,
                    args.virtual_capture_cfg,
                    capture_device_name=args.capture_device,
                    gpu_adapter=args.gpu_adapter,
                )
                # Close immediately once the window appears (during startup, before steady playback).
                marker_found, titles = wait_for_virtual_capture_window(
                    proc.pid, args.startup_wait_sec, fatal_out=fatal_dialogs
                )
            except Exception as exc:
                leg_failures.append(f"exception: {exc}")
            finally:
                if proc is not None:
                    closed_method, hung, close_posted = close_pid_gracefully(
                        proc, args.close_timeout_sec, route=route, fatal_out=fatal_dialogs
                    )

        if proc is None:
            leg_failures.append("process failed to launch")
            for msg in leg_failures:
                failures.append(f"{leg_name}: {msg}")
            leg_results.append({"leg": leg_name, "passed": False, "failures": leg_failures})
            continue

        res, log_text = collect_run_result(
            proc,
            args.vp_log,
            log_snap,
            marker_found,
            titles,
            closed_method,
            hung,
            t0,
            close_posted=close_posted,
            require_renderer_identity=False,
            crash_artifacts_before=crash_before,
            fatal_error_dialogs=fatal_dialogs,
            report_path=args.report,
            scenario_name="1b_feeder_close_during_startup",
            leg_name=leg_name,
        )
        total_restarts += res.extra_restarts
        leg_failures.extend(
            check_common_run_health(
                res, args, require_marker=True, require_no_fallback=not use_original_pathway
            )
        )
        orig_confirmed = False
        orig_hits: List[str] = []
        if use_original_pathway:
            orig_confirmed, orig_hits = has_original_pathway_confirmation(log_text)
            if not orig_confirmed:
                leg_failures.append(
                    "S14 FAILED: Original pathway leg did not confirm Original pathway active in vp.log"
                )
        for msg in leg_failures:
            failures.append(f"{leg_name}: {msg}")
        leg_results.append(
            {
                "leg": leg_name,
                "pathway": "original" if use_original_pathway else "vpv",
                "route": route,
                "original_pathway_confirmed": orig_confirmed,
                "original_pathway_hits": orig_hits,
                "passed": len(leg_failures) == 0,
                "failures": leg_failures,
                "run": dataclasses.asdict(res),
            }
        )

    return {
        "name": "1b_feeder_close_during_startup",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": total_restarts,
        "failures": failures,
        "details": {"legs": leg_results},
    }


def scenario_1c_feeder_close_during_playback_routes(args: argparse.Namespace) -> Dict[str, object]:
    """M2 / N7 / S14: Close during active playback across real close routes in VP-V & Original.

    N7 Root Cause Verified:
      - Plain VK_ESCAPE is bound by Bill (VideoProcessorDlg.cpp:571 / VideoProcessor.rc:331)
        to ID_COMMAND_FULLSCREEN_EXIT (exits fullscreen when fullscreen; intentionally a no-op
        when windowed).
      - Real focused Shift+Escape bypasses the plain-Escape accelerator and triggers Windows
        dialog WM_COMMAND(IDCANCEL), which F62 routes through WM_CLOSE on VP-V.
    Both real focused keyboard paths are tested via Win32 SendInput here.
    """
    # Tuple: (leg_name, use_original_pathway, route, escape_probe_mode)
    # escape_probe_mode: "" | "windowed_plain_escape" | "fullscreen_plain_escape"
    legs = (
        ("vpv_active_wm_close", False, "wm_close", ""),
        ("vpv_active_sc_close", False, "sc_close", ""),
        ("vpv_active_shift_escape_real_input", False, "shift_escape", ""),
        ("vpv_active_plain_escape_windowed_stays_open", False, "wm_close", "windowed_plain_escape"),
        ("vpv_active_plain_escape_fullscreen_exits_fullscreen", False, "wm_close", "fullscreen_plain_escape"),
        ("original_active_wm_close", True, "wm_close", ""),
        ("original_active_sc_close", True, "sc_close", ""),
    )
    leg_results: List[Dict[str, object]] = []
    failures: List[str] = []
    too_slow_notes: List[str] = []
    total_restarts = 0

    for leg_name, use_original_pathway, route, escape_probe_mode in legs:
        fatal_dialogs: List[str] = []
        crash_before = snapshot_crash_artifacts(args.vp_log)
        log_snap = snapshot_log_state(args.vp_log)
        t0 = time.monotonic()
        proc: Optional[subprocess.Popen[bytes]] = None
        marker_found = False
        titles: List[str] = []
        closed_method = "not_started"
        close_posted = 0
        hung = False
        plain_esc_detail = ""
        leg_failures: List[str] = []
        with DiskBackedFileGuard(args.cfg_path, scope="scenario") as cfg_guard:
            try:
                if use_original_pathway:
                    atomic_write_bytes(
                        args.cfg_path,
                        _set_vpv_cfg_original_pathway(cfg_guard.original_bytes, True),
                    )
                proc = launch_exe(
                    args.exe,
                    args.virtual_capture_cfg,
                    capture_device_name=args.capture_device,
                    gpu_adapter=args.gpu_adapter,
                )
                marker_found, titles = wait_for_proof_of_life(
                    proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown,
                    fatal_out=fatal_dialogs,
                )
                time.sleep(max(0.5, args.settle_sec))
                if escape_probe_mode == "windowed_plain_escape":
                    sent, plain_esc_detail = send_real_focused_key_to_pid(
                        proc.pid, VK_ESCAPE, with_shift=False
                    )
                    if sent != 1:
                        leg_failures.append(
                            f"N7 FAILED: could not send real focused plain Escape ({plain_esc_detail})"
                        )
                    else:
                        time.sleep(1.0)
                        if proc.poll() is not None:
                            leg_failures.append(
                                f"N7 FAILED: plain Escape in windowed mode exited unexpectedly "
                                f"(exit_code={proc.returncode}); expected Bill's ID_COMMAND_FULLSCREEN_EXIT no-op"
                            )
                elif escape_probe_mode == "fullscreen_plain_escape":
                    # Enter fullscreen via real focused Alt+Enter (Bill's ID_COMMAND_FULLSCREEN_TOGGLE),
                    # then send real focused plain Escape and verify fullscreen exits cleanly without closing app.
                    sent_fs, fs_detail = send_real_focused_key_to_pid(
                        proc.pid, VK_RETURN, with_alt=True
                    )
                    if sent_fs != 1:
                        leg_failures.append(
                            f"N7 FAILED: could not send real focused Alt+Enter for fullscreen ({fs_detail})"
                        )
                    elif not wait_for_fullscreen_state(proc.pid, want_fullscreen=True, timeout_sec=3.0):
                        leg_failures.append(
                            f"N7 FAILED: window did not enter fullscreen after real focused Alt+Enter ({fs_detail})"
                        )
                    else:
                        time.sleep(0.5)
                        sent_esc, esc_detail = send_real_focused_key_to_pid(
                            proc.pid, VK_ESCAPE, with_shift=False
                        )
                        plain_esc_detail = f"alt_enter={fs_detail}; esc={esc_detail}"
                        if sent_esc != 1:
                            leg_failures.append(
                                f"N7 FAILED: could not send real focused plain Escape in fullscreen ({esc_detail})"
                            )
                        elif not wait_for_fullscreen_state(proc.pid, want_fullscreen=False, timeout_sec=3.0):
                            leg_failures.append(
                                f"N7 FAILED: real focused plain Escape did not exit fullscreen ({plain_esc_detail})"
                            )
                        else:
                            time.sleep(0.5)
                            if proc.poll() is not None:
                                leg_failures.append(
                                    f"N7 FAILED: plain Escape in fullscreen closed the app (exit_code={proc.returncode}); "
                                    "expected exit fullscreen only"
                                )
            except Exception as exc:
                leg_failures.append(f"exception: {exc}")
            finally:
                if proc is not None:
                    closed_method, hung, close_posted = close_pid_gracefully(
                        proc, args.close_timeout_sec, route=route, fatal_out=fatal_dialogs
                    )

        if proc is None:
            leg_failures.append("process failed to launch")
            for msg in leg_failures:
                failures.append(f"{leg_name}: {msg}")
            leg_results.append({"leg": leg_name, "passed": False, "status": STATUS_FAIL, "failures": leg_failures})
            continue

        res, log_text = collect_run_result(
            proc,
            args.vp_log,
            log_snap,
            marker_found,
            titles,
            closed_method,
            hung,
            t0,
            close_posted=close_posted,
            require_renderer_identity=True,
            crash_artifacts_before=crash_before,
            fatal_error_dialogs=fatal_dialogs,
            report_path=args.report,
            scenario_name="1c_feeder_close_during_playback_routes",
            leg_name=leg_name,
        )
        total_restarts += res.extra_restarts
        leg_failures.extend(
            check_common_run_health(
                res, args, require_marker=True, require_no_fallback=not use_original_pathway
            )
        )
        # R8: Entering fullscreen creates a separate window and may bump renderer generation to 2.
        if escape_probe_mode == "fullscreen_plain_escape":
            leg_failures.extend(
                check_proof_of_life_assertions(
                    res,
                    min_frames_shown=args.min_frames_shown,
                    expected_generation=None,
                    max_allowed_generation=2,
                )
            )
        else:
            leg_failures.extend(
                check_proof_of_life_assertions(
                    res, min_frames_shown=args.min_frames_shown, expected_generation=1
                )
            )
        if not res.closed_method.startswith(f"{route}("):
            leg_failures.append(
                f"S14 FAILED: expected clean close via {route}, got {res.closed_method}"
            )
        if route == "shift_escape" and not res.idcancel_routed:
            leg_failures.append(
                "N7/F62 FAILED: real focused Shift+Escape did not log 'Dialog cancel (IDCANCEL) routed through the close path'"
            )
        orig_confirmed = False
        orig_hits: List[str] = []
        if use_original_pathway:
            orig_confirmed, orig_hits = has_original_pathway_confirmation(log_text)
            if not orig_confirmed:
                leg_failures.append(
                    "S14 FAILED: Original pathway leg did not confirm Original pathway active in vp.log"
                )
        drop_hard, leg_too_slow, leg_ts_reasons = check_drop_and_rate_health(
            res,
            max_drop_ratio=args.max_drop_ratio,
            allow_too_slow_classification=True,
        )
        leg_failures.extend(drop_hard)
        if leg_too_slow:
            for note in leg_ts_reasons:
                too_slow_notes.append(f"{leg_name}: {note}")
        for msg in leg_failures:
            failures.append(f"{leg_name}: {msg}")
        leg_status = (
            STATUS_FAIL
            if leg_failures
            else (STATUS_TOO_SLOW_TO_JUDGE if leg_too_slow else STATUS_PASS)
        )
        leg_results.append(
            {
                "leg": leg_name,
                "pathway": "original" if use_original_pathway else "vpv",
                "route": route,
                "plain_escape_detail": plain_esc_detail,
                "idcancel_routed": res.idcancel_routed,
                "original_pathway_confirmed": orig_confirmed,
                "original_pathway_hits": orig_hits,
                "status": leg_status,
                "passed": leg_status == STATUS_PASS,
                "failures": leg_failures,
                "too_slow_reasons": leg_ts_reasons,
                "run": dataclasses.asdict(res),
            }
        )

    if failures:
        status = STATUS_FAIL
    elif too_slow_notes:
        status = STATUS_TOO_SLOW_TO_JUDGE
    else:
        status = STATUS_PASS

    return {
        "name": "1c_feeder_close_during_playback_routes",
        "required": True,
        "status": status,
        "extra_restarts": total_restarts,
        "failures": failures,
        "details": {
            "too_slow_reasons": too_slow_notes,
            "reason": too_slow_notes[0] if (status == STATUS_TOO_SLOW_TO_JUDGE and too_slow_notes) else "ok",
            "legs": leg_results,
        },
    }


def scenario_1d_magewell_4k_buffer_limit(args: argparse.Namespace) -> Dict[str, object]:
    """N9 / R11: Live leg at Magewell 4K ring buffer limit (ring_buffer_count=32) at 60 fps
    with a cold start (empty shader cache) and strict held-buffer ceiling (< 32)."""
    if not os.path.isfile(args.virtual_capture_cfg):
        return {
            "name": "1d_magewell_4k_buffer_limit",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": [f"virtual capture config missing: {args.virtual_capture_cfg}"],
            "details": {},
        }

    magewell_limit = 32
    failures: List[str] = []
    fatal_dialogs: List[str] = []
    process_metrics: List[Dict[str, object]] = []
    crash_before = snapshot_crash_artifacts(args.vp_log)
    log_snap = snapshot_log_state(args.vp_log)
    t0 = time.monotonic()
    proc: Optional[subprocess.Popen[bytes]] = None
    marker_found = False
    titles: List[str] = []
    closed_method = "not_started"
    close_posted = 0
    hung = False

    with tempfile.TemporaryDirectory(prefix="vpv_soak1d_coldcache_") as cold_cache_dir:
        with DiskBackedFileGuard(args.virtual_capture_cfg) as vc_guard:
            try:
                # F3-10: Intentionally runs at 640x360@60 to stress the 32-buffer pool limit,
                # NOT 4K pixel throughput (which depends on GPU tier).
                custom_bytes = _build_custom_virtual_capture_cfg(
                    vc_guard.original_bytes or b"",
                    overrides={
                        "width": 640,
                        "height": 360,
                        "fps_num": 60,
                        "fps_den": 1,
                        "pixel_format": "bgra8",
                        "ring_buffer_count": magewell_limit,
                    },
                    strip_keys=("sequence_file", "manifest_file", "format_switch_after_frames", "max_frames"),
                )
                atomic_write_bytes(args.virtual_capture_cfg, custom_bytes)
                proc = launch_exe(
                    args.exe,
                    args.virtual_capture_cfg,
                    capture_device_name=args.capture_device,
                    gpu_adapter=args.gpu_adapter,
                    shader_cache_dir=cold_cache_dir,
                )
                marker_found, titles = wait_for_proof_of_life(
                    proc, args.vp_log, log_snap, max(args.startup_wait_sec, args.cold_startup_limit_sec),
                    args.min_frames_shown, fatal_out=fatal_dialogs,
                )
                sleep_watching_for_fatal(
                    proc.pid, max(2.5, args.settle_sec), fatal_out=fatal_dialogs,
                    vp_log_path=args.vp_log, metrics_out=process_metrics,
                )
            except Exception as exc:
                failures.append(f"exception: {exc}")
            finally:
                if proc is not None:
                    closed_method, hung, close_posted = close_pid_gracefully(
                        proc, args.close_timeout_sec, fatal_out=fatal_dialogs
                    )

    if proc is None:
        return {
            "name": "1d_magewell_4k_buffer_limit",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": failures or ["process failed to launch"],
            "details": {},
        }

    res, _ = collect_run_result(
        proc,
        args.vp_log,
        log_snap,
        marker_found,
        titles,
        closed_method,
        hung,
        t0,
        close_posted=close_posted,
        require_renderer_identity=True,
        crash_artifacts_before=crash_before,
        fatal_error_dialogs=fatal_dialogs,
        report_path=args.report,
        scenario_name="1d_magewell_4k_buffer_limit",
        leg_name="60fps_cold_start",
    )
    failures.extend(check_common_run_health(res, args, require_marker=True, require_no_fallback=True))
    failures.extend(
        check_proof_of_life_assertions(
            res, min_frames_shown=args.min_frames_shown, expected_generation=1
        )
    )
    drop_hard, _, _ = check_drop_and_rate_health(
        res,
        max_drop_ratio=args.max_drop_ratio,
        allow_too_slow_classification=False,
    )
    failures.extend(drop_hard)
    # MEDIUM #5 / BH2 #7: Verify empty VP_TEST_SHADER_CACHE_DIR truly forced a cold shader compile.
    startup_bucket = (res.startup_steady or {}).get("startup", {})
    cold_compiles = int(startup_bucket.get("shader_compile_events", 0))
    ambig_compiles = int(startup_bucket.get("ambiguous_compile_events", 0))
    if cold_compiles <= 0:
        if ambig_compiles > 0:
            failures.append(
                f"COLD CACHE AMBIGUOUS (1d): shader_compile_events=0 but ambiguous_compile_events={ambig_compiles} "
                "(Frame 1 cache growth overlapped a worker job or generation change; see ShaderCompileCounter)"
            )
        else:
            failures.append(
                "COLD CACHE FAILED (1d): expected startup shader_compile_events > 0 with empty VP_TEST_SHADER_CACHE_DIR"
            )
    if res.vc_ring_size != magewell_limit:
        failures.append(
            f"N9 FAILED: VirtualCaptureDevice logged ring_size={res.vc_ring_size} (expected {magewell_limit})"
        )
    if res.vc_max_held_buffers <= 0:
        failures.append(
            "N9 FAILED: max_held_buffers was not observed > 0 in VirtualCaptureDevice delivery stats"
        )
    elif res.vc_max_held_buffers >= magewell_limit:
        failures.append(
            f"N9 FAILED: max_held_buffers={res.vc_max_held_buffers} reached Magewell 4K pool ceiling {magewell_limit}"
        )

    return {
        "name": "1d_magewell_4k_buffer_limit",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {
            "fps": 60,
            "cold_start_empty_shader_cache": True,
            "ring_buffer_limit": magewell_limit,
            "vc_ring_size": res.vc_ring_size,
            "vc_max_held_buffers": res.vc_max_held_buffers,
            "process_metrics": process_metrics,
            "startup_steady": res.startup_steady,
            "run": dataclasses.asdict(res),
        },
    }


def scenario_1e_laptop_holdable_zero_drop(args: argparse.Namespace) -> Dict[str, object]:
    """N2: Laptop-holdable 640x360@30fps leg MUST hold < 1% drops even on Intel UHD Graphics (strict PASS/FAIL)."""
    if not os.path.isfile(args.virtual_capture_cfg):
        return {
            "name": "1e_laptop_holdable_zero_drop",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": [f"virtual capture config missing: {args.virtual_capture_cfg}"],
            "details": {},
        }

    failures: List[str] = []
    fatal_dialogs: List[str] = []
    process_metrics: List[Dict[str, object]] = []
    crash_before = snapshot_crash_artifacts(args.vp_log)
    log_snap = snapshot_log_state(args.vp_log)
    t0 = time.monotonic()
    proc: Optional[subprocess.Popen[bytes]] = None
    marker_found = False
    titles: List[str] = []
    closed_method = "not_started"
    close_posted = 0
    hung = False

    with DiskBackedFileGuard(args.virtual_capture_cfg) as vc_guard:
        try:
            custom_bytes = _build_custom_virtual_capture_cfg(
                vc_guard.original_bytes or b"",
                overrides={
                    "width": 640,
                    "height": 360,
                    "fps_num": 30,
                    "fps_den": 1,
                    "pixel_format": "bgra8",
                    "ring_buffer_count": 48,
                },
                strip_keys=("sequence_file", "manifest_file", "format_switch_after_frames", "max_frames"),
            )
            atomic_write_bytes(args.virtual_capture_cfg, custom_bytes)
            proc = launch_exe(
                args.exe,
                args.virtual_capture_cfg,
                capture_device_name=args.capture_device,
                gpu_adapter=args.gpu_adapter,
            )
            marker_found, titles = wait_for_proof_of_life(
                proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown,
                fatal_out=fatal_dialogs,
            )
            sleep_watching_for_fatal(
                proc.pid, max(3.0, args.settle_sec), fatal_out=fatal_dialogs,
                vp_log_path=args.vp_log, metrics_out=process_metrics,
            )
        except Exception as exc:
            failures.append(f"exception: {exc}")
        finally:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(
                    proc, args.close_timeout_sec, fatal_out=fatal_dialogs
                )

    if proc is None:
        return {
            "name": "1e_laptop_holdable_zero_drop",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": failures or ["process failed to launch"],
            "details": {},
        }

    res, _ = collect_run_result(
        proc,
        args.vp_log,
        log_snap,
        marker_found,
        titles,
        closed_method,
        hung,
        t0,
        close_posted=close_posted,
        require_renderer_identity=True,
        crash_artifacts_before=crash_before,
        fatal_error_dialogs=fatal_dialogs,
        report_path=args.report,
        scenario_name="1e_laptop_holdable_zero_drop",
        leg_name="640x360_30fps",
    )
    failures.extend(check_common_run_health(res, args, require_marker=True, require_no_fallback=True))
    failures.extend(
        check_proof_of_life_assertions(
            res, min_frames_shown=max(15, args.min_frames_shown), expected_generation=1
        )
    )
    # Strict hard gate (allow_too_slow_classification=False): 640x360@30 must hold < 1% drops even on iGPU.
    # Warm-cache leg (no empty VP_TEST_SHADER_CACHE_DIR); cold cache is verified strictly by 1d and 1g.
    drop_hard, _, _ = check_drop_and_rate_health(
        res,
        max_drop_ratio=args.max_drop_ratio,
        allow_too_slow_classification=False,
    )
    failures.extend(drop_hard)

    return {
        "name": "1e_laptop_holdable_zero_drop",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {
            "resolution": "640x360@30",
            "gpu_adapter": res.gpu_adapter,
            "frames_shown": res.frames_shown,
            "player_dropped_total": res.player_dropped_total,
            "max_render_cycle_ms": res.max_render_cycle_ms,
            "process_metrics": process_metrics,
            "run": dataclasses.asdict(res),
        },
    }


def _osd_panels_to_src_rects(
    osd_panels: Sequence[Dict[str, float]],
    frames: Sequence[_stamp_live.CapturedOutputFrame],
    src_w: int,
    src_h: int,
    frame_index: int = 0,
) -> List[_stamp_live.Rect]:
    """M30: Map logged screen-space OSD rectangles back to source pixel coordinates using the
    specified frame's own crop rect (defaults to frame_index=0 when constant)."""
    if not osd_panels or not frames:
        return []
    safe_idx = max(0, min(len(frames) - 1, int(frame_index)))
    return osd_panels_to_src_rects_for_frame(osd_panels, frames[safe_idx], src_w, src_h)


def osd_panels_to_src_rects_for_frame(
    osd_panels: Sequence[Dict[str, float]],
    fr: _stamp_live.CapturedOutputFrame,
    src_w: int,
    src_h: int,
) -> List[_stamp_live.Rect]:
    """Map logged OSD rectangles back to source pixel coordinates for a single captured frame."""
    if not osd_panels:
        return []
    crop_w = fr.crop_x1 - fr.crop_x0
    crop_h = fr.crop_y1 - fr.crop_y0
    if crop_w <= 1.0 or crop_h <= 1.0:
        crop_x0, crop_y0, crop_w, crop_h = 0.0, 0.0, float(fr.width), float(fr.height)
    else:
        crop_x0, crop_y0 = fr.crop_x0, fr.crop_y0
    out: List[_stamp_live.Rect] = []
    for p in osd_panels:
        x0 = int(math.floor((p["x0"] - crop_x0) * float(src_w) / crop_w))
        y0 = int(math.floor((p["y0"] - crop_y0) * float(src_h) / crop_h))
        x1 = int(math.ceil((p["x1"] - crop_x0) * float(src_w) / crop_w))
        y1 = int(math.ceil((p["y1"] - crop_y0) * float(src_h) / crop_h))
        r = _stamp_live.Rect(x0, y0, max(0, x1 - x0), max(0, y1 - y0)).intersect(
            _stamp_live.Rect(0, 0, src_w, src_h)
        )
        if not r.empty():
            out.append(r)
    return out


def check_output_pixel_liveness(
    frames: Sequence[_stamp_live.CapturedOutputFrame],
    min_distinct_frames: int = 2,
    max_black_ratio: float = 0.5,
) -> Tuple[bool, List[str], Dict[str, object]]:
    """M19: Lightweight sampled luma hash & black-frame liveness check so frozen or all-black
    rendered output can never silently pass."""
    errs: List[str] = []
    if not frames:
        return False, ["M19 liveness FAILED: 0 captured frames"], {"distinct_frames": 0, "black_frames": 0}
    hashes: Set[int] = set()
    black_frames = 0
    for fr in frames:
        n = len(fr.luma)
        if n == 0:
            black_frames += 1
            continue
        step = max(1, n // 256)
        h = 0x811C9DC5
        peak = 0
        for i in range(0, n, step):
            v = int(fr.luma[i])
            if v > peak:
                peak = v
            h = ((h ^ v) * 0x01000193) & 0xFFFFFFFF
        hashes.add(h)
        if peak <= 1:
            black_frames += 1
    black_ratio = float(black_frames) / float(len(frames))
    if black_ratio > max_black_ratio:
        errs.append(
            f"M19 liveness FAILED: {black_frames}/{len(frames)} frames ({black_ratio * 100.0:.1f}%) "
            f"are near-black (limit {max_black_ratio * 100.0:.1f}%)"
        )
    if len(frames) >= min_distinct_frames and len(hashes) < min_distinct_frames:
        errs.append(
            f"M19 liveness FAILED: only {len(hashes)} distinct sampled frame hash(es) across "
            f"{len(frames)} frames (required >= {min_distinct_frames})"
        )
    return len(errs) == 0, errs, {
        "frame_count": len(frames),
        "distinct_frames": len(hashes),
        "black_frames": black_frames,
        "black_ratio": round(black_ratio, 4),
    }


def verify_fault_leg_exact_frames(
    leg_name: str,
    check_summary: Dict[str, object],
    injected_frame_ids: Sequence[int],
    freeze_repeat_count: int = 3,
    late_delay_ms: float = 200.0,
    expected_fps: float = 30.0,
) -> Tuple[bool, List[str], Dict[str, object]]:
    """R5 / M1 / M2 / M3: Verify that a negative-control fault leg caught ALL of its OWN injected
    faults at the EXACT injected frame numbers within the captured window, with ZERO unexpected
    same-kind OR cross-kind faults anywhere in the leg."""
    errs: List[str] = []
    decoded_ids = list(check_summary.get("decoded_ids") or [])
    if not decoded_ids:
        return False, [f"R5 FAILED ({leg_name}): 0 decoded frame IDs in capture"], {}
    lo_id = int(min(decoded_ids))
    hi_id = int(max(decoded_ids))
    injected_set = {int(i) for i in injected_frame_ids}
    # BH2 #4: For neg_frozen_frame, only require Frozen for injected IDs where lo_id < i <= hi_id
    # (the transition into `i` was observed before the freeze run). If first_valid_idx lands on the
    # tail of a freeze run at lo_id, do not falsely fail on an incomplete leading freeze.
    if leg_name == "neg_frozen_frame":
        expected_in_window = sorted(i for i in injected_set if lo_id < i <= hi_id)
    else:
        expected_in_window = sorted(i for i in injected_set if lo_id <= i <= hi_id)
    if check_summary.get("faults_truncated"):
        return False, [f"R5 FAILED ({leg_name}): faults_all was truncated; cannot prove exact fault match"], {}
    faults_all = list(check_summary.get("faults_all") or check_summary.get("faults") or [])

    expected_kind_map = {
        "neg_frozen_frame": "Frozen",
        "neg_dropped_frame": "DroppedFrame",
        "neg_mixed_frame": "MixedFrame",
        "neg_late_frame": "LateFrame",
    }
    if leg_name not in expected_kind_map:
        return False, [f"R5 FAILED: unknown fault leg {leg_name!r}"], {}
    expected_kind = expected_kind_map[leg_name]

    # BH2 #1b: Derive expected 2x catch-up recovery window (in source frames) from late_delay_ms
    # & period_ms, AND record measured drain rate from consecutive recovery-tail lateness_ms deltas
    # so we never silently assume 60 Hz 2x drain without logging the real observed drain rate.
    period_ms = 1000.0 / max(1.0, float(expected_fps))
    assumed_drain_ms_per_frame = 0.5 * period_ms
    recovery_frames = (
        int(math.ceil(max(0.0, float(late_delay_ms)) / assumed_drain_ms_per_frame))
        if (leg_name == "neg_late_frame" and late_delay_ms > 0.0)
        else 0
    )
    measured_drain_deltas: List[float] = []
    if leg_name == "neg_late_frame":
        cum_by_fid: Dict[int, float] = {}
        for fl_probe in faults_all:
            if (
                str(fl_probe.get("kind", "")) == "LateFrame"
                and fl_probe.get("late_kind") == "cumulative"
                and isinstance(fl_probe.get("frame_id"), int)
                and isinstance(fl_probe.get("lateness_ms"), (int, float))
            ):
                cum_by_fid[int(fl_probe["frame_id"])] = float(fl_probe["lateness_ms"])
        for fid_k in sorted(cum_by_fid):
            if (fid_k + 1) in cum_by_fid:
                delta_drain = cum_by_fid[fid_k] - cum_by_fid[fid_k + 1]
                measured_drain_deltas.append(delta_drain)
    measured_drain_ms_per_frame: Optional[float] = (
        round(sum(measured_drain_deltas) / len(measured_drain_deltas), 3)
        if measured_drain_deltas
        else None
    )

    matched_ids: Set[int] = set()
    unexpected_ids: Set[int] = set()
    unexpected_cross_faults: List[Dict[str, object]] = []
    ambiguous_ranges: List[List[int]] = []
    recovery_tail_late_ids: List[int] = []
    frozen_drop_matched_ids: List[List[int]] = []

    for fl in faults_all:
        kind = str(fl.get("kind", ""))
        if kind == expected_kind:
            if leg_name == "neg_dropped_frame":
                m_ids = fl.get("missing_frame_ids")
                if isinstance(m_ids, list):
                    for fid in m_ids:
                        if int(fid) in injected_set:
                            matched_ids.add(int(fid))
                        else:
                            unexpected_ids.add(int(fid))
                elif isinstance(fl.get("missing_range"), list) and len(fl["missing_range"]) == 2:
                    r0, r1 = int(fl["missing_range"][0]), int(fl["missing_range"][1])
                    ambiguous_ranges.append([r0, r1])
                else:
                    unexpected_cross_faults.append(fl)
            elif leg_name == "neg_mixed_frame":
                inf = fl.get("inferred_frame_id")
                if isinstance(inf, int):
                    if inf in injected_set:
                        matched_ids.add(inf)
                    else:
                        unexpected_ids.add(inf)
                else:
                    unexpected_cross_faults.append(fl)
            elif leg_name == "neg_late_frame":
                fid = fl.get("frame_id")
                if isinstance(fid, int):
                    if fid in injected_set:
                        matched_ids.add(fid)
                    elif (
                        fl.get("late_kind") == "cumulative"
                        and recovery_frames > 0
                        and any(0 < (fid - src_fid) <= recovery_frames for src_fid in injected_set)
                    ):
                        # M1/M3: Expected cumulative catch-up tail after an injected late frame
                        # draining at the 2x catch-up rate (minRecoveryGap = periodTicks / 2).
                        recovery_tail_late_ids.append(fid)
                    else:
                        unexpected_ids.add(fid)
                else:
                    unexpected_cross_faults.append(fl)
            else:
                fid = fl.get("frame_id")
                if isinstance(fid, int):
                    if fid in injected_set:
                        matched_ids.add(fid)
                    else:
                        unexpected_ids.add(fid)
                else:
                    unexpected_cross_faults.append(fl)
        elif (
            leg_name == "neg_frozen_frame"
            and kind == "UnexpectedRepeat"
            and isinstance(fl.get("frame_id"), int)
            and int(fl["frame_id"]) in injected_set
        ):
            # A real frozen frame repeats the same injected source ID >= 2 times before emitting Frozen.
            continue
        elif (
            leg_name == "neg_frozen_frame"
            and kind == "DroppedFrame"
            and isinstance(fl.get("missing_frame_ids"), list)
        ):
            # M2: write_stamped_vpvseq("frozen", freeze_repeat_count=K) replaces [fid+1..fid+K]
            # with copies of frame[fid], so after the repeats the decoder legitimately jumps from
            # fid -> fid+K+1 and reports DroppedFrame(missing_frame_ids=[fid+1..fid+K]).
            # Whitelist ONLY that exact contiguous ID list for an injected fid in injected_set.
            m_ids_int = [int(x) for x in fl["missing_frame_ids"]]
            prev_fid = fl.get("prev_frame_id")
            exact_frozen_drop = False
            for src_fid in injected_set:
                expected_missing = list(range(src_fid + 1, src_fid + int(freeze_repeat_count) + 1))
                if m_ids_int == expected_missing and (prev_fid is None or int(prev_fid) == src_fid):
                    exact_frozen_drop = True
                    frozen_drop_matched_ids.append(m_ids_int)
                    break
            if not exact_frozen_drop:
                unexpected_cross_faults.append(fl)
        else:
            unexpected_cross_faults.append(fl)

    missing_expected = sorted(set(expected_in_window) - matched_ids)
    if not expected_in_window and not (leg_name == "neg_mixed_frame" and matched_ids):
        errs.append(
            f"R5 FAILED ({leg_name}): no injected {expected_kind} source ID fell in decoded range [{lo_id}..{hi_id}]"
        )
    elif missing_expected:
        errs.append(
            f"R5 FAILED ({leg_name}): missing expected {expected_kind} frame(s) {missing_expected} "
            f"from window {expected_in_window} (matched={sorted(matched_ids)}, "
            f"ambiguous_ranges={ambiguous_ranges}, unexpected={sorted(unexpected_ids)})"
        )
    if ambiguous_ranges:
        errs.append(
            f"R5 FAILED ({leg_name}): ambiguous missing_range(s) {ambiguous_ranges} prevent exact drop proof"
        )
    if unexpected_ids:
        errs.append(
            f"R5 FAILED ({leg_name}): unexpected non-injected {expected_kind} frame(s) at {sorted(unexpected_ids)}"
        )
    if unexpected_cross_faults:
        summary_cross = [
            f"{f.get('kind')}(frame_id={f.get('frame_id', f.get('inferred_frame_id', f.get('missing_frame_ids')))}, slot={f.get('slot')})"
            for f in unexpected_cross_faults[:6]
        ]
        errs.append(
            f"R5 FAILED ({leg_name}): unexpected cross-kind fault(s) ({len(unexpected_cross_faults)}): {summary_cross}"
        )
    if (
        leg_name == "neg_late_frame"
        and len(recovery_tail_late_ids) >= 2
        and (measured_drain_ms_per_frame is None or measured_drain_ms_per_frame <= 0.0)
    ):
        errs.append(
            f"R5 FAILED ({leg_name}): recovery-tail frames observed ({len(recovery_tail_late_ids)}) "
            f"but measured_drain_ms_per_frame={measured_drain_ms_per_frame} (expected positive drain rate)"
        )

    detail = {
        "decoded_range": [lo_id, hi_id],
        "expected_in_window": expected_in_window,
        "matched_injected_ids": sorted(matched_ids),
        "missing_expected_ids": missing_expected,
        "unexpected_fault_ids": sorted(unexpected_ids),
        "unexpected_cross_fault_count": len(unexpected_cross_faults),
        "recovery_tail_late_ids": sorted(recovery_tail_late_ids),
        "frozen_drop_matched_ids": frozen_drop_matched_ids,
        "assumed_drain_ms_per_frame": round(assumed_drain_ms_per_frame, 3) if leg_name == "neg_late_frame" else None,
        "measured_drain_ms_per_frame": measured_drain_ms_per_frame,
    }
    return len(errs) == 0, errs, detail


def discover_output_capture_sessions(base_cap_path: str, log_text: str = "") -> List[str]:
    """M8: Discover VPVOCAP1 session files emitted by SoakOutputCapture for `base_cap_path`:
    session 0 uses `base_cap_path`, session k>=1 uses `<base_cap_path>.gen<k>` (ordered numerically).
    When `log_text` contains matching `SoakV3OutputCapture: closed path=...` lines for this base
    path, those logged paths are AUTHORITATIVE (never merge unlogged stray files from os.listdir).
    Directory scanning is used ONLY when `log_text` is empty (e.g. offline CLI tools)."""
    abs_base = os.path.abspath(base_cap_path)
    base_dir = os.path.dirname(abs_base) or "."
    base_name = os.path.basename(abs_base)
    gen_rx = re.compile(rf"^{re.escape(base_name)}\.gen(\d+)$")

    found_from_log: Dict[int, str] = {}
    if log_text:
        for line in log_text.splitlines():
            m_cap = SOAK_OUTPUT_CAPTURE_CLOSED_RX.search(line)
            if not m_cap:
                continue
            logged_path = m_cap.group(1).strip()
            logged_name = os.path.basename(logged_path)
            sess_idx: Optional[int] = int(m_cap.group(4)) if m_cap.group(4) is not None else None
            if logged_name == base_name:
                sess_idx = 0 if sess_idx is None else sess_idx
            else:
                m_g = gen_rx.match(logged_name)
                if not m_g:
                    continue
                sess_idx = int(m_g.group(1)) if sess_idx is None else sess_idx
            cand = logged_path if os.path.isfile(logged_path) else os.path.join(base_dir, logged_name)
            if os.path.isfile(cand):
                found_from_log[sess_idx] = os.path.abspath(cand)
        if found_from_log:
            return [found_from_log[k] for k in sorted(found_from_log.keys())]

    found: Dict[int, str] = {}
    if os.path.isdir(base_dir):
        try:
            for entry in os.listdir(base_dir):
                full = os.path.join(base_dir, entry)
                if not os.path.isfile(full):
                    continue
                if entry == base_name:
                    found[0] = full
                else:
                    m = gen_rx.match(entry)
                    if m:
                        found[int(m.group(1))] = full
        except OSError:
            pass

    return [found[k] for k in sorted(found.keys())]


def read_vpvocap1_sessions(
    base_cap_path: str,
    log_text: str = "",
) -> Tuple[int, List[_stamp_live.CapturedOutputFrame], List[str]]:
    """Read and concatenate all VPVOCAP1 session files (base + `.gen<N>`) in session order."""
    session_paths = discover_output_capture_sessions(base_cap_path, log_text=log_text)
    if not session_paths:
        raise FileNotFoundError(f"no VPVOCAP1 output capture files found for {base_cap_path}")
    qpc_freq: Optional[int] = None
    all_frames: List[_stamp_live.CapturedOutputFrame] = []
    for sp in session_paths:
        sf, frs = _stamp_live.read_vpvocap1(sp)
        if qpc_freq is None:
            qpc_freq = sf
        elif sf != qpc_freq:
            raise RuntimeError(
                f"VPVOCAP1 qpc_freq mismatch across sessions: {sp} has {sf} != {qpc_freq}"
            )
        all_frames.extend(frs)
    return int(qpc_freq or 1), all_frames, session_paths


def _keep_failed_1f_artifacts(
    report_path: str,
    leg_name: str,
    seq_path: str,
    cap_path: str,
    log_text: str = "",
) -> List[str]:
    """R4 (Must-Fix #3): Keep `.vpvseq` and all `.vpvocap1` / `.gen<N>` sessions beside the report whenever a 1f leg fails."""
    cap_sessions = discover_output_capture_sessions(cap_path, log_text=log_text)
    sources = [seq_path] + (cap_sessions if cap_sessions else [cap_path])
    if not report_path:
        return [p for p in sources if os.path.exists(p)]
    abs_rep = os.path.abspath(report_path)
    rep_dir = os.path.dirname(abs_rep) or "."
    rep_stem = os.path.splitext(os.path.basename(abs_rep))[0]
    dst_dir = os.path.join(rep_dir, f"{rep_stem}_artifacts", f"1f_{leg_name}")
    os.makedirs(dst_dir, exist_ok=True)
    # F4-01: Remove stale `<leg>.vpvocap1*` files from prior failed runs before copying fresh artifacts.
    stale_prefix = f"{os.path.basename(cap_path)}"
    stale_gen_rx = re.compile(rf"^{re.escape(stale_prefix)}\.gen\d+$")
    try:
        for existing_name in os.listdir(dst_dir):
            if existing_name == stale_prefix or stale_gen_rx.match(existing_name):
                existing_p = os.path.join(dst_dir, existing_name)
                if os.path.isfile(existing_p):
                    os.unlink(existing_p)
    except OSError:
        pass
    saved: List[str] = []
    for src in sources:
        if os.path.isfile(src):
            dst = os.path.join(dst_dir, os.path.basename(src))
            shutil.copy2(src, dst)
            saved.append(dst)
    return saved


def scenario_1f_live_stamped_sequence_and_4_negative_faults(args: argparse.Namespace) -> Dict[str, object]:
    """N4 / R4 / R5 / R6: End-to-end live stamped .vpvseq playback -> VPVOCAP1 rendered output capture ->
    SoakV3Stamp decode + real QPC cadence check + 4 live negative fault legs (frozen, dropped, mixed, late).
    Clean leg MUST pass first; otherwise all 4 fault legs are marked NOT_JUDGED.
    Failed leg capture artifacts are ALWAYS kept beside the report."""
    if not os.path.isfile(args.virtual_capture_cfg):
        return {
            "name": "1f_live_stamped_sequence_and_4_negative_faults",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": [f"virtual capture config missing: {args.virtual_capture_cfg}"],
            "details": {},
        }

    src_w, src_h = 640, 360
    fps_num, fps_den = 30, 1
    frame_count = 120  # 4.0 s at 30 fps — plenty of runway after startup reveal

    # Tuple: (leg_name, seq_fault_mode, extra_cfg_overrides, expect_pass, expected_fault_kinds)
    legs: Tuple[Tuple[str, str, Dict[str, object], bool, Tuple[str, ...]], ...] = (
        ("clean_stamped_live", "clean", {}, True, ()),
        ("neg_frozen_frame", "frozen", {}, False, ("Frozen",)),
        ("neg_dropped_frame", "clean", {"drop_every_n": 12}, False, ("DroppedFrame",)),
        ("neg_mixed_frame", "mixed", {}, False, ("MixedFrame",)),
        ("neg_late_frame", "clean", {"late_every_n": 24, "late_delay_ms": 200.0}, False, ("LateFrame",)),
    )

    leg_results: List[Dict[str, object]] = []
    failures: List[str] = []
    total_restarts = 0
    clean_leg_passed = False

    with tempfile.TemporaryDirectory(prefix="vpv_soak1f_") as tmp_dir:
        with DiskBackedFileGuard(args.virtual_capture_cfg) as vc_guard:
            base_vc_bytes = vc_guard.original_bytes or b""
            for leg_name, seq_fault_mode, extra_overrides, expect_pass, expected_kinds in legs:
                # R5: Clean leg must pass first; otherwise mark fault legs NOT_JUDGED.
                if not expect_pass and not clean_leg_passed:
                    leg_results.append(
                        {
                            "leg": leg_name,
                            "expect_pass": False,
                            "expected_fault_kinds": list(expected_kinds),
                            "status": STATUS_NOT_JUDGED,
                            "passed": False,
                            "reason": "Clean leg failed — fault legs cannot be judged",
                            "failures": [],
                        }
                    )
                    continue

                seq_path = os.path.join(tmp_dir, f"{leg_name}.vpvseq")
                cap_path = os.path.join(tmp_dir, f"{leg_name}.vpvocap1")
                freeze_repeat_count = 3
                leg_failures: List[str] = []
                fatal_dialogs: List[str] = []
                process_metrics: List[Dict[str, object]] = []
                check_summary: Dict[str, object] = {}
                exact_match_detail: Dict[str, object] = {}
                kept_artifacts: List[str] = []
                injected_frame_ids: List[int] = []

                # M8: Remove any pre-existing <base> and <base>.gen* files before launching exe.
                for stale_f in discover_output_capture_sessions(cap_path):
                    try:
                        if os.path.exists(stale_f):
                            os.unlink(stale_f)
                    except OSError:
                        pass

                try:
                    seq_meta = _stamp_live.write_stamped_vpvseq(
                        seq_path,
                        width=src_w,
                        height=src_h,
                        fps_num=fps_num,
                        fps_den=fps_den,
                        frame_count=frame_count,
                        fault_mode=seq_fault_mode,
                        fault_every_n=(18 if seq_fault_mode == "frozen" else (12 if seq_fault_mode == "mixed" else 0)),
                        freeze_repeat_count=freeze_repeat_count,
                        mix_alpha=0.30,
                        loop_hint=False,
                    )
                    if leg_name in ("neg_frozen_frame", "neg_mixed_frame"):
                        injected_frame_ids = [int(i) for i in seq_meta.get("injected_indices", [])]
                    elif leg_name == "neg_dropped_frame":
                        every_n = int(extra_overrides.get("drop_every_n", 12))
                        # VirtualCaptureDevice.cpp:1003: ((frameIndex + 1) % dropEveryN) == 0
                        injected_frame_ids = [i for i in range(frame_count) if ((i + 1) % every_n) == 0]
                    elif leg_name == "neg_late_frame":
                        every_n = int(extra_overrides.get("late_every_n", 12))
                        # VirtualCaptureDevice.cpp:1006: ((frameIndex + 1) % lateEveryN) == 0
                        injected_frame_ids = [i for i in range(frame_count) if ((i + 1) % every_n) == 0]
                except Exception as exc:
                    leg_failures.append(f"failed to generate stamped sequence: {exc}")
                    for msg in leg_failures:
                        failures.append(f"{leg_name}: {msg}")
                    leg_results.append({"leg": leg_name, "status": STATUS_FAIL, "passed": False, "failures": leg_failures})
                    continue

                overrides: Dict[str, object] = {
                    "width": src_w,
                    "height": src_h,
                    "fps_num": fps_num,
                    "fps_den": fps_den,
                    "pixel_format": "bgra8",
                    "ring_buffer_count": 48,
                    "sequence_file": seq_path,
                    "loop_sequence": False,
                    "max_frames": frame_count,
                }
                overrides.update(extra_overrides)
                custom_bytes = _build_custom_virtual_capture_cfg(
                    base_vc_bytes,
                    overrides=overrides,
                    strip_keys=(
                        "manifest_file",
                        "format_switch_after_frames",
                        "drop_every_n",
                        "miss_every_n",
                        "late_every_n",
                        "late_delay_ms",
                    ),
                )

                crash_before = snapshot_crash_artifacts(args.vp_log)
                log_snap = snapshot_log_state(args.vp_log)
                t0 = time.monotonic()
                proc: Optional[subprocess.Popen[bytes]] = None
                marker_found = False
                titles: List[str] = []
                closed_method = "not_started"
                close_posted = 0
                hung = False
                try:
                    atomic_write_bytes(args.virtual_capture_cfg, custom_bytes)
                    proc = launch_exe(
                        args.exe,
                        args.virtual_capture_cfg,
                        capture_device_name=args.capture_device,
                        gpu_adapter=args.gpu_adapter,
                        output_capture_path=cap_path,
                        output_capture_max_frames=180,
                    )
                    marker_found, titles = wait_for_proof_of_life(
                        proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown,
                        fatal_out=fatal_dialogs,
                    )
                    # Let the 120-frame (4.0 s) sequence stream through live capture and presentation
                    # (3.2 s post-reveal leaves ~0.8 s margin after startup reveal for tail frames).
                    sleep_watching_for_fatal(
                        proc.pid, 3.2, fatal_out=fatal_dialogs,
                        vp_log_path=args.vp_log, metrics_out=process_metrics,
                    )
                    # F4-06: Poll up to 5.0s for VirtualCaptureDevice phase=complete on slower GPUs.
                    tail_deadline = time.monotonic() + 5.0
                    while time.monotonic() < tail_deadline and proc.poll() is None:
                        delta_tail, _, _ = read_log_delta(args.vp_log, log_snap)
                        if "VirtualCaptureDevice: delivery stats phase=complete" in delta_tail:
                            break
                        sleep_watching_for_fatal(proc.pid, 0.25, fatal_out=fatal_dialogs)
                except Exception as exc:
                    leg_failures.append(f"exception: {exc}")
                finally:
                    if proc is not None:
                        closed_method, hung, close_posted = close_pid_gracefully(
                            proc, args.close_timeout_sec, fatal_out=fatal_dialogs
                        )

                if proc is None:
                    leg_failures.append("process failed to launch")
                    kept_artifacts = _keep_failed_1f_artifacts(args.report, leg_name, seq_path, cap_path)
                    for msg in leg_failures:
                        failures.append(f"{leg_name}: {msg}")
                    leg_results.append(
                        {
                            "leg": leg_name,
                            "status": STATUS_FAIL,
                            "passed": False,
                            "failures": leg_failures,
                            "kept_artifacts": kept_artifacts,
                        }
                    )
                    continue

                res, log_text = collect_run_result(
                    proc,
                    args.vp_log,
                    log_snap,
                    marker_found,
                    titles,
                    closed_method,
                    hung,
                    t0,
                    close_posted=close_posted,
                    require_renderer_identity=True,
                    crash_artifacts_before=crash_before,
                    fatal_error_dialogs=fatal_dialogs,
                    report_path=args.report,
                    scenario_name="1f_live_stamped_sequence_and_4_negative_faults",
                    leg_name=leg_name,
                )
                total_restarts += res.extra_restarts
                leg_failures.extend(
                    check_common_run_health(res, args, require_marker=True, require_no_fallback=True)
                )
                leg_failures.extend(
                    check_proof_of_life_assertions(
                        res, min_frames_shown=max(12, args.min_frames_shown), expected_generation=1
                    )
                )
                if expect_pass:
                    drop_hard, _, _ = check_drop_and_rate_health(
                        res,
                        max_drop_ratio=args.max_drop_ratio,
                        allow_too_slow_classification=False,
                    )
                    leg_failures.extend(drop_hard)

                if res.output_capture_closed_count < 1:
                    leg_failures.append(
                        "N4 FAILED: missing SoakV3OutputCapture: closed summary line in vp.log"
                    )
                if res.output_capture_errors > 0:
                    leg_failures.append(
                        f"N4 FAILED: SoakV3OutputCapture reported errors={res.output_capture_errors} (expected 0)"
                    )

                try:
                    pol = parse_proof_of_life(log_text)
                    qpc_freq, cap_frames, _cap_sessions = read_vpvocap1_sessions(cap_path, log_text=log_text)
                    osd_panels = pol.get("osd_panels", [])  # type: ignore[arg-type]
                    manifest_boxes = _osd_panels_to_src_rects(
                        osd_panels,
                        cap_frames,
                        src_w,
                        src_h,
                    )
                    manifest_boxes_per_frame = None
                    if osd_panels and cap_frames:
                        crop_keys = {
                            (round(fr.crop_x0, 3), round(fr.crop_y0, 3), round(fr.crop_x1, 3), round(fr.crop_y1, 3))
                            for fr in cap_frames
                        }
                        if len(crop_keys) > 1:
                            manifest_boxes_per_frame = [
                                osd_panels_to_src_rects_for_frame(osd_panels, fr, src_w, src_h)
                                for fr in cap_frames
                            ]
                    check_summary = _stamp_live.check_captured_output_sequence(
                        qpc_freq=qpc_freq,
                        frames=cap_frames,
                        expected_fps=float(fps_num) / float(fps_den),
                        src_width=src_w,
                        src_height=src_h,
                        min_decoded=12,
                        manifest_src_boxes=manifest_boxes,
                        manifest_src_boxes_per_frame=manifest_boxes_per_frame,
                    )
                    checker_passed = bool(check_summary.get("passed", False))
                    fault_kinds = list(check_summary.get("fault_kinds", []))
                    if expect_pass:
                        if not checker_passed:
                            leg_failures.append(
                                f"N4 CLEAN LEG FAILED stamp/cadence check: fault_kinds={fault_kinds} "
                                f"faults={check_summary.get('faults', [])[:4]}"
                            )
                        live_ok, live_errs, _live_info = check_output_pixel_liveness(cap_frames)
                        if not live_ok:
                            leg_failures.extend(live_errs)
                    else:
                        if checker_passed:
                            leg_failures.append(
                                f"N4 NEGATIVE CONTROL FAILED: injected fault '{leg_name}' was NOT caught "
                                f"(checker passed on {check_summary.get('captured_count', 0)} captured frames!)"
                            )
                        elif expected_kinds and not any(k in fault_kinds for k in expected_kinds):
                            leg_failures.append(
                                f"N4 NEGATIVE CONTROL MISCLASSIFIED: expected one of {expected_kinds}, "
                                f"got fault_kinds={fault_kinds}"
                            )
                        else:
                            exact_ok, exact_errs, exact_match_detail = verify_fault_leg_exact_frames(
                                leg_name,
                                check_summary,
                                injected_frame_ids,
                                freeze_repeat_count=freeze_repeat_count,
                                late_delay_ms=float(extra_overrides.get("late_delay_ms", 200.0)),
                                expected_fps=float(fps_num) / float(fps_den),
                            )
                            if not exact_ok:
                                leg_failures.extend(exact_errs)
                except Exception as exc:
                    leg_failures.append(f"N4 output capture read/decode error: {exc}")

                # R4 (Must-Fix #3): KEEP capture & sequence files whenever a leg fails; delete only on PASS.
                if leg_failures:
                    kept_artifacts = _keep_failed_1f_artifacts(
                        args.report, leg_name, seq_path, cap_path, log_text=log_text
                    )
                else:
                    if expect_pass:
                        clean_leg_passed = True
                    cleanup_targets = {seq_path, cap_path}
                    cleanup_targets.update(discover_output_capture_sessions(cap_path, log_text=log_text))
                    cleanup_targets.update(discover_output_capture_sessions(cap_path))
                    for tmp_f in sorted(cleanup_targets):
                        try:
                            if os.path.exists(tmp_f):
                                os.unlink(tmp_f)
                        except OSError:
                            pass

                for msg in leg_failures:
                    failures.append(f"{leg_name}: {msg}")
                leg_results.append(
                    {
                        "leg": leg_name,
                        "expect_pass": expect_pass,
                        "expected_fault_kinds": list(expected_kinds),
                        "injected_frame_ids": injected_frame_ids,
                        "exact_frame_match": exact_match_detail,
                        "kept_artifacts": kept_artifacts,
                        "process_metrics": process_metrics,
                        "status": STATUS_PASS if not leg_failures else STATUS_FAIL,
                        "passed": len(leg_failures) == 0,
                        "failures": leg_failures,
                        "stamp_check": check_summary,
                        "run": dataclasses.asdict(res),
                    }
                )

    return {
        "name": "1f_live_stamped_sequence_and_4_negative_faults",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": total_restarts,
        "failures": failures,
        "details": {"clean_leg_passed": clean_leg_passed, "legs": leg_results},
    }


def scenario_1g_empty_shader_cache_cold_start(args: argparse.Namespace) -> Dict[str, object]:
    """Must-Fix #5: Dedicated empty-shader-cache cold-start leg with its own cold startup limit,
    followed by steady-play verification (>= --steady-sec, 0 stalls, <= --max-drop-ratio drops)."""
    failures: List[str] = []
    fatal_dialogs: List[str] = []
    process_metrics: List[Dict[str, object]] = []
    crash_before = snapshot_crash_artifacts(args.vp_log)
    log_snap = snapshot_log_state(args.vp_log)
    t0 = time.monotonic()
    proc: Optional[subprocess.Popen[bytes]] = None
    marker_found = False
    titles: List[str] = []
    closed_method = "not_started"
    close_posted = 0
    hung = False
    steady_sec = max(1.0, float(args.steady_sec))

    with tempfile.TemporaryDirectory(prefix="vpv_soak1g_empty_cache_") as empty_cache_dir:
        try:
            proc = launch_exe(
                args.exe,
                args.virtual_capture_cfg,
                capture_device_name=args.capture_device,
                gpu_adapter=args.gpu_adapter,
                shader_cache_dir=empty_cache_dir,
            )
            marker_found, titles = wait_for_proof_of_life(
                proc,
                args.vp_log,
                log_snap,
                max(args.startup_wait_sec, args.cold_startup_limit_sec),
                args.min_frames_shown,
                fatal_out=fatal_dialogs,
            )
            # +1.0 s grace matches first-live-frame-reveal+1.0s startup split boundary.
            sleep_watching_for_fatal(
                proc.pid, steady_sec + 1.0, fatal_out=fatal_dialogs,
                vp_log_path=args.vp_log, metrics_out=process_metrics,
            )
        except Exception as exc:
            failures.append(f"exception: {exc}")
        finally:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(
                    proc, args.close_timeout_sec, fatal_out=fatal_dialogs
                )

    if proc is None:
        return {
            "name": "1g_empty_shader_cache_cold_start",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": failures or ["process failed to launch"],
            "details": {},
        }

    res, _ = collect_run_result(
        proc,
        args.vp_log,
        log_snap,
        marker_found,
        titles,
        closed_method,
        hung,
        t0,
        close_posted=close_posted,
        require_renderer_identity=True,
        crash_artifacts_before=crash_before,
        fatal_error_dialogs=fatal_dialogs,
        report_path=args.report,
        scenario_name="1g_empty_shader_cache_cold_start",
        leg_name="empty_cache",
    )
    failures.extend(check_common_run_health(res, args, require_marker=True, require_no_fallback=True))
    failures.extend(
        check_proof_of_life_assertions(
            res, min_frames_shown=args.min_frames_shown, expected_generation=1
        )
    )
    # MEDIUM #4: Enforce full drop/rate health in 1g as well as steady-window & cold-cache proof.
    drop_hard, _, _ = check_drop_and_rate_health(
        res,
        max_drop_ratio=args.max_drop_ratio,
        allow_too_slow_classification=False,
    )
    failures.extend(drop_hard)
    # Enforce cold startup limit on time_to_first_picture_ms, cold shader compile proof, and strict steady-play limits.
    cold_limit_ms = float(args.cold_startup_limit_sec) * 1000.0
    failures.extend(
        check_startup_and_steady_health(
            res,
            max_drop_ratio=args.max_drop_ratio,
            startup_max_first_frame_ms=cold_limit_ms,
            startup_max_stall_ms=0.0,
            startup_max_drops=-1,
            min_steady_sec=steady_sec,
            require_cold_shader_compile=True,
        )
    )
    print(f"  [1g_empty_cache] {'PASS' if not failures else 'FAIL'} | {_format_startup_steady_note(res)}")

    return {
        "name": "1g_empty_shader_cache_cold_start",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {
            "cold_startup_limit_sec": args.cold_startup_limit_sec,
            "steady_sec_requested": steady_sec,
            "process_metrics": process_metrics,
            "startup_steady": res.startup_steady,
            "run": dataclasses.asdict(res),
        },
    }


def _read_vpvseq_dims(seq_path: str, base_dir: str) -> Optional[Tuple[int, int]]:
    """Read (defaultWidth, defaultHeight) from a 72-byte VPVSEQ01 header if readable."""
    if not seq_path:
        return None
    cand = seq_path
    if not os.path.isabs(cand) and base_dir:
        joined = os.path.join(base_dir, cand)
        if os.path.isfile(joined):
            cand = joined
    if not os.path.isfile(cand):
        return None
    try:
        with open(cand, "rb") as f:
            raw = f.read(72)
        if len(raw) < 72 or raw[:8] != b"VPVSEQ01":
            return None
        fields = struct.unpack_from("<8sIIIIQQQIIIIII", raw, 0)
        return int(fields[8]), int(fields[9])
    except OSError:
        return None


def _mutate_virtual_capture_config(
    original_bytes: bytes, cfg_path: str = "", switch_delay_sec: float = 4.0
) -> Tuple[bytes, int, int, int, int]:
    """Return `(alt_bytes, init_w, init_h, switch_w, switch_h)` arming mid-stream `format_switch_after_frames`.

    M10 / R10 fix: Because `VirtualCaptureDevice` ignores `format_switch_after_frames` when
    `sequence_file` / `manifest_file` is active, this strips those keys on the temp config.
    And instead of switching at frame 30 (before the first frame is shown), it derives the
    switch frame from fps * switch_delay_sec (default 4.0 s -> 240 frames at 60 fps, ~2 s
    after first shown frame on a warm start) so generation 1 genuinely presents live frames.
    """
    base_dir = os.path.dirname(os.path.abspath(cfg_path)) if cfg_path else ""
    text = original_bytes.decode("utf-8", errors="replace")
    try:
        parsed = json.loads(text)
    except json.JSONDecodeError:
        parsed = None

    if isinstance(parsed, dict):
        swapped = dict(parsed)
        seq_file = str(swapped.pop("sequence_file", "") or "")
        swapped.pop("manifest_file", None)
        seq_dims = _read_vpvseq_dims(seq_file, base_dir)
        init_w = seq_dims[0] if seq_dims else int(swapped.get("width", 1920))
        init_h = seq_dims[1] if seq_dims else int(swapped.get("height", 1080))
        switch_w = 1280 if init_w != 1280 else 1920
        switch_h = 720 if switch_w == 1280 else 1080
        fps_num = int(swapped.get("fps_num", 60) or 60)
        fps_den = max(1, int(swapped.get("fps_den", 1) or 1))
        fps = float(fps_num) / float(fps_den)
        switch_after = max(60, int(round(fps * max(2.0, float(switch_delay_sec)))))
        swapped["width"] = init_w
        swapped["height"] = init_h
        swapped["fps_num"] = fps_num
        swapped["fps_den"] = fps_den
        swapped["format_switch_after_frames"] = switch_after
        swapped["switch_width"] = switch_w
        swapped["switch_height"] = switch_h
        swapped["switch_fps_num"] = 60
        swapped["switch_fps_den"] = 1
        return (json.dumps(swapped, indent=2) + "\n").encode("utf-8"), init_w, init_h, switch_w, switch_h

    lines = text.splitlines()
    init_w = 1920
    init_h = 1080
    fps_num = 60
    fps_den = 1
    seq_file = ""
    for line in lines:
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        sep = stripped.find("=")
        if sep < 0:
            sep = stripped.find(":")
        if sep < 0:
            continue
        key = stripped[:sep].strip().lower()
        val = stripped[sep + 1 :].strip().strip('"').strip("'")
        if key == "width":
            try:
                init_w = int(val)
            except ValueError:
                pass
        elif key == "height":
            try:
                init_h = int(val)
            except ValueError:
                pass
        elif key == "fps_num":
            try:
                fps_num = int(val)
            except ValueError:
                pass
        elif key == "fps_den":
            try:
                fps_den = max(1, int(val))
            except ValueError:
                pass
        elif key == "sequence_file":
            seq_file = val

    seq_dims = _read_vpvseq_dims(seq_file, base_dir)
    if seq_dims:
        init_w, init_h = seq_dims

    switch_w = 1280 if init_w != 1280 else 1920
    switch_h = 720 if switch_w == 1280 else 1080
    fps = float(fps_num) / float(max(1, fps_den))
    switch_after = max(60, int(round(fps * max(2.0, float(switch_delay_sec)))))

    overrides = {
        "width": str(init_w),
        "height": str(init_h),
        "format_switch_after_frames": str(switch_after),
        "switch_width": str(switch_w),
        "switch_height": str(switch_h),
        "switch_fps_num": "60",
        "switch_fps_den": "1",
    }
    stripped_keys = {"sequence_file", "manifest_file"}
    seen = set()
    out_lines: List[str] = []
    for line in lines:
        stripped = line.strip()
        if not stripped.startswith("#") and ("=" in stripped or ":" in stripped):
            sep = stripped.find("=")
            if sep < 0:
                sep = stripped.find(":")
            key = stripped[:sep].strip().lower()
            if key in stripped_keys:
                continue
            if key in overrides:
                out_lines.append(f"{key}={overrides[key]}")
                seen.add(key)
                continue
        out_lines.append(line)
    for k, v in overrides.items():
        if k not in seen:
            out_lines.append(f"{k}={v}")
    return ("\n".join(out_lines) + "\n").encode("utf-8"), init_w, init_h, switch_w, switch_h


def scenario_2_source_change(args: argparse.Namespace) -> Dict[str, object]:
    """M10 / N2 / N8: Strict chronological ordered evidence: first format shown -> switch -> second format shown."""
    if not os.path.isfile(args.virtual_capture_cfg):
        return {
            "name": "2_source_change",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": [f"virtual capture config missing: {args.virtual_capture_cfg}"],
            "details": {},
        }

    failures: List[str] = []
    fatal_dialogs: List[str] = []
    process_metrics: List[Dict[str, object]] = []
    crash_before = snapshot_crash_artifacts(args.vp_log)
    log_snap = snapshot_log_state(args.vp_log)
    t0 = time.monotonic()
    proc: Optional[subprocess.Popen[bytes]] = None
    marker_found = False
    titles: List[str] = []
    closed_method = "not_started"
    close_posted = 0
    hung = False
    init_w = init_h = switch_w = switch_h = 0

    with DiskBackedFileGuard(args.virtual_capture_cfg) as vc_guard:
        orig_bytes = vc_guard.original_bytes or b""
        alt_bytes, init_w, init_h, switch_w, switch_h = _mutate_virtual_capture_config(
            orig_bytes,
            cfg_path=args.virtual_capture_cfg,
            switch_delay_sec=args.source_switch_delay_sec,
        )
        if alt_bytes == orig_bytes:
            return {
                "name": "2_source_change",
                "required": True,
                "status": STATUS_FAIL,
                "extra_restarts": 0,
                "failures": ["config mutation produced identical bytes (alt_bytes == orig_bytes)"],
                "details": {},
            }
        try:
            atomic_write_bytes(args.virtual_capture_cfg, alt_bytes)
            proc = launch_exe(
                args.exe,
                args.virtual_capture_cfg,
                capture_device_name=args.capture_device,
                gpu_adapter=args.gpu_adapter,
            )
            marker_found, titles = wait_for_proof_of_life(
                proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown,
                fatal_out=fatal_dialogs,
            )
            # Wait past source_switch_delay_sec + 3.0 s post-switch presentation margin (covers
            # renderer restart + first-live-frame-reveal + steady frames on generation 2).
            sleep_watching_for_fatal(proc.pid, max(args.source_switch_delay_sec + 3.0, args.settle_sec), fatal_out=fatal_dialogs)
        except Exception as exc:
            failures.append(f"exception: {exc}")
        finally:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(
                    proc, args.close_timeout_sec, fatal_out=fatal_dialogs
                )

    if proc is None:
        return {
            "name": "2_source_change",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": failures or ["process failed to launch"],
            "details": {},
        }

    res, log_text = collect_run_result(
        proc,
        args.vp_log,
        log_snap,
        marker_found,
        titles,
        closed_method,
        hung,
        t0,
        close_posted=close_posted,
        require_renderer_identity=True,
        crash_artifacts_before=crash_before,
        fatal_error_dialogs=fatal_dialogs,
        report_path=args.report,
        scenario_name="2_source_change",
        leg_name="switch",
    )
    chronology = verify_source_change_chronology(log_text, init_w, init_h, switch_w, switch_h)
    gen1_presented = sum(
        int(s.get("presented_frames", 0))
        for s in res.present_summaries
        if int(s.get("generation", 0)) == 1
    )
    if gen1_presented <= 0:
        failures.append(
            f"R10 FAILED: generation 1 presented 0 frames before source switch ({init_w}x{init_h} -> {switch_w}x{switch_h})"
        )

    failures.extend(check_common_run_health(res, args, require_marker=True, require_no_fallback=True))
    failures.extend(
        check_proof_of_life_assertions(
            res,
            min_frames_shown=args.min_frames_shown,
            expected_generation=None,
            max_allowed_generation=1 + args.max_source_change_restarts,
        )
    )
    if not bool(chronology["ordered_verified"]):
        failures.append(f"M10 ordered source-change check FAILED: {chronology['reason']}")

    drop_hard, is_too_slow, ts_reasons = check_drop_and_rate_health(
        res,
        max_drop_ratio=args.max_drop_ratio,
        allow_too_slow_classification=True,
    )
    failures.extend(drop_hard)
    status = (
        STATUS_FAIL
        if failures
        else (STATUS_TOO_SLOW_TO_JUDGE if is_too_slow else STATUS_PASS)
    )

    return {
        "name": "2_source_change",
        "required": True,
        "status": status,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {
            "initial_resolution": f"{init_w}x{init_h}",
            "target_switch_resolution": f"{switch_w}x{switch_h}",
            "chronology": chronology,
            "too_slow_reasons": ts_reasons,
            "reason": ts_reasons[0] if (status == STATUS_TOO_SLOW_TO_JUDGE and ts_reasons) else "ok",
            "run": dataclasses.asdict(res),
        },
    }


def scenario_3_profile_or_rule_switch(args: argparse.Namespace) -> Dict[str, object]:
    if not args.hook_profile_switch:
        return {
            "name": "3_profile_or_rule_switch",
            "required": True,
            "status": STATUS_UNVERIFIED,
            "extra_restarts": 0,
            "failures": [],
            "details": {"reason": "No --hook-profile-switch supplied (not fake-passed)."},
        }

    failures: List[str] = []
    fatal_dialogs: List[str] = []
    hook_info: Dict[str, object] = {}
    crash_before = snapshot_crash_artifacts(args.vp_log)
    log_snap = snapshot_log_state(args.vp_log)
    t0 = time.monotonic()
    proc: Optional[subprocess.Popen[bytes]] = None
    marker_found = False
    titles: List[str] = []
    closed_method = "not_started"
    close_posted = 0
    hung = False
    try:
        proc = launch_exe(
            args.exe,
            args.virtual_capture_cfg,
            capture_device_name=args.capture_device,
            gpu_adapter=args.gpu_adapter,
        )
        marker_found, titles = wait_for_proof_of_life(
            proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown,
            fatal_out=fatal_dialogs,
        )
        hook_info = run_hook_command(
            args.hook_profile_switch,
            proc.pid,
            args.exe,
            args.vp_log,
            args.cfg_path,
            args.virtual_capture_cfg,
        )
        if hook_info["returncode"] != 0:
            failures.append(f"hook exited {hook_info['returncode']}")
        sleep_watching_for_fatal(proc.pid, max(0.5, args.settle_sec), fatal_out=fatal_dialogs)
    except Exception as exc:
        failures.append(f"exception: {exc}")
    finally:
        if proc is not None:
            closed_method, hung, close_posted = close_pid_gracefully(
                proc, args.close_timeout_sec, fatal_out=fatal_dialogs
            )

    if proc is None:
        return {
            "name": "3_profile_or_rule_switch",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": failures or ["process failed to launch"],
            "details": {},
        }

    res, _ = collect_run_result(
        proc,
        args.vp_log,
        log_snap,
        marker_found,
        titles,
        closed_method,
        hung,
        t0,
        close_posted=close_posted,
        require_renderer_identity=True,
        crash_artifacts_before=crash_before,
        fatal_error_dialogs=fatal_dialogs,
        report_path=args.report,
        scenario_name="3_profile_or_rule_switch",
        leg_name="switch",
    )
    failures.extend(check_common_run_health(res, args, require_marker=True, require_no_fallback=True))
    failures.extend(
        check_proof_of_life_assertions(
            res,
            min_frames_shown=args.min_frames_shown,
            expected_generation=None,
            max_allowed_generation=1 + args.max_switch_restarts,
        )
    )
    drop_hard, is_too_slow, ts_reasons = check_drop_and_rate_health(
        res, max_drop_ratio=args.max_drop_ratio, allow_too_slow_classification=True
    )
    failures.extend(drop_hard)
    status = STATUS_FAIL if failures else (STATUS_TOO_SLOW_TO_JUDGE if is_too_slow else STATUS_PASS)

    return {
        "name": "3_profile_or_rule_switch",
        "required": True,
        "status": status,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {
            "hook": hook_info,
            "too_slow_reasons": ts_reasons,
            "reason": ts_reasons[0] if (status == STATUS_TOO_SLOW_TO_JUDGE and ts_reasons) else "ok",
            "run": dataclasses.asdict(res),
        },
    }


def scenario_4_config_edit_and_apply(args: argparse.Namespace) -> Dict[str, object]:
    if not args.hook_config_apply:
        return {
            "name": "4_config_edit_and_apply",
            "required": True,
            "status": STATUS_UNVERIFIED,
            "extra_restarts": 0,
            "failures": [],
            "details": {"reason": "No --hook-config-apply supplied (not fake-passed)."},
        }

    failures: List[str] = []
    fatal_dialogs: List[str] = []
    hook_info: Dict[str, object] = {}
    sig_initial = file_signature(args.cfg_path)
    sig_before_apply: Dict[str, object] = {}
    sig_after_apply: Dict[str, object] = {}
    crash_before = snapshot_crash_artifacts(args.vp_log)
    log_snap = snapshot_log_state(args.vp_log)
    t0 = time.monotonic()
    proc: Optional[subprocess.Popen[bytes]] = None
    marker_found = False
    titles: List[str] = []
    closed_method = "not_started"
    close_posted = 0
    hung = False
    with DiskBackedFileGuard(args.cfg_path):
        try:
            proc = launch_exe(
                args.exe,
                args.virtual_capture_cfg,
                capture_device_name=args.capture_device,
                gpu_adapter=args.gpu_adapter,
            )
            marker_found, titles = wait_for_proof_of_life(
                proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown,
                fatal_out=fatal_dialogs,
            )
            sleep_watching_for_fatal(proc.pid, max(0.5, args.settle_sec), fatal_out=fatal_dialogs)
            sig_before_apply = file_signature(args.cfg_path)
            if sig_before_apply != sig_initial:
                failures.append(
                    f"vpv.cfg mutated BEFORE Apply: initial={sig_initial}, before_apply={sig_before_apply}"
                )
            hook_info = run_hook_command(
                args.hook_config_apply,
                proc.pid,
                args.exe,
                args.vp_log,
                args.cfg_path,
                args.virtual_capture_cfg,
            )
            if hook_info["returncode"] != 0:
                failures.append(f"hook exited {hook_info['returncode']}")
            sleep_watching_for_fatal(proc.pid, max(0.5, args.settle_sec), fatal_out=fatal_dialogs)
            sig_after_apply = file_signature(args.cfg_path)
            if sig_after_apply == sig_before_apply:
                failures.append("vpv.cfg did not change after Apply hook")
        except Exception as exc:
            failures.append(f"exception: {exc}")
        finally:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(
                    proc, args.close_timeout_sec, fatal_out=fatal_dialogs
                )

    if proc is None:
        return {
            "name": "4_config_edit_and_apply",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": failures or ["process failed to launch"],
            "details": {},
        }

    res, _ = collect_run_result(
        proc,
        args.vp_log,
        log_snap,
        marker_found,
        titles,
        closed_method,
        hung,
        t0,
        close_posted=close_posted,
        require_renderer_identity=True,
        crash_artifacts_before=crash_before,
        fatal_error_dialogs=fatal_dialogs,
        report_path=args.report,
        scenario_name="4_config_edit_and_apply",
        leg_name="apply",
    )
    failures.extend(check_common_run_health(res, args, require_marker=True, require_no_fallback=True))
    failures.extend(
        check_proof_of_life_assertions(
            res,
            min_frames_shown=args.min_frames_shown,
            expected_generation=None,
            max_allowed_generation=1 + args.max_switch_restarts,
        )
    )
    drop_hard, is_too_slow, ts_reasons = check_drop_and_rate_health(
        res, max_drop_ratio=args.max_drop_ratio, allow_too_slow_classification=True
    )
    failures.extend(drop_hard)
    status = STATUS_FAIL if failures else (STATUS_TOO_SLOW_TO_JUDGE if is_too_slow else STATUS_PASS)

    return {
        "name": "4_config_edit_and_apply",
        "required": True,
        "status": status,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {
            "sig_initial": sig_initial,
            "sig_before_apply": sig_before_apply,
            "sig_after_apply": sig_after_apply,
            "hook": hook_info,
            "too_slow_reasons": ts_reasons,
            "reason": ts_reasons[0] if (status == STATUS_TOO_SLOW_TO_JUDGE and ts_reasons) else "ok",
            "run": dataclasses.asdict(res),
        },
    }


def scenario_5_damaged_vpv_cfg(args: argparse.Namespace) -> Dict[str, object]:
    corrupt_payload = b"[[[CORRUPT_VPV_CFG\n=broken=line\x00\xff\n"
    failures: List[str] = []
    fatal_dialogs: List[str] = []
    process_metrics: List[Dict[str, object]] = []
    crash_before = snapshot_crash_artifacts(args.vp_log)
    log_snap = snapshot_log_state(args.vp_log)
    t0 = time.monotonic()
    proc: Optional[subprocess.Popen[bytes]] = None
    marker_found = False
    titles: List[str] = []
    closed_method = "not_started"
    close_posted = 0
    hung = False
    with DiskBackedFileGuard(args.cfg_path):
        try:
            atomic_write_bytes(args.cfg_path, corrupt_payload)
            proc = launch_exe(
                args.exe,
                args.virtual_capture_cfg,
                capture_device_name=args.capture_device,
                gpu_adapter=args.gpu_adapter,
            )
            marker_found, titles = wait_for_proof_of_life(
                proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown,
                fatal_out=fatal_dialogs,
            )
            sleep_watching_for_fatal(proc.pid, max(0.5, args.settle_sec), fatal_out=fatal_dialogs)
        except Exception as exc:
            failures.append(f"exception: {exc}")
        finally:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(
                    proc, args.close_timeout_sec, fatal_out=fatal_dialogs
                )

    if proc is None:
        return {
            "name": "5_damaged_vpv_cfg",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": failures or ["process failed to launch"],
            "details": {},
        }

    res, _ = collect_run_result(
        proc,
        args.vp_log,
        log_snap,
        marker_found,
        titles,
        closed_method,
        hung,
        t0,
        close_posted=close_posted,
        require_renderer_identity=True,
        crash_artifacts_before=crash_before,
        fatal_error_dialogs=fatal_dialogs,
        report_path=args.report,
        scenario_name="5_damaged_vpv_cfg",
        leg_name="corrupt",
    )
    failures.extend(check_common_run_health(res, args, require_marker=True, require_no_fallback=True))
    failures.extend(
        check_proof_of_life_assertions(
            res,
            min_frames_shown=args.min_frames_shown,
            expected_generation=None,
            max_allowed_generation=1 + args.max_damaged_cfg_restarts,
        )
    )
    if res.fallback_hits:
        failures.append(
            "Owner 2026-12-24 ruling violation: vp.log contains 'falling back to Original pathway' "
            f"({len(res.fallback_hits)} hit(s))"
        )
    drop_hard, is_too_slow, ts_reasons = check_drop_and_rate_health(
        res, max_drop_ratio=args.max_drop_ratio, allow_too_slow_classification=True
    )
    failures.extend(drop_hard)
    status = STATUS_FAIL if failures else (STATUS_TOO_SLOW_TO_JUDGE if is_too_slow else STATUS_PASS)

    return {
        "name": "5_damaged_vpv_cfg",
        "required": True,
        "status": status,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {
            "too_slow_reasons": ts_reasons,
            "reason": ts_reasons[0] if (status == STATUS_TOO_SLOW_TO_JUDGE and ts_reasons) else "ok",
            "run": dataclasses.asdict(res),
        },
    }


def scenario_6_forced_renderer_failure_retry(args: argparse.Namespace) -> Dict[str, object]:
    if not args.hook_force_renderer_fail:
        return {
            "name": "6_forced_renderer_failure_retry",
            "required": True,
            "status": STATUS_UNVERIFIED,
            "extra_restarts": 0,
            "failures": [],
            "details": {"reason": "No --hook-force-renderer-fail supplied (not fake-passed)."},
        }

    failures: List[str] = []
    fatal_dialogs: List[str] = []
    hook_info: Dict[str, object] = {}
    crash_before = snapshot_crash_artifacts(args.vp_log)
    log_snap = snapshot_log_state(args.vp_log)
    t0 = time.monotonic()
    proc: Optional[subprocess.Popen[bytes]] = None
    marker_found = False
    titles: List[str] = []
    closed_method = "not_started"
    close_posted = 0
    hung = False
    try:
        proc = launch_exe(
            args.exe,
            args.virtual_capture_cfg,
            capture_device_name=args.capture_device,
            gpu_adapter=args.gpu_adapter,
        )
        marker_found, titles = wait_for_proof_of_life(
            proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown,
            fatal_out=fatal_dialogs,
        )
        hook_info = run_hook_command(
            args.hook_force_renderer_fail,
            proc.pid,
            args.exe,
            args.vp_log,
            args.cfg_path,
            args.virtual_capture_cfg,
        )
        if hook_info["returncode"] != 0:
            failures.append(f"hook exited {hook_info['returncode']}")
        sleep_watching_for_fatal(proc.pid, max(1.0, args.settle_sec), fatal_out=fatal_dialogs)
    except Exception as exc:
        failures.append(f"exception: {exc}")
    finally:
        if proc is not None:
            closed_method, hung, close_posted = close_pid_gracefully(
                proc, args.close_timeout_sec, fatal_out=fatal_dialogs
            )

    if proc is None:
        return {
            "name": "6_forced_renderer_failure_retry",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": failures or ["process failed to launch"],
            "details": {},
        }

    res, log_text = collect_run_result(
        proc,
        args.vp_log,
        log_snap,
        marker_found,
        titles,
        closed_method,
        hung,
        t0,
        close_posted=close_posted,
        require_renderer_identity=True,
        crash_artifacts_before=crash_before,
        fatal_error_dialogs=fatal_dialogs,
        report_path=args.report,
        scenario_name="6_forced_renderer_failure_retry",
        leg_name="retry",
    )
    failure_retry_hits = scan_patterns(log_text, RENDERER_FAILURE_RETRY_PATTERNS)

    failures.extend(check_common_run_health(res, args, require_marker=True, require_no_fallback=True))
    failures.extend(
        check_proof_of_life_assertions(
            res,
            min_frames_shown=args.min_frames_shown,
            expected_generation=None,
            max_allowed_generation=1 + args.max_retry_restarts,
        )
    )
    if not failure_retry_hits and res.extra_restarts == 0:
        failures.append(
            "forced renderer failure hook produced no failure/retry event or renderer generation bump in vp.log"
        )
    drop_hard, is_too_slow, ts_reasons = check_drop_and_rate_health(
        res, max_drop_ratio=args.max_drop_ratio, allow_too_slow_classification=True
    )
    failures.extend(drop_hard)
    status = STATUS_FAIL if failures else (STATUS_TOO_SLOW_TO_JUDGE if is_too_slow else STATUS_PASS)

    return {
        "name": "6_forced_renderer_failure_retry",
        "required": True,
        "status": status,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {
            "hook": hook_info,
            "failure_retry_hits": failure_retry_hits,
            "too_slow_reasons": ts_reasons,
            "reason": ts_reasons[0] if (status == STATUS_TOO_SLOW_TO_JUDGE and ts_reasons) else "ok",
            "run": dataclasses.asdict(res),
        },
    }


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(
        description="Soak V3 Stage 1b F2 Restart & Executable Lifecycle Suite"
    )
    p.add_argument("--self-test", action="store_true", help="Run pure-Python unit checks on harness logic and exit")
    p.add_argument("--exe", default="", help="Path to VideoProcessor.exe")
    p.add_argument("--vp-log", default="", help="Path to vp.log")
    p.add_argument("--cfg-path", default="", help="Path to vpv.cfg (strictly vpv.cfg only)")
    p.add_argument(
        "--virtual-capture-cfg",
        default="",
        help="Path to virtual capture config for VP_VIRTUAL_CAPTURE_CONFIG",
    )
    p.add_argument(
        "--capture-device",
        default=DEFAULT_VIRTUAL_CAPTURE_DEVICE,
        help=(
            "Capture device name passed via /capture_device when virtual capture is armed "
            f"(default: {DEFAULT_VIRTUAL_CAPTURE_DEVICE!r})"
        ),
    )
    p.add_argument("--default-cfg", default="", help="Optional shipped default config path")
    p.add_argument("--cycles", type=int, default=20, help="Clean start/stop cycles (default 20)")
    p.add_argument("--min-frames-shown", type=int, default=5, help="Minimum live frames shown for proof of life (default 5)")
    p.add_argument("--startup-wait-sec", type=float, default=15.0)
    p.add_argument("--settle-sec", type=float, default=2.0)
    p.add_argument("--steady-sec", type=float, default=20.0, help="Minimum steady-play duration in seconds (default 20.0)")
    p.add_argument("--cold-startup-limit-sec", type=float, default=15.0, help="Cold empty-shader-cache startup limit in seconds (default 15.0)")
    p.add_argument("--startup-max-first-frame-ms", type=float, default=0.0, help="Optional warm-start first-picture limit (0 = print-only provisional)")
    p.add_argument("--startup-max-stall-ms", type=float, default=0.0, help="Optional warm-start max stall limit (0 = print-only provisional)")
    p.add_argument("--startup-max-drops", type=int, default=-1, help="Optional warm-start drop limit (-1 = print-only provisional)")
    p.add_argument("--source-switch-delay-sec", type=float, default=4.0, help="Source-change switch delay in seconds from start (~2 s after first frame)")
    p.add_argument("--close-timeout-sec", type=float, default=15.0)
    p.add_argument("--max-source-change-restarts", type=int, default=1)
    p.add_argument("--max-switch-restarts", type=int, default=1)
    p.add_argument("--max-damaged-cfg-restarts", type=int, default=0)
    p.add_argument("--max-retry-restarts", type=int, default=3)
    p.add_argument("--hook-profile-switch", default="")
    p.add_argument("--hook-config-apply", default="")
    p.add_argument("--hook-force-renderer-fail", default="")
    p.add_argument(
        "--gpu-adapter",
        default="",
        help="Optional DXGI adapter selector passed via VP_TEST_ADAPTER (e.g. 'NVIDIA' for discrete RTX 3050 Ti).",
    )
    p.add_argument(
        "--max-drop-ratio",
        type=float,
        default=0.01,
        help="Maximum allowed player drop ratio before failing or flagging TOO_SLOW_TO_JUDGE (default 0.01 = 1%%).",
    )
    p.add_argument(
        "--require-all-hooks",
        action="store_true",
        default=True,
        help="Deprecated alias: strict mode is now ON by default (use --allow-unverified-dev for dev opt-out).",
    )
    p.add_argument(
        "--allow-unverified-dev",
        action="store_true",
        help="Development-only opt-out: exit 0 even when scenarios are UNVERIFIED (overall_status stays INCOMPLETE_DEV_ALLOWED, never PASS).",
    )
    p.add_argument(
        "--allow-dirty-dev",
        action="store_true",
        help="Development-only opt-out: do not fail S13 build-identity check on dirty=1 local builds.",
    )
    p.add_argument("--report", default="exe_lifecycle_report.json")
    return p.parse_args(argv)


def _self_test() -> int:
    """Pure-Python unit tests verifying Round-2 + blind-audit fixes (positive + negative controls)."""
    # 1. R1 / R2: Only vpv.cfg accepted; VideoProcessor.cfg, whitespace, and symlink to wrong target refused.
    validate_vpv_cfg_path(r"C:\dev\vp-soak-stage1b\x64\Release\vpv.cfg")
    validate_vpv_cfg_path(r"C:\dev\vp-soak-stage1b\x64\Release\VPV.CFG")
    for bad_cfg in (
        r"C:\dev\vp-soak-stage1b\x64\Release\VideoProcessor.cfg",
        r"C:\dev\vp-soak-stage1b\x64\Release\VideoProcessor.ini",
        r"C:\dev\vp-soak-stage1b\x64\Release\other.cfg",
        "",
        "   ",
    ):
        try:
            validate_vpv_cfg_path(bad_cfg)
            raise AssertionError(f"R1/R2 failed to reject {bad_cfg!r}")
        except RuntimeError:
            pass

    # 2. R13: Deployed folder C:\Videoprocessor\vp refused.
    for bad_dir in (
        r"C:\Videoprocessor\vp\VideoProcessor.exe",
        r"c:\videoprocessor\vp\vpv.cfg",
        r"C:\Program Files\VideoProcessor\VideoProcessor.exe",
    ):
        try:
            refuse_deployed_install_folder(bad_dir)
            raise AssertionError(f"R13 failed to reject {bad_dir!r}")
        except RuntimeError:
            pass

    # 3. R3 / R7: Both Alpha backlog recovery and VP held backlog shed counted; summary accounting checked.
    sample_log = "\n".join([
        "[2026-12-26 10:00:00.000] libplacebo DXGI adapter: name=NVIDIA GeForce RTX 3050 Ti luid=1234",
        "[2026-12-26 10:00:00.500] VP-V virtual capture feeder ARMED (VP_VIRTUAL_CAPTURE_CONFIG set)",
        "[2026-12-26 10:00:00.700] Renderer transition: process=123 generation=1 event=first-live-frame-reveal",
        "[2026-12-26 10:00:00.750] Alpha backlog recovery: generation=1 trigger=render_stall render_cycle_ms=120.5 dropped=2 dropped_total=2",
        "[2026-12-26 10:00:02.100] VP held backlog shed: dropped=3 queueBefore=13 target=10",
        "[2026-12-26 10:00:02.500] VirtualCaptureDevice: delivery stats phase=run delivered=110 achieved_fps=60.0 expected_fps=60.0 window_s=1.8 missed=0 injected_drops=0 pool_exhausted_drops=0 late=0 behind_frames=0 max_held_buffers=18 ring_size=48",
        "[2026-12-26 10:00:03.000] SoakV3PresentSummary: presented_frames=95 pathway=vpv generation=1 dropped_total=5 queue_depth=12 repeated_frames=2 scene_repeats=0",
    ])
    pol = parse_proof_of_life(sample_log)
    assert pol["held_backlog_shed_frames"] == 3, pol
    assert pol["backlog_recovery_drops"] == 2, pol
    assert pol["player_dropped_total"] == 5, pol
    assert pol["summary_has_accounting"] is True
    assert pol["summary_dropped_total"] == 5
    assert pol["summary_queue_depth"] == 12
    assert pol["summary_repeated_frames"] == 2
    assert pol["summary_queue_depth_by_gen"] == {1: 12}
    assert pol["summary_repeats_by_gen"] == {1: 2}
    assert bool(VIRTUAL_FEEDER_ARMED_RX.search(sample_log))
    # Negative control for R9: log missing ARMED phrase must NOT match VIRTUAL_FEEDER_ARMED_RX.
    assert not bool(VIRTUAL_FEEDER_ARMED_RX.search("VirtualCaptureDeviceDiscoverer created"))
    ss = pol["startup_steady"]
    assert ss["startup"]["drops"] == 2, ss
    assert ss["steady"]["held_backlog_shed_frames"] == 3, ss
    assert ss["steady"]["drops"] == 3, ss

    # Check R7 exact accounting: shown_unique (95 - 2 = 93) + dropped (5) + queued (12) = 110 == delivered (110).
    base_res = RunResult(
        pid=1, exit_code=0, closed_method="wm_close(posted=1)", close_posted=1, hung=False,
        marker_found=True, window_titles=[], log_offset_start=0, log_offset_end=1, log_delta_bytes=1,
        capture_running=True, frames_shown=95, present_summaries=pol["present_summaries"],
        gpu_adapter="NVIDIA", player_dropped_total=5, backlog_recovery_events=1, render_stall_count=1,
        max_render_cycle_ms=120.5, hard_overflow_hits=[], vc_delivered=110, vc_achieved_fps=60.0,
        vc_expected_fps=60.0, vc_window_s=1.8, vc_behind_frames=0, vc_max_held_buffers=18, vc_ring_size=48,
        output_capture_closed_count=0, output_capture_frames=0, output_capture_errors=0,
        new_crash_files=[], idcancel_routed=False, max_renderer_generation=1, renderer_generations_seen=[1],
        extra_restarts=0, build_identity={"ok": True, "issues": []}, pool_exhausted_hits=[],
        delivery_fault_hits=[], restart_hits=[], live_config_hits=[], fallback_hits=[],
        keyboard_close_hits=[], duration_sec=3.0, summary_has_accounting=True,
        summary_dropped_total=5, summary_queue_depth=12, summary_repeated_frames=2,
        backlog_recovery_drops=2, held_backlog_shed_frames=3, startup_steady=ss,
    )
    assert check_delivery_accounting(base_res) == [], check_delivery_accounting(base_res)
    # R7 negative controls: mismatch, vc_delivered==0, repeated > shown, dropped < log floor.
    assert any("accounting mismatch" in e for e in check_delivery_accounting(dataclasses.replace(base_res, vc_delivered=115)))
    assert any("vc_delivered=0" in e for e in check_delivery_accounting(dataclasses.replace(base_res, vc_delivered=0)))
    assert any("repeated_frames(96) > presented_frames(95)" in e for e in check_delivery_accounting(dataclasses.replace(base_res, summary_repeated_frames=96)))
    assert any("logged drop floor" in e for e in check_delivery_accounting(dataclasses.replace(base_res, summary_dropped_total=4)))

    # 3b. Startup vs steady negative controls (HIGH #1 + MEDIUM #5).
    steady_errs = check_startup_and_steady_health(base_res, max_drop_ratio=0.01, min_steady_sec=20.0)
    assert any("duration_sec=" in e for e in steady_errs), steady_errs
    assert any("steady_drops=" in e for e in steady_errs), steady_errs
    no_rev_res = dataclasses.replace(base_res, startup_steady={"split_basis": "no_reveal", "startup": {"time_to_first_picture_ms": None, "shader_compile_events": 0}, "steady": {"duration_sec": 0.0, "stall_count": 1, "drops": 0}})
    no_rev_errs = check_startup_and_steady_health(
        no_rev_res,
        max_drop_ratio=0.01,
        startup_max_first_frame_ms=5000.0,
        min_steady_sec=20.0,
        require_cold_shader_compile=True,
    )
    assert any("time_to_first_picture_ms missing" in e for e in no_rev_errs), no_rev_errs
    assert any("shader_compile_events > 0" in e for e in no_rev_errs), no_rev_errs
    assert any("missing first-live-frame-reveal split" in e for e in no_rev_errs), no_rev_errs
    assert any("stall_count=1" in e for e in no_rev_errs), no_rev_errs

    # 4. R12: Fatal error log hit AND fatal error dialog hit both fail any leg.
    fatal_log = "configuration has unknown section [vpv]"
    pol_f = parse_proof_of_life(fatal_log)
    assert len(pol_f["fatal_error_log_hits"]) == 1
    dummy_args = parse_args(["--self-test"])
    fatal_res = dataclasses.replace(base_res, fatal_error_log_hits=pol_f["fatal_error_log_hits"])
    assert any("FATAL ERROR LOG" in e for e in check_common_run_health(fatal_res, dummy_args))
    fatal_dlg_res = dataclasses.replace(base_res, fatal_error_dialogs=["Fatal error dialog (hwnd=9): boom"])
    assert any("FATAL ERROR WINDOW" in e for e in check_common_run_health(fatal_dlg_res, dummy_args))

    # 5. R8: Fullscreen Window class detection.
    wins_windowed = [WindowInfo(hwnd=1, pid=10, title="VideoProcessor", visible=True, class_name="#32770")]
    wins_fs = wins_windowed + [WindowInfo(hwnd=2, pid=10, title="Waiting", visible=True, class_name="Fullscreen Window")]
    assert not is_fullscreen_active_for_windows(wins_windowed)
    assert is_fullscreen_active_for_windows(wins_fs)

    # 6. R10: Source-change switch delay derived from fps * switch_delay_sec (not hardcoded 30).
    mut_bytes, iw, ih, sw, sh = _mutate_virtual_capture_config(
        json.dumps({"width": 1920, "height": 1080, "fps_num": 60, "fps_den": 1}).encode("utf-8"),
        switch_delay_sec=4.0,
    )
    mut_cfg = json.loads(mut_bytes.decode("utf-8"))
    assert mut_cfg["format_switch_after_frames"] == 240, mut_cfg
    assert (iw, ih, sw, sh) == (1920, 1080, 1280, 720)

    # 7. R5: Exact injected frame-number verification (ALL in-window IDs required, zero unexpected/cross-kind faults).
    ok_f, errs_f, _ = verify_fault_leg_exact_frames(
        "neg_frozen_frame",
        {"decoded_ids": list(range(10, 40)), "faults_all": [{"kind": "Frozen", "frame_id": 18}, {"kind": "Frozen", "frame_id": 36}]},
        [18, 36],
    )
    assert ok_f, errs_f
    part_f, _, _ = verify_fault_leg_exact_frames(
        "neg_frozen_frame",
        {"decoded_ids": list(range(10, 40)), "faults_all": [{"kind": "Frozen", "frame_id": 18}]},
        [18, 36],
    )
    assert not part_f, "R5 failed to reject partial Frozen hit"
    bad_f, _, _ = verify_fault_leg_exact_frames(
        "neg_frozen_frame",
        {"decoded_ids": list(range(10, 40)), "faults_all": [{"kind": "Frozen", "frame_id": 18}, {"kind": "Frozen", "frame_id": 36}, {"kind": "Frozen", "frame_id": 22}]},
        [18, 36],
    )
    assert not bad_f, "R5 failed to reject unexpected Frozen frame"

    ok_d, errs_d, _ = verify_fault_leg_exact_frames(
        "neg_dropped_frame",
        {"decoded_ids": [10, 12, 22, 24], "faults_all": [{"kind": "DroppedFrame", "missing_frame_ids": [11]}, {"kind": "DroppedFrame", "missing_frame_ids": [23]}]},
        [11, 23],
    )
    assert ok_d, errs_d
    # Ambiguous missing_range spanning unreadable slots must NOT satisfy exact drop verification.
    amb_d, _, _ = verify_fault_leg_exact_frames(
        "neg_dropped_frame",
        {"decoded_ids": [9, 13], "faults_all": [{"kind": "DroppedFrame", "missing_range": [10, 12]}]},
        [11, 23],
    )
    assert not amb_d, "R5 failed to reject ambiguous missing_range"
    bad_d, _, _ = verify_fault_leg_exact_frames(
        "neg_dropped_frame",
        {"decoded_ids": [10, 12, 14, 24], "faults_all": [{"kind": "DroppedFrame", "missing_frame_ids": [11]}, {"kind": "DroppedFrame", "missing_frame_ids": [13]}, {"kind": "DroppedFrame", "missing_frame_ids": [23]}]},
        [11, 23],
    )
    assert not bad_d, "R5 failed to reject unexpected non-injected drop"

    ok_m, errs_m, _ = verify_fault_leg_exact_frames(
        "neg_mixed_frame",
        {"decoded_ids": [10, 11, 13, 14], "faults_all": [{"kind": "MixedFrame", "inferred_frame_id": 12}]},
        [12],
    )
    assert ok_m, errs_m
    bad_m, _, _ = verify_fault_leg_exact_frames(
        "neg_mixed_frame",
        {"decoded_ids": [10, 11, 13, 14], "faults_all": [{"kind": "MixedFrame", "inferred_frame_id": 12}, {"kind": "MixedFrame", "inferred_frame_id": 9}]},
        [12],
    )
    assert not bad_m, "R5 failed to reject unexpected non-injected MixedFrame"

    ok_l, errs_l, _ = verify_fault_leg_exact_frames(
        "neg_late_frame",
        {"decoded_ids": list(range(10, 30)), "faults_all": [{"kind": "LateFrame", "frame_id": 11}, {"kind": "LateFrame", "frame_id": 23}]},
        [11, 23],
    )
    assert ok_l, errs_l
    bad_l, _, _ = verify_fault_leg_exact_frames(
        "neg_late_frame",
        {"decoded_ids": list(range(10, 30)), "faults_all": [{"kind": "LateFrame", "frame_id": 11}, {"kind": "LateFrame", "frame_id": 23}, {"kind": "LateFrame", "frame_id": 15}]},
        [11, 23],
    )
    assert not bad_l, "R5 failed to reject unexpected non-injected LateFrame"

    # 8. Log archiving beside report.
    with tempfile.TemporaryDirectory() as td:
        rep_p = os.path.join(td, "report.json")
        arch_p = archive_leg_log(rep_p, "1a_test", "leg_one", "hello log\n")
        assert arch_p and os.path.isfile(arch_p)
        kept = _keep_failed_1f_artifacts(rep_p, "clean_stamped_live", arch_p, arch_p)
        assert kept and os.path.isfile(kept[0])

    print("test_exe_lifecycle.py self-test PASSED (R1-R13 + startup/steady + negative controls verified)")
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)
    if args.self_test:
        return _self_test()
    for req_name in ("exe", "vp_log", "cfg_path", "virtual_capture_cfg"):
        if not getattr(args, req_name):
            sys.stderr.write(f"ERROR: --{req_name.replace('_', '-')} is required (or pass --self-test).\n")
            return 2
    if not IS_WINDOWS:
        sys.stderr.write("ERROR: test_exe_lifecycle.py requires Windows to launch VideoProcessor.exe.\n")
        return 2
    if not os.path.isfile(args.exe):
        sys.stderr.write(f"ERROR: --exe not found: {args.exe}\n")
        return 2

    # R1 / R2 (Must-Fix #1): Strictly refuse any --cfg-path not named `vpv.cfg`.
    try:
        validate_vpv_cfg_path(args.cfg_path)
    except RuntimeError as exc:
        sys.stderr.write(f"ERROR: {exc}\n")
        return 2

    # N8 / R13: Refuse to run against a deployed install folder, and auto-recover any stale on-disk backups.
    try:
        refuse_deployed_install_folder(
            args.exe, args.cfg_path, args.virtual_capture_cfg, args.vp_log, args.report
        )
    except RuntimeError as exc:
        sys.stderr.write(f"ERROR: {exc}\n")
        return 2

    startup_recoveries: List[str] = []
    for tracked_path in (args.cfg_path, args.virtual_capture_cfg):
        msg = recover_stale_disk_backup(tracked_path)
        if msg:
            startup_recoveries.append(msg)
            print(msg)

    default_guard: Optional[DiskBackedFileGuard] = None
    if args.default_cfg and os.path.isfile(args.default_cfg):
        default_guard = DiskBackedFileGuard(args.cfg_path, scope="default")
        default_guard.save()
        with open(args.default_cfg, "rb") as f:
            atomic_write_bytes(args.cfg_path, f.read())

    results: List[Dict[str, object]] = []
    try:
        results.append(scenario_0_normal_start_no_feeder(args))
        results.append(scenario_1_shipped_default_clean_start_stop(args))
        results.append(scenario_1a_feeder_close_before_capture_starts(args))
        results.append(scenario_1b_feeder_close_during_startup(args))
        results.append(scenario_1c_feeder_close_during_playback_routes(args))
        results.append(scenario_1d_magewell_4k_buffer_limit(args))
        results.append(scenario_1e_laptop_holdable_zero_drop(args))
        results.append(scenario_1f_live_stamped_sequence_and_4_negative_faults(args))
        results.append(scenario_1g_empty_shader_cache_cold_start(args))
        results.append(scenario_2_source_change(args))
        results.append(scenario_3_profile_or_rule_switch(args))
        results.append(scenario_4_config_edit_and_apply(args))
        results.append(scenario_5_damaged_vpv_cfg(args))
        results.append(scenario_6_forced_renderer_failure_retry(args))
    finally:
        if default_guard is not None:
            default_guard.restore()

    passed_scenarios = [r["name"] for r in results if r["status"] == STATUS_PASS]
    failed_scenarios = [r["name"] for r in results if r["status"] == STATUS_FAIL]
    too_slow_scenarios = [r["name"] for r in results if r["status"] == STATUS_TOO_SLOW_TO_JUDGE]
    unverified_scenarios = [r["name"] for r in results if r["status"] == STATUS_UNVERIFIED]
    skipped_scenarios = [r["name"] for r in results if r["status"] == STATUS_SKIPPED]

    # M4 + N2: Strict default ON. Any FAIL -> exit 1; any TOO_SLOW_TO_JUDGE -> non-PASS exit 2;
    # any UNVERIFIED -> INCOMPLETE exit 2 (unless --allow-unverified-dev explicitly set for dev).
    if failed_scenarios:
        overall_status = STATUS_FAIL
        exit_code = 1
    elif too_slow_scenarios:
        overall_status = STATUS_TOO_SLOW_TO_JUDGE
        exit_code = 2
    elif unverified_scenarios:
        if args.allow_unverified_dev:
            overall_status = STATUS_INCOMPLETE_DEV_ALLOWED
            exit_code = 0
        else:
            overall_status = STATUS_INCOMPLETE
            exit_code = 2
    else:
        overall_status = STATUS_PASS
        exit_code = 0

    counts = {
        "passed": len(passed_scenarios),
        "failed": len(failed_scenarios),
        "too_slow_to_judge": len(too_slow_scenarios),
        "unverified": len(unverified_scenarios),
        "skipped": len(skipped_scenarios),
        "total": len(results),
    }

    report = {
        "timestamp_utc": _dt.datetime.now(_dt.timezone.utc).isoformat(),
        "exe": os.path.abspath(args.exe),
        "vp_log": os.path.abspath(args.vp_log),
        "cfg_path": os.path.abspath(args.cfg_path),
        "virtual_capture_cfg": os.path.abspath(args.virtual_capture_cfg),
        "capture_device": args.capture_device,
        "gpu_adapter": args.gpu_adapter,
        "max_drop_ratio": args.max_drop_ratio,
        "cycles": args.cycles,
        "min_frames_shown": args.min_frames_shown,
        "steady_sec": args.steady_sec,
        "cold_startup_limit_sec": args.cold_startup_limit_sec,
        "startup_max_first_frame_ms": args.startup_max_first_frame_ms,
        "startup_max_stall_ms": args.startup_max_stall_ms,
        "startup_max_drops": args.startup_max_drops,
        "source_switch_delay_sec": args.source_switch_delay_sec,
        "strict_mode": not bool(args.allow_unverified_dev),
        "allow_unverified_dev": bool(args.allow_unverified_dev),
        "allow_dirty_dev": bool(args.allow_dirty_dev),
        "startup_backup_recoveries": startup_recoveries,
        "counts": counts,
        "too_slow_scenarios": too_slow_scenarios,
        "unverified_scenarios": unverified_scenarios,
        "skipped_scenarios": skipped_scenarios,
        "overall_status": overall_status,
        "scenarios": results,
    }
    atomic_write_bytes(args.report, (json.dumps(report, indent=2) + "\n").encode("utf-8"))

    print(f"{'Scenario':<52} {'Status':<18} {'Restarts':>8}  Notes")
    for r in results:
        note = "; ".join(r["failures"]) if r["failures"] else r.get("details", {}).get("reason", "ok")
        print(f"{r['name']:<52} {r['status']:<18} {r['extra_restarts']:>8}  {note}")
    print(
        f"\nSummary: overall={overall_status} "
        f"(passed={counts['passed']}, failed={counts['failed']}, "
        f"too_slow={counts['too_slow_to_judge']}, "
        f"unverified={counts['unverified']}, skipped={counts['skipped']}, total={counts['total']})"
    )
    if too_slow_scenarios:
        print(f"TOO_SLOW_TO_JUDGE scenarios: {', '.join(too_slow_scenarios)}")
    if unverified_scenarios:
        print(f"Unverified scenarios: {', '.join(unverified_scenarios)}")
    print(f"Report written to: {os.path.abspath(args.report)}")
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
