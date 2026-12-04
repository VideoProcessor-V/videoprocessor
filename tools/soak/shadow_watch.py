# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Live Capture AI Shadow Observer — anomaly watcher & evidence bundler (stdlib only).

Watches a running VideoProcessor session (read-only against --working-dir) by tailing
logs/vp.log (with vp.log -> vp.log.0 rotation handling and === VP LOG SESSION START ===
filtering) and <Out>/soak.csv, detecting real-time anomalies and writing atomic,
AI-inspectable incident bundles under <Out>/incidents/ plus a live stream at
<Out>/shadow-events.jsonl.

CLI:
    python -I -B tools/soak/shadow_watch.py --working-dir DIR --out DIR [--pid PID]
        [--thresholds FILE] [--max-incidents 100] [--max-bundle-mb 250]
        [--cooldown-s 30] [--heartbeat-minutes 0] [--health-interval-s 60]
        [--warmup-min 30] [--context-lines 40] [--no-screenshots]
        [--no-signal-transitions] [--launch-utc ISO] [--stop-file PATH]
        [--poll-interval-s 0.5] [--once]

Exit codes: 0 normal shutdown, 2 usage / safety refusal.
"""

import argparse
import collections
import csv
import ctypes
import datetime
import json
import math
import os
import re
import shutil
import signal
import struct
import sys
import time
import zlib

_HERE = os.path.dirname(os.path.abspath(__file__))
_VPLOG = os.path.join(os.path.dirname(_HERE), "vplog")
if _VPLOG not in sys.path:
    sys.path.insert(0, _VPLOG)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

import parse  # noqa: E402
import report  # noqa: E402

SCHEMA_INCIDENT = "vp-shadow-incident/1"
SCHEMA_EVENT = "vp-shadow-event/1"

MB = 1024.0 * 1024.0
_SESSION_MARK = "=== VP LOG SESSION START ==="
_PREFIX_RE = parse._PREFIX_RE
_DEVREM_RE = report._DEVREM_RE
_BAD_CAUSES = frozenset(report._BAD_CAUSES)

# Derived constants (Rule 1 — every limit derived from thresholds.json / soak contract / video physics):
# - Cooldown: 3 * steady_window_s (= 30 s, matching resync_schedule.py's 30 s min storm separation).
# - Drop burst window: 60.0 s (1 VPEV1 frame_stats reporting window, window_s=60.000).
# - Sustained frame spike count: 2 consecutive frame_stats windows (filters single-window jitter).
# - Severe frame spike ratio: 2.0 * frame_period_ms (p99 >= 2 frame periods = full missed vblank).
# - Sudden memory jump budget: SOAK_NOMINAL_HOURS (= 8.0 h from README.md `-Hours 8`) * hourly leak limit
#   (= 16 MB RAM / 32 MB VRAM — one full 8-hour soak's leak budget in a single step, matching ~1x 1080p
#   16-bit RGBA surface (15.8 MB) / ~0.5x 4K 16-bit RGBA surface (31.6 MB)), excluded +/-steady_window_s.
# - Minimum slope climb delta: 0.5 * (default_warmup_min / 60.0) = 0.25 h of hourly leak limit
#   (= 0.5 MB RAM / 1.0 MB VRAM, >= 8x/16x Windows x64 64 KiB VirtualAlloc granularity) so OS heap noise
#   over short windows does not extrapolate into false hourly leak slopes.
# - Minimum slope evaluation span: 60.0 s (1 standard telemetry window).
# - Session clock-skew tolerance: 2.0 s (exact match with report.py:158,164).
# - Config snapshot read cap: 1 MiB per cfg file; log read chunk cap: 4 MiB per read iteration.
# - Cooldown table bound: 1024 keys (Rule 2 — strictly bounded O(1) memory; far above finite categorical keys).
DEFAULT_MAX_INCIDENTS = 100
DEFAULT_MAX_BUNDLE_MB = 250.0
DEFAULT_CONTEXT_LINES = 40
DEFAULT_POLL_INTERVAL_S = 0.5
DEFAULT_HEALTH_INTERVAL_S = 60.0
DROP_BURST_WINDOW_S = 60.0
SUSTAINED_SPIKE_WINDOWS = 2
SEVERE_SPIKE_PERIOD_MULT = 2.0
SOAK_NOMINAL_HOURS = 8.0
SLOPE_MIN_DELTA_HOURS = 0.5 * (float(report.DEFAULTS["warmup_min"]) / 60.0)  # 0.25 h (half default warm-up)
SLOPE_MIN_SPAN_S = 60.0
CLOCK_SKEW_TOLERANCE_S = 2.0
CFG_READ_CAP_BYTES = 1024 * 1024
LOG_READ_CHUNK_BYTES = 4 * 1024 * 1024
HEADER_FINGERPRINT_BYTES = 256
MAX_COOLDOWN_KEYS = 1024

# 14 logical VP-V observer module groups aligned with docs/design/slots.json & core/FallbackCatalog.cpp:
# - colour.dm aggregates slots colour.dm_pre, colour.dm_curve, colour.dm_trims
# - drive.led aggregates slots drive.led_measure, drive.led_compensation
# - motion.cadence tracks pulldown/cadence telemetry alongside input.queue_timing
CANONICAL_MODULES = (
    "input.capture",
    "input.signal",
    "input.queue_timing",
    "motion.cadence",
    "motion.estimation",
    "scaling.rebase",
    "repair.deband",
    "repair.texture_restore",
    "colour.sdr_tone_shape",
    "colour.dm",
    "output.calibration_lut",
    "output.dither",
    "drive.led",
    "output.presentation",
)

SEVERITY_BY_REASON = {
    "gpu_error": "critical",
    "drops_repeats_burst": "error",
    "resync_anomaly": "error",
    "frame_time_spike": "error",
    "fallback_engaged": "warning",
    "vram_or_ram_climb": "warning",
    "signal_transition": "info",
    "periodic_heartbeat": "info",
}

SEVERITY_RANK = {
    "info": 0,
    "warning": 1,
    "error": 2,
    "critical": 3,
}

_DV_TRANSITION_RE = re.compile(
    r"Dolby Vision:\s*(tunnel locked[^;\r\n]*|handed off to HDR10 path|SDR passthrough|tunnel off)",
    re.I,
)
_CADENCE_FPS_RE = re.compile(r"(\d+(?:\.\d+)?)\s*p\b", re.I)
_CADENCE_PULLDOWN_32_RE = re.compile(r"\b(?:3:2|2:3|4 new of 5)\b", re.I)

_RAW_MODULE_PATTERNS = (
    ("colour.dm", re.compile(r"\bDolby Vision:|dv_l1_authority|dv_trims\b", re.I)),
    ("input.signal", re.compile(r"\bContent intent:|Dolby Vision:", re.I)),
    ("motion.estimation", re.compile(r"\bMotion intent:|optical[ _-]flow\b", re.I)),
    ("motion.cadence", re.compile(r"^\s*Pulldown:", re.I)),
    ("repair.deband", re.compile(r"\bVP deband|deband shader|post_decode_deband\b", re.I)),
    ("repair.texture_restore", re.compile(r"\bTexture restore|texture_restore\b", re.I)),
    ("scaling.rebase", re.compile(r"\bRe-base\b|\brebase_decision\b", re.I)),
    ("output.dither", re.compile(r"\bsigma-delta\b|\bdither need\b", re.I)),
    ("colour.sdr_tone_shape", re.compile(r"\bSDR tone shape|tone_shape\b", re.I)),
    ("output.calibration_lut", re.compile(r"\bCalibration LUT|3D LUT\b", re.I)),
    ("drive.led", re.compile(r"\bLED compensation|LED measurement\b", re.I)),
    ("input.capture", re.compile(r"\bcapture GPU unpack|native RGB ingest\b", re.I)),
)


# ----------------------------------------------------------------------------------------------
# Safety & time helpers

def _norm_path(p):
    return os.path.normcase(os.path.abspath(p)).rstrip("\\/")


def _is_under(child, parent):
    c = _norm_path(child)
    p = _norm_path(parent)
    return c == p or c.startswith(p + os.sep)


def _utc_now():
    return datetime.datetime.now(datetime.timezone.utc)


def _fmt_utc(dt):
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=datetime.timezone.utc)
    return dt.astimezone(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _fmt_utc_compact(dt):
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=datetime.timezone.utc)
    return dt.astimezone(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ")


def _parse_utc_to_local_naive(iso_str):
    """Parse an ISO-8601 UTC timestamp to naive local datetime (matches report.py:_run_start)."""
    if not iso_str:
        return None
    d = datetime.datetime.fromisoformat(iso_str.replace("Z", "+00:00"))
    if d.tzinfo is None:
        d = d.replace(tzinfo=datetime.timezone.utc)
    return d.astimezone().replace(tzinfo=None)


def _local_naive_to_utc(local_dt):
    """Convert naive local wall datetime to aware UTC datetime (DST-aware at local_dt's own date)."""
    if local_dt is None:
        return None
    return local_dt.astimezone(datetime.timezone.utc)


def _parse_utc_dt(iso_str):
    if not iso_str:
        return None
    d = datetime.datetime.fromisoformat(iso_str.replace("Z", "+00:00"))
    if d.tzinfo is None:
        d = d.replace(tzinfo=datetime.timezone.utc)
    return d.astimezone(datetime.timezone.utc)


def _num(s):
    try:
        if s is None or str(s).strip() == "":
            return None
        v = float(s)
        return v if math.isfinite(v) else None
    except ValueError:
        return None


def _sanitize_token(text):
    clean = re.sub(r"[^A-Za-z0-9_-]+", "_", str(text)).strip("_")
    return clean or "event"


def _median(vals):
    if not vals:
        return None
    s = sorted(vals)
    n = len(s)
    mid = n // 2
    if n % 2 == 1:
        return s[mid]
    return 0.5 * (s[mid - 1] + s[mid])


def _cadence_locked_fps(pattern, signal_state):
    """Derive presented film fps from a VPEV1/legacy cadence lock pattern + active signal rate."""
    pat = (pattern or "").strip()
    if not pat or pat.lower() in ("none", "off", "lost"):
        return None
    m = _CADENCE_FPS_RE.search(pat)
    if m:
        v = _num(m.group(1))
        if v is not None and v > 0:
            return v
    if _CADENCE_PULLDOWN_32_RE.search(pat):
        sig_fps = signal_state.get("fps") if signal_state else None
        if sig_fps and sig_fps > 0:
            # 3:2 / 2:3 pulldown: 2 film frames per 5 60 Hz refreshes (59.94 -> 23.976),
            # or 4 film frames per 5 30 Hz frames (29.97 -> 23.976). Midpoint = 0.5 * (30 + 60) = 45 Hz.
            if sig_fps >= 0.5 * (30.0 + 60.0):
                return sig_fps * 2.0 / 5.0
            return sig_fps * 4.0 / 5.0
        return 24000.0 / 1001.0
    return None


def _is_finite_float(v):
    return v is not None and isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(float(v))


def _dv_transition_category(desc):
    low = (desc or "").strip().lower()
    if "tunnel locked" in low:
        return "tunnel_locked"
    if "hdr10" in low:
        return "hdr10_handoff"
    if "sdr passthrough" in low:
        return "sdr_passthrough"
    if "tunnel off" in low:
        return "tunnel_off"
    return "dv_other"


class _RunningOLS:
    """Exact O(1)-memory / O(1)-time shifted least-squares linear slope accumulator (Rule 2)."""

    def __init__(self):
        self.n = 0
        self.x0 = 0.0
        self.y0 = 0.0
        self.last_x = 0.0
        self.last_y = 0.0
        self.sx = 0.0
        self.sy = 0.0
        self.sxx = 0.0
        self.sxy = 0.0

    def add(self, x, y):
        if self.n == 0:
            self.x0 = x
            self.y0 = y
        self.last_x = x
        self.last_y = y
        dx = x - self.x0
        dy = y - self.y0
        self.n += 1
        self.sx += dx
        self.sy += dy
        self.sxx += dx * dx
        self.sxy += dx * dy

    def span(self):
        return (self.last_x - self.x0) if self.n >= 2 else 0.0

    def net_delta(self):
        return (self.last_y - self.y0) if self.n >= 2 else 0.0

    def slope(self):
        if self.n < 2:
            return None
        denom = self.sxx - (self.sx * self.sx) / self.n
        if denom <= 0.0:
            return None
        num = self.sxy - (self.sx * self.sy) / self.n
        return num / denom


# ----------------------------------------------------------------------------------------------
# Signal & module classification helpers (shared with shadow_digest.py)

def classify_fallback_module(fallback_id):
    """Map a FallbackCatalog / VPEV1 fallback id to its canonical VP-V module group."""
    low = (fallback_id or "").strip().lower()
    if not low:
        return "other:unknown"
    if "dv deband" in low or "deband" in low:
        return "repair.deband"
    if "dolby vision gpu unpack" in low or ("dv" in low and "unpack" in low):
        return "input.signal"
    if "capture" in low or "early upload" in low or "native rgb" in low or "gpu_unpack" in low or "gpu unpack" in low:
        return "input.capture"
    if "dolby" in low or low.startswith("dv ") or low.startswith("dv_") or "display mapping" in low or "dm " in low:
        return "colour.dm"
    if "texture" in low or "grain" in low or low.startswith("td"):
        return "repair.texture_restore"
    if "re-base" in low or "rebase" in low or "4k route" in low or "output scaling" in low:
        return "scaling.rebase"
    if "dither" in low:
        return "output.dither"
    if "calibration" in low or "lut" in low or "appearance" in low:
        return "output.calibration_lut"
    if "sdr tone" in low or "tone shape" in low:
        return "colour.sdr_tone_shape"
    if "led" in low:
        return "drive.led"
    if "pulldown" in low or "cadence" in low:
        return "motion.cadence"
    if "motion" in low or "vector" in low or "optical" in low or "dejudder" in low or "nvof" in low or "detail pulse" in low:
        return "motion.estimation"
    if ("entrance" in low or "resync" in low or "queue" in low
            or "analysis_lane" in low or "render-ahead" in low
            or "look-ahead" in low or "delay budget" in low):
        return "input.queue_timing"
    if "refresh rate" in low or "btb" in low or "wtw" in low or "present" in low:
        return "output.presentation"
    if "source resolution" in low or "source geometry" in low or "signal" in low:
        return "input.signal"
    return "other:" + _sanitize_token(low)


def describe_dynamic_range(transfer, dv):
    """Derive human-readable dynamic range label from VPEV1 source_change fields."""
    dv_clean = (dv or "").strip()
    dv_low = dv_clean.lower()
    if dv_clean and dv_low not in ("off", "none", "0", "false", "no"):
        return "DV (%s)" % dv_clean
    tr = (transfer or "").strip().lower()
    if tr in ("pq", "st2084", "hdr10"):
        return "HDR10"
    if tr == "hlg":
        return "HLG"
    if tr:
        return "SDR (%s)" % transfer.strip()
    return "SDR"


def signal_state_from_source_change(fields):
    """Build normalized signal_state dict from VPEV1 kind=source_change fields."""
    w = _num(fields.get("w"))
    h = _num(fields.get("h"))
    rnum = _num(fields.get("rate_num"))
    rden = _num(fields.get("rate_den"))
    fps = None
    if rnum is not None and rden is not None and rnum > 0 and rden > 0:
        fps = round(rnum / rden, 3)
    transfer = fields.get("transfer", "")
    dv = fields.get("dv", "")
    return {
        "w": int(w) if w is not None else None,
        "h": int(h) if h is not None else None,
        "rate_num": int(rnum) if rnum is not None else None,
        "rate_den": int(rden) if rden is not None else None,
        "fps": fps,
        "transfer": transfer,
        "dv": dv,
        "dynamic_range": describe_dynamic_range(transfer, dv),
    }


def signal_signature(state):
    if not state:
        return ""
    return "%sx%s@%s/%s/%s" % (
        state.get("w"), state.get("h"), state.get("fps"),
        state.get("transfer", ""), state.get("dv", ""),
    )


def frame_period_ms_from_signal(state):
    if not state:
        return None
    rnum = state.get("rate_num")
    rden = state.get("rate_den")
    if rnum and rden and rnum > 0 and rden > 0:
        return 1000.0 * float(rden) / float(rnum)
    fps = state.get("fps")
    if fps and fps > 0:
        return 1000.0 / float(fps)
    return None


class ModuleTracker:
    """Tracks VP-V module engagement (active, fallback, dormant) from parsed events & raw lines."""

    def __init__(self):
        self.active_counts = {m: 0 for m in CANONICAL_MODULES}
        self.fallback_counts = {}      # module -> total engaged count
        self.engaged_fallbacks = {}    # fallback_id -> {id, reason, module}
        self.extra_active = {}         # non-canonical module -> count

    def _mark_active(self, mod):
        if mod in self.active_counts:
            self.active_counts[mod] += 1
        else:
            self.extra_active[mod] = self.extra_active.get(mod, 0) + 1

    def observe_event(self, ev):
        kind = ev.kind
        f = ev.fields
        if kind == "source_change":
            self._mark_active("input.signal")
            dv = (f.get("dv") or "").strip().lower()
            if dv and dv not in ("off", "none", "0", "false", "no"):
                self._mark_active("colour.dm")
        elif kind in ("resync", "gate"):
            self._mark_active("input.queue_timing")
        elif kind == "resync_settle":
            self._mark_active("input.queue_timing")
            if f.get("vectors") == "valid":
                self._mark_active("motion.estimation")
            if f.get("relock") in ("yes", "no"):
                self._mark_active("motion.cadence")
        elif kind == "cadence":
            self._mark_active("motion.cadence")
        elif kind in ("frame_stats", "repeat"):
            self._mark_active("output.presentation")
        elif kind == "fallback":
            fb_id = f.get("id", "") or "unknown"
            mod = classify_fallback_module(fb_id)
            state = (f.get("state") or "").lower()
            if state == "engaged":
                self.fallback_counts[mod] = self.fallback_counts.get(mod, 0) + 1
                self.engaged_fallbacks[fb_id] = {
                    "id": fb_id,
                    "reason": f.get("reason", ""),
                    "module": mod,
                }
            elif state == "released":
                self.engaged_fallbacks.pop(fb_id, None)
                self._mark_active(mod)

    def observe_raw_line(self, raw_line):
        msg = raw_line
        pm = _PREFIX_RE.match(raw_line)
        if pm:
            msg = raw_line[pm.end():]
        if msg.startswith("VPEV1") or "Fallbacks engaged:" in msg:
            return
        for mod, rx in _RAW_MODULE_PATTERNS:
            if rx.search(msg):
                self._mark_active(mod)

    def active_modules_list(self):
        mods = [m for m in CANONICAL_MODULES if self.active_counts[m] > 0]
        for m in sorted(self.extra_active):
            if self.extra_active[m] > 0:
                mods.append(m)
        return mods

    def engaged_fallbacks_list(self):
        return [dict(self.engaged_fallbacks[k]) for k in sorted(self.engaged_fallbacks)]

    def summary_rows(self):
        """Return ordered list of dicts: {module, state, active_count, fallback_count, currently_in_fallback, engaged_fallback_ids}."""
        all_mods = list(CANONICAL_MODULES)
        extras = sorted((set(self.extra_active) | set(self.fallback_counts)) - set(CANONICAL_MODULES))
        all_mods.extend(extras)
        rows = []
        for mod in all_mods:
            ac = self.active_counts.get(mod, self.extra_active.get(mod, 0))
            fc = self.fallback_counts.get(mod, 0)
            active_fbs = [v for v in self.engaged_fallbacks.values() if v["module"] == mod]
            if fc > 0:
                state = "fallback"
            elif ac > 0:
                state = "active"
            else:
                state = "dormant"
            rows.append({
                "module": mod,
                "state": state,
                "active_count": ac,
                "fallback_count": fc,
                "currently_in_fallback": bool(active_fbs),
                "engaged_fallback_ids": sorted(v["id"] for v in active_fbs),
            })
        return rows


# ----------------------------------------------------------------------------------------------
# Pure-stdlib PNG writer + Win32 PID-scoped window capture (ZERO third-party deps)

_PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
_WIN32_GDI_CACHE = None


def _png_chunk(chunk_type, data):
    crc = zlib.crc32(chunk_type)
    crc = zlib.crc32(data, crc) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + chunk_type + data + struct.pack(">I", crc)


def bgra_to_rgb(bgra_bytes, width, height, top_down=True):
    """Convert tightly packed 32-bit BGRA buffer to tightly packed 24-bit RGB bytes."""
    if width <= 0 or height <= 0:
        raise ValueError("invalid dimensions: %dx%d" % (width, height))
    expected = width * height * 4
    if len(bgra_bytes) != expected:
        raise ValueError("bgra length %d != expected %d" % (len(bgra_bytes), expected))
    if top_down:
        src = bgra_bytes
    else:
        stride = width * 4
        rows = [bgra_bytes[(height - 1 - y) * stride:(height - y) * stride] for y in range(height)]
        src = b"".join(rows)
    rgb = bytearray(width * height * 3)
    rgb[0::3] = src[2::4]  # R
    rgb[1::3] = src[1::4]  # G
    rgb[2::3] = src[0::4]  # B
    return bytes(rgb)


def encode_png_rgb(width, height, rgb_bytes):
    """Encode tightly packed 8-bit RGB bytes into a valid PNG byte stream (stdlib only)."""
    if width <= 0 or height <= 0:
        raise ValueError("PNG dimensions must be positive: %dx%d" % (width, height))
    expected = width * height * 3
    if len(rgb_bytes) != expected:
        raise ValueError("RGB byte length %d != width*height*3 (%d)" % (len(rgb_bytes), expected))
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    stride = width * 3
    mv = memoryview(rgb_bytes)
    raw_parts = []
    for y in range(height):
        raw_parts.append(b"\x00")
        raw_parts.append(mv[y * stride:(y + 1) * stride].tobytes())
    compressed = zlib.compress(b"".join(raw_parts), level=6)
    return (
        _PNG_SIGNATURE
        + _png_chunk(b"IHDR", ihdr)
        + _png_chunk(b"IDAT", compressed)
        + _png_chunk(b"IEND", b"")
    )


def write_png_rgb(path, width, height, rgb_bytes):
    """Write tightly packed 8-bit RGB bytes to a PNG file."""
    data = encode_png_rgb(width, height, rgb_bytes)
    with open(path, "wb") as f:
        f.write(data)
    return len(data)


def _get_win32_gdi():
    """Lazily bind and cache Win32 ctypes DLLs and structs once (64-bit HANDLE safe)."""
    global _WIN32_GDI_CACHE
    if _WIN32_GDI_CACHE is not None:
        return _WIN32_GDI_CACHE
    from ctypes import wintypes

    class RECT(ctypes.Structure):
        _fields_ = [("left", wintypes.LONG), ("top", wintypes.LONG),
                    ("right", wintypes.LONG), ("bottom", wintypes.LONG)]

    class BITMAPINFOHEADER(ctypes.Structure):
        _fields_ = [
            ("biSize", wintypes.DWORD),
            ("biWidth", wintypes.LONG),
            ("biHeight", wintypes.LONG),
            ("biPlanes", wintypes.WORD),
            ("biBitCount", wintypes.WORD),
            ("biCompression", wintypes.DWORD),
            ("biSizeImage", wintypes.DWORD),
            ("biXPelsPerMeter", wintypes.LONG),
            ("biYPelsPerMeter", wintypes.LONG),
            ("biClrUsed", wintypes.DWORD),
            ("biClrImportant", wintypes.DWORD),
        ]

    class BITMAPINFO(ctypes.Structure):
        _fields_ = [("bmiHeader", BITMAPINFOHEADER), ("bmiColors", wintypes.DWORD * 3)]

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    gdi32 = ctypes.WinDLL("gdi32", use_last_error=True)

    kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    kernel32.GetExitCodeProcess.restype = wintypes.BOOL
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel32.CloseHandle.restype = wintypes.BOOL

    WNDENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user32.EnumWindows.argtypes = [WNDENUMPROC, wintypes.LPARAM]
    user32.EnumWindows.restype = wintypes.BOOL
    user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user32.GetWindowThreadProcessId.restype = wintypes.DWORD
    user32.IsWindowVisible.argtypes = [wintypes.HWND]
    user32.IsWindowVisible.restype = wintypes.BOOL
    user32.IsIconic.argtypes = [wintypes.HWND]
    user32.IsIconic.restype = wintypes.BOOL
    user32.IsHungAppWindow.argtypes = [wintypes.HWND]
    user32.IsHungAppWindow.restype = wintypes.BOOL
    user32.GetWindowRect.argtypes = [wintypes.HWND, ctypes.POINTER(RECT)]
    user32.GetWindowRect.restype = wintypes.BOOL
    user32.GetWindowDC.argtypes = [wintypes.HWND]
    user32.GetWindowDC.restype = wintypes.HDC
    user32.ReleaseDC.argtypes = [wintypes.HWND, wintypes.HDC]
    user32.ReleaseDC.restype = ctypes.c_int
    user32.PrintWindow.argtypes = [wintypes.HWND, wintypes.HDC, wintypes.UINT]
    user32.PrintWindow.restype = wintypes.BOOL

    gdi32.CreateCompatibleDC.argtypes = [wintypes.HDC]
    gdi32.CreateCompatibleDC.restype = wintypes.HDC
    gdi32.DeleteDC.argtypes = [wintypes.HDC]
    gdi32.DeleteDC.restype = wintypes.BOOL
    gdi32.CreateCompatibleBitmap.argtypes = [wintypes.HDC, ctypes.c_int, ctypes.c_int]
    gdi32.CreateCompatibleBitmap.restype = wintypes.HBITMAP
    gdi32.SelectObject.argtypes = [wintypes.HDC, wintypes.HGDIOBJ]
    gdi32.SelectObject.restype = wintypes.HGDIOBJ
    gdi32.DeleteObject.argtypes = [wintypes.HGDIOBJ]
    gdi32.DeleteObject.restype = wintypes.BOOL
    gdi32.BitBlt.argtypes = [
        wintypes.HDC, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
        wintypes.HDC, ctypes.c_int, ctypes.c_int, wintypes.DWORD,
    ]
    gdi32.BitBlt.restype = wintypes.BOOL
    gdi32.GetDIBits.argtypes = [
        wintypes.HDC, wintypes.HBITMAP, wintypes.UINT, wintypes.UINT,
        ctypes.c_void_p, ctypes.POINTER(BITMAPINFO), wintypes.UINT,
    ]
    gdi32.GetDIBits.restype = ctypes.c_int

    _WIN32_GDI_CACHE = {
        "wintypes": wintypes,
        "RECT": RECT,
        "BITMAPINFOHEADER": BITMAPINFOHEADER,
        "BITMAPINFO": BITMAPINFO,
        "WNDENUMPROC": WNDENUMPROC,
        "kernel32": kernel32,
        "user32": user32,
        "gdi32": gdi32,
    }
    return _WIN32_GDI_CACHE


def _capture_hwnd_to_png(hwnd, width, height, out_path, win32=None):
    """Capture a single Win32 HWND to PNG with strict GDI contract & cleanup (Rule 2).

    Deselects hbmp from mem_dc BEFORE calling GetDIBits (required by Win32 GetDIBits spec).
    """
    PW_RENDERFULLCONTENT = 0x00000002
    SRCCOPY = 0x00CC0020
    BI_RGB = 0
    DIB_RGB_COLORS = 0

    w32 = win32 if win32 is not None else _get_win32_gdi()
    user32 = w32["user32"]
    gdi32 = w32["gdi32"]
    BITMAPINFOHEADER = w32["BITMAPINFOHEADER"]
    BITMAPINFO = w32["BITMAPINFO"]

    wnd_dc = user32.GetWindowDC(hwnd)
    if not wnd_dc:
        return "unavailable:win32_getwindowdc_failed_%d" % ctypes.get_last_error(), "none"
    mem_dc = None
    hbmp = None
    old_obj = None
    try:
        mem_dc = gdi32.CreateCompatibleDC(wnd_dc)
        if not mem_dc:
            return "unavailable:win32_createcompatibledc_failed_%d" % ctypes.get_last_error(), "none"
        hbmp = gdi32.CreateCompatibleBitmap(wnd_dc, width, height)
        if not hbmp:
            return "unavailable:win32_createcompatiblebitmap_failed_%d" % ctypes.get_last_error(), "none"
        old_obj = gdi32.SelectObject(mem_dc, hbmp)
        hgdi_err = ctypes.c_void_p(-1).value
        if not old_obj or old_obj == hgdi_err:
            old_obj = None
            return "unavailable:win32_selectobject_failed_%d" % ctypes.get_last_error(), "none"

        method = "none"
        is_hung_fn = getattr(user32, "IsHungAppWindow", None)
        is_hung = bool(is_hung_fn(hwnd)) if callable(is_hung_fn) else False
        if user32.PrintWindow(hwnd, mem_dc, PW_RENDERFULLCONTENT):
            method = "printwindow_full"
        elif (not is_hung) and user32.PrintWindow(hwnd, mem_dc, 0):
            method = "printwindow"
        elif gdi32.BitBlt(mem_dc, 0, 0, width, height, wnd_dc, 0, 0, SRCCOPY):
            method = "bitblt"
        else:
            return "unavailable:win32_capture_failed_%d" % ctypes.get_last_error(), "none"

        # Win32 GDI contract: hbmp MUST be deselected from mem_dc before calling GetDIBits.
        gdi32.SelectObject(mem_dc, old_obj)
        old_obj = None

        bmi = BITMAPINFO()
        bmi.bmiHeader.biSize = ctypes.sizeof(BITMAPINFOHEADER)
        bmi.bmiHeader.biWidth = width
        bmi.bmiHeader.biHeight = -height  # top-down DIB
        bmi.bmiHeader.biPlanes = 1
        bmi.bmiHeader.biBitCount = 32
        bmi.bmiHeader.biCompression = BI_RGB
        buf = (ctypes.c_ubyte * (width * height * 4))()
        lines = gdi32.GetDIBits(mem_dc, hbmp, 0, height, buf, ctypes.byref(bmi), DIB_RGB_COLORS)
        if lines != height:
            return "unavailable:win32_getdibits_failed_%d" % ctypes.get_last_error(), "none"
        rgb = bgra_to_rgb(bytes(buf), width, height, top_down=True)
        write_png_rgb(out_path, width, height, rgb)
        return "ok", method
    except OSError as ex:
        return "unavailable:write_failed_%s" % _sanitize_token(ex), "none"
    finally:
        if mem_dc and old_obj:
            gdi32.SelectObject(mem_dc, old_obj)
        if hbmp:
            gdi32.DeleteObject(hbmp)
        if mem_dc:
            gdi32.DeleteDC(mem_dc)
        if wnd_dc:
            user32.ReleaseDC(hwnd, wnd_dc)


def capture_pid_window_png(pid, out_path):
    """Best-effort PID-scoped Win32 window capture to PNG (stdlib ctypes only).

    Returns (status, method):
      - ("ok", "printwindow_full" | "printwindow" | "bitblt") on success
      - ("unavailable:<reason>", "none") on any failure (Rule 4 — NEVER silent).
    """
    if pid is None or pid <= 0:
        return "unavailable:no_pid", "none"
    if sys.platform != "win32":
        return "unavailable:unsupported_platform", "none"

    try:
        w32 = _get_win32_gdi()
    except Exception as ex:
        return "unavailable:ctypes_init_failed_%s" % _sanitize_token(ex), "none"

    PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
    STILL_ACTIVE = 259
    wintypes = w32["wintypes"]
    kernel32 = w32["kernel32"]
    user32 = w32["user32"]
    RECT = w32["RECT"]
    WNDENUMPROC = w32["WNDENUMPROC"]

    # 1. Verify target PID is alive.
    hproc = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, int(pid))
    if not hproc:
        err = ctypes.get_last_error()
        if err == 5:
            return "unavailable:process_access_denied", "none"
        return "unavailable:process_not_running", "none"
    try:
        exit_code = wintypes.DWORD(0)
        if kernel32.GetExitCodeProcess(hproc, ctypes.byref(exit_code)) and exit_code.value != STILL_ACTIVE:
            return "unavailable:process_not_running", "none"
    finally:
        kernel32.CloseHandle(hproc)

    # 2. Find largest visible non-minimized top-level window belonging strictly to pid.
    found_any = False
    found_minimized = False
    candidates = []  # (area, hwnd, w, h)

    def _cb(hwnd, _lparam):
        nonlocal found_any, found_minimized
        wpid = wintypes.DWORD(0)
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(wpid))
        if wpid.value != int(pid):
            return True
        found_any = True
        if not user32.IsWindowVisible(hwnd):
            return True
        if user32.IsIconic(hwnd):
            found_minimized = True
            return True
        rc = RECT()
        if not user32.GetWindowRect(hwnd, ctypes.byref(rc)):
            return True
        w = rc.right - rc.left
        h = rc.bottom - rc.top
        if w > 0 and h > 0:
            candidates.append((w * h, hwnd, w, h))
        return True

    enum_proc = WNDENUMPROC(_cb)
    user32.EnumWindows(enum_proc, 0)
    if not candidates:
        if found_minimized:
            return "unavailable:window_minimized", "none"
        if found_any:
            return "unavailable:no_visible_window", "none"
        return "unavailable:no_window", "none"

    candidates.sort(key=lambda c: c[0], reverse=True)
    _area, hwnd, width, height = candidates[0]
    return _capture_hwnd_to_png(hwnd, width, height, out_path, win32=w32)


