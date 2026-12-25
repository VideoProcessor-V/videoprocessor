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
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
import time
from typing import Dict, List, Optional, Sequence, Tuple, Union

# ---------------------------------------------------------------------------
# Verified live vp.log patterns
# ---------------------------------------------------------------------------

DEFAULT_VIRTUAL_CAPTURE_DEVICE = "VP-V Virtual Test Capture [VIRTUAL CAPTURE]"
VIRTUAL_CAPTURE_TITLE_MARKER = "[VIRTUAL CAPTURE]"
LOG_PREFIX_WINDOW_BYTES = 4096

STATUS_PASS = "PASS"
STATUS_FAIL = "FAIL"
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

# M3: Real frames shown patterns.
FIRST_LIVE_FRAME_REVEAL_RX = re.compile(
    r"Renderer transition: process=\d+ generation=(\d+) event=first-live-frame-reveal"
)
ALPHA_TELEMETRY_RX = re.compile(
    r"Alpha presentation telemetry: generation=(\d+).*?\bsource=(\d+)\s+presented=(\d+)(?:.*?\bsession_frames=(\d+))?"
)
EXPLICIT_FRAMES_SHOWN_RX = re.compile(
    r"\b(?:frames_shown|presented_frames)=([1-9]\d*)\b"
)
RENDERED_SOURCE_FRAME_RX = re.compile(
    r"(?:VP submitted geometry:.*?\bsource=|Alpha frame pacing trace:.*?\bsource=|OSD cadence interval:.*?\bsource=|Alpha native profile OSD placement:.*?\bsource_seq=)(\d+)"
)
EARLY_UPLOAD_FRAMES_RX = re.compile(
    r"early upload frames \(\d+ of (\d+) frames took the render upload"
)
VC_DELIVERED_RX = re.compile(
    r"VirtualCaptureDevice:\s+delivery stats phase=\w+ delivered=(\d+)"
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
VK_ESCAPE = 0x1B

IS_WINDOWS = sys.platform == "win32"

if IS_WINDOWS:
    from ctypes import wintypes

    _user32 = ctypes.WinDLL("user32", use_last_error=True)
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


def post_close_route_to_pid(target_pid: int, route: str = "wm_close") -> int:
    """Send a targeted close signal (`wm_close`, `sc_close`, `escape`) to the PID's main window."""
    if not IS_WINDOWS:
        raise RuntimeError("Win32 PostMessageW is only available on Windows.")
    windows = enum_windows_for_pid(target_pid)
    main_win = select_main_window(windows)
    if main_win is None:
        return 0

    if route == "sc_close":
        return 1 if _user32.PostMessageW(main_win.hwnd, WM_SYSCOMMAND, SC_CLOSE, 0) else 0
    if route == "escape":
        # F62: MFC dialog Escape dispatches WM_COMMAND(IDCANCEL), routed by VpvGuiHost::SubclassProc
        # through HandleDialogCancel -> WM_CLOSE on VP-V pathway.
        return 1 if _user32.PostMessageW(main_win.hwnd, WM_COMMAND, IDCANCEL, 0) else 0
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
    """M3: Extract capture-running state, real frames shown, and pool exhaustion evidence."""
    capture_hits = scan_patterns(log_text, CAPTURE_RUNNING_PATTERNS)
    reveals: List[Dict[str, object]] = []
    telemetry_samples: List[Dict[str, object]] = []
    pool_exhausted_hits: List[str] = []
    delivery_fault_hits: List[str] = []
    max_presented = 0
    max_source_frames = 0
    max_vc_delivered = 0

    for line_idx, line in enumerate(log_text.splitlines()):
        m_rev = FIRST_LIVE_FRAME_REVEAL_RX.search(line)
        if m_rev:
            reveals.append(
                {
                    "line_idx": line_idx,
                    "generation": int(m_rev.group(1)),
                    "line": line.strip(),
                }
            )

        m_tel = ALPHA_TELEMETRY_RX.search(line)
        if m_tel:
            gen = int(m_tel.group(1))
            src_cnt = int(m_tel.group(2))
            pres_cnt = int(m_tel.group(3))
            sess_cnt = int(m_tel.group(4)) if m_tel.group(4) is not None else pres_cnt
            max_presented = max(max_presented, pres_cnt, sess_cnt)
            max_source_frames = max(max_source_frames, src_cnt)
            telemetry_samples.append(
                {
                    "line_idx": line_idx,
                    "generation": gen,
                    "source": src_cnt,
                    "presented": pres_cnt,
                    "session_frames": sess_cnt,
                }
            )

        m_exp = EXPLICIT_FRAMES_SHOWN_RX.search(line)
        if m_exp:
            max_presented = max(max_presented, int(m_exp.group(1)))

        m_rsf = RENDERED_SOURCE_FRAME_RX.search(line)
        if m_rsf:
            max_source_frames = max(max_source_frames, int(m_rsf.group(1)))

        m_euf = EARLY_UPLOAD_FRAMES_RX.search(line)
        if m_euf:
            max_source_frames = max(max_source_frames, int(m_euf.group(1)))

        m_vcd = VC_DELIVERED_RX.search(line)
        if m_vcd:
            max_vc_delivered = max(max_vc_delivered, int(m_vcd.group(1)))

        if POOL_EXHAUSTED_RX.search(line):
            pool_exhausted_hits.append(line.strip())
        if DELIVERY_FAULT_RX.search(line):
            delivery_fault_hits.append(line.strip())

    # Pigeonhole proof of life for silent Original mode: once first-live-frame-reveal has fired
    # and zero pool exhaustion occurred on the 48-slot ring, delivering > 48 frames proves at least
    # (max_vc_delivered - 48) frames were consumed and released by the live renderer.
    if len(reveals) > 0 and not pool_exhausted_hits and max_vc_delivered > 48:
        max_source_frames = max(max_source_frames, max_vc_delivered - 48)

    # Only count rendered source frames as frames_shown when at least one live frame reveal fired
    # (prevents a non-presenting pipeline from ever passing M3).
    effective_rendered = max_source_frames if len(reveals) > 0 else 0
    frames_shown = max(max_presented, effective_rendered, len(reveals))
    capture_running = bool(capture_hits) or (max_source_frames > 0) or (len(reveals) > 0)
    clean_shutdown_complete = bool(CLEAN_SHUTDOWN_COMPLETE_RX.search(log_text)) and not bool(
        FORCED_SHUTDOWN_RX.search(log_text)
    )
    return {
        "capture_running": capture_running,
        "capture_hits": capture_hits,
        "frames_shown": frames_shown,
        "source_frames": max_source_frames,
        "first_live_frame_reveals": reveals,
        "telemetry_sample_count": len(telemetry_samples),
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
    source_frames: int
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


def build_child_env(virtual_capture_cfg: Optional[str]) -> Dict[str, str]:
    env = dict(os.environ)
    if virtual_capture_cfg:
        env["VP_VIRTUAL_CAPTURE_CONFIG"] = os.path.abspath(virtual_capture_cfg)
    else:
        env.pop("VP_VIRTUAL_CAPTURE_CONFIG", None)
    return env


def launch_exe(
    exe_path: str,
    virtual_capture_cfg: Optional[str],
    capture_device_name: Optional[str] = None,
    extra_args: Optional[Sequence[str]] = None,
    cwd: Optional[str] = None,
) -> subprocess.Popen[bytes]:
    env = build_child_env(virtual_capture_cfg)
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
    """Wait until the virtual capture window is visible AND frames are actually being shown."""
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
            and int(pol["frames_shown"]) >= max(1, min_frames_shown)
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
) -> Tuple[RunResult, str]:
    log_text, log_offset_end, delta_bytes = read_log_delta(
        vp_log_path, log_snapshot_start
    )
    max_gen, gens_seen, _ = parse_renderer_generations(log_text)
    pol = parse_proof_of_life(log_text)
    build_id = parse_build_identity(log_text, require_renderer=require_renderer_identity)
    extra_restarts = max(0, max_gen - 1)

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
        source_frames=int(pol["source_frames"]),
        max_renderer_generation=max_gen,
        renderer_generations_seen=gens_seen,
        extra_restarts=extra_restarts,
        build_identity=build_id,
        pool_exhausted_hits=list(pol["pool_exhausted_hits"]),
        delivery_fault_hits=list(pol["delivery_fault_hits"]),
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
    # MFC modal dialog InitInstance() returns FALSE -> CWinAppEx::ExitInstance() returns
    # m_msgCur.wParam (often timer ID 1..32 on clean shutdown when timers ran during retirement).
    # Accept small non-zero return codes ONLY when not hung AND vp.log confirms clean teardown
    # with zero Forced shutdown lines; reject any crash/watchdog/forced code unconditionally.
    clean_mfc_exit = (
        (not res.hung)
        and res.clean_shutdown_complete
        and res.exit_code is not None
        and 0 <= res.exit_code <= 32
    )
    if res.exit_code != 0 and not clean_mfc_exit:
        errs.append(f"exit_code={res.exit_code} (expected 0 or verified clean MFC teardown)")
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


def check_proof_of_life_assertions(
    res: RunResult,
    min_frames_shown: int,
    expected_generation: Optional[int] = 1,
    max_allowed_generation: Optional[int] = None,
) -> List[str]:
    """M3 & S11: Enforce real capture, real frames shown (> 0), and renderer generation count."""
    errs: List[str] = []
    if not res.capture_running:
        errs.append("M3 proof-of-life FAILED: capture never reached CAPTURING / active state")
    if res.frames_shown < max(1, min_frames_shown):
        errs.append(
            f"M3 proof-of-life FAILED: frames_shown={res.frames_shown} (required >= {max(1, min_frames_shown)})"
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
    log_snap = snapshot_log_state(args.vp_log)
    t0 = time.monotonic()
    proc: Optional[subprocess.Popen[bytes]] = None
    titles: List[str] = []
    closed_method = "not_started"
    close_posted = 0
    hung = False
    try:
        proc = launch_exe(args.exe, None, capture_device_name=None)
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
    """M3 & S11: Repeated clean starts/stops (default 20 cycles) with proof of life & gen == 1."""
    cycles: List[Dict[str, object]] = []
    failures: List[str] = []
    total_restarts = 0

    for idx in range(1, args.cycles + 1):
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

        for msg in cycle_failures:
            failures.append(f"cycle {idx}: {msg}")

        cycles.append(
            {
                "cycle": idx,
                "extra_restarts": res.extra_restarts,
                "renderer_generation": res.max_renderer_generation,
                "frames_shown": res.frames_shown,
                "passed": len(cycle_failures) == 0,
                "failures": cycle_failures,
                "run": dataclasses.asdict(res),
            }
        )

    return {
        "name": "1_shipped_default_clean_start_stop",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": total_restarts,
        "failures": failures,
        "details": {"cycles_requested": args.cycles, "cycles": cycles},
    }


def scenario_1b_feeder_close_before_playback(args: argparse.Namespace) -> Dict[str, object]:
    """M2 & S14: Close with virtual capture feeder selected BEFORE playback starts (VP-V & Original via vpv.cfg)."""
    # Tuple: (leg_name, use_original_pathway, route)
    legs = (
        ("vpv_before_playback_wm_close", False, "wm_close"),
        ("original_before_playback_wm_close", True, "wm_close"),
    )
    leg_results: List[Dict[str, object]] = []
    failures: List[str] = []
    total_restarts = 0

    for leg_name, use_original_pathway, route in legs:
        cfg_existed, cfg_orig_bytes = _backup_file_state(args.cfg_path)
        log_snap = snapshot_log_state(args.vp_log)
        t0 = time.monotonic()
        proc: Optional[subprocess.Popen[bytes]] = None
        marker_found = False
        titles: List[str] = []
        closed_method = "not_started"
        close_posted = 0
        hung = False
        leg_failures: List[str] = []
        try:
            if use_original_pathway:
                atomic_write_bytes(
                    args.cfg_path,
                    _set_vpv_cfg_original_pathway(cfg_orig_bytes, True),
                )
            proc = launch_exe(
                args.exe,
                args.virtual_capture_cfg,
                capture_device_name=args.capture_device,
            )
            # Close immediately once the window appears (before waiting for steady playback).
            marker_found, titles = wait_for_virtual_capture_window(
                proc.pid, args.startup_wait_sec
            )
        except Exception as exc:
            leg_failures.append(f"exception: {exc}")
        finally:
            try:
                if proc is not None:
                    closed_method, hung, close_posted = close_pid_gracefully(
                        proc, args.close_timeout_sec, route=route
                    )
            finally:
                if use_original_pathway:
                    _restore_file_state(args.cfg_path, cfg_existed, cfg_orig_bytes)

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
        "name": "1b_feeder_close_before_playback",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": total_restarts,
        "failures": failures,
        "details": {"legs": leg_results},
    }


def scenario_1c_feeder_close_during_playback_routes(args: argparse.Namespace) -> Dict[str, object]:
    """M2 & S14: Close while frames are actively flowing across routes (wm_close/sc_close/escape) in VP-V & Original."""
    # F62 (Owner 2026-12-24): Escape routes through close on VP-V only; Original keeps Bill's behavior.
    # Tuple: (leg_name, use_original_pathway, route)
    legs = (
        ("vpv_active_wm_close", False, "wm_close"),
        ("vpv_active_sc_close", False, "sc_close"),
        ("vpv_active_escape", False, "escape"),
        ("original_active_wm_close", True, "wm_close"),
        ("original_active_sc_close", True, "sc_close"),
    )
    leg_results: List[Dict[str, object]] = []
    failures: List[str] = []
    total_restarts = 0

    for leg_name, use_original_pathway, route in legs:
        cfg_existed, cfg_orig_bytes = _backup_file_state(args.cfg_path)
        log_snap = snapshot_log_state(args.vp_log)
        t0 = time.monotonic()
        proc: Optional[subprocess.Popen[bytes]] = None
        marker_found = False
        titles: List[str] = []
        closed_method = "not_started"
        close_posted = 0
        hung = False
        leg_failures: List[str] = []
        try:
            if use_original_pathway:
                atomic_write_bytes(
                    args.cfg_path,
                    _set_vpv_cfg_original_pathway(cfg_orig_bytes, True),
                )
            proc = launch_exe(
                args.exe,
                args.virtual_capture_cfg,
                capture_device_name=args.capture_device,
            )
            marker_found, titles = wait_for_proof_of_life(
                proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown
            )
            time.sleep(max(0.5, args.settle_sec))
        except Exception as exc:
            leg_failures.append(f"exception: {exc}")
        finally:
            try:
                if proc is not None:
                    closed_method, hung, close_posted = close_pid_gracefully(
                        proc, args.close_timeout_sec, route=route
                    )
            finally:
                if use_original_pathway:
                    _restore_file_state(args.cfg_path, cfg_existed, cfg_orig_bytes)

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
        "name": "1c_feeder_close_during_playback_routes",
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
    """M10: Strict chronological ordered evidence: first format shown -> switch -> second format shown."""
    existed, orig_bytes = _backup_file_state(args.virtual_capture_cfg)
    if not existed or orig_bytes is None:
        return {
            "name": "2_source_change",
            "required": True,
            "status": STATUS_FAIL,
            "extra_restarts": 0,
            "failures": [f"virtual capture config missing: {args.virtual_capture_cfg}"],
            "details": {},
        }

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

    failures: List[str] = []
    log_snap = snapshot_log_state(args.vp_log)
    t0 = time.monotonic()
    proc: Optional[subprocess.Popen[bytes]] = None
    marker_found = False
    titles: List[str] = []
    closed_method = "not_started"
    close_posted = 0
    hung = False
    try:
        atomic_write_bytes(args.virtual_capture_cfg, alt_bytes)
        proc = launch_exe(
            args.exe,
            args.virtual_capture_cfg,
            capture_device_name=args.capture_device,
        )
        marker_found, titles = wait_for_proof_of_life(
            proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown
        )
        # Allow enough frames for `format_switch_after_frames=30` + post-switch presentation.
        time.sleep(max(3.0, args.settle_sec))
    except Exception as exc:
        failures.append(f"exception: {exc}")
    finally:
        try:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(proc, args.close_timeout_sec)
        finally:
            _restore_file_state(args.virtual_capture_cfg, existed, orig_bytes)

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

    return {
        "name": "2_source_change",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {
            "initial_resolution": f"{init_w}x{init_h}",
            "target_switch_resolution": f"{switch_w}x{switch_h}",
            "chronology": chronology,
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

    return {
        "name": "3_profile_or_rule_switch",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {"hook": hook_info, "run": dataclasses.asdict(res)},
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

    existed, orig_bytes = _backup_file_state(args.cfg_path)
    failures: List[str] = []
    hook_info: Dict[str, object] = {}
    sig_initial = file_signature(args.cfg_path)
    sig_before_apply: Dict[str, object] = {}
    sig_after_apply: Dict[str, object] = {}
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
        try:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(proc, args.close_timeout_sec)
        finally:
            _restore_file_state(args.cfg_path, existed, orig_bytes)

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

    return {
        "name": "4_config_edit_and_apply",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {
            "sig_initial": sig_initial,
            "sig_before_apply": sig_before_apply,
            "sig_after_apply": sig_after_apply,
            "hook": hook_info,
            "run": dataclasses.asdict(res),
        },
    }


def scenario_5_damaged_vpv_cfg(args: argparse.Namespace) -> Dict[str, object]:
    existed, orig_bytes = _backup_file_state(args.cfg_path)
    corrupt_payload = b"[[[CORRUPT_VPV_CFG\n=broken=line\x00\xff\n"
    failures: List[str] = []
    log_snap = snapshot_log_state(args.vp_log)
    t0 = time.monotonic()
    proc: Optional[subprocess.Popen[bytes]] = None
    marker_found = False
    titles: List[str] = []
    closed_method = "not_started"
    close_posted = 0
    hung = False
    try:
        atomic_write_bytes(args.cfg_path, corrupt_payload)
        proc = launch_exe(
            args.exe,
            args.virtual_capture_cfg,
            capture_device_name=args.capture_device,
        )
        marker_found, titles = wait_for_proof_of_life(
            proc, args.vp_log, log_snap, args.startup_wait_sec, args.min_frames_shown
        )
        time.sleep(max(0.5, args.settle_sec))
    except Exception as exc:
        failures.append(f"exception: {exc}")
    finally:
        try:
            if proc is not None:
                closed_method, hung, close_posted = close_pid_gracefully(proc, args.close_timeout_sec)
        finally:
            _restore_file_state(args.cfg_path, existed, orig_bytes)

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

    return {
        "name": "5_damaged_vpv_cfg",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {"run": dataclasses.asdict(res)},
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

    return {
        "name": "6_forced_renderer_failure_retry",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": res.extra_restarts,
        "failures": failures,
        "details": {
            "hook": hook_info,
            "failure_retry_hits": failure_retry_hits,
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

    default_backup: Tuple[bool, Optional[bytes]] = (False, None)
    if args.default_cfg and os.path.isfile(args.default_cfg):
        default_backup = _backup_file_state(args.cfg_path)
        with open(args.default_cfg, "rb") as f:
            atomic_write_bytes(args.cfg_path, f.read())

    results: List[Dict[str, object]] = []
    try:
        results.append(scenario_0_normal_start_no_feeder(args))
        results.append(scenario_1_shipped_default_clean_start_stop(args))
        results.append(scenario_1b_feeder_close_before_playback(args))
        results.append(scenario_1c_feeder_close_during_playback_routes(args))
        results.append(scenario_2_source_change(args))
        results.append(scenario_3_profile_or_rule_switch(args))
        results.append(scenario_4_config_edit_and_apply(args))
        results.append(scenario_5_damaged_vpv_cfg(args))
        results.append(scenario_6_forced_renderer_failure_retry(args))
    finally:
        if args.default_cfg and os.path.isfile(args.default_cfg):
            _restore_file_state(args.cfg_path, default_backup[0], default_backup[1])

    passed_scenarios = [r["name"] for r in results if r["status"] == STATUS_PASS]
    failed_scenarios = [r["name"] for r in results if r["status"] == STATUS_FAIL]
    unverified_scenarios = [r["name"] for r in results if r["status"] == STATUS_UNVERIFIED]
    skipped_scenarios = [r["name"] for r in results if r["status"] == STATUS_SKIPPED]

    # M4: Strict default ON. Any UNVERIFIED yields INCOMPLETE and non-zero exit (2),
    # NEVER PASS or exit 0 (unless --allow-unverified-dev is explicitly opted in for dev).
    if failed_scenarios:
        overall_status = STATUS_FAIL
        exit_code = 1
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
        "cycles": args.cycles,
        "min_frames_shown": args.min_frames_shown,
        "strict_mode": not bool(args.allow_unverified_dev),
        "allow_unverified_dev": bool(args.allow_unverified_dev),
        "allow_dirty_dev": bool(args.allow_dirty_dev),
        "counts": counts,
        "unverified_scenarios": unverified_scenarios,
        "skipped_scenarios": skipped_scenarios,
        "overall_status": overall_status,
        "scenarios": results,
    }
    atomic_write_bytes(args.report, (json.dumps(report, indent=2) + "\n").encode("utf-8"))

    print(f"{'Scenario':<42} {'Status':<11} {'Restarts':>8}  Notes")
    for r in results:
        note = "; ".join(r["failures"]) if r["failures"] else r.get("details", {}).get("reason", "ok")
        print(f"{r['name']:<42} {r['status']:<11} {r['extra_restarts']:>8}  {note}")
    print(
        f"\nSummary: overall={overall_status} "
        f"(passed={counts['passed']}, failed={counts['failed']}, "
        f"unverified={counts['unverified']}, skipped={counts['skipped']}, total={counts['total']})"
    )
    if unverified_scenarios:
        print(f"Unverified scenarios: {', '.join(unverified_scenarios)}")
    print(f"Report written to: {os.path.abspath(args.report)}")
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
