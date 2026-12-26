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
STATUS_INCOMPLETE = "INCOMPLETE"
STATUS_INCOMPLETE_DEV_ALLOWED = "INCOMPLETE_DEV_ALLOWED"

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
SOAK_PRESENT_SUMMARY_RX = re.compile(
    r"SoakV3PresentSummary:\s+presented_frames=(\d+)\s+pathway=(vpv|original)\s+generation=(\d+)"
)
SOAK_OUTPUT_CAPTURE_CLOSED_RX = re.compile(
    r"SoakV3OutputCapture:\s+closed\s+path=.*?\bframes_captured=(\d+)\s+errors=(\d+)"
)
ALPHA_TELEMETRY_RX = re.compile(
    r"Alpha presentation telemetry: generation=(\d+).*?\bsource=(\d+)\s+presented=(\d+)(?:.*?\bsession_frames=(\d+))?"
)
# N2 / N9: Player drops, hard overflow, render stalls, bound GPU adapter, and feeder delivery stats.
DXGI_ADAPTER_RX = re.compile(
    r"libplacebo DXGI adapter:\s+name=(.+?)\s+luid="
)
BACKLOG_RECOVERY_RX = re.compile(
    r"Alpha backlog recovery:.*?generation=(\d+).*?trigger=(\S+).*?render_cycle_ms=([0-9.]+).*?dropped=(\d+)\s+dropped_total=(\d+)"
)
HARD_OVERFLOW_RX = re.compile(r"\bhard overflow\b", re.IGNORECASE)
VC_STATS_RX = re.compile(
    r"VirtualCaptureDevice:\s+delivery stats phase=(\w+)\s+delivered=(\d+)\s+"
    r"achieved_fps=([0-9.]+)\s+expected_fps=([0-9.]+)\s+window_s=([0-9.]+)\s+"
    r"missed=(\d+)\s+injected_drops=(\d+)\s+pool_exhausted_drops=(\d+)\s+"
    r"late=(\d+)\s+behind_frames=(\d+)"
    r"(?:.*?max_held_buffers=(\d+))?"
    r"(?:.*?ring_size=(\d+))?"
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
            visible = bool(_user32.IsWindowVisible(hwnd))
            matches.append(
                WindowInfo(
                    hwnd=int(hwnd),
                    pid=int(owner_pid.value),
                    title=title,
                    visible=visible,
                )
            )
        return True

    enum_proc = _WNDENUMPROC(_callback)
    _user32.EnumWindows(enum_proc, 0)
    return matches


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


def wait_for_fullscreen_state(target_pid: int, want_fullscreen: bool, timeout_sec: float = 3.0) -> bool:
    """Wait until the child PID's main window enters or exits fullscreen."""
    deadline = time.monotonic() + max(0.2, timeout_sec)
    while time.monotonic() < deadline:
        main_win = select_main_window(enum_windows_for_pid(target_pid))
        if main_win is not None and is_window_fullscreen(main_win.hwnd) == want_fullscreen:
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


def parse_proof_of_life(log_text: str) -> Dict[str, object]:
    """M3 / N1 / N2 / N3 / N9: Extract real presented frames (strictly from SoakV3PresentSummary),
    player drops/stalls/hard-overflow, bound DXGI adapter, feeder stats, and max_held_buffers."""
    capture_hits = scan_patterns(log_text, CAPTURE_RUNNING_PATTERNS)
    reveals: List[Dict[str, object]] = []
    present_summaries: List[Dict[str, object]] = []
    telemetry_samples: List[Dict[str, object]] = []
    pool_exhausted_hits: List[str] = []
    delivery_fault_hits: List[str] = []
    hard_overflow_hits: List[str] = []
    osd_panels: List[Dict[str, float]] = []

    gpu_adapter = ""
    player_drops_by_gen: Dict[int, int] = {}
    backlog_recovery_events = 0
    render_stall_count = 0
    max_render_cycle_ms = 0.0
    max_vc_delivered = 0
    vc_achieved_fps = 0.0
    vc_expected_fps = 0.0
    vc_window_s = 0.0
    vc_behind_frames = 0
    vc_max_held_buffers = 0
    vc_ring_size = 0
    vc_pool_exhausted = 0
    output_capture_closed_count = 0
    output_capture_frames = 0
    output_capture_errors = 0
    idcancel_routed = False

    for line_idx, line in enumerate(log_text.splitlines()):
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
            present_summaries.append(
                {
                    "line_idx": line_idx,
                    "presented_frames": int(m_sum.group(1)),
                    "pathway": m_sum.group(2),
                    "generation": int(m_sum.group(3)),
                    "line": line.strip(),
                }
            )

        m_cap = SOAK_OUTPUT_CAPTURE_CLOSED_RX.search(line)
        if m_cap:
            output_capture_closed_count += 1
            output_capture_frames += int(m_cap.group(1))
            output_capture_errors += int(m_cap.group(2))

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
            dropped_total = int(m_br.group(5))
            if trigger == "render_stall":
                render_stall_count += 1
            if rc_ms > max_render_cycle_ms:
                max_render_cycle_ms = rc_ms
            if dropped_total > player_drops_by_gen.get(br_gen, 0):
                player_drops_by_gen[br_gen] = dropped_total

        if HARD_OVERFLOW_RX.search(line):
            hard_overflow_hits.append(line.strip())

        m_vc = VC_STATS_RX.search(line)
        if m_vc:
            vc_deliv = int(m_vc.group(2))
            if vc_deliv >= max_vc_delivered:
                max_vc_delivered = vc_deliv
                vc_achieved_fps = float(m_vc.group(3))
                vc_expected_fps = float(m_vc.group(4))
                vc_window_s = float(m_vc.group(5))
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

    # N1 + N3: Authoritative count of real presented frames STRICTLY from SoakV3PresentSummary.
    frames_shown = sum(int(s["presented_frames"]) for s in present_summaries)
    player_dropped_total = sum(player_drops_by_gen.values())
    capture_running = bool(capture_hits) or (max_vc_delivered > 0) or (len(reveals) > 0)
    clean_shutdown_complete = bool(CLEAN_SHUTDOWN_COMPLETE_RX.search(log_text)) and not bool(
        FORCED_SHUTDOWN_RX.search(log_text)
    )
    return {
        "capture_running": capture_running,
        "capture_hits": capture_hits,
        "frames_shown": frames_shown,
        "present_summaries": present_summaries,
        "first_live_frame_reveals": reveals,
        "telemetry_sample_count": len(telemetry_samples),
        "gpu_adapter": gpu_adapter,
        "player_dropped_total": player_dropped_total,
        "backlog_recovery_events": backlog_recovery_events,
        "render_stall_count": render_stall_count,
        "max_render_cycle_ms": round(max_render_cycle_ms, 3),
        "hard_overflow_hits": hard_overflow_hits,
        "vc_delivered": max_vc_delivered,
        "vc_achieved_fps": round(vc_achieved_fps, 3),
        "vc_expected_fps": round(vc_expected_fps, 3),
        "vc_window_s": round(vc_window_s, 3),
        "vc_behind_frames": vc_behind_frames,
        "vc_max_held_buffers": vc_max_held_buffers,
        "vc_ring_size": vc_ring_size,
        "vc_pool_exhausted": vc_pool_exhausted,
        "output_capture_closed_count": output_capture_closed_count,
        "output_capture_frames": output_capture_frames,
        "output_capture_errors": output_capture_errors,
        "idcancel_routed": idcancel_routed,
        "osd_panels": osd_panels,
        "pool_exhausted_hits": pool_exhausted_hits,
        "delivery_fault_hits": delivery_fault_hits,
        "clean_shutdown_complete": clean_shutdown_complete,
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


def build_child_env(
    virtual_capture_cfg: Optional[str],
    gpu_adapter: str = "",
    output_capture_path: Optional[str] = None,
    output_capture_max_frames: Optional[int] = None,
) -> Dict[str, str]:
    env = dict(os.environ)
    if virtual_capture_cfg:
        env["VP_VIRTUAL_CAPTURE_CONFIG"] = os.path.abspath(virtual_capture_cfg)
    else:
        env.pop("VP_VIRTUAL_CAPTURE_CONFIG", None)
    if gpu_adapter:
        env["VP_TEST_ADAPTER"] = gpu_adapter
    if output_capture_path:
        env["VP_VPV_SOAK_OUTPUT_CAPTURE_PATH"] = os.path.abspath(output_capture_path)
        if output_capture_max_frames is not None and output_capture_max_frames > 0:
            env["VP_VPV_SOAK_OUTPUT_CAPTURE_MAX_FRAMES"] = str(int(output_capture_max_frames))
    else:
        env.pop("VP_VPV_SOAK_OUTPUT_CAPTURE_PATH", None)
        env.pop("VP_VPV_SOAK_OUTPUT_CAPTURE_MAX_FRAMES", None)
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
) -> subprocess.Popen[bytes]:
    env = build_child_env(
        virtual_capture_cfg,
        gpu_adapter=gpu_adapter,
        output_capture_path=output_capture_path,
        output_capture_max_frames=output_capture_max_frames,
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
    pid: int, startup_wait_sec: float
) -> Tuple[bool, List[str]]:
    deadline = time.monotonic() + max(0.5, startup_wait_sec)
    last_titles: List[str] = []
    while time.monotonic() < deadline:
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
) -> Tuple[bool, List[str]]:
    """Wait until the virtual capture window is visible AND first live frame reveal has fired.
    Authoritative presented_frames count is emitted by SoakV3PresentSummary on renderer stop
    and verified after process exit."""
    _ = min_frames_shown
    deadline = time.monotonic() + max(1.0, timeout_sec)
    marker_found = False
    last_titles: List[str] = []
    while time.monotonic() < deadline:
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
) -> Tuple[str, bool, int]:
    """Close `proc` by PID only via `route` (`wm_close`, `sc_close`, `escape`) -> terminate -> kill."""
    if proc.poll() is not None:
        return "exited_before_close", False, 0

    posted = post_close_route_to_pid(proc.pid, route=route)
    deadline = time.monotonic() + max(1.0, close_timeout_sec)
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            return f"{route}(posted={posted})", False, posted
        time.sleep(0.2)

    hung = True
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
    )
    return res, log_text