# ----------------------------------------------------------------------------------------------
# Log & CSV Tailers (binary-offset safe, Windows rotation-aware, visible I/O diagnostics)

def _parse_line_wall(line):
    pm = _PREFIX_RE.match(line)
    if not pm:
        return None
    try:
        return datetime.datetime.strptime(pm.group(1), "%Y-%m-%d %H:%M:%S")
    except ValueError:
        return None


class LogTailer:
    """Tails vp.log with vp.log -> vp.log.0 rotation handling and session-start filtering."""

    def __init__(self, log_path, rotated_path=None, session_start_local=None,
                 require_session_marker=True):
        self.log_path = log_path
        self.rotated_path = rotated_path if rotated_path is not None else (log_path + ".0")
        self.session_start_local = session_start_local
        self.require_session_marker = require_session_marker
        self.in_session = not require_session_marker
        self._saw_session_marker = False
        self.offset = 0
        self.file_id = None
        self.header_sig = b""
        self.partial = b""
        self.line_no = 0
        self.rotations = 0
        self.ignored_pre_session = 0
        self.lines_seen = 0
        self.io_errors = 0
        self.last_io_error = ""

    def _record_io_error(self, where, ex):
        self.io_errors += 1
        self.last_io_error = "%s: %s" % (where, ex)

    def _read_header_sig(self, path):
        try:
            with open(path, "rb") as f:
                return f.read(HEADER_FINGERPRINT_BYTES)
        except OSError as ex:
            self._record_io_error("read_header_sig", ex)
            return b""

    def _read_chunk(self, path, start_offset, flush_partial=False):
        out = []
        new_offset = start_offset
        chunks = []
        try:
            with open(path, "rb") as f:
                f.seek(start_offset)
                while True:
                    block = f.read(LOG_READ_CHUNK_BYTES)
                    if not block:
                        break
                    chunks.append(block)
                    if len(block) < LOG_READ_CHUNK_BYTES:
                        break
                new_offset = f.tell()
        except OSError as ex:
            self._record_io_error("read_chunk", ex)
            return out, start_offset
        data = b"".join(chunks)
        if not data and not (flush_partial and self.partial):
            return out, new_offset
        buf = self.partial + data
        parts = buf.split(b"\n")
        if flush_partial:
            self.partial = b""
            complete = parts[:-1] + ([parts[-1]] if parts[-1] else [])
        else:
            self.partial = parts[-1]
            complete = parts[:-1]
        for raw_b in complete:
            line = raw_b.rstrip(b"\r").decode("utf-8", errors="replace")
            out.append(line)
        return out, new_offset

    def attach_to_latest_session(self, attach_local):
        """Attach to an already-running VP log without discarding the active session.

        When vp.log already exists and contains one or more === VP LOG SESSION START ===
        markers:
          - Everything before the LAST marker is ignored (counted in ignored_pre_session).
          - Sets in_session=True and anchors session_start_local to the marker's wall time
            (if present), so subsequent live lines are NOT rejected as pre-session.
          - Lines from the last marker up to (attach_local - CLOCK_SKEW_TOLERANCE_S) are
            returned as warm_lines (for state hydration without firing stale historical alerts).
          - Lines at/after (attach_local - CLOCK_SKEW_TOLERANCE_S) are returned as live_lines
            to be processed normally right away.

        Returns (marker_wall_or_None, warm_lines, live_lines) where each line item is
        (source_path, line_no, text).
        """
        if not os.path.isfile(self.log_path):
            self.session_start_local = attach_local
            return None, [], []
        try:
            st = os.stat(self.log_path)
        except OSError as ex:
            self._record_io_error("attach_stat", ex)
            self.session_start_local = attach_local
            return None, [], []

        cur_id = (st.st_dev, st.st_ino)
        cur_sig = self._read_header_sig(self.log_path)
        lines, new_off = self._read_chunk(self.log_path, 0, flush_partial=False)
        self.file_id = cur_id
        self.header_sig = cur_sig
        self.offset = new_off
        self.line_no = len(lines)
        self.lines_seen += len(lines)

        last_mark_idx = -1
        for idx, ln in enumerate(lines):
            if _SESSION_MARK in ln:
                last_mark_idx = idx

        if last_mark_idx < 0:
            if self.require_session_marker:
                # No session marker exists in the file yet: wait for a fresh in-run marker.
                self.ignored_pre_session += len(lines)
                self.session_start_local = attach_local
                return None, [], []
            last_mark_idx = 0

        self.ignored_pre_session += last_mark_idx
        self.in_session = True
        self._saw_session_marker = True
        marker_wall = _parse_line_wall(lines[last_mark_idx]) if lines else None
        if marker_wall is not None:
            self.session_start_local = marker_wall
        else:
            self.session_start_local = attach_local

        warm_lines = []
        live_lines = []
        last_wall = marker_wall
        for idx in range(last_mark_idx, len(lines)):
            ln = lines[idx]
            lno = idx + 1
            wall = _parse_line_wall(ln)
            if wall is not None:
                last_wall = wall
            eff_wall = wall if wall is not None else last_wall
            is_pre_attach = (
                eff_wall is not None
                and attach_local is not None
                and (eff_wall - attach_local).total_seconds() < -CLOCK_SKEW_TOLERANCE_S
            )
            if is_pre_attach:
                warm_lines.append((self.log_path, lno, ln))
            else:
                live_lines.append((self.log_path, lno, ln))
        return marker_wall, warm_lines, live_lines

    def _filter_line(self, line):
        """Apply session-start and pre-session wall-clock filtering. Returns (keep, line_no).

        Once an in-run === VP LOG SESSION START === marker has been accepted (_saw_session_marker),
        subsequent lines are never dropped by a backward wall-clock step (DST fall-back / NTP).
        """
        self.line_no += 1
        self.lines_seen += 1
        wall = _parse_line_wall(line)
        is_old_wall = (
            wall is not None
            and self.session_start_local is not None
            and (wall - self.session_start_local).total_seconds() < -CLOCK_SKEW_TOLERANCE_S
        )
        if _SESSION_MARK in line:
            if not self._saw_session_marker and is_old_wall:
                # Marker belongs to an older session; stay pre-session until an in-run marker arrives.
                self.in_session = False
                self.ignored_pre_session += 1
                return False, self.line_no
            self.in_session = True
            self._saw_session_marker = True
            return True, self.line_no
        if not self.in_session or (not self._saw_session_marker and is_old_wall):
            self.ignored_pre_session += 1
            return False, self.line_no
        return True, self.line_no

    def poll(self, flush_partial=False):
        """Return list of (source_path, line_no, line_text) newly added since last poll."""
        emitted = []
        if not os.path.isfile(self.log_path):
            return emitted
        try:
            st = os.stat(self.log_path)
        except OSError as ex:
            self._record_io_error("poll_stat", ex)
            return emitted

        cur_id = (st.st_dev, st.st_ino)
        cur_sig = self._read_header_sig(self.log_path)
        rotated = False
        if self.file_id is not None:
            if st.st_size < self.offset:
                rotated = True
            elif cur_id != self.file_id and (st.st_ino != 0 or self.file_id[1] != 0):
                rotated = True
            elif self.header_sig and cur_sig and not cur_sig.startswith(self.header_sig[:min(len(self.header_sig), len(cur_sig))]):
                rotated = True

        if rotated:
            self.rotations += 1
            # Drain any tail written to the old file right before rename to vp.log.0.
            if self.rotated_path and os.path.isfile(self.rotated_path) and self.header_sig:
                rot_sig = self._read_header_sig(self.rotated_path)
                if rot_sig.startswith(self.header_sig):
                    tail_lines, _ = self._read_chunk(self.rotated_path, self.offset, flush_partial=True)
                    for ln in tail_lines:
                        keep, lno = self._filter_line(ln)
                        if keep:
                            emitted.append((self.rotated_path, lno, ln))
            # Switch cleanly to the new vp.log from offset 0.
            self.offset = 0
            self.partial = b""
            self.line_no = 0
            self.file_id = cur_id
            self.header_sig = cur_sig
        elif self.file_id is None:
            self.file_id = cur_id
            self.header_sig = cur_sig
        elif len(self.header_sig) < HEADER_FINGERPRINT_BYTES and len(cur_sig) > len(self.header_sig):
            self.header_sig = cur_sig

        lines, new_off = self._read_chunk(self.log_path, self.offset, flush_partial=flush_partial)
        self.offset = new_off
        for ln in lines:
            keep, lno = self._filter_line(ln)
            if keep:
                emitted.append((self.log_path, lno, ln))
        return emitted


