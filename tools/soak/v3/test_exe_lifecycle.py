#!/usr/bin/env python3
"""
Soak V3 Stage 1 — F2 Restart & Executable Lifecycle Suite (`test_exe_lifecycle.py`).

Launches the real `VideoProcessor.exe` with `VP_VIRTUAL_CAPTURE_CONFIG` set ONLY
in the child process environment dictionary (never modifying system/user env),
tails `vp.log` incrementally from per-launch byte offsets + prefix SHA-256 so
prior runs never pollute counts and truncate-on-launch never hides new entries,
and enforces strictly PID-only process management (WM_CLOSE to HWNDs owned by
`proc.pid`; PID-scoped `proc.terminate()` / `proc.kill()` only after timeout).
NEVER kills by process name.

Stdlib-only Python 3 (compatible with C:\\Program Files\\KiCad\\9.0\\bin\\python.exe).

Scenarios (shipped defaults first):
  0. 0_normal_start_no_feeder
       Normal launch without VP_VIRTUAL_CAPTURE_CONFIG must never arm the feeder.
  1. 1_shipped_default_clean_start_stop
       Repeated clean starts/stops (default 5 cycles). Asserts extra_restarts == 0 (F2),
       clean exit code (0), no hung process, vp.log grew (log_delta_bytes > 0), and
       [VIRTUAL CAPTURE] safety marker in a visible window title owned by the child PID.
  2. 2_source_change
       Mutates virtual capture config to arm mid-stream `format_switch_after_frames`
       with a distinct target resolution (asserting alt_bytes != orig_bytes), launches
       VideoProcessor.exe, verifies bounded restarts, clean exit, safety marker,
       log growth, and format-switch/reconfigure evidence in vp.log (marking UNVERIFIED
       cleanly if no switch log line appears), and restores original config bytes in
       finally AFTER closing the process.
  3. 3_profile_or_rule_switch
       Runs optional --hook-profile-switch while the exe is live; checks bounded
       restarts, clean exit, marker, no fallback, log growth, and no hang.
       Reports UNVERIFIED honestly when no hook is passed.
  4. 4_config_edit_and_apply
       Verifies vpv.cfg SHA-256 and mtime_ns are unchanged BEFORE Apply, then runs
       --hook-config-apply and verifies apply behavior / change only after Apply,
       clean exit, marker, no fallback, log growth, and no hang.
       Reports UNVERIFIED honestly when no hook is passed.
  5. 5_damaged_vpv_cfg
       Backs up vpv.cfg, writes corrupt content, launches VideoProcessor.exe,
       always closes process and restores backup (or deletes if originally absent)
       in finally. Asserts no crash, clean exit, marker, log growth, no restart loop,
       and FAILS if vp.log contains "falling back to Original pathway"
       (Owner 2026-12-24 ruling: stay in VP-V; proven RED on 3891ced8c).
  6. 6_forced_renderer_failure_retry
       Runs optional --hook-force-renderer-fail command and verifies a real
       failure/retry event in vp.log, bounded retry, clean exit, marker, no fallback,
       log growth, and zero infinite restart loop. Reports UNVERIFIED honestly when
       no hook is passed.

Scratch-Tree Product-Breaking Negative Control Recipe (ZERO debug switches in prod):
  1. Create a temporary scratch copy of the repo (separate worktree/directory).
  2. In the scratch copy ONLY, inside src/VP-V/gui/VpvGuiHost.cpp inside
     VpvGuiHost::OnInitDialog, add a one-shot call:
         static bool fired = false;
         if (!fired) { fired = true; dlg.OnCommandRendererRestart(); }
  3. Build VideoProcessor.exe from the scratch copy ONLY (never commit or ship).
  4. Run run_exe_lifecycle.ps1 with -ExePath pointing to the scratch build.
  5. Confirm 1_shipped_default_clean_start_stop FAILS with extra_restarts >= 1
     and non-zero exit code, proving F2 detection is live and non-vacuous.
  6. Delete the scratch copy after confirming RED.

Verified live vp.log patterns (C:\\dev\\vp-train2-build):
  - VideoProcessorDlg.cpp:6289, 6298, 6325, 6326, 7640, 12881, 14856, 14917, 15228, 15518
  - VpvGuiHost.cpp:404, 410, 426, 432, 667, 1931
  - VpvShutdownAndRetry.cpp:80, 89, 95, 106, 112, 128, 191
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
import subprocess
import sys
import tempfile
import time
from typing import Dict, List, Optional, Sequence, Tuple, Union

# ---------------------------------------------------------------------------
# Verified live vp.log patterns
# ---------------------------------------------------------------------------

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

VIRTUAL_CAPTURE_TITLE_MARKER = "[VIRTUAL CAPTURE]"
LOG_PREFIX_WINDOW_BYTES = 4096

STATUS_PASS = "PASS"
STATUS_FAIL = "FAIL"
STATUS_UNVERIFIED = "UNVERIFIED"


def build_source_change_patterns(
    switch_width: int, switch_height: int
) -> Tuple[Tuple[str, re.Pattern[str]], ...]:
    return (
        (
            "capture_video_state_ack",
            re.compile(r"Capture video-state acknowledgement:"),
        ),
        (
            "capture_video_state_change_class",
            re.compile(r"source_change_class=|applied_change_class="),
        ),
        (
            "renderer_rejected_capture_video_state",
            re.compile(
                r"Renderer rejected capture video state update; action=restart renderer|"
                r"Capture video state update was rejected by renderer; restarting renderer"
            ),
        ),
        (
            "target_resolution_logged",
            re.compile(rf"\b{int(switch_width)}x{int(switch_height)}\b"),
        ),
        (
            "format_switch_or_reconfigure",
            re.compile(
                r"OnCaptureDeviceVideoStateChange|VideoStateChange|format.?switch|reconfigur",
                re.IGNORECASE,
            ),
        ),
    )


# ---------------------------------------------------------------------------
# Win32 ctypes helpers (PID-only window discovery and WM_CLOSE)
# ---------------------------------------------------------------------------

WM_CLOSE = 0x0010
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


def post_wm_close_to_pid(target_pid: int) -> int:
    """Post WM_CLOSE to visible/titled top-level windows owned by `target_pid`."""
    if not IS_WINDOWS:
        raise RuntimeError("Win32 PostMessageW is only available on Windows.")
    windows = enum_windows_for_pid(target_pid)
    posted = 0
    for win in windows:
        if win.visible or win.title:
            if _user32.PostMessageW(win.hwnd, WM_CLOSE, 0, 0):
                posted += 1
    if posted == 0:
        for win in windows:
            if _user32.PostMessageW(win.hwnd, WM_CLOSE, 0, 0):
                posted += 1
    return posted


# ---------------------------------------------------------------------------
# File / log utilities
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


def get_log_offset(log_path: str) -> int:
    if not os.path.exists(log_path):
        return 0
    return os.path.getsize(log_path)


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
    """Read new bytes written to `log_path` since `start`.

    Resets read offset to 0 if the file shrunk OR if the trailing prefix window
    hash changed (catching truncate-and-overwrite-past-old-size on launch).
    Returns `(decoded_text, new_end_offset, delta_bytes)`.
    """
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


# ---------------------------------------------------------------------------
# Process lifecycle (strictly PID-only)
# ---------------------------------------------------------------------------

@dataclasses.dataclass
class RunResult:
    pid: int
    exit_code: Optional[int]
    closed_method: str
    hung: bool
    marker_found: bool
    window_titles: List[str]
    log_offset_start: int
    log_offset_end: int
    log_delta_bytes: int
    restart_hits: List[Dict[str, str]]
    live_config_hits: List[Dict[str, str]]
    fallback_hits: List[Dict[str, str]]
    keyboard_close_hits: List[Dict[str, str]]
    duration_sec: float


def build_child_env(virtual_capture_cfg: Optional[str]) -> Dict[str, str]:
    env = dict(os.environ)
    if virtual_capture_cfg:
        env["VP_VIRTUAL_CAPTURE_CONFIG"] = os.path.abspath(virtual_capture_cfg)
    else:
        env.pop("VP_VIRTUAL_CAPTURE_CONFIG", None)
    return env


def launch_exe(
    exe_path: str, virtual_capture_cfg: Optional[str], cwd: Optional[str] = None
) -> subprocess.Popen[bytes]:
    env = build_child_env(virtual_capture_cfg)
    work_dir = cwd if cwd else os.path.dirname(os.path.abspath(exe_path))
    return subprocess.Popen(
        [os.path.abspath(exe_path)],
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
        time.sleep(0.25)
    return False, last_titles


def close_pid_gracefully(
    proc: subprocess.Popen[bytes], close_timeout_sec: float
) -> Tuple[str, bool]:
    """Close `proc` by PID only (WM_CLOSE -> PID terminate -> PID kill)."""
    if proc.poll() is not None:
        return "exited_before_close", False

    posted = post_wm_close_to_pid(proc.pid)
    deadline = time.monotonic() + max(1.0, close_timeout_sec)
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            return f"wm_close(posted={posted})", False
        time.sleep(0.2)

    hung = True
    try:
        proc.terminate()
    except OSError:
        pass
    term_deadline = time.monotonic() + 5.0
    while time.monotonic() < term_deadline:
        if proc.poll() is not None:
            return f"forced_terminate(wm_close_posted={posted})", hung
        time.sleep(0.2)

    try:
        proc.kill()
    except OSError:
        pass
    try:
        proc.wait(timeout=5.0)
    except subprocess.TimeoutExpired:
        pass
    return f"forced_kill(wm_close_posted={posted})", hung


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
) -> Tuple[RunResult, str]:
    log_text, log_offset_end, delta_bytes = read_log_delta(
        vp_log_path, log_snapshot_start
    )
    res = RunResult(
        pid=proc.pid,
        exit_code=proc.returncode,
        closed_method=closed_method,
        hung=hung,
        marker_found=marker_found,
        window_titles=window_titles,
        log_offset_start=log_snapshot_start.offset,
        log_offset_end=log_offset_end,
        log_delta_bytes=delta_bytes,
        restart_hits=scan_patterns(log_text, RESTART_PATTERNS),
        live_config_hits=scan_patterns(log_text, LIVE_CONFIG_APPLY_PATTERNS),
        fallback_hits=scan_patterns(log_text, FALLBACK_FORBIDDEN_PATTERNS),
        keyboard_close_hits=scan_patterns(log_text, KEYBOARD_CLOSE_PATTERNS),
        duration_sec=round(time.monotonic() - started_monotonic, 3),
    )
    return res, log_text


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


# ---------------------------------------------------------------------------
# Scenarios
# ---------------------------------------------------------------------------

def scenario_1_shipped_default_clean_start_stop(args: argparse.Namespace) -> Dict[str, object]:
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
        hung = False
        cycle_failures: List[str] = []
        try:
            proc = launch_exe(args.exe, args.virtual_capture_cfg)
            marker_found, titles = wait_for_virtual_capture_window(
                proc.pid, args.startup_wait_sec
            )
            time.sleep(max(0.5, args.settle_sec))
        except Exception as exc:
            cycle_failures.append(f"exception: {exc}")
        finally:
            if proc is not None:
                closed_method, hung = close_pid_gracefully(proc, args.close_timeout_sec)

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
            proc, args.vp_log, log_snap, marker_found, titles, closed_method, hung, t0
        )
        restarts = len(res.restart_hits)
        total_restarts += restarts

        if res.log_delta_bytes <= 0:
            cycle_failures.append("vp.log did not grow (log_delta_bytes=0)")
        if restarts != 0:
            cycle_failures.append(f"extra_restarts={restarts} (expected 0)")
        if res.exit_code != 0:
            cycle_failures.append(f"exit_code={res.exit_code} (expected 0)")
        if res.hung:
            cycle_failures.append(f"hung=True ({res.closed_method})")
        if not res.marker_found:
            cycle_failures.append(
                f"missing title marker {VIRTUAL_CAPTURE_TITLE_MARKER!r}; saw {res.window_titles}"
            )
        if res.fallback_hits:
            cycle_failures.append(f"forbidden fallback hit(s): {len(res.fallback_hits)}")

        for msg in cycle_failures:
            failures.append(f"cycle {idx}: {msg}")

        cycles.append(
            {
                "cycle": idx,
                "extra_restarts": restarts,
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


def _mutate_virtual_capture_config(original_bytes: bytes) -> Tuple[bytes, int, int]:
    """Return `(alt_bytes, switch_width, switch_height)` arming mid-stream `format_switch_after_frames`."""
    text = original_bytes.decode("utf-8", errors="replace")
    try:
        parsed = json.loads(text)
    except json.JSONDecodeError:
        parsed = None

    if isinstance(parsed, dict):
        swapped = dict(parsed)
        cur_w = int(swapped.get("width", 1920))
        switch_w = 1280 if cur_w != 1280 else 1920
        switch_h = 720 if switch_w == 1280 else 1080
        cur_after = int(swapped.get("format_switch_after_frames", 0) or 0)
        swapped["format_switch_after_frames"] = 30 if cur_after <= 0 else cur_after + 1
        swapped["switch_width"] = switch_w
        swapped["switch_height"] = switch_h
        swapped["switch_fps_num"] = 60
        swapped["switch_fps_den"] = 1
        return (json.dumps(swapped, indent=2) + "\n").encode("utf-8"), switch_w, switch_h

    lines = text.splitlines()
    cur_w = 1920
    for line in lines:
        stripped = line.strip()
        if stripped.lower().startswith("width="):
            try:
                cur_w = int(stripped.split("=", 1)[1].strip())
            except ValueError:
                pass
    switch_w = 1280 if cur_w != 1280 else 1920
    switch_h = 720 if switch_w == 1280 else 1080

    overrides = {
        "format_switch_after_frames": "30",
        "switch_width": str(switch_w),
        "switch_height": str(switch_h),
        "switch_fps_num": "60",
        "switch_fps_den": "1",
    }
    seen = set()
    out_lines: List[str] = []
    for line in lines:
        stripped = line.strip()
        if "=" in stripped and not stripped.startswith("#"):
            key = stripped.split("=", 1)[0].strip().lower()
            if key in overrides:
                out_lines.append(f"{key}={overrides[key]}")
                seen.add(key)
                continue
        out_lines.append(line)
    for k, v in overrides.items():
        if k not in seen:
            out_lines.append(f"{k}={v}")
    return ("\n".join(out_lines) + "\n").encode("utf-8"), switch_w, switch_h


def scenario_2_source_change(args: argparse.Namespace) -> Dict[str, object]:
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

    alt_bytes, switch_w, switch_h = _mutate_virtual_capture_config(orig_bytes)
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
    hung = False
    try:
        atomic_write_bytes(args.virtual_capture_cfg, alt_bytes)
        proc = launch_exe(args.exe, args.virtual_capture_cfg)
        marker_found, titles = wait_for_virtual_capture_window(
            proc.pid, args.startup_wait_sec
        )
        # Allow enough frames for `format_switch_after_frames=30` to fire mid-stream.
        time.sleep(max(2.0, args.settle_sec))
    except Exception as exc:
        failures.append(f"exception: {exc}")
    finally:
        try:
            if proc is not None:
                closed_method, hung = close_pid_gracefully(proc, args.close_timeout_sec)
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
        proc, args.vp_log, log_snap, marker_found, titles, closed_method, hung, t0
    )
    restarts = len(res.restart_hits)
    source_change_hits = scan_patterns(
        log_text, build_source_change_patterns(switch_w, switch_h)
    )

    if res.log_delta_bytes <= 0:
        failures.append("vp.log did not grow (log_delta_bytes=0)")
    if restarts > args.max_source_change_restarts:
        failures.append(
            f"restarts={restarts} exceeded bound {args.max_source_change_restarts}"
        )
    if res.exit_code != 0:
        failures.append(f"exit_code={res.exit_code} (expected 0)")
    if res.hung:
        failures.append(f"hung=True ({res.closed_method})")
    if not res.marker_found:
        failures.append(
            f"missing title marker {VIRTUAL_CAPTURE_TITLE_MARKER!r}; saw {res.window_titles}"
        )
    if res.fallback_hits:
        failures.append(f"forbidden fallback hit(s): {len(res.fallback_hits)}")

    status = STATUS_FAIL if failures else STATUS_PASS
    reason = "ok"
    if not failures and not source_change_hits and restarts == 0:
        status = STATUS_UNVERIFIED
        reason = (
            f"format_switch_after_frames armed ({switch_w}x{switch_h}, alt_bytes != orig_bytes) "
            "but no explicit format-switch/reconfigure evidence appeared in vp.log"
        )

    return {
        "name": "2_source_change",
        "required": True,
        "status": status,
        "extra_restarts": restarts,
        "failures": failures,
        "details": {
            "reason": reason,
            "uses_format_switch_after_frames": True,
            "target_switch_resolution": f"{switch_w}x{switch_h}",
            "source_change_hits": source_change_hits,
            "run": dataclasses.asdict(res),
        },
    }


def scenario_3_profile_or_rule_switch(args: argparse.Namespace) -> Dict[str, object]:
    if not args.hook_profile_switch:
        return {
            "name": "3_profile_or_rule_switch",
            "required": False,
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
    hung = False
    try:
        proc = launch_exe(args.exe, args.virtual_capture_cfg)
        marker_found, titles = wait_for_virtual_capture_window(
            proc.pid, args.startup_wait_sec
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
            closed_method, hung = close_pid_gracefully(proc, args.close_timeout_sec)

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
        proc, args.vp_log, log_snap, marker_found, titles, closed_method, hung, t0
    )
    restarts = len(res.restart_hits)
    if res.log_delta_bytes <= 0:
        failures.append("vp.log did not grow (log_delta_bytes=0)")
    if restarts > args.max_switch_restarts:
        failures.append(f"restarts={restarts} exceeded bound {args.max_switch_restarts}")
    if res.hung:
        failures.append(f"hung=True ({res.closed_method})")
    if res.exit_code != 0:
        failures.append(f"exit_code={res.exit_code} (expected 0)")
    if not res.marker_found:
        failures.append(
            f"missing title marker {VIRTUAL_CAPTURE_TITLE_MARKER!r}; saw {res.window_titles}"
        )
    if res.fallback_hits:
        failures.append(f"forbidden fallback hit(s): {len(res.fallback_hits)}")

    return {
        "name": "3_profile_or_rule_switch",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": restarts,
        "failures": failures,
        "details": {"hook": hook_info, "run": dataclasses.asdict(res)},
    }


def scenario_4_config_edit_and_apply(args: argparse.Namespace) -> Dict[str, object]:
    if not args.hook_config_apply:
        return {
            "name": "4_config_edit_and_apply",
            "required": False,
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
    hung = False
    try:
        proc = launch_exe(args.exe, args.virtual_capture_cfg)
        marker_found, titles = wait_for_virtual_capture_window(
            proc.pid, args.startup_wait_sec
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
                closed_method, hung = close_pid_gracefully(proc, args.close_timeout_sec)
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
        proc, args.vp_log, log_snap, marker_found, titles, closed_method, hung, t0
    )
    if res.log_delta_bytes <= 0:
        failures.append("vp.log did not grow (log_delta_bytes=0)")
    if res.exit_code != 0:
        failures.append(f"exit_code={res.exit_code} (expected 0)")
    if res.hung:
        failures.append(f"hung=True ({res.closed_method})")
    if not res.marker_found:
        failures.append(
            f"missing title marker {VIRTUAL_CAPTURE_TITLE_MARKER!r}; saw {res.window_titles}"
        )
    if res.fallback_hits:
        failures.append(f"forbidden fallback hit(s): {len(res.fallback_hits)}")

    return {
        "name": "4_config_edit_and_apply",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": len(res.restart_hits),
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
    hung = False
    try:
        atomic_write_bytes(args.cfg_path, corrupt_payload)
        proc = launch_exe(args.exe, args.virtual_capture_cfg)
        marker_found, titles = wait_for_virtual_capture_window(
            proc.pid, args.startup_wait_sec
        )
        time.sleep(max(0.5, args.settle_sec))
    except Exception as exc:
        failures.append(f"exception: {exc}")
    finally:
        try:
            if proc is not None:
                closed_method, hung = close_pid_gracefully(proc, args.close_timeout_sec)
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
        proc, args.vp_log, log_snap, marker_found, titles, closed_method, hung, t0
    )
    restarts = len(res.restart_hits)
    if res.log_delta_bytes <= 0:
        failures.append("vp.log did not grow (log_delta_bytes=0)")
    if res.fallback_hits:
        failures.append(
            "Owner 2026-12-24 ruling violation: vp.log contains 'falling back to Original pathway' "
            f"({len(res.fallback_hits)} hit(s))"
        )
    if restarts > args.max_damaged_cfg_restarts:
        failures.append(
            f"restart loop detected: restarts={restarts} > {args.max_damaged_cfg_restarts}"
        )
    if res.exit_code != 0:
        failures.append(f"exit_code={res.exit_code} (expected 0 / no crash)")
    if res.hung:
        failures.append(f"hung=True ({res.closed_method})")
    if not res.marker_found:
        failures.append(
            f"missing title marker {VIRTUAL_CAPTURE_TITLE_MARKER!r}; saw {res.window_titles}"
        )

    return {
        "name": "5_damaged_vpv_cfg",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": restarts,
        "failures": failures,
        "details": {"run": dataclasses.asdict(res)},
    }


def scenario_6_forced_renderer_failure_retry(args: argparse.Namespace) -> Dict[str, object]:
    if not args.hook_force_renderer_fail:
        return {
            "name": "6_forced_renderer_failure_retry",
            "required": False,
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
    hung = False
    try:
        proc = launch_exe(args.exe, args.virtual_capture_cfg)
        marker_found, titles = wait_for_virtual_capture_window(
            proc.pid, args.startup_wait_sec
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
            closed_method, hung = close_pid_gracefully(proc, args.close_timeout_sec)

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
        proc, args.vp_log, log_snap, marker_found, titles, closed_method, hung, t0
    )
    restarts = len(res.restart_hits)
    failure_retry_hits = scan_patterns(log_text, RENDERER_FAILURE_RETRY_PATTERNS)

    if res.log_delta_bytes <= 0:
        failures.append("vp.log did not grow (log_delta_bytes=0)")
    if not failure_retry_hits and restarts == 0:
        failures.append(
            "forced renderer failure hook produced no failure/retry event in vp.log"
        )
    if restarts > args.max_retry_restarts:
        failures.append(
            f"unbounded restart/retry detected: restarts={restarts} > {args.max_retry_restarts}"
        )
    if res.exit_code != 0:
        failures.append(f"exit_code={res.exit_code} (expected 0)")
    if res.hung:
        failures.append(f"hung=True ({res.closed_method})")
    if not res.marker_found:
        failures.append(
            f"missing title marker {VIRTUAL_CAPTURE_TITLE_MARKER!r}; saw {res.window_titles}"
        )
    if res.fallback_hits:
        failures.append(f"forbidden fallback hit(s): {len(res.fallback_hits)}")

    return {
        "name": "6_forced_renderer_failure_retry",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": restarts,
        "failures": failures,
        "details": {
            "hook": hook_info,
            "failure_retry_hits": failure_retry_hits,
            "run": dataclasses.asdict(res),
        },
    }


def wait_for_any_window(
    pid: int, startup_wait_sec: float
) -> List[str]:
    deadline = time.monotonic() + max(0.5, startup_wait_sec)
    while time.monotonic() < deadline:
        windows = enum_windows_for_pid(pid)
        titles = [w.title for w in windows if w.visible and w.title]
        if titles:
            return titles
        time.sleep(0.25)
    return []


def scenario_0_normal_start_no_feeder(args: argparse.Namespace) -> Dict[str, object]:
    """Review-3 s4: normal start without VP_VIRTUAL_CAPTURE_CONFIG must never load the feeder."""
    failures: List[str] = []
    log_snap = snapshot_log_state(args.vp_log)
    t0 = time.monotonic()
    proc: Optional[subprocess.Popen[bytes]] = None
    titles: List[str] = []
    closed_method = "not_started"
    hung = False
    try:
        proc = launch_exe(args.exe, None)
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
            closed_method, hung = close_pid_gracefully(proc, args.close_timeout_sec)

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
        proc, args.vp_log, log_snap, marker_found, titles, closed_method, hung, t0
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
    if res.log_delta_bytes <= 0:
        failures.append("vp.log did not grow (log_delta_bytes=0)")
    if not titles:
        failures.append("normal start produced no visible window (vacuous check guard)")
    if marker_found:
        failures.append(f"unexpected {VIRTUAL_CAPTURE_TITLE_MARKER} in normal-start title: {titles}")
    if feeder_log_hits:
        failures.append(f"normal start emitted virtual-capture log line(s): {feeder_log_hits}")
    if res.fallback_hits:
        failures.append(f"forbidden fallback hit(s): {len(res.fallback_hits)}")
    if res.exit_code != 0:
        failures.append(f"exit_code={res.exit_code} (expected 0)")
    if res.hung:
        failures.append(f"hung=True ({res.closed_method})")

    return {
        "name": "0_normal_start_no_feeder",
        "required": True,
        "status": STATUS_PASS if not failures else STATUS_FAIL,
        "extra_restarts": len(res.restart_hits),
        "failures": failures,
        "details": {"feeder_log_hits": feeder_log_hits, "run": dataclasses.asdict(res)},
    }


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(
        description="Soak V3 Stage 1 F2 Restart & Executable Lifecycle Suite"
    )
    p.add_argument("--exe", required=True, help="Path to VideoProcessor.exe")
    p.add_argument("--vp-log", required=True, help="Path to vp.log")
    p.add_argument("--cfg-path", required=True, help="Path to vpv.cfg")
    p.add_argument(
        "--virtual-capture-cfg",
        required=True,
        help="Path to virtual capture config for VP_VIRTUAL_CAPTURE_CONFIG",
    )
    p.add_argument("--default-cfg", default="", help="Optional shipped default config path")
    p.add_argument("--cycles", type=int, default=5, help="Clean start/stop cycles (default 5)")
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
        help="Fail overall_status if any scenario is UNVERIFIED.",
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
        results.append(scenario_2_source_change(args))
        results.append(scenario_3_profile_or_rule_switch(args))
        results.append(scenario_4_config_edit_and_apply(args))
        results.append(scenario_5_damaged_vpv_cfg(args))
        results.append(scenario_6_forced_renderer_failure_retry(args))
    finally:
        if args.default_cfg and os.path.isfile(args.default_cfg):
            _restore_file_state(args.cfg_path, default_backup[0], default_backup[1])

    required_failures = [r for r in results if r["status"] == STATUS_FAIL]
    unverified_scenarios = [r["name"] for r in results if r["status"] == STATUS_UNVERIFIED]
    overall_failed = bool(required_failures) or (
        bool(args.require_all_hooks) and bool(unverified_scenarios)
    )
    report = {
        "timestamp_utc": _dt.datetime.now(_dt.timezone.utc).isoformat(),
        "exe": os.path.abspath(args.exe),
        "vp_log": os.path.abspath(args.vp_log),
        "cfg_path": os.path.abspath(args.cfg_path),
        "virtual_capture_cfg": os.path.abspath(args.virtual_capture_cfg),
        "require_all_hooks": bool(args.require_all_hooks),
        "unverified_scenarios": unverified_scenarios,
        "overall_status": STATUS_FAIL if overall_failed else STATUS_PASS,
        "scenarios": results,
    }
    atomic_write_bytes(args.report, (json.dumps(report, indent=2) + "\n").encode("utf-8"))

    print(f"{'Scenario':<38} {'Status':<11} {'Restarts':>8}  Notes")
    for r in results:
        note = "; ".join(r["failures"]) if r["failures"] else r.get("details", {}).get("reason", "ok")
        print(f"{r['name']:<38} {r['status']:<11} {r['extra_restarts']:>8}  {note}")
    if unverified_scenarios:
        print(f"\nUnverified scenarios: {', '.join(unverified_scenarios)}")
    print(f"\nReport written to: {os.path.abspath(args.report)}")
    return 1 if overall_failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