def check_common_run_health(
    res: RunResult,
    args: argparse.Namespace,
    require_marker: bool = True,
    require_no_fallback: bool = True,
) -> List[str]:
    errs: List[str] = []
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
        max_behind = max(2, int(math.ceil(0.02 * res.vc_delivered)))
        if res.vc_behind_frames > max_behind:
            hard_errs.append(
                f"N2 feeder fell behind schedule: behind_frames={res.vc_behind_frames} > {max_behind}"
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


def check_proof_of_life_assertions(
    res: RunResult,
    min_frames_shown: int,
    expected_generation: Optional[int] = 1,
    max_allowed_generation: Optional[int] = None,
) -> List[str]:
    """M3 / N1 / N3 / S11: Enforce real capture, authoritative SoakV3PresentSummary frames_shown (> 0),
    and renderer generation count."""
    errs: List[str] = []
    if not res.capture_running:
        errs.append("M3 proof-of-life FAILED: capture never reached CAPTURING / active state")
    if not res.present_summaries:
        errs.append("N1/N3 proof-of-life FAILED: missing SoakV3PresentSummary line in vp.log")
    if res.frames_shown < max(1, min_frames_shown):
        errs.append(
            f"M3/N1 proof-of-life FAILED: presented_frames={res.frames_shown} (required >= {max(1, min_frames_shown)})"
        )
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

def refuse_deployed_install_folder(*paths: str) -> None:
    """N8: Refuse to run against a deployed install folder (Program Files / ProgramData / AppData)."""
    forbidden_roots: List[str] = [
        r"c:\program files",
        r"c:\program files (x86)",
        r"c:\programdata",
    ]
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

def wait_for_any_window(pid: int, startup_wait_sec: float) -> List[str]:
    deadline = time.monotonic() + max(0.5, startup_wait_sec)
    while time.monotonic() < deadline:
        windows = enum_windows_for_pid(pid)
        titles = [w.title for w in windows if w.visible and w.title]
        if titles:
            return titles
        time.sleep(0.2)
    return []


def scenario_0_normal_start_no_feeder(args: argparse.Namespace) -> Dict[str, object]:
    """Normal launch without VP_VIRTUAL_CAPTURE_CONFIG must never arm or load the feeder."""
    failures: List[str] = []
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
        titles = wait_for_any_window(proc.pid, args.startup_wait_sec)
        time.sleep(max(0.5, args.settle_sec))
        after_windows = enum_windows_for_pid(proc.pid)
        after_titles = [w.title for w in after_windows if w.visible and w.title]
        if after_titles:
            titles = after_titles
    except Exception as exc:
        failures.append(f"exception: {exc}")
    finally:
        if proc is not None:
            closed_method, hung, close_posted = close_pid_gracefully(proc, args.close_timeout_sec)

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
        try:
            proc = launch_exe(
                args.exe,
                args.virtual_capture_cfg,
                capture_device_name=args.capture_device,
                gpu_adapter=args.gpu_adapter,
            )
            marker_found, titles = wait_for_proof_of_life(
                proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown
            )
            time.sleep(max(0.5, args.settle_sec))
        except Exception as exc:
            cycle_failures.append(f"exception: {exc}")
        finally:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(
                    proc, args.close_timeout_sec, route="wm_close"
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
        cycles.append(
            {
                "cycle": idx,
                "extra_restarts": res.extra_restarts,
                "renderer_generation": res.max_renderer_generation,
                "frames_shown": res.frames_shown,
                "player_dropped_total": res.player_dropped_total,
                "gpu_adapter": res.gpu_adapter,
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
                titles = wait_for_any_window(proc.pid, args.startup_wait_sec)
                time.sleep(0.5)
            except Exception as exc:
                leg_failures.append(f"exception: {exc}")
            finally:
                if proc is not None:
                    closed_method, hung, close_posted = close_pid_gracefully(
                        proc, args.close_timeout_sec, route=route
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
        )
        total_restarts += res.extra_restarts
        leg_failures.extend(
            check_common_run_health(
                res, args, require_marker=False, require_no_fallback=not use_original_pathway
            )
        )
        if not titles:
            leg_failures.append("no visible window appeared before close")
        discoverer_armed = bool(
            re.search(r"VirtualCaptureDeviceDiscoverer|\[VIRTUAL CAPTURE\]", log_text, re.IGNORECASE)
        )
        if not discoverer_armed:
            leg_failures.append(
                "N11 FAILED: virtual capture discoverer did not arm/log while waiting before capture starts"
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
                    proc.pid, args.startup_wait_sec
                )
            except Exception as exc:
                leg_failures.append(f"exception: {exc}")
            finally:
                if proc is not None:
                    closed_method, hung, close_posted = close_pid_gracefully(
                        proc, args.close_timeout_sec, route=route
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
                    proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown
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
                        proc, args.close_timeout_sec, route=route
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
        )
        total_restarts += res.extra_restarts
        leg_failures.extend(
            check_common_run_health(
                res, args, require_marker=True, require_no_fallback=not use_original_pathway
            )
        )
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
    """N9: Live leg at Magewell 4K ring buffer limit (ring_buffer_count=32) with strict held-buffer ceiling."""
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
            )
            marker_found, titles = wait_for_proof_of_life(
                proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown
            )
            time.sleep(max(2.5, args.settle_sec))
        except Exception as exc:
            failures.append(f"exception: {exc}")
        finally:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(proc, args.close_timeout_sec)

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
            "ring_buffer_limit": magewell_limit,
            "vc_ring_size": res.vc_ring_size,
            "vc_max_held_buffers": res.vc_max_held_buffers,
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
                proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown
            )
            time.sleep(max(3.0, args.settle_sec))
        except Exception as exc:
            failures.append(f"exception: {exc}")
        finally:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(proc, args.close_timeout_sec)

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
    )
    failures.extend(check_common_run_health(res, args, require_marker=True, require_no_fallback=True))
    failures.extend(
        check_proof_of_life_assertions(
            res, min_frames_shown=max(15, args.min_frames_shown), expected_generation=1
        )
    )
    # Strict hard gate (allow_too_slow_classification=False): 640x360@30 must hold < 1% drops even on iGPU.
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
            "run": dataclasses.asdict(res),
        },
    }