class SoakCsvTailer:
    """Incrementally reads new rows from <Out>/soak.csv with visible I/O error tracking."""

    def __init__(self, csv_path):
        self.csv_path = csv_path
        self.offset = 0
        self.partial = b""
        self.header = None
        self.io_errors = 0
        self.last_io_error = ""

    def poll(self, flush_partial=False):
        if not os.path.isfile(self.csv_path):
            return []
        try:
            st = os.stat(self.csv_path)
        except OSError as ex:
            self.io_errors += 1
            self.last_io_error = "csv_stat: %s" % ex
            return []
        if st.st_size < self.offset:
            self.offset = 0
            self.partial = b""
            self.header = None
        try:
            with open(self.csv_path, "rb") as f:
                f.seek(self.offset)
                data = f.read()
                self.offset = f.tell()
        except OSError as ex:
            self.io_errors += 1
            self.last_io_error = "csv_read: %s" % ex
            return []
        if not data and not (flush_partial and self.partial):
            return []
        buf = self.partial + data
        parts = buf.split(b"\n")
        if flush_partial:
            self.partial = b""
            complete = parts[:-1] + ([parts[-1]] if parts[-1] else [])
        else:
            self.partial = parts[-1]
            complete = parts[:-1]

        rows = []
        for raw_b in complete:
            text = raw_b.rstrip(b"\r").decode("utf-8-sig", errors="replace").strip()
            if not text:
                continue
            if self.header is None:
                self.header = next(csv.reader([text]))
                continue
            vals = next(csv.reader([text]))
            raw_map = dict(zip(self.header, vals))
            el = _num(raw_map.get("elapsed_s"))
            if el is None:
                continue
            row = {"utc": raw_map.get("utc", ""), "elapsed_s": el}
            for col in ("private_bytes", "working_set", "handles", "threads",
                        "gdi_objects", "user_objects", "gpu_dedicated", "gpu_shared",
                        "nvidia_util", "nvidia_temp", "nvidia_clk_gr", "nvidia_clk_mem", "log_offset"):
                if col in raw_map:
                    row[col] = _num(raw_map.get(col))
            rows.append(row)
        return rows


# ----------------------------------------------------------------------------------------------
# Shadow Observer core engine

class ShadowObserver:
    """Real-time anomaly detector and atomic evidence bundler."""

    def __init__(
        self,
        out_dir,
        working_dir=None,
        pid=None,
        thresholds=None,
        max_incidents=DEFAULT_MAX_INCIDENTS,
        max_bundle_mb=DEFAULT_MAX_BUNDLE_MB,
        cooldown_s=None,
        heartbeat_minutes=0.0,
        health_interval_s=DEFAULT_HEALTH_INTERVAL_S,
        warmup_min=None,
        context_lines=DEFAULT_CONTEXT_LINES,
        screenshots_enabled=True,
        capture_signal_transitions=True,
        frame_p99_max_ms=None,
        ram_jump_mb=None,
        vram_jump_mb=None,
        launch_utc=None,
        capture_fn=None,
        clock_fn=None,
        utc_fn=None,
    ):
        self.out_dir = os.path.abspath(out_dir)
        self.working_dir = os.path.abspath(working_dir) if working_dir else None
        self.pid = pid
        self.th = dict(report.DEFAULTS)
        if thresholds:
            self.th.update(thresholds)
        if warmup_min is not None:
            self.th["warmup_min"] = warmup_min
        self.warmup_s = float(self.th["warmup_min"]) * 60.0
        self.steady_window_s = float(self.th["steady_window_s"])
        self.cooldown_s = float(cooldown_s) if cooldown_s is not None else (3.0 * self.steady_window_s)
        self.max_incidents = int(max_incidents)
        self.max_bundle_bytes = int(float(max_bundle_mb) * MB)
        self.heartbeat_s = float(heartbeat_minutes) * 60.0 if heartbeat_minutes > 0 else 0.0
        self.health_interval_s = float(health_interval_s)
        self.context_lines = max(0, int(context_lines))
        self.screenshots_enabled = bool(screenshots_enabled)
        self.capture_signal_transitions = bool(capture_signal_transitions)
        self.frame_p99_max_ms = float(frame_p99_max_ms) if frame_p99_max_ms is not None else None
        self.ram_jump_mb = (float(ram_jump_mb) if ram_jump_mb is not None
                            else SOAK_NOMINAL_HOURS * float(self.th["private_bytes_mb_per_h"]))
        self.vram_jump_mb = (float(vram_jump_mb) if vram_jump_mb is not None
                             else SOAK_NOMINAL_HOURS * float(self.th["vram_mb_per_h"]))

        self._capture_fn = capture_fn if capture_fn is not None else capture_pid_window_png
        self._clock_fn = clock_fn if clock_fn is not None else time.monotonic
        self._utc_fn = utc_fn if utc_fn is not None else _utc_now

        self._start_utc_dt = self._utc_fn()
        self.launch_utc_dt = _parse_utc_dt(launch_utc) if isinstance(launch_utc, str) else (launch_utc or self._start_utc_dt)
        self.session_start_local = self.launch_utc_dt.astimezone().replace(tzinfo=None)
        self._start_mono = self._clock_fn()
        self._session_offset_s = max(0.0, (self._start_utc_dt - self.launch_utc_dt).total_seconds())
        self._last_heartbeat_s = 0.0
        self._last_health_s = 0.0

        self.incidents_dir = os.path.join(self.out_dir, "incidents")
        self.events_path = os.path.join(self.out_dir, "shadow-events.jsonl")
        os.makedirs(self.incidents_dir, exist_ok=True)

        # Ring buffer of recent log lines (Rule 2: strictly O(context_lines) memory).
        self._ring = collections.deque(maxlen=max(1, self.context_lines + 1))

        # Timeline & anchor state.
        self._anchor = None          # (ts, t_ms)
        self._latest_ts = 0.0
        self.signal_state = {}
        self.modules = ModuleTracker()
        self.latest_csv_row = None

        # Transition timestamps for +/-steady_window_s exclusion (bounded deque).
        self._transition_times = collections.deque(maxlen=4096)
        # Pending drop events awaiting +steady_window_s confirmation (or flush).
        # Item: (ts, line_no, raw, detail, weight, ring_snapshot)
        self._pending_drops = []
        self._confirmed_drops = collections.deque()  # (ts, weight) only (Rule 2)

        # Cumulative resync_settle failure counters (matches report.py:387-390).
        self._relock_fail_count = 0
        self._unsettled_count = 0

        # Frame-time & cadence tracking (source_change / cadence-lock authoritative; never auto-adapts to GPU stalls).
        self._p99_baseline_samples = []
        self._p99_baseline = None
        self._cadence_locked_fps = None
        self._consecutive_p99_spikes = 0

        # Memory / VRAM tracking: O(1)-memory incremental OLS + deferred jump checks.
        self._ram_ols = _RunningOLS()
        self._vram_ols = _RunningOLS()
        self._prev_ram = None        # (elapsed_s, mb)
        self._prev_vram = None       # (elapsed_s, mb)
        self._pending_jumps = []     # (el, metric, col, raw_val, prev_mb, val_mb, delta_mb, jump_mb, utc, ring_snap)

        # Bounded cooldown & suppression tracking: key -> {"last_ts": float, "suppressed": int}.
        self._cooldowns = {}
        self.suppressed_total = 0
        self.total_incidents = 0
        self._next_seq = 1
        self._bundles = []           # [{"name", "path", "severity", "bytes", "seq"}]
        self._total_bundle_bytes = 0
        self.scan_errors = []
        self._scan_existing_bundles()

    def anchor_session_start(self, launch_utc_dt, session_start_local=None, reference_utc=None, sync_offset=True):
        """Re-anchor session start clock (used on live mid-session attach or historical --once)."""
        self.launch_utc_dt = launch_utc_dt
        self.session_start_local = (
            session_start_local if session_start_local is not None
            else launch_utc_dt.astimezone().replace(tzinfo=None)
        )
        if sync_offset:
            ref = reference_utc if reference_utc is not None else self._utc_fn()
            self._session_offset_s = max(0.0, (ref - self.launch_utc_dt).total_seconds())
        else:
            self._session_offset_s = 0.0

    def _scan_existing_bundles(self):
        if not os.path.isdir(self.incidents_dir):
            return
        max_seq = 0
        found = []
        for name in sorted(os.listdir(self.incidents_dir)):
            if name.startswith(".tmp_"):
                continue
            full = os.path.join(self.incidents_dir, name)
            if not os.path.isdir(full):
                continue
            b_bytes = self._dir_size(full)
            sev = "critical"  # Fail safe: unreadable/corrupt bundle is never silently downgraded to info.
            seq = 0
            inc_json = os.path.join(full, "incident.json")
            if os.path.isfile(inc_json):
                try:
                    with open(inc_json, "r", encoding="utf-8-sig") as f:
                        meta = json.load(f)
                    if not isinstance(meta, dict):
                        raise ValueError("expected JSON object")
                    raw_sev = meta.get("severity", "warning")
                    sev = raw_sev if isinstance(raw_sev, str) and raw_sev in SEVERITY_RANK else "critical"
                    raw_seq = meta.get("seq", 0)
                    if isinstance(raw_seq, bool) or raw_seq is None:
                        raise TypeError("seq must be an integer")
                    seq = int(raw_seq)
                except (OSError, ValueError, TypeError) as ex:
                    sev = "critical"
                    seq = 0
                    self.scan_errors.append("unreadable %s/incident.json: %s" % (name, ex))
            else:
                self.scan_errors.append("missing %s/incident.json" % name)
            max_seq = max(max_seq, seq)
            found.append({"name": name, "path": full, "severity": sev, "bytes": b_bytes, "seq": seq})
            self._total_bundle_bytes += b_bytes
        found.sort(key=lambda b: (b["seq"], b["name"]))
        self._bundles = found
        self._next_seq = max_seq + 1

    @staticmethod
    def _dir_size(path):
        total = 0
        for dp, _dn, fn in os.walk(path):
            for name in fn:
                try:
                    total += os.path.getsize(os.path.join(dp, name))
                except OSError:
                    pass
        return total

    def _uptime_now(self):
        return max(0.0, float(self._clock_fn() - self._start_mono))

    def _elapsed_now(self):
        return max(0.0, self._session_offset_s + self._uptime_now())

    def _event_ts(self, ev):
        ts = None
        if ev.wall is not None and self.session_start_local is not None:
            ts = (ev.wall - self.session_start_local).total_seconds()
            if ev.t_ms is not None:
                self._anchor = (ts, ev.t_ms)
        elif ev.t_ms is not None and self._anchor is not None:
            ts = self._anchor[0] + (ev.t_ms - self._anchor[1]) / 1000.0
        elif ev.t_ms is not None:
            ts = ev.t_ms / 1000.0
            self._anchor = (ts, ev.t_ms)
        if ts is None:
            ts = self._elapsed_now()
        if ts > self._latest_ts:
            self._latest_ts = ts
        return ts

    def _raw_line_ts(self, raw_line):
        wall = _parse_line_wall(raw_line)
        if wall is not None and self.session_start_local is not None:
            ts = (wall - self.session_start_local).total_seconds()
            if ts > self._latest_ts:
                self._latest_ts = ts
            return ts
        return max(self._latest_ts, self._elapsed_now())

    def _near_transition(self, ts):
        win = self.steady_window_s
        for tr_ts in self._transition_times:
            if abs(ts - tr_ts) <= win:
                return True
        return False

    def _bound_cooldowns(self, now_ts):
        """Keep self._cooldowns strictly O(1) bounded (Rule 2)."""
        if len(self._cooldowns) < MAX_COOLDOWN_KEYS:
            return
        expired = [k for k, v in self._cooldowns.items() if (now_ts - v["last_ts"]) >= self.cooldown_s]
        for k in expired:
            del self._cooldowns[k]
        while len(self._cooldowns) >= MAX_COOLDOWN_KEYS:
            oldest_key = min(self._cooldowns, key=lambda k: self._cooldowns[k]["last_ts"])
            del self._cooldowns[oldest_key]

    def _append_event(self, payload):
        rec = {"schema": SCHEMA_EVENT}
        rec.update(payload)
        line = json.dumps(rec, sort_keys=False) + "\n"
        with open(self.events_path, "a", encoding="utf-8") as f:
            f.write(line)
            f.flush()

    def emit_session_start(self, attach_utc=None, threshold_notes=()):
        payload = {
            "type": "session_start",
            "utc": _fmt_utc(self.launch_utc_dt),
            "out_dir": self.out_dir,
            "working_dir": self.working_dir,
            "pid": self.pid,
            "thresholds": self.th,
            "max_incidents": self.max_incidents,
            "max_bundle_mb": round(self.max_bundle_bytes / MB, 3),
            "cooldown_s": self.cooldown_s,
            "heartbeat_minutes": round(self.heartbeat_s / 60.0, 3),
            "screenshots_enabled": self.screenshots_enabled,
        }
        if attach_utc is not None:
            payload["attach_utc"] = _fmt_utc(attach_utc)
        if threshold_notes:
            payload["threshold_notes"] = list(threshold_notes)
        if self.scan_errors:
            payload["scan_errors"] = list(self.scan_errors)
        self._append_event(payload)

    def emit_health(
        self,
        log_lines_seen=0,
        log_rotations=0,
        elapsed_s=None,
        in_session=True,
        ignored_pre_session=0,
        tail_io_errors=0,
        last_tail_error="",
    ):
        el = self._elapsed_now() if elapsed_s is None else float(elapsed_s)
        pace_t = self._uptime_now() if elapsed_s is None else max(0.0, el - self._session_offset_s)
        self._append_event({
            "type": "health",
            "utc": _fmt_utc(self._utc_fn()),
            "elapsed_s": round(el, 2),
            "in_session": bool(in_session),
            "ignored_pre_session": int(ignored_pre_session),
            "tail_io_errors": int(tail_io_errors),
            "last_tail_error": str(last_tail_error or ""),
            "total_incidents": self.total_incidents,
            "suppressed_total": self.suppressed_total,
            "bundle_count": len(self._bundles),
            "bundle_mb": round(self._total_bundle_bytes / MB, 3),
            "signal_state": dict(self.signal_state),
            "latest_soak_csv_row": dict(self.latest_csv_row) if self.latest_csv_row else None,
            "active_modules_seen": self.modules.active_modules_list(),
            "engaged_fallbacks": self.modules.engaged_fallbacks_list(),
            "log_lines_seen": log_lines_seen,
            "log_rotations": log_rotations,
        })
        self._last_health_s = pace_t

    def emit_session_end(
        self,
        reason="stopped",
        elapsed_s=None,
        in_session=True,
        ignored_pre_session=0,
        tail_io_errors=0,
        last_tail_error="",
    ):
        el = self._elapsed_now() if elapsed_s is None else float(elapsed_s)
        self._append_event({
            "type": "session_end",
            "utc": _fmt_utc(self._utc_fn()),
            "elapsed_s": round(el, 2),
            "reason": reason,
            "in_session": bool(in_session),
            "ignored_pre_session": int(ignored_pre_session),
            "tail_io_errors": int(tail_io_errors),
            "last_tail_error": str(last_tail_error or ""),
            "total_incidents": self.total_incidents,
            "suppressed_total": self.suppressed_total,
            "bundle_count": len(self._bundles),
            "bundle_mb": round(self._total_bundle_bytes / MB, 3),
        })

    def warm_log_line(self, line_no, raw_line):
        """Hydrate ring/signal/module/transition state from pre-attach in-session lines without alerting."""
        self._ring.append((line_no, raw_line))
        self.modules.observe_raw_line(raw_line)
        parsed = parse.parse_lines([raw_line])
        saw_source_change = False
        for ev in parsed:
            ev.line_no = line_no
            ts = self._event_ts(ev)
            self.modules.observe_event(ev)
            if ev.kind == "source_change":
                saw_source_change = True
                self._transition_times.append(ts)
                self.signal_state = signal_state_from_source_change(ev.fields)
                self._cadence_locked_fps = None
            elif ev.kind == "cadence":
                st = (ev.fields.get("state") or "").lower()
                if st == "locked":
                    self._cadence_locked_fps = _cadence_locked_fps(ev.fields.get("pattern", ""), self.signal_state)
                elif st == "lost":
                    self._cadence_locked_fps = None
            elif ev.kind == "resync":
                if ev.fields.get("level") == "full":
                    self._transition_times.append(ts)
                if ev.fields.get("cause") == "pulldown_off":
                    self._cadence_locked_fps = None
        if not saw_source_change:
            msg = raw_line
            pm = _PREFIX_RE.match(raw_line)
            if pm:
                msg = raw_line[pm.end():]
            if not msg.startswith("VPEV1"):
                m_dv = _DV_TRANSITION_RE.search(msg)
                if m_dv:
                    ts = self._raw_line_ts(raw_line)
                    self._transition_times.append(ts)
                    desc = m_dv.group(1).strip()
                    self.signal_state["dv"] = desc
                    self.signal_state["dynamic_range"] = "DV (%s)" % desc if "tunnel locked" in desc.lower() else desc

    def _snapshot_configs(self, dest_path):
        """Read-only copy of active vpv.cfg + VideoProcessor.cfg into dest_path.

        Returns (status, files_found). NEVER modifies working_dir (Rule 4: explicit status if absent/error).
        """
        if not self.working_dir:
            with open(dest_path, "w", encoding="utf-8") as f:
                f.write("# STATUS: unavailable:no_working_dir\n")
            return "unavailable:no_working_dir", []

        names = ("vpv.cfg", "VideoProcessor.cfg")
        parts = []
        found = []
        errors = []
        absent = []
        for name in names:
            src = os.path.join(self.working_dir, name)
            if not os.path.isfile(src):
                absent.append(name)
                continue
            try:
                with open(src, "rb") as f:
                    raw = f.read(CFG_READ_CAP_BYTES + 1)
                truncated = len(raw) > CFG_READ_CAP_BYTES
                if truncated:
                    raw = raw[:CFG_READ_CAP_BYTES]
                text = raw.decode("utf-8", errors="replace")
                parts.append("# === %s ===\n" % name)
                if truncated:
                    parts.append("# NOTE: TRUNCATED AT %d BYTES\n" % CFG_READ_CAP_BYTES)
                parts.append(text)
                if not text.endswith("\n"):
                    parts.append("\n")
                found.append(name)
            except OSError as ex:
                errors.append("%s:%s" % (name, _sanitize_token(ex)))

        if found and not errors:
            status = "ok"
        elif found and errors:
            status = "partial:%s" % ",".join(errors)
        elif errors:
            status = "unavailable:%s" % ",".join(errors)
        else:
            status = "unavailable:none_found"

        with open(dest_path, "w", encoding="utf-8", newline="\n") as f:
            f.write("# cfg_snapshot_status: %s\n" % status)
            if absent:
                f.write("# absent: %s\n" % ", ".join(absent))
            if errors:
                f.write("# read_errors: %s\n" % ", ".join(errors))
            if parts:
                f.write("\n")
                f.write("".join(parts))
        return status, found

    def _enforce_caps_for_new_bundle(self, new_bytes, reason, new_severity):
        """Enforce max_incidents and max_bundle_bytes with strict severity-priority FIFO pruning.

        Evicts oldest lowest-severity bundles first (info -> warning -> error -> critical), and
        never lets a lower-severity event evict strictly higher-severity evidence. Any prune
        failure (e.g. Windows file lock) is reported visibly via cap_notice (Rule 4).
        """
        if new_bytes > self.max_bundle_bytes:
            self._append_event({
                "type": "cap_notice",
                "utc": _fmt_utc(self._utc_fn()),
                "skipped_reason": reason,
                "skipped_severity": new_severity,
                "bundle_count": len(self._bundles),
                "bundle_mb": round(self._total_bundle_bytes / MB, 3),
                "detail": "single incident bundle (%d bytes) exceeds max_bundle_bytes (%d bytes)"
                          % (new_bytes, self.max_bundle_bytes),
            })
            return False

        new_rank = SEVERITY_RANK.get(new_severity, 1)
        # Pre-check feasibility BEFORE deleting anything (Rule 2: zero destructive partial eviction).
        kept_high_count = 0
        kept_high_bytes = 0
        for b in self._bundles:
            if SEVERITY_RANK.get(b["severity"], 1) > new_rank:
                kept_high_count += 1
                kept_high_bytes += b["bytes"]
        if kept_high_count >= self.max_incidents or kept_high_bytes + new_bytes > self.max_bundle_bytes:
            cap_reason = "max_incidents" if kept_high_count >= self.max_incidents else "max_bundle_mb"
            self._append_event({
                "type": "cap_notice",
                "utc": _fmt_utc(self._utc_fn()),
                "skipped_reason": reason,
                "skipped_severity": new_severity,
                "bundle_count": len(self._bundles),
                "bundle_mb": round(self._total_bundle_bytes / MB, 3),
                "detail": "preserved higher-severity incident bundles under %s cap (kept=%d, %d bytes)"
                          % (cap_reason, kept_high_count, kept_high_bytes),
            })
            return False

        while self._bundles and (
            len(self._bundles) >= self.max_incidents
            or self._total_bundle_bytes + new_bytes > self.max_bundle_bytes
        ):
            cap_reason = "max_incidents" if len(self._bundles) >= self.max_incidents else "max_bundle_mb"
            # Pick oldest bundle with lowest severity rank that is <= new_rank.
            victim_idx = None
            victim_rank = None
            for i, b in enumerate(self._bundles):
                r = SEVERITY_RANK.get(b["severity"], 1)
                if r <= new_rank:
                    if victim_rank is None or r < victim_rank:
                        victim_rank = r
                        victim_idx = i
            if victim_idx is None:
                # All retained bundles are strictly higher severity than this new event: preserve them.
                self._append_event({
                    "type": "cap_notice",
                    "utc": _fmt_utc(self._utc_fn()),
                    "skipped_reason": reason,
                    "skipped_severity": new_severity,
                    "bundle_count": len(self._bundles),
                    "bundle_mb": round(self._total_bundle_bytes / MB, 3),
                    "detail": "preserved higher-severity incident bundles under %s cap" % cap_reason,
                })
                return False

            victim = self._bundles[victim_idx]
            try:
                shutil.rmtree(victim["path"])
            except OSError as ex:
                if os.path.isdir(victim["path"]):
                    rem = self._dir_size(victim["path"])
                    self._total_bundle_bytes = max(0, self._total_bundle_bytes - victim["bytes"] + rem)
                    victim["bytes"] = rem
                else:
                    self._bundles.pop(victim_idx)
                    self._total_bundle_bytes = max(0, self._total_bundle_bytes - victim["bytes"])
                self._append_event({
                    "type": "cap_notice",
                    "utc": _fmt_utc(self._utc_fn()),
                    "skipped_reason": reason,
                    "skipped_severity": new_severity,
                    "bundle_count": len(self._bundles),
                    "bundle_mb": round(self._total_bundle_bytes / MB, 3),
                    "detail": "failed to prune %s (%s): %s" % (victim["name"], cap_reason, ex),
                })
                return False

            self._bundles.pop(victim_idx)
            self._total_bundle_bytes = max(0, self._total_bundle_bytes - victim["bytes"])
            self._append_event({
                "type": "cap_prune",
                "utc": _fmt_utc(self._utc_fn()),
                "pruned_bundle": victim["name"],
                "pruned_severity": victim["severity"],
                "reason": cap_reason,
                "bundle_count": len(self._bundles),
                "bundle_mb": round(self._total_bundle_bytes / MB, 3),
            })
        return True

    def trigger_incident(
        self,
        reason,
        subreason="",
        detail="",
        trigger_line="",
        trigger_line_no=None,
        event_ts=None,
        cooldown_key=None,
        after_lines=(),
        bypass_cooldown=False,
        ring_override=None,
    ):
        """Create an atomic incident bundle (unless rate-limited by cooldown or blocked by disk cap).

        Returns incident metadata dict on creation, or None if suppressed/capped.
        """
        ts = float(event_ts) if event_ts is not None else max(self._latest_ts, self._elapsed_now())
        ckey = cooldown_key if cooldown_key is not None else (reason, subreason)
        suppressed_since_last = 0
        update_cooldown = not bypass_cooldown and self.cooldown_s > 0
        if update_cooldown:
            rec = self._cooldowns.get(ckey)
            if rec is not None and 0.0 <= (ts - rec["last_ts"]) < self.cooldown_s:
                rec["suppressed"] += 1
                self.suppressed_total += 1
                return None
            if rec is not None:
                suppressed_since_last = rec["suppressed"]

        seq = self._next_seq
        now_utc = self._utc_fn()
        utc_iso = _fmt_utc(now_utc)
        severity = SEVERITY_BY_REASON.get(reason, "warning")
        bundle_name = "%04d_%s_%s" % (seq, _fmt_utc_compact(now_utc), _sanitize_token(reason))
        tmp_dir = os.path.join(self.incidents_dir, ".tmp_%04d_%d" % (seq, os.getpid()))
        final_dir = os.path.join(self.incidents_dir, bundle_name)
        shutil.rmtree(tmp_dir, ignore_errors=True)
        os.makedirs(tmp_dir, exist_ok=True)

        try:
            # 1. log_context.txt (bounded window centered on the triggering line).
            ctx_path = os.path.join(tmp_dir, "log_context.txt")
            ring_items = list(ring_override) if ring_override is not None else list(self._ring)
            ctx_lines = []
            for lno, text in ring_items:
                mark = ">>> " if (trigger_line_no is not None and lno == trigger_line_no and text == trigger_line) else "    "
                ctx_lines.append("%s%6d | %s\n" % (mark, lno, text))
            if trigger_line and not any(ln.startswith(">>> ") for ln in ctx_lines):
                lno_str = "%6d" % trigger_line_no if trigger_line_no is not None else "     -"
                ctx_lines.append(">>> %s | %s\n" % (lno_str, trigger_line))
            for lno, text in list(after_lines)[:self.context_lines]:
                ctx_lines.append("    %6d | %s\n" % (lno, text))
            with open(ctx_path, "w", encoding="utf-8", newline="\n") as f:
                f.writelines(ctx_lines)

            # 2. vpv_cfg_snapshot.cfg (read-only copy).
            cfg_path = os.path.join(tmp_dir, "vpv_cfg_snapshot.cfg")
            cfg_status, cfg_files = self._snapshot_configs(cfg_path)

            # 3. frame.png (best-effort PID-scoped screenshot; NEVER silent on failure).
            png_path = os.path.join(tmp_dir, "frame.png")
            if not self.screenshots_enabled:
                shot_status, shot_method = "unavailable:disabled_by_flag", "none"
            else:
                try:
                    shot_status, shot_method = self._capture_fn(self.pid, png_path)
                except Exception as ex:
                    shot_status, shot_method = "unavailable:exception_%s" % _sanitize_token(ex), "none"
            if shot_status == "ok" and os.path.isfile(png_path) and os.path.getsize(png_path) > 0:
                shot_file = "frame.png"
            else:
                if os.path.exists(png_path):
                    try:
                        os.remove(png_path)
                    except OSError:
                        pass
                if shot_status == "ok":
                    shot_status = "unavailable:empty_png"
                    shot_method = "none"
                shot_file = None

            # 4. incident.json.
            meta = {
                "schema": SCHEMA_INCIDENT,
                "seq": seq,
                "reason": reason,
                "subreason": subreason,
                "severity": severity,
                "utc": utc_iso,
                "elapsed_s": round(ts, 3),
                "trigger_line": trigger_line,
                "trigger_line_no": trigger_line_no,
                "detail": detail,
                "suppressed_since_last": suppressed_since_last,
                "latest_soak_csv_row": dict(self.latest_csv_row) if self.latest_csv_row else None,
                "signal_state": dict(self.signal_state),
                "active_modules_seen": self.modules.active_modules_list(),
                "engaged_fallbacks": self.modules.engaged_fallbacks_list(),
                "cfg_snapshot_status": cfg_status,
                "cfg_snapshot_files": cfg_files,
                "screenshot_status": shot_status,
                "screenshot_method": shot_method,
                "screenshot_file": shot_file,
            }
            inc_path = os.path.join(tmp_dir, "incident.json")
            with open(inc_path, "w", encoding="utf-8", newline="\n") as f:
                json.dump(meta, f, indent=2)
                f.write("\n")

            # 5. Enforce disk & count caps, then commit atomically.
            new_bytes = self._dir_size(tmp_dir)
            if not self._enforce_caps_for_new_bundle(new_bytes, reason, severity):
                shutil.rmtree(tmp_dir, ignore_errors=True)
                return None

            base_bundle = bundle_name
            collision_idx = 1
            while os.path.exists(final_dir):
                bundle_name = "%s_%d" % (base_bundle, collision_idx)
                final_dir = os.path.join(self.incidents_dir, bundle_name)
                collision_idx += 1
            # Retry transient Windows AV/indexer PermissionError briefly before failing (Rule 2).
            for attempt in range(3):
                try:
                    os.replace(tmp_dir, final_dir)
                    break
                except PermissionError:
                    if attempt == 2:
                        raise
                    time.sleep(0.02 * (attempt + 1))

            # Commit cooldown state ONLY after atomic bundle commit succeeds (Rule 2).
            if update_cooldown:
                self._bound_cooldowns(ts)
                self._cooldowns[ckey] = {"last_ts": ts, "suppressed": 0}

            self._next_seq = seq + 1
            self.total_incidents += 1
            self._bundles.append({
                "name": bundle_name,
                "path": final_dir,
                "severity": severity,
                "bytes": new_bytes,
                "seq": seq,
            })
            self._total_bundle_bytes += new_bytes

            rel_bundle = "incidents/" + bundle_name
            self._append_event({
                "type": "incident",
                "seq": seq,
                "utc": utc_iso,
                "elapsed_s": round(ts, 3),
                "reason": reason,
                "subreason": subreason,
                "severity": severity,
                "detail": detail,
                "bundle_rel_path": rel_bundle,
                "incident_json_rel_path": rel_bundle + "/incident.json",
                "log_context_rel_path": rel_bundle + "/log_context.txt",
                "screenshot_status": shot_status,
                "screenshot_rel_path": (rel_bundle + "/frame.png") if shot_file else None,
                "signal_state": dict(self.signal_state),
                "suppressed_since_last": suppressed_since_last,
            })
            return meta
        except Exception as ex:
            shutil.rmtree(tmp_dir, ignore_errors=True)
            try:
                self._append_event({
                    "type": "bundle_error",
                    "utc": utc_iso,
                    "elapsed_s": round(ts, 3),
                    "reason": reason,
                    "subreason": subreason,
                    "severity": severity,
                    "detail": "%s: %s" % (type(ex).__name__, ex),
                })
            except OSError:
                pass
            raise

    def _confirm_pending_drops(self, up_to_ts=None):
        """Evaluate buffered drops once +steady_window_s has passed (or on flush)."""
        if not self._pending_drops:
            return []
        created = []
        still_pending = []
        burst_threshold = int(math.floor(float(self.th["drops_per_h"]))) + 1
        current_ring = list(self._ring)
        for item in self._pending_drops:
            dts, lno, raw, detail, weight, ring_snap = item
            if up_to_ts is not None and (up_to_ts - dts) <= self.steady_window_s:
                still_pending.append(item)
                continue
            if self._near_transition(dts):
                continue
            self._confirmed_drops.append((dts, weight))
            while self._confirmed_drops and (dts - self._confirmed_drops[0][0]) > DROP_BURST_WINDOW_S:
                self._confirmed_drops.popleft()
            total_weight = sum(x[1] for x in self._confirmed_drops)
            if total_weight >= burst_threshold:
                after_from_ring = [(rl, rt) for (rl, rt) in current_ring if rl > lno]
                inc = self.trigger_incident(
                    reason="drops_repeats_burst",
                    subreason="steady_state_burst",
                    detail="%d steady-state drops/repeats (%d events) within %.0f s (1h budget=%g, steady window=+/-%gs): %s"
                           % (total_weight, len(self._confirmed_drops), DROP_BURST_WINDOW_S,
                              self.th["drops_per_h"], self.steady_window_s, detail),
                    trigger_line=raw,
                    trigger_line_no=lno,
                    event_ts=dts,
                    cooldown_key=("drops_repeats_burst", "steady"),
                    after_lines=after_from_ring[:self.context_lines],
                    ring_override=ring_snap,
                )
                if inc:
                    created.append(inc)
        self._pending_drops = still_pending
        return created

    def _confirm_pending_jumps(self, up_to_ts=None):
        """Evaluate deferred RAM/VRAM sudden jumps once +steady_window_s has passed (or on flush)."""
        if not self._pending_jumps:
            return []
        created = []
        still_pending = []
        for item in self._pending_jumps:
            el, metric, col, raw_val, prev_mb, val_mb, delta_mb, jump_mb, utc_s, ring_snap = item
            if up_to_ts is not None and (up_to_ts - el) <= self.steady_window_s:
                still_pending.append(item)
                continue
            if self._near_transition(el):
                continue
            inc = self.trigger_incident(
                reason="vram_or_ram_climb",
                subreason="%s_sudden_jump" % metric,
                detail="%s jumped +%.2f MB (%.2f -> %.2f MB; jump limit %.2f MB)"
                       % (metric.upper(), delta_mb, prev_mb, val_mb, jump_mb),
                trigger_line="soak.csv utc=%s elapsed_s=%.1f %s=%.0f" % (utc_s, el, col, raw_val),
                event_ts=el,
                cooldown_key=("vram_or_ram_climb", metric, "jump"),
                ring_override=ring_snap,
            )
            if inc:
                created.append(inc)
        self._pending_jumps = still_pending
        return created

    def process_log_line(self, line_no, raw_line, after_lines=()):
        """Process one in-session vp.log line. Returns list of created incident dicts."""
        self._ring.append((line_no, raw_line))
        self.modules.observe_raw_line(raw_line)
        created = []

        parsed = parse.parse_lines([raw_line])
        saw_gpu_event = False
        saw_source_change = False
        line_ts = None

        for ev in parsed:
            ev.line_no = line_no
            ts = self._event_ts(ev)
            line_ts = ts
            self.modules.observe_event(ev)

            # 1. GPU errors (VPEV1 kind=gpu_error or legacy libplacebo [error|fatal])
            if ev.kind == "gpu_error":
                saw_gpu_event = True
                api = ev.fields.get("api", "gpu")
                code = ev.fields.get("code", "")
                what = ev.fields.get("what", "")
                inc = self.trigger_incident(
                    reason="gpu_error",
                    subreason="%s:%s" % (api, code),
                    detail="%s %s %s" % (api, code, what),
                    trigger_line=raw_line,
                    trigger_line_no=line_no,
                    event_ts=ts,
                    cooldown_key=("gpu_error", api, code),
                    after_lines=after_lines,
                )
                if inc:
                    created.append(inc)

            # 2. Fallback engaged
            elif ev.kind == "fallback" and ev.fields.get("state") == "engaged":
                fb_id = ev.fields.get("id", "unknown")
                fb_reason = ev.fields.get("reason", "")
                inc = self.trigger_incident(
                    reason="fallback_engaged",
                    subreason=fb_id,
                    detail="fallback engaged: %s (%s)" % (fb_id, fb_reason),
                    trigger_line=raw_line,
                    trigger_line_no=line_no,
                    event_ts=ts,
                    cooldown_key=("fallback_engaged", fb_id),
                    after_lines=after_lines,
                )
                if inc:
                    created.append(inc)

            # 3. Signal transition (source_change)
            elif ev.kind == "source_change":
                saw_source_change = True
                self._transition_times.append(ts)
                new_state = signal_state_from_source_change(ev.fields)
                prev_fps = self.signal_state.get("fps")
                prev_sig = signal_signature(self.signal_state)
                new_sig = signal_signature(new_state)
                self.signal_state = new_state
                if new_state.get("fps") != prev_fps or self._cadence_locked_fps is not None:
                    # Reset cadence lock & p99 baseline on signal frame-rate change (e.g. 60 Hz menu -> 23.976 Hz movie).
                    self._cadence_locked_fps = None
                    self._p99_baseline = None
                    self._p99_baseline_samples.clear()
                    self._consecutive_p99_spikes = 0
                if self.capture_signal_transitions:
                    inc = self.trigger_incident(
                        reason="signal_transition",
                        subreason=new_state["dynamic_range"],
                        detail="signal %s -> %s (%sx%s @ %s fps, transfer=%s, dv=%s)" % (
                            prev_sig or "initial", new_sig,
                            new_state["w"], new_state["h"], new_state["fps"],
                            new_state["transfer"] or "sdr", new_state["dv"] or "off",
                        ),
                        trigger_line=raw_line,
                        trigger_line_no=line_no,
                        event_ts=ts,
                        cooldown_key=("signal_transition", new_sig),
                        after_lines=after_lines,
                    )
                    if inc:
                        created.append(inc)

            # 3b. Cadence lock/loss (authoritative IVTC / pulldown film cadence update)
            elif ev.kind == "cadence":
                cstate = (ev.fields.get("state") or "").lower()
                if cstate == "locked":
                    locked_fps = _cadence_locked_fps(ev.fields.get("pattern", ""), self.signal_state)
                    if locked_fps != self._cadence_locked_fps:
                        self._cadence_locked_fps = locked_fps
                        self._p99_baseline = None
                        self._p99_baseline_samples.clear()
                        self._consecutive_p99_spikes = 0
                elif cstate == "lost":
                    if self._cadence_locked_fps is not None:
                        self._cadence_locked_fps = None
                        self._p99_baseline = None
                        self._p99_baseline_samples.clear()
                        self._consecutive_p99_spikes = 0

            # 4. Resync events (FULL transition window + uncaused FULL anomaly + minor drop)
            elif ev.kind == "resync":
                level = ev.fields.get("level", "")
                cause = ev.fields.get("cause", "")
                if cause == "pulldown_off" and self._cadence_locked_fps is not None:
                    self._cadence_locked_fps = None
                    self._p99_baseline = None
                    self._p99_baseline_samples.clear()
                    self._consecutive_p99_spikes = 0
                if level == "full":
                    self._transition_times.append(ts)
                    if cause in _BAD_CAUSES:
                        inc = self.trigger_incident(
                            reason="resync_anomaly",
                            subreason="uncaused_full:%s" % (cause or "empty"),
                            detail="uncaused FULL resync (cause=%r, seq=%s)" % (cause, ev.fields.get("seq", "")),
                            trigger_line=raw_line,
                            trigger_line_no=line_no,
                            event_ts=ts,
                            cooldown_key=("resync_anomaly", "uncaused_full", cause),
                            after_lines=after_lines,
                        )
                        if inc:
                            created.append(inc)
                if parse.category(ev) == "drop":
                    gap_val = _num(ev.fields.get("gap"))
                    weight = max(1, int(gap_val)) if gap_val is not None and gap_val >= 1 else 1
                    self._pending_drops.append((ts, line_no, raw_line, "resync:%s" % cause, weight, list(self._ring)))

            # 5. Repeat events (steady-state drop/repeat)
            elif ev.kind == "repeat":
                cause = ev.fields.get("cause", "repeat")
                cnt_val = _num(ev.fields.get("count"))
                weight = max(1, int(cnt_val)) if cnt_val is not None and cnt_val >= 1 else 1
                self._pending_drops.append((ts, line_no, raw_line, "repeat:%s" % cause, weight, list(self._ring)))

            # 6. Resync settle anomalies (cumulative relock=no / vectors=invalid vs limits; slow settle_ms)
            elif ev.kind == "resync_settle":
                problems = []
                key_tags = []
                relock = ev.fields.get("relock", "")
                vectors = ev.fields.get("vectors", "")
                settle_ms = _num(ev.fields.get("settle_ms"))
                if relock == "no":
                    self._relock_fail_count += 1
                    if self._relock_fail_count > int(self.th["settle_relock_fail_max"]):
                        problems.append("relock=no")
                        key_tags.append("relock_fail")
                if vectors == "invalid":
                    self._unsettled_count += 1
                    if self._unsettled_count > int(self.th["settle_unsettled_max"]):
                        problems.append("vectors=invalid")
                        key_tags.append("vectors_invalid")
                if settle_ms is not None and settle_ms > float(self.th["settle_p95_ms_max"]):
                    problems.append("settle_ms=%.1f>%g" % (settle_ms, self.th["settle_p95_ms_max"]))
                    key_tags.append("slow_settle")
                if problems:
                    inc = self.trigger_incident(
                        reason="resync_anomaly",
                        subreason=",".join(problems),
                        detail="resync_settle anomaly (%s; seq=%s, cause=%s)"
                               % (", ".join(problems), ev.fields.get("seq", ""), ev.fields.get("cause", "")),
                        trigger_line=raw_line,
                        trigger_line_no=line_no,
                        event_ts=ts,
                        cooldown_key=("resync_anomaly", "settle", ",".join(key_tags)),
                        after_lines=after_lines,
                    )
                    if inc:
                        created.append(inc)

            # 7. Frame stats -> sustained p99 spike detection
            # Signal period (or explicit cadence lock for IVTC/pulldown) stays authoritative so
            # real GPU throughput drops (e.g. 60->30 fps halving n) NEVER mask frame_time_spike!
            elif ev.kind == "frame_stats":
                p99 = _num(ev.fields.get("p99_ms"))
                win_s = _num(ev.fields.get("window_s"))
                n_frames = _num(ev.fields.get("n"))
                if p99 is not None:
                    creep_frac = float(self.th["p99_creep_pct"]) / 100.0
                    creep_mult = 1.0 + creep_frac
                    if self._cadence_locked_fps and self._cadence_locked_fps > 0:
                        period_ms = 1000.0 / self._cadence_locked_fps
                    else:
                        sig_period = frame_period_ms_from_signal(self.signal_state)
                        if sig_period is not None:
                            period_ms = sig_period
                        elif win_s and n_frames and win_s > 0 and n_frames > 0:
                            period_ms = 1000.0 * win_s / n_frames
                        else:
                            period_ms = None

                    # Establish rolling baseline from initial min_samples clean windows.
                    if self._p99_baseline is None and len(self._p99_baseline_samples) < int(self.th["min_samples"]):
                        if period_ms is None or p99 <= period_ms * creep_mult:
                            self._p99_baseline_samples.append(p99)
                            if len(self._p99_baseline_samples) >= int(self.th["min_samples"]):
                                self._p99_baseline = _median(self._p99_baseline_samples)

                    # Compute threshold ceiling: explicit --frame-p99-max-ms overrides derived period/baseline.
                    limits = []
                    if self.frame_p99_max_ms is not None:
                        limits.append(("explicit", self.frame_p99_max_ms))
                        severe = p99 >= self.frame_p99_max_ms * SEVERE_SPIKE_PERIOD_MULT
                    else:
                        if self._p99_baseline is not None and self._p99_baseline > 0:
                            limits.append(("baseline+%.0f%%" % self.th["p99_creep_pct"], self._p99_baseline * creep_mult))
                        if period_ms is not None and period_ms > 0:
                            limits.append(("period+%.0f%%" % self.th["p99_creep_pct"], period_ms * creep_mult))
                        severe = (period_ms is not None and p99 >= period_ms * SEVERE_SPIKE_PERIOD_MULT)

                    breached = [(lbl, lim) for lbl, lim in limits if p99 > lim]
                    if breached:
                        self._consecutive_p99_spikes += 1
                    else:
                        self._consecutive_p99_spikes = 0

                    if severe or (breached and self._consecutive_p99_spikes >= SUSTAINED_SPIKE_WINDOWS):
                        lbl, lim = breached[0] if breached else ("2x_period", period_ms * SEVERE_SPIKE_PERIOD_MULT)
                        sub = "severe_p99" if severe else "sustained_p99"
                        inc = self.trigger_incident(
                            reason="frame_time_spike",
                            subreason=sub,
                            detail="frame_stats p99_ms=%.3f exceeded %s limit %.3f ms (streak=%d)"
                                   % (p99, lbl, lim, self._consecutive_p99_spikes),
                            trigger_line=raw_line,
                            trigger_line_no=line_no,
                            event_ts=ts,
                            cooldown_key=("frame_time_spike", sub),
                            after_lines=after_lines,
                        )
                        if inc:
                            created.append(inc)

        # Raw device-removed scan (matches report.py:check_gpu when no VPEV1/legacy adapter matched).
        if not saw_gpu_event and _DEVREM_RE.search(raw_line):
            ts = line_ts if line_ts is not None else self._raw_line_ts(raw_line)
            line_ts = ts
            inc = self.trigger_incident(
                reason="gpu_error",
                subreason="device_removed",
                detail="device-removed / GPU hang detected in vp.log",
                trigger_line=raw_line,
                trigger_line_no=line_no,
                event_ts=ts,
                cooldown_key=("gpu_error", "device_removed"),
                after_lines=after_lines,
            )
            if inc:
                created.append(inc)

        # Legacy Dolby Vision handoff/tunnel transitions: ALWAYS update signal_state & transition window;
        # gate only incident bundle creation on self.capture_signal_transitions.
        if not saw_source_change:
            msg = raw_line
            pm = _PREFIX_RE.match(raw_line)
            if pm:
                msg = raw_line[pm.end():]
            if not msg.startswith("VPEV1"):
                m_dv = _DV_TRANSITION_RE.search(msg)
                if m_dv:
                    ts = line_ts if line_ts is not None else self._raw_line_ts(raw_line)
                    line_ts = ts
                    self._transition_times.append(ts)
                    desc = m_dv.group(1).strip()
                    self.signal_state["dv"] = desc
                    self.signal_state["dynamic_range"] = (
                        "DV (%s)" % desc if "tunnel locked" in desc.lower() else desc
                    )
                    if self.capture_signal_transitions:
                        inc = self.trigger_incident(
                            reason="signal_transition",
                            subreason="dv_transition",
                            detail="Dolby Vision transition: %s" % desc,
                            trigger_line=raw_line,
                            trigger_line_no=line_no,
                            event_ts=ts,
                            cooldown_key=("signal_transition", "dv", _dv_transition_category(desc)),
                            after_lines=after_lines,
                        )
                        if inc:
                            created.append(inc)

        # Advance pending drops and deferred sudden jumps whenever time moves past +steady_window_s.
        if line_ts is not None:
            created.extend(self._confirm_pending_drops(up_to_ts=line_ts))
            created.extend(self._confirm_pending_jumps(up_to_ts=line_ts))
        return created

    def process_csv_row(self, row):
        """Process one soak.csv row and detect RAM/VRAM live slope (O(1) OLS) or sudden jump."""
        self.latest_csv_row = dict(row)
        el = float(row["elapsed_s"])
        if el > self._latest_ts:
            self._latest_ts = el
        created = []

        checks = (
            ("ram", "private_bytes", float(self.th["private_bytes_mb_per_h"]), self.ram_jump_mb,
             self._ram_ols, "_prev_ram"),
            ("vram", "gpu_dedicated", float(self.th["vram_mb_per_h"]), self.vram_jump_mb,
             self._vram_ols, "_prev_vram"),
        )
        for metric, col, limit_mb_h, jump_mb, ols, prev_attr in checks:
            raw_val = row.get(col)
            if raw_val is None:
                continue
            val_mb = float(raw_val) / MB
            prev = getattr(self, prev_attr)
            if prev is not None:
                delta_mb = val_mb - prev[1]
                if delta_mb >= jump_mb:
                    # Defer confirmation by +steady_window_s so pre-transition reallocations are excluded.
                    self._pending_jumps.append((
                        el, metric, col, raw_val, prev[1], val_mb, delta_mb, jump_mb,
                        row.get("utc", ""), list(self._ring),
                    ))
            setattr(self, prev_attr, (el, val_mb))

            if el >= self.warmup_s:
                ols.add(el / 3600.0, val_mb)
                if ols.n >= int(self.th["min_samples"]):
                    span_s = ols.span() * 3600.0
                    if span_s >= SLOPE_MIN_SPAN_S:
                        slope = ols.slope()
                        net_climb = ols.net_delta()
                        min_delta = SLOPE_MIN_DELTA_HOURS * limit_mb_h
                        if slope is not None and slope > limit_mb_h and net_climb >= min_delta:
                            inc = self.trigger_incident(
                                reason="vram_or_ram_climb",
                                subreason="%s_slope" % metric,
                                detail="%s live slope %.2f MB/h > %g MB/h (+%.2f MB over %.1f min, %d samples)"
                                       % (metric.upper(), slope, limit_mb_h, net_climb, span_s / 60.0, ols.n),
                                trigger_line="soak.csv utc=%s elapsed_s=%.1f %s=%.0f"
                                             % (row.get("utc", ""), el, col, raw_val),
                                event_ts=el,
                                cooldown_key=("vram_or_ram_climb", metric, "slope"),
                            )
                            if inc:
                                created.append(inc)

        created.extend(self._confirm_pending_drops(up_to_ts=el))
        created.extend(self._confirm_pending_jumps(up_to_ts=el))
        return created

    def maybe_tick(
        self,
        elapsed_s=None,
        log_lines_seen=0,
        log_rotations=0,
        in_session=True,
        ignored_pre_session=0,
        tail_io_errors=0,
        last_tail_error="",
    ):
        """Run periodic tasks: drop/jump confirmation, periodic_heartbeat bundle, and health JSONL."""
        el = self._elapsed_now() if elapsed_s is None else float(elapsed_s)
        pace_t = self._uptime_now() if elapsed_s is None else max(0.0, el - self._session_offset_s)
        horizon = max(el, self._latest_ts)
        created = []
        created.extend(self._confirm_pending_drops(up_to_ts=horizon))
        created.extend(self._confirm_pending_jumps(up_to_ts=horizon))

        if self.heartbeat_s > 0 and (pace_t - self._last_heartbeat_s) >= self.heartbeat_s:
            self._last_heartbeat_s = pace_t
            inc = self.trigger_incident(
                reason="periodic_heartbeat",
                subreason="interval",
                detail="periodic shadow heartbeat at elapsed=%.1f s (interval=%.1f min)"
                       % (el, self.heartbeat_s / 60.0),
                trigger_line="periodic_heartbeat elapsed_s=%.1f" % el,
                event_ts=el,
                bypass_cooldown=True,
            )
            if inc:
                created.append(inc)

        if self.health_interval_s > 0 and (pace_t - self._last_health_s) >= self.health_interval_s:
            self.emit_health(
                log_lines_seen=log_lines_seen,
                log_rotations=log_rotations,
                elapsed_s=el,
                in_session=in_session,
                ignored_pre_session=ignored_pre_session,
                tail_io_errors=tail_io_errors,
                last_tail_error=last_tail_error,
            )
        return created

    def flush(self):
        """Confirm any pending buffered drops and jumps at end of stream/session."""
        created = []
        created.extend(self._confirm_pending_drops(up_to_ts=None))
        created.extend(self._confirm_pending_jumps(up_to_ts=None))
        return created