def _osd_panels_to_src_rects(
    osd_panels: Sequence[Dict[str, float]],
    frames: Sequence[_stamp_live.CapturedOutputFrame],
    src_w: int,
    src_h: int,
) -> List[_stamp_live.Rect]:
    """Map logged screen-space OSD rectangles (if any) back to source pixel coordinates for occlusion manifest."""
    if not osd_panels or not frames:
        return []
    fr = frames[0]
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


def scenario_1f_live_stamped_sequence_and_4_negative_faults(args: argparse.Namespace) -> Dict[str, object]:
    """N4: End-to-end live stamped .vpvseq playback -> VPVOCAP1 rendered output capture ->
    SoakV3Stamp decode + real QPC cadence check + 4 live negative fault legs (frozen, dropped, mixed, late)."""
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
    # Fault kind strings MUST match soak_v3_stamp_live.py exactly:
    #   "Frozen", "DroppedFrame", "MixedFrame", "LateFrame", "SwappedOrder", "DecodeFailure".
    legs: Tuple[Tuple[str, str, Dict[str, object], bool, Tuple[str, ...]], ...] = (
        ("clean_stamped_live", "clean", {}, True, ()),
        ("neg_frozen_frame", "frozen", {}, False, ("Frozen",)),
        ("neg_dropped_frame", "clean", {"drop_every_n": 12}, False, ("DroppedFrame",)),
        ("neg_mixed_frame", "mixed", {}, False, ("MixedFrame", "DecodeFailure")),
        ("neg_late_frame", "clean", {"late_every_n": 12, "late_delay_ms": 200.0}, False, ("LateFrame",)),
    )

    leg_results: List[Dict[str, object]] = []
    failures: List[str] = []
    total_restarts = 0

    with tempfile.TemporaryDirectory(prefix="vpv_soak1f_") as tmp_dir:
        with DiskBackedFileGuard(args.virtual_capture_cfg) as vc_guard:
            base_vc_bytes = vc_guard.original_bytes or b""
            for leg_name, seq_fault_mode, extra_overrides, expect_pass, expected_kinds in legs:
                seq_path = os.path.join(tmp_dir, f"{leg_name}.vpvseq")
                cap_path = os.path.join(tmp_dir, f"{leg_name}.vpvocap1")
                leg_failures: List[str] = []
                check_summary: Dict[str, object] = {}

                try:
                    _stamp_live.write_stamped_vpvseq(
                        seq_path,
                        width=src_w,
                        height=src_h,
                        fps_num=fps_num,
                        fps_den=fps_den,
                        frame_count=frame_count,
                        fault_mode=seq_fault_mode,
                        fault_every_n=(18 if seq_fault_mode == "frozen" else (12 if seq_fault_mode == "mixed" else 0)),
                        freeze_repeat_count=3,
                        mix_alpha=0.30,
                        loop_hint=False,
                    )
                except Exception as exc:
                    leg_failures.append(f"failed to generate stamped sequence: {exc}")
                    for msg in leg_failures:
                        failures.append(f"{leg_name}: {msg}")
                    leg_results.append({"leg": leg_name, "passed": False, "failures": leg_failures})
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
                        proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown
                    )
                    # Let the 120-frame (4.0 s) sequence stream through live capture and presentation.
                    time.sleep(3.2)
                except Exception as exc:
                    leg_failures.append(f"exception: {exc}")
                finally:
                    if proc is not None:
                        closed_method, hung, close_posted = close_pid_gracefully(proc, args.close_timeout_sec)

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
                    require_renderer_identity=True,
                    crash_artifacts_before=crash_before,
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

                # MEDIUM #5: Verify SoakV3OutputCapture closed cleanly with zero readback/IO errors.
                if res.output_capture_closed_count < 1:
                    leg_failures.append(
                        "N4 FAILED: missing SoakV3OutputCapture: closed summary line in vp.log"
                    )
                if res.output_capture_errors > 0:
                    leg_failures.append(
                        f"N4 FAILED: SoakV3OutputCapture reported errors={res.output_capture_errors} (expected 0)"
                    )

                # Read captured VPVOCAP1 rendered output and run real-QPC SoakV3Stamp checker.
                try:
                    qpc_freq, cap_frames = _stamp_live.read_vpvocap1(cap_path)
                    pol = parse_proof_of_life(log_text)
                    manifest_boxes = _osd_panels_to_src_rects(
                        pol.get("osd_panels", []),  # type: ignore[arg-type]
                        cap_frames,
                        src_w,
                        src_h,
                    )
                    check_summary = _stamp_live.check_captured_output_sequence(
                        qpc_freq=qpc_freq,
                        frames=cap_frames,
                        expected_fps=float(fps_num) / float(fps_den),
                        src_width=src_w,
                        src_height=src_h,
                        min_decoded=12,
                        manifest_src_boxes=manifest_boxes,
                    )
                    checker_passed = bool(check_summary.get("passed", False))
                    fault_kinds = list(check_summary.get("fault_kinds", []))
                    if expect_pass:
                        if not checker_passed:
                            leg_failures.append(
                                f"N4 CLEAN LEG FAILED stamp/cadence check: fault_kinds={fault_kinds} "
                                f"faults={check_summary.get('faults', [])[:4]}"
                            )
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
                        elif (
                            "DecodeFailure" in expected_kinds
                            and int(check_summary.get("counts", {}).get("clean_decoded", 0)) < 12
                            and int(check_summary.get("counts", {}).get("mixed", 0)) == 0
                        ):
                            leg_failures.append(
                                f"N4 NEGATIVE CONTROL BLANK CAPTURE: '{leg_name}' had "
                                f"clean_decoded={check_summary.get('counts', {}).get('clean_decoded', 0)} and mixed=0 "
                                f"(cannot pass solely on unreadable/blank frames)"
                            )
                except Exception as exc:
                    leg_failures.append(f"N4 output capture read/decode error: {exc}")

                # Remove temporary sequence/capture files immediately after each leg to keep disk lean.
                for tmp_f in (seq_path, cap_path):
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
        "details": {"legs": leg_results},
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
    original_bytes: bytes, cfg_path: str = ""
) -> Tuple[bytes, int, int, int, int]:
    """Return `(alt_bytes, init_w, init_h, switch_w, switch_h)` arming mid-stream `format_switch_after_frames`.

    M10 fix: Because `VirtualCaptureDevice` ignores `format_switch_after_frames` when
    `sequence_file` / `manifest_file` is active, this explicitly strips those two keys
    on the temporary mutated source-change config (restored in finally:) so the
    mid-stream format switch genuinely fires.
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
        cur_after = int(swapped.get("format_switch_after_frames", 0) or 0)
        swapped["width"] = init_w
        swapped["height"] = init_h
        swapped["fps_num"] = int(swapped.get("fps_num", 60) or 60)
        swapped["fps_den"] = int(swapped.get("fps_den", 1) or 1)
        swapped["format_switch_after_frames"] = 30 if cur_after <= 0 else cur_after + 1
        swapped["switch_width"] = switch_w
        swapped["switch_height"] = switch_h
        swapped["switch_fps_num"] = 60
        swapped["switch_fps_den"] = 1
        return (json.dumps(swapped, indent=2) + "\n").encode("utf-8"), init_w, init_h, switch_w, switch_h

    lines = text.splitlines()
    init_w = 1920
    init_h = 1080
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
        elif key == "sequence_file":
            seq_file = val

    seq_dims = _read_vpvseq_dims(seq_file, base_dir)
    if seq_dims:
        init_w, init_h = seq_dims

    switch_w = 1280 if init_w != 1280 else 1920
    switch_h = 720 if switch_w == 1280 else 1080

    overrides = {
        "width": str(init_w),
        "height": str(init_h),
        "format_switch_after_frames": "30",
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
            orig_bytes, cfg_path=args.virtual_capture_cfg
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
                proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown
            )
            # Allow enough frames for `format_switch_after_frames=30` + post-switch presentation.
            time.sleep(max(3.0, args.settle_sec))
        except Exception as exc:
            failures.append(f"exception: {exc}")
        finally:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(proc, args.close_timeout_sec)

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
    )
    chronology = verify_source_change_chronology(log_text, init_w, init_h, switch_w, switch_h)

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
            proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown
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
        time.sleep(max(0.5, args.settle_sec))
    except Exception as exc:
        failures.append(f"exception: {exc}")
    finally:
        if proc is not None:
            closed_method, hung, close_posted = close_pid_gracefully(proc, args.close_timeout_sec)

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
                proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown
            )
            time.sleep(max(0.5, args.settle_sec))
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
            time.sleep(max(0.5, args.settle_sec))
            sig_after_apply = file_signature(args.cfg_path)
            if sig_after_apply == sig_before_apply:
                failures.append("vpv.cfg did not change after Apply hook")
        except Exception as exc:
            failures.append(f"exception: {exc}")
        finally:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(proc, args.close_timeout_sec)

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
                proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown
            )
            time.sleep(max(0.5, args.settle_sec))
        except Exception as exc:
            failures.append(f"exception: {exc}")
        finally:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(proc, args.close_timeout_sec)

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
            proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown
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
        time.sleep(max(1.0, args.settle_sec))
    except Exception as exc:
        failures.append(f"exception: {exc}")
    finally:
        if proc is not None:
            closed_method, hung, close_posted = close_pid_gracefully(proc, args.close_timeout_sec)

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
    p.add_argument("--exe", required=True, help="Path to VideoProcessor.exe")
    p.add_argument("--vp-log", required=True, help="Path to vp.log")
    p.add_argument("--cfg-path", required=True, help="Path to vpv.cfg")
    p.add_argument(
        "--virtual-capture-cfg",
        required=True,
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
        help="Maximum allowed player drop ratio before failing or flagging TOO_SLOW_TO_JUDGE (default 0.01 = 1%).",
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


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)
    if not IS_WINDOWS:
        sys.stderr.write("ERROR: test_exe_lifecycle.py requires Windows to launch VideoProcessor.exe.\n")
        return 2
    if not os.path.isfile(args.exe):
        sys.stderr.write(f"ERROR: --exe not found: {args.exe}\n")
        return 2

    # N8: Refuse to run against a deployed install folder, and auto-recover any stale on-disk backups.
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