# ----------------------------------------------------------------------------------------------
# CLI entry point

def _validate_paths(working_dir, out_dir, log_override):
    if _is_under(out_dir, r"C:\Videoprocessor"):
        return "--out (%s) must not be under C:\\Videoprocessor" % out_dir
    if working_dir:
        if _is_under(out_dir, working_dir):
            return "--out (%s) must not be inside --working-dir (%s)" % (out_dir, working_dir)
        if not os.path.isdir(working_dir) and not log_override:
            return "--working-dir does not exist: %s" % working_dir
    elif not log_override:
        return "either --working-dir or --log is required"
    return None


def _first_session_marker_wall(log_path):
    if not os.path.isfile(log_path):
        return None
    try:
        with open(log_path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                if _SESSION_MARK in line:
                    w = _parse_line_wall(line)
                    if w is not None:
                        return w
    except OSError:
        return None
    return None


def main(argv=None):
    ap = argparse.ArgumentParser(description="VideoProcessor Live Capture AI Shadow Observer")
    ap.add_argument("--working-dir", help="VP deployment directory (strictly read-only)")
    ap.add_argument("--out", required=True, help="Output soak/shadow directory")
    ap.add_argument("--log", help="Optional explicit vp.log path (defaults to <working-dir>/logs/vp.log)")
    ap.add_argument("--csv", help="Optional explicit soak.csv path (defaults to <out>/soak.csv)")
    ap.add_argument("--pid", type=int, default=None, help="Watched VideoProcessor PID (for window screenshot)")
    ap.add_argument("--thresholds", help="Optional thresholds.json override")
    ap.add_argument("--warmup-min", type=float, default=None, help="Override warmup minutes for memory slope")
    ap.add_argument("--max-incidents", type=int, default=DEFAULT_MAX_INCIDENTS)
    ap.add_argument("--max-bundle-mb", type=float, default=DEFAULT_MAX_BUNDLE_MB)
    ap.add_argument("--cooldown-s", type=float, default=None)
    ap.add_argument("--heartbeat-minutes", type=float, default=0.0)
    ap.add_argument("--health-interval-s", type=float, default=DEFAULT_HEALTH_INTERVAL_S)
    ap.add_argument("--context-lines", type=int, default=DEFAULT_CONTEXT_LINES)
    ap.add_argument("--frame-p99-max-ms", type=float, default=None,
                    help="Explicit frame_stats p99_ms ceiling overriding derived period/baseline limits")
    ap.add_argument("--ram-jump-mb", type=float, default=None)
    ap.add_argument("--vram-jump-mb", type=float, default=None)
    ap.add_argument("--no-screenshots", action="store_true")
    ap.add_argument("--no-signal-transitions", action="store_true")
    ap.add_argument("--no-require-session-marker", action="store_true",
                    help="Process lines even before === VP LOG SESSION START === (e.g. attach mid-run)")
    ap.add_argument("--launch-utc", help="ISO-8601 UTC launch time of the watched session")
    ap.add_argument("--stop-file", help="Sentinel file path; when created, drain cleanly and exit 0")
    ap.add_argument("--poll-interval-s", type=float, default=DEFAULT_POLL_INTERVAL_S)
    ap.add_argument("--once", action="store_true", help="Single pass over current log/csv then flush and exit")
    a = ap.parse_args(argv)

    if a.max_incidents < 1:
        print("shadow_watch: REFUSED: --max-incidents must be >= 1", file=sys.stderr)
        return 2
    if not _is_finite_float(a.max_bundle_mb) or a.max_bundle_mb <= 0:
        print("shadow_watch: REFUSED: --max-bundle-mb must be a finite number > 0", file=sys.stderr)
        return 2
    if a.cooldown_s is not None and (not _is_finite_float(a.cooldown_s) or a.cooldown_s < 0):
        print("shadow_watch: REFUSED: --cooldown-s must be a finite number >= 0", file=sys.stderr)
        return 2
    if not _is_finite_float(a.heartbeat_minutes) or a.heartbeat_minutes < 0:
        print("shadow_watch: REFUSED: --heartbeat-minutes must be a finite number >= 0", file=sys.stderr)
        return 2
    if not _is_finite_float(a.health_interval_s) or a.health_interval_s < 0:
        print("shadow_watch: REFUSED: --health-interval-s must be a finite number >= 0", file=sys.stderr)
        return 2
    if not _is_finite_float(a.poll_interval_s) or a.poll_interval_s <= 0:
        print("shadow_watch: REFUSED: --poll-interval-s must be a finite number > 0", file=sys.stderr)
        return 2
    if a.context_lines < 0:
        print("shadow_watch: REFUSED: --context-lines must be >= 0", file=sys.stderr)
        return 2
    for flag_name, val, allow_zero in (
        ("--warmup-min", a.warmup_min, True),
        ("--frame-p99-max-ms", a.frame_p99_max_ms, False),
        ("--ram-jump-mb", a.ram_jump_mb, False),
        ("--vram-jump-mb", a.vram_jump_mb, False),
    ):
        if val is not None and (not _is_finite_float(val) or (val < 0 if allow_zero else val <= 0)):
            print("shadow_watch: REFUSED: %s must be a finite number %s 0"
                  % (flag_name, ">=" if allow_zero else ">"), file=sys.stderr)
            return 2

    err = _validate_paths(a.working_dir, a.out, a.log)
    if err:
        print("shadow_watch: REFUSED: %s" % err, file=sys.stderr)
        return 2

    th_path = a.thresholds
    if th_path is None and os.path.isfile(os.path.join(_HERE, "thresholds.json")):
        th_path = os.path.join(_HERE, "thresholds.json")
    try:
        th, th_notes = report.load_thresholds(th_path)
    except (OSError, ValueError) as ex:
        print("shadow_watch: REFUSED: cannot load thresholds: %s" % ex, file=sys.stderr)
        return 2
    for note in th_notes:
        print("shadow_watch: warning: %s" % note, file=sys.stderr)

    try:
        launch_dt = _parse_utc_dt(a.launch_utc) if a.launch_utc else _utc_now()
    except ValueError as ex:
        print("shadow_watch: REFUSED: invalid --launch-utc: %s" % ex, file=sys.stderr)
        return 2

    os.makedirs(a.out, exist_ok=True)
    log_path = os.path.abspath(a.log) if a.log else os.path.join(os.path.abspath(a.working_dir), "logs", "vp.log")
    csv_path = os.path.abspath(a.csv) if a.csv else os.path.join(os.path.abspath(a.out), "soak.csv")

    obs = ShadowObserver(
        out_dir=a.out,
        working_dir=a.working_dir,
        pid=a.pid,
        thresholds=th,
        max_incidents=a.max_incidents,
        max_bundle_mb=a.max_bundle_mb,
        cooldown_s=a.cooldown_s,
        heartbeat_minutes=a.heartbeat_minutes,
        health_interval_s=a.health_interval_s,
        warmup_min=a.warmup_min,
        context_lines=a.context_lines,
        screenshots_enabled=not a.no_screenshots,
        capture_signal_transitions=not a.no_signal_transitions,
        frame_p99_max_ms=a.frame_p99_max_ms,
        ram_jump_mb=a.ram_jump_mb,
        vram_jump_mb=a.vram_jump_mb,
        launch_utc=launch_dt,
    )

    attach_utc = None
    pre_attach_warm = []
    pre_attach_live = []
    if a.launch_utc:
        if a.once:
            obs._session_offset_s = 0.0
        log_tailer = LogTailer(
            log_path=log_path,
            session_start_local=obs.session_start_local,
            require_session_marker=not a.no_require_session_marker,
        )
    elif a.once:
        # Offline single-pass mode without --launch-utc: infer historical session start from soak.csv or vp.log.
        session_start_local = None
        inferred_utc = None
        if os.path.isfile(csv_path):
            csv_rows, _prob = report.read_csv(csv_path)
            if csv_rows:
                session_start_local = report._run_start(csv_rows, [])
                try:
                    inferred_utc = (
                        _parse_utc_dt(csv_rows[0]["utc"])
                        - datetime.timedelta(seconds=float(csv_rows[0]["elapsed_s"]))
                    )
                except ValueError:
                    if session_start_local is not None:
                        inferred_utc = _local_naive_to_utc(session_start_local)
        if session_start_local is None:
            mark_wall = _first_session_marker_wall(log_path)
            if mark_wall is not None:
                session_start_local = mark_wall
                inferred_utc = _local_naive_to_utc(mark_wall)
        if inferred_utc is not None:
            obs.anchor_session_start(inferred_utc, session_start_local=session_start_local, sync_offset=False)
        else:
            obs._session_offset_s = 0.0
        log_tailer = LogTailer(
            log_path=log_path,
            session_start_local=session_start_local,
            require_session_marker=not a.no_require_session_marker,
        )
    else:
        # Standalone live attach without --launch-utc: lock onto existing active session if present!
        attach_utc = launch_dt
        attach_local = obs.session_start_local
        log_tailer = LogTailer(
            log_path=log_path,
            session_start_local=attach_local,
            require_session_marker=not a.no_require_session_marker,
        )
        marker_wall, pre_attach_warm, pre_attach_live = log_tailer.attach_to_latest_session(attach_local)
        if marker_wall is not None:
            obs.anchor_session_start(
                _local_naive_to_utc(marker_wall),
                session_start_local=marker_wall,
                reference_utc=attach_utc,
                sync_offset=True,
            )

    csv_tailer = SoakCsvTailer(csv_path)

    stop_requested = [False]
    stop_reason = ["once_complete" if a.once else "stopped"]

    def _handle_signal(_signum, _frame):
        stop_requested[0] = True
        stop_reason[0] = "signal"

    for sig_name in ("SIGINT", "SIGTERM"):
        sig = getattr(signal, sig_name, None)
        if sig is not None:
            try:
                signal.signal(sig, _handle_signal)
            except (OSError, ValueError):
                pass

    def _tail_diag():
        errs = log_tailer.io_errors + csv_tailer.io_errors
        err_parts = [p for p in (log_tailer.last_io_error, csv_tailer.last_io_error) if p]
        last = "; ".join(err_parts)
        return {
            "in_session": log_tailer.in_session,
            "ignored_pre_session": log_tailer.ignored_pre_session,
            "tail_io_errors": errs,
            "last_tail_error": last,
        }

    def _safe_step(label, fn):
        try:
            fn()
        except (OSError, ValueError, KeyError) as ex:
            print("shadow_watch: warning: %s failed: %s" % (label, ex), file=sys.stderr)

    def _drain(flush_partial=False):
        log_batch = log_tailer.poll(flush_partial=flush_partial)
        for idx, (_src, lno, text) in enumerate(log_batch):
            after = [(l, t) for (_s, l, t) in log_batch[idx + 1:idx + 1 + obs.context_lines]]
            _safe_step("process_log_line(%d)" % lno, lambda ln=lno, tx=text, af=after: obs.process_log_line(ln, tx, after_lines=af))
        for row in csv_tailer.poll(flush_partial=flush_partial):
            _safe_step("process_csv_row", lambda r=row: obs.process_csv_row(r))

    obs.emit_session_start(attach_utc=attach_utc, threshold_notes=th_notes)
    for _src, lno, text in pre_attach_warm:
        obs.warm_log_line(lno, text)
    for idx, (_src, lno, text) in enumerate(pre_attach_live):
        after = [(l, t) for (_s, l, t) in pre_attach_live[idx + 1:idx + 1 + obs.context_lines]]
        _safe_step("pre_attach_live(%d)" % lno, lambda ln=lno, tx=text, af=after: obs.process_log_line(ln, tx, after_lines=af))

    exit_code = 0
    try:
        if a.once:
            _drain(flush_partial=True)
            _safe_step("flush", obs.flush)
            obs.emit_health(log_lines_seen=log_tailer.lines_seen, log_rotations=log_tailer.rotations, **_tail_diag())
        else:
            while not stop_requested[0]:
                _drain(flush_partial=False)
                _safe_step(
                    "maybe_tick",
                    lambda: obs.maybe_tick(
                        log_lines_seen=log_tailer.lines_seen,
                        log_rotations=log_tailer.rotations,
                        **_tail_diag(),
                    ),
                )
                if a.stop_file and os.path.exists(a.stop_file):
                    stop_reason[0] = "stop_file"
                    break
                time.sleep(a.poll_interval_s)
            # Final drain + flush before exit so shutdown events are never lost.
            _drain(flush_partial=True)
            _safe_step("flush", obs.flush)
            obs.emit_health(log_lines_seen=log_tailer.lines_seen, log_rotations=log_tailer.rotations, **_tail_diag())
    except KeyboardInterrupt:
        stop_reason[0] = "interrupted"
        _drain(flush_partial=True)
        _safe_step("flush", obs.flush)
    except Exception as ex:
        stop_reason[0] = "error:%s" % _sanitize_token(type(ex).__name__)
        print("shadow_watch: fatal error: %s: %s" % (type(ex).__name__, ex), file=sys.stderr)
        exit_code = 1
    finally:
        try:
            obs.emit_session_end(reason=stop_reason[0], **_tail_diag())
        except OSError as ex:
            print("shadow_watch: warning: failed to emit session_end: %s" % ex, file=sys.stderr)
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
