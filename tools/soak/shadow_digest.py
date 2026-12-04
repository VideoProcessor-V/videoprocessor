# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Live Capture AI Shadow Observer — AI-ready session digest generator (stdlib only).

Reads a soak/shadow output directory (<Out>: shadow-events.jsonl, incidents/*/incident.json,
soak.csv, report.json, soak-exit.json, collected/vp.log*) and emits:
  - <Out>/shadow-digest.md
  - <Out>/shadow-digest.json

CLI:
    python -I -B tools/soak/shadow_digest.py --out DIR [--thresholds FILE] [--warmup-min M] [--log PATH]

Exit codes:
    0 CLEAN
    1 INCIDENTS_FOUND (critical/error incidents including pruned/capped severe events, crash, or report.json FAIL)
    3 WARNINGS (warning incidents, cap prune/notice, or malformed event lines; no critical/error)
    2 usage / safety refusal
"""

import argparse
import datetime
import json
import os
import sys

_HERE = os.path.dirname(os.path.abspath(__file__))
_VPLOG = os.path.join(os.path.dirname(_HERE), "vplog")
if _VPLOG not in sys.path:
    sys.path.insert(0, _VPLOG)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

import parse  # noqa: E402
import report  # noqa: E402
import shadow_watch as sw  # noqa: E402

SCHEMA_DIGEST = "vp-shadow-digest/1"
VERDICT_CLEAN = "CLEAN"
VERDICT_WARNINGS = "WARNINGS"
VERDICT_INCIDENTS = "INCIDENTS_FOUND"

MB = sw.MB


def _atomic_write_text(path, text):
    tmp = path + ".tmp.%d" % os.getpid()
    try:
        with open(tmp, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
        os.replace(tmp, path)
    except Exception:
        try:
            if os.path.exists(tmp):
                os.remove(tmp)
        except OSError:
            pass
        raise


def _fmt_hms(seconds):
    s = max(0, int(round(float(seconds or 0.0))))
    h, rem = divmod(s, 3600)
    m, sec = divmod(rem, 60)
    return "%02d:%02d:%02d" % (h, m, sec)


def _read_jsonl(path):
    """Read shadow-events.jsonl; returns (events, malformed_count, present)."""
    if not os.path.isfile(path):
        return [], 0, False
    events = []
    malformed = 0
    with open(path, "r", encoding="utf-8-sig", errors="replace") as f:
        for line in f:
            stripped = line.strip()
            if not stripped:
                continue
            try:
                obj = json.loads(stripped)
                if isinstance(obj, dict):
                    events.append(obj)
                else:
                    malformed += 1
            except ValueError:
                malformed += 1
    return events, malformed, True


def _read_json_optional(path):
    if not os.path.isfile(path):
        return None, False, ""
    try:
        with open(path, "r", encoding="utf-8-sig") as f:
            data = json.load(f)
        if not isinstance(data, dict):
            return None, True, "expected JSON object"
        return data, True, ""
    except (OSError, ValueError) as ex:
        return None, True, str(ex)


def _load_incident_bundles(out_dir):
    """Load incidents/*/incident.json sorted by (seq, utc, folder). Returns (incidents, notes)."""
    inc_root = os.path.join(out_dir, "incidents")
    if not os.path.isdir(inc_root):
        return [], []
    incidents = []
    notes = []
    for name in sorted(os.listdir(inc_root)):
        if name.startswith(".tmp_"):
            continue
        bdir = os.path.join(inc_root, name)
        if not os.path.isdir(bdir):
            continue
        inc_json = os.path.join(bdir, "incident.json")
        if not os.path.isfile(inc_json):
            notes.append("incident folder %s missing incident.json" % name)
            continue
        try:
            with open(inc_json, "r", encoding="utf-8-sig") as f:
                meta = json.load(f)
            if not isinstance(meta, dict):
                raise ValueError("expected JSON object")
            raw_seq = meta.get("seq", 0)
            if isinstance(raw_seq, bool) or raw_seq is None:
                raise TypeError("seq must be an integer")
            seq = int(raw_seq)
            raw_sup = meta.get("suppressed_since_last", 0)
            if isinstance(raw_sup, bool):
                raise TypeError("suppressed_since_last must be an integer")
            sup = int(raw_sup or 0)
            rel_base = "incidents/" + name
            ctx_rel = (rel_base + "/log_context.txt") if os.path.isfile(os.path.join(bdir, "log_context.txt")) else None
            cfg_rel = (rel_base + "/vpv_cfg_snapshot.cfg") if os.path.isfile(os.path.join(bdir, "vpv_cfg_snapshot.cfg")) else None
            shot_name = meta.get("screenshot_file")
            shot_rel = None
            if (isinstance(shot_name, str) and shot_name
                    and os.path.basename(shot_name) == shot_name
                    and shot_name not in (".", "..")
                    and os.path.isfile(os.path.join(bdir, shot_name))):
                shot_rel = rel_base + "/" + shot_name

            sig_state = meta.get("signal_state")
            act_mods = meta.get("active_modules_seen")
            eng_fbs = meta.get("engaged_fallbacks")
            incidents.append({
                "seq": seq,
                "utc": str(meta.get("utc", "") or ""),
                "elapsed_s": sw._num(meta.get("elapsed_s")),
                "severity": str(meta.get("severity", "warning") or "warning"),
                "reason": str(meta.get("reason", "unknown") or "unknown"),
                "subreason": str(meta.get("subreason", "") or ""),
                "detail": str(meta.get("detail", "") or ""),
                "trigger_line": str(meta.get("trigger_line", "") or ""),
                "trigger_line_no": meta.get("trigger_line_no"),
                "suppressed_since_last": sup,
                "signal_state": sig_state if isinstance(sig_state, dict) else {},
                "active_modules_seen": act_mods if isinstance(act_mods, list) else [],
                "engaged_fallbacks": eng_fbs if isinstance(eng_fbs, list) else [],
                "cfg_snapshot_status": str(meta.get("cfg_snapshot_status", "unknown") or "unknown"),
                "screenshot_status": str(meta.get("screenshot_status", "unavailable:unknown") or "unavailable:unknown"),
                "screenshot_method": str(meta.get("screenshot_method", "none") or "none"),
                "bundle_rel_path": rel_base,
                "incident_json_rel_path": rel_base + "/incident.json",
                "log_context_rel_path": ctx_rel,
                "cfg_snapshot_rel_path": cfg_rel,
                "screenshot_rel_path": shot_rel,
            })
        except (OSError, ValueError, TypeError) as ex:
            notes.append("incident folder %s unreadable incident.json: %s" % (name, ex))
            continue

    incidents.sort(key=lambda x: (x["seq"], x["utc"], x["bundle_rel_path"]))
    return incidents, notes


def _load_log_files(out_dir, log_override=None):
    if log_override:
        if os.path.isfile(log_override):
            return [(os.path.abspath(log_override), parse.parse_file(log_override))]
        return []
    collected = os.path.join(out_dir, "collected")
    return report.load_logs(collected)


def _summarize_csv_and_frames(rows, files, th, warmup_s):
    """Compute RAM, VRAM, handle, thread, and frame_stats telemetry summary."""
    summary = {
        "csv_samples": len(rows),
        "ram_mb": None,
        "vram_mb": None,
        "handles": None,
        "threads": None,
        "frame_stats": None,
    }

    def _metric_stats(col, div=1.0):
        all_vals = [(r["elapsed_s"], r[col] / div) for r in rows if r.get(col) is not None]
        if not all_vals:
            return None
        post = [(t, v) for t, v in all_vals if t >= warmup_s]
        slope = None
        if len(post) >= int(th["min_samples"]):
            slope = report.linear_slope([t / 3600.0 for t, _ in post], [v for _, v in post])
        ys = [v for _, v in all_vals]
        return {
            "samples": len(all_vals),
            "post_warmup_samples": len(post),
            "min": round(min(ys), 3),
            "max": round(max(ys), 3),
            "last": round(ys[-1], 3),
            "slope_per_h": round(slope, 3) if slope is not None else None,
        }

    summary["ram_mb"] = _metric_stats("private_bytes", MB)
    summary["vram_mb"] = _metric_stats("gpu_dedicated", MB)
    summary["handles"] = _metric_stats("handles", 1.0)
    t_stats = _metric_stats("threads", 1.0)
    if t_stats is not None:
        post_t = [r["threads"] for r in rows if r["elapsed_s"] >= warmup_s and r.get("threads") is not None]
        t_stats["post_warmup_range"] = round(max(post_t) - min(post_t), 3) if post_t else None
    summary["threads"] = t_stats

    p50s, p99s, maxs = [], [], []
    for _p, e in report._all_events(files):
        if e.kind == "frame_stats":
            v50 = sw._num(e.fields.get("p50_ms"))
            v99 = sw._num(e.fields.get("p99_ms"))
            vmx = sw._num(e.fields.get("max_ms"))
            if v50 is not None:
                p50s.append(v50)
            if v99 is not None:
                p99s.append(v99)
            if vmx is not None:
                maxs.append(vmx)
    if p99s or p50s or maxs:
        p99s_sorted = sorted(p99s)
        summary["frame_stats"] = {
            "windows": max(len(p99s), len(p50s), len(maxs)),
            "p50_median_ms": round(sw._median(p50s), 3) if p50s else None,
            "p99_median_ms": round(sw._median(p99s_sorted), 3) if p99s_sorted else None,
            "p99_p95_ms": round(report._pct(p99s_sorted, 95), 3) if p99s_sorted else None,
            "p99_max_ms": round(max(p99s_sorted), 3) if p99s_sorted else None,
            "max_ms": round(max(maxs), 3) if maxs else None,
        }
    return summary


def _extract_timeline_and_modules(files, start_local, incidents, jsonl_events, notes):
    """Build chronological signal timeline and ModuleTracker engagement summary."""
    tracker = sw.ModuleTracker()
    timeline = []
    seen_log_transitions = False
    has_logs = bool(files)

    # 1. Inspect parsed in-session events from collected vp.log* (authoritative engaged + released timeline).
    for _p, e in report._all_events(files):
        tracker.observe_event(e)
        if e.kind == "source_change":
            seen_log_transitions = True
            st = sw.signal_state_from_source_change(e.fields)
            timeline.append({
                "elapsed_s": round(e.ts, 3) if e.ts is not None else None,
                "wall": e.wall.isoformat(sep=" ") if e.wall else "",
                "w": st["w"],
                "h": st["h"],
                "fps": st["fps"],
                "transfer": st["transfer"],
                "dv": st["dv"],
                "dynamic_range": st["dynamic_range"],
                "source": "vp.log",
                "raw": e.raw,
            })

    # 2. Scan raw in-session log lines for module activity and legacy DV transitions.
    for p, _evs in files:
        cut = report._CUT.get(p, 0)
        try:
            with open(p, "r", encoding="utf-8", errors="replace") as f:
                for i, raw in enumerate(f, 1):
                    if i < cut:
                        continue
                    line = raw.rstrip("\r\n")
                    wall = sw._parse_line_wall(line)
                    if start_local is not None and wall is not None:
                        if (wall - start_local).total_seconds() < -sw.CLOCK_SKEW_TOLERANCE_S:
                            continue
                    tracker.observe_raw_line(line)
                    msg = line
                    pm = sw._PREFIX_RE.match(line)
                    if pm:
                        msg = line[pm.end():]
                    if msg.startswith("VPEV1"):
                        continue
                    m_dv = sw._DV_TRANSITION_RE.search(msg)
                    if m_dv:
                        seen_log_transitions = True
                        desc = m_dv.group(1).strip()
                        el = (wall - start_local).total_seconds() if (wall and start_local) else None
                        timeline.append({
                            "elapsed_s": round(el, 3) if el is not None else None,
                            "wall": wall.isoformat(sep=" ") if wall else "",
                            "w": None,
                            "h": None,
                            "fps": None,
                            "transfer": "",
                            "dv": desc,
                            "dynamic_range": "DV (%s)" % desc if "tunnel locked" in desc.lower() else desc,
                            "source": "vp.log",
                            "raw": line,
                        })
        except OSError as ex:
            notes.append("failed to read %s for raw scan: %s" % (p, ex))

    # 3. Merge fallback/module metadata ONLY as supplementary evidence (never resurrecting released fallbacks!).
    latest_health = None
    for ev in reversed(jsonl_events):
        if ev.get("type") == "health":
            latest_health = ev
            break

    for inc in incidents:
        for mod in inc.get("active_modules_seen") or []:
            if mod in tracker.active_counts:
                if tracker.active_counts[mod] == 0:
                    tracker.active_counts[mod] = 1
            elif mod not in tracker.extra_active:
                tracker.extra_active[mod] = 1
        if not has_logs:
            # Without collected vp.log, reconstruct fallback history from incidents + latest health snapshot.
            if inc.get("reason") == "fallback_engaged":
                fb_id = inc.get("subreason", "unknown")
                mod = sw.classify_fallback_module(fb_id)
                tracker.fallback_counts[mod] = tracker.fallback_counts.get(mod, 0) + 1
            for fb in inc.get("engaged_fallbacks") or []:
                fb_id = fb.get("id", "unknown")
                mod = fb.get("module") or sw.classify_fallback_module(fb_id)
                if tracker.fallback_counts.get(mod, 0) == 0:
                    tracker.fallback_counts[mod] = 1
                if latest_health is None and fb_id not in tracker.engaged_fallbacks:
                    tracker.engaged_fallbacks[fb_id] = {
                        "id": fb_id,
                        "reason": fb.get("reason", ""),
                        "module": mod,
                    }
        if not seen_log_transitions and inc.get("reason") == "signal_transition":
            st = inc.get("signal_state") or {}
            timeline.append({
                "elapsed_s": inc.get("elapsed_s"),
                "wall": inc.get("utc", ""),
                "w": st.get("w"),
                "h": st.get("h"),
                "fps": st.get("fps"),
                "transfer": st.get("transfer", ""),
                "dv": st.get("dv", ""),
                "dynamic_range": st.get("dynamic_range") or inc.get("subreason", ""),
                "source": "incident",
                "raw": inc.get("trigger_line", ""),
            })

    if latest_health is not None:
        for mod in latest_health.get("active_modules_seen") or []:
            if mod in tracker.active_counts:
                if tracker.active_counts[mod] == 0:
                    tracker.active_counts[mod] = 1
            elif mod not in tracker.extra_active:
                tracker.extra_active[mod] = 1
        if not has_logs:
            for fb in latest_health.get("engaged_fallbacks") or []:
                fb_id = fb.get("id", "unknown")
                mod = fb.get("module") or sw.classify_fallback_module(fb_id)
                if tracker.fallback_counts.get(mod, 0) == 0:
                    tracker.fallback_counts[mod] = 1
                tracker.engaged_fallbacks[fb_id] = {
                    "id": fb_id,
                    "reason": fb.get("reason", ""),
                    "module": mod,
                }

    timeline.sort(key=lambda t: (t["elapsed_s"] is None, t["elapsed_s"] or 0.0, t["wall"]))
    return timeline, tracker.summary_rows()


def _esc_md(text):
    return str(text or "").replace("|", "/").replace("\r", " ").replace("\n", " ")


def render_markdown(digest):
    """Render concise, AI-inspectable Markdown digest."""
    lines = [
        "# Live Capture AI Shadow Digest",
        "",
        "Verdict: **%s**" % digest["verdict"],
        "",
        "- Duration: `%s` (%.1f s)" % (_fmt_hms(digest["duration_s"]), digest["duration_s"]),
        "- Build ID: `%s`" % digest["build_id"],
        "- Soak report verdict: `%s`" % digest["report_overall"],
        "- Crash: `%s`" % ("yes" if digest["crash"] else "no"),
        "- Incidents on disk: **%d** (critical=%d, error=%d, warning=%d, info=%d)" % (
            digest["incident_counts"]["total"],
            digest["incident_counts"]["critical"],
            digest["incident_counts"]["error"],
            digest["incident_counts"]["warning"],
            digest["incident_counts"]["info"],
        ),
        "- Rate-limited (suppressed) alerts: `%d` | Cap prunes: `%d` | Cap notices: `%d` | Pruned/capped severe: `%d` | Tail I/O errors: `%d`" % (
            digest["suppressed_total"], digest["cap_prunes"], digest["cap_notices"],
            digest["pruned_or_capped_severe"], digest["tail_io_errors"],
        ),
    ]

    # Signal timeline
    lines += ["", "## Signal Timeline", ""]
    if digest["signal_timeline"]:
        lines += [
            "| Elapsed | Wall / UTC | Resolution | FPS | Transfer | DV | Dynamic Range | Source |",
            "|---|---|---|---|---|---|---|---|",
        ]
        for s in digest["signal_timeline"]:
            el_s = _fmt_hms(s["elapsed_s"]) if s["elapsed_s"] is not None else "-"
            res = "%dx%d" % (s["w"], s["h"]) if (s["w"] and s["h"]) else "-"
            fps = "%.3f" % s["fps"] if s["fps"] is not None else "-"
            lines.append("| %s | %s | %s | %s | %s | %s | %s | %s |" % (
                el_s, _esc_md(s["wall"] or "-"), res, fps,
                _esc_md(s["transfer"] or "-"), _esc_md(s["dv"] or "-"),
                _esc_md(s["dynamic_range"] or "-"), _esc_md(s["source"]),
            ))
    else:
        lines.append("_No signal transitions recorded in this session._")

    # Module engagement summary
    lines += ["", "## Module Engagement Summary", ""]
    active_m = [m["module"] for m in digest["module_engagement"] if m["state"] == "active"]
    fallback_m = [m["module"] for m in digest["module_engagement"] if m["state"] == "fallback"]
    dormant_m = [m["module"] for m in digest["module_engagement"] if m["state"] == "dormant"]
    lines.append("- Active (%d): %s" % (len(active_m), ", ".join(active_m) or "none"))
    lines.append("- Fallback (%d): %s" % (len(fallback_m), ", ".join(fallback_m) or "none"))
    lines.append("- Dormant (%d): %s" % (len(dormant_m), ", ".join(dormant_m) or "none"))
    lines += [
        "",
        "| Module | State | Active Events | Fallback Events | Currently Engaged Fallbacks |",
        "|---|---|---|---|---|",
    ]
    for m in digest["module_engagement"]:
        fbs = ", ".join(m["engaged_fallback_ids"]) if m["engaged_fallback_ids"] else "-"
        lines.append("| %s | %s | %d | %d | %s |" % (
            _esc_md(m["module"]), m["state"], m["active_count"], m["fallback_count"], _esc_md(fbs)
        ))

    # Telemetry summary
    tel = digest["telemetry"]
    lines += ["", "## Memory, VRAM & Frame-Time Summary", ""]
    lines.append("| Metric | Samples | Min | Max | Last / Median | Slope / Range |")
    lines.append("|---|---|---|---|---|---|")
    if tel["ram_mb"]:
        r = tel["ram_mb"]
        sl = "%.3f MB/h" % r["slope_per_h"] if r["slope_per_h"] is not None else "n/a"
        lines.append("| RAM (private_bytes) | %d | %.1f MB | %.1f MB | %.1f MB | %s |" % (
            r["samples"], r["min"], r["max"], r["last"], sl))
    else:
        lines.append("| RAM (private_bytes) | 0 | - | - | - | no data |")
    if tel["vram_mb"]:
        v = tel["vram_mb"]
        sl = "%.3f MB/h" % v["slope_per_h"] if v["slope_per_h"] is not None else "n/a"
        lines.append("| VRAM (gpu_dedicated) | %d | %.1f MB | %.1f MB | %.1f MB | %s |" % (
            v["samples"], v["min"], v["max"], v["last"], sl))
    else:
        lines.append("| VRAM (gpu_dedicated) | 0 | - | - | - | no data |")
    if tel["handles"]:
        h = tel["handles"]
        sl = "%.2f /h" % h["slope_per_h"] if h["slope_per_h"] is not None else "n/a"
        lines.append("| Handles | %d | %.0f | %.0f | %.0f | %s |" % (
            h["samples"], h["min"], h["max"], h["last"], sl))
    if tel["threads"]:
        t = tel["threads"]
        rng = "range %.0f" % t["post_warmup_range"] if t.get("post_warmup_range") is not None else "n/a"
        lines.append("| Threads | %d | %.0f | %.0f | %.0f | %s |" % (
            t["samples"], t["min"], t["max"], t["last"], rng))
    if tel["frame_stats"]:
        fs = tel["frame_stats"]
        p50 = "%.3f ms" % fs["p50_median_ms"] if fs["p50_median_ms"] is not None else "-"
        p99 = "%.3f ms" % fs["p99_median_ms"] if fs["p99_median_ms"] is not None else "-"
        p99_max = "%.3f ms" % fs["p99_max_ms"] if fs["p99_max_ms"] is not None else "-"
        mx = "%.3f ms" % fs["max_ms"] if fs["max_ms"] is not None else "-"
        lines.append("| Frame time (p50 / p99 / max) | %d win | p50 %s | p99 max %s | p99 med %s | max %s |" % (
            fs["windows"], p50, p99_max, p99, mx))
    else:
        lines.append("| Frame time (frame_stats) | 0 | - | - | - | no data |")

    # Ordered incident index
    lines += ["", "## Incident Index", ""]
    if digest["incidents"]:
        lines += [
            "| # | Elapsed | UTC | Severity | Reason | Detail | Screenshot | Log Context | Metadata |",
            "|---|---|---|---|---|---|---|---|---|",
        ]
        for inc in digest["incidents"]:
            el_s = _fmt_hms(inc["elapsed_s"]) if inc["elapsed_s"] is not None else "-"
            shot_cell = ("`%s`" % inc["screenshot_rel_path"]) if inc["screenshot_rel_path"] else _esc_md(inc["screenshot_status"])
            ctx_cell = ("`%s`" % inc["log_context_rel_path"]) if inc["log_context_rel_path"] else "-"
            meta_cell = "`%s`" % inc["incident_json_rel_path"]
            reason_lbl = inc["reason"] + (": " + inc["subreason"] if inc["subreason"] else "")
            lines.append("| %d | %s | %s | %s | %s | %s | %s | %s | %s |" % (
                inc["seq"], el_s, _esc_md(inc["utc"]), inc["severity"],
                _esc_md(reason_lbl), _esc_md(inc["detail"][:120]),
                shot_cell, ctx_cell, meta_cell,
            ))
    else:
        lines.append("_No incident bundles recorded._")

    if digest["notes"]:
        lines += ["", "## Data Sources & Notes", ""]
        for note in digest["notes"]:
            lines.append("- %s" % note)

    return "\n".join(lines) + "\n"


def generate_digest(out_dir, th_path=None, warmup_min=None, log_override=None):
    """Build shadow-digest.json and shadow-digest.md inside out_dir. Returns digest dict."""
    out_dir = os.path.abspath(out_dir)
    th, notes = report.load_thresholds(th_path)
    if warmup_min is not None:
        th["warmup_min"] = warmup_min
    warmup_s = float(th["warmup_min"]) * 60.0

    # Read all available inputs transparently (Rule 4: note missing/unreadable sources).
    jsonl_events, malformed_jsonl, has_jsonl = _read_jsonl(os.path.join(out_dir, "shadow-events.jsonl"))
    if not has_jsonl:
        notes.append("shadow-events.jsonl absent")
    if malformed_jsonl:
        notes.append("shadow-events.jsonl had %d malformed line(s)" % malformed_jsonl)

    incidents, inc_notes = _load_incident_bundles(out_dir)
    notes.extend(inc_notes)

    rows, csv_problem = report.read_csv(os.path.join(out_dir, "soak.csv"))
    if csv_problem:
        notes.append(csv_problem)

    rep_data, has_rep, rep_err = _read_json_optional(os.path.join(out_dir, "report.json"))
    if rep_err:
        notes.append("report.json unreadable: %s" % rep_err)
    elif not has_rep:
        notes.append("report.json absent")

    exit_data, has_exit, exit_err = _read_json_optional(os.path.join(out_dir, "soak-exit.json"))
    if exit_err:
        notes.append("soak-exit.json unreadable: %s" % exit_err)

    files = _load_log_files(out_dir, log_override=log_override)
    if not files:
        notes.append("collected vp.log absent")

    # Determine run start local naive time (prefer session_start / soak-exit / soak.csv / first event).
    start_local = None
    launch_utc = ""
    end_utc = ""
    for ev in jsonl_events:
        if ev.get("type") == "session_start" and ev.get("utc"):
            launch_utc = ev["utc"]
            try:
                start_local = sw._parse_utc_to_local_naive(launch_utc)
            except ValueError:
                pass
            break
    if not launch_utc and exit_data and exit_data.get("launch_utc"):
        launch_utc = exit_data["launch_utc"]
        if start_local is None:
            try:
                start_local = sw._parse_utc_to_local_naive(launch_utc)
            except ValueError:
                pass
    if start_local is None:
        start_local = report._run_start(rows, [e for _p, evs in files for e in evs])
    for ev in reversed(jsonl_events):
        if ev.get("utc"):
            end_utc = ev["utc"]
            break
    if not end_utc and exit_data and exit_data.get("end_utc"):
        end_utc = exit_data["end_utc"]

    pre_ignored = report.assign_times(files, start_local)
    if pre_ignored:
        notes.append("%d pre-session event(s) in vp.log ignored" % pre_ignored)

    # Duration calculation (best available source, finite-guarded).
    dur_candidates = [0.0]
    if rows:
        v = sw._num(rows[-1].get("elapsed_s"))
        if v is not None:
            dur_candidates.append(v)
    for ev in jsonl_events:
        v = sw._num(ev.get("elapsed_s"))
        if v is not None:
            dur_candidates.append(v)
    for inc in incidents:
        v = sw._num(inc.get("elapsed_s"))
        if v is not None:
            dur_candidates.append(v)
    for _p, e in report._all_events(files):
        if e.ts is not None and e.ts > 0:
            dur_candidates.append(float(e.ts))
    duration_s = max(dur_candidates)

    build_id = report.build_id_of(files)
    if build_id == "unknown" and rep_data and rep_data.get("build_id"):
        build_id = rep_data["build_id"]

    raw_notes_before = len(notes)
    timeline, module_rows = _extract_timeline_and_modules(files, start_local, incidents, jsonl_events, notes)
    raw_scan_errors = len(notes) - raw_notes_before
    telemetry = _summarize_csv_and_frames(rows, files, th, warmup_s)

    # Event stream counters & historical severe-incident preservation (Rule 4 — pruning/capping/errors must not mask verdict).
    cap_prunes = sum(1 for ev in jsonl_events if ev.get("type") == "cap_prune")
    cap_notices = sum(1 for ev in jsonl_events if ev.get("type") == "cap_notice")
    bundle_errors = 0
    tail_io_errors = 0
    last_tail_error = ""
    scan_errors_seen = 0
    has_session_start = False
    session_ends = []
    ever_in_session = False
    ignored_pre_max = 0
    surviving_seqs = set(inc["seq"] for inc in incidents)
    pruned_or_capped_severe = 0
    for ev in jsonl_events:
        etype = ev.get("type")
        if etype == "session_start":
            has_session_start = True
        elif etype == "session_end":
            session_ends.append(ev)
        if ev.get("in_session") is True:
            ever_in_session = True
        ign = sw._num(ev.get("ignored_pre_session"))
        if ign is not None and int(ign) > ignored_pre_max:
            ignored_pre_max = int(ign)
        t_errs = sw._num(ev.get("tail_io_errors"))
        if t_errs is not None and int(t_errs) > tail_io_errors:
            tail_io_errors = int(t_errs)
        if ev.get("last_tail_error"):
            last_tail_error = str(ev["last_tail_error"])
        if etype == "session_start" and isinstance(ev.get("scan_errors"), list):
            scan_errors_seen += len(ev["scan_errors"])
        if etype == "incident":
            sev = ev.get("severity") or sw.SEVERITY_BY_REASON.get(ev.get("reason", ""), "")
            if sev in ("critical", "error") and ev.get("seq") not in surviving_seqs:
                pruned_or_capped_severe += 1
        elif etype == "cap_notice":
            sev = ev.get("skipped_severity") or sw.SEVERITY_BY_REASON.get(ev.get("skipped_reason", ""), "")
            if sev in ("critical", "error"):
                pruned_or_capped_severe += 1
        elif etype == "bundle_error":
            bundle_errors += 1
            sev = ev.get("severity") or sw.SEVERITY_BY_REASON.get(ev.get("reason", ""), "")
            if sev in ("critical", "error"):
                pruned_or_capped_severe += 1

    watcher_lifecycle_problem = False
    if has_session_start and not session_ends:
        watcher_lifecycle_problem = True
        notes.append("shadow_watch session_start has no matching session_end (watcher may have crashed or been killed)")
    for se in session_ends:
        sreason = str(se.get("reason", "") or "")
        if sreason.startswith("error"):
            watcher_lifecycle_problem = True
            notes.append("shadow_watch exited with error: %s" % sreason)
    if session_ends and (session_ends[-1].get("in_session") is False) and not ever_in_session and ignored_pre_max > 0:
        watcher_lifecycle_problem = True
        notes.append("shadow_watch never entered session (in_session=false; %d log line(s) ignored)" % ignored_pre_max)

    stderr_log_path = os.path.join(out_dir, "shadow-watch-stderr.log")
    stderr_log_bytes = 0
    if os.path.isfile(stderr_log_path):
        try:
            stderr_log_bytes = os.path.getsize(stderr_log_path)
        except OSError:
            stderr_log_bytes = 0
    if stderr_log_bytes > 0:
        watcher_lifecycle_problem = True
        notes.append("shadow-watch-stderr.log is non-empty (%d bytes)" % stderr_log_bytes)

    no_data_sources = not (has_jsonl or incidents or rows or has_rep or has_exit or files)
    if no_data_sources:
        notes.append("no soak or shadow data sources found in output directory")

    suppressed_total = 0
    for ev in reversed(jsonl_events):
        if "suppressed_total" in ev:
            sv = sw._num(ev.get("suppressed_total"))
            suppressed_total = int(sv) if sv is not None else 0
            break
    if suppressed_total == 0:
        suppressed_total = sum(inc["suppressed_since_last"] for inc in incidents)
    if cap_prunes:
        notes.append("%d older incident bundle(s) pruned to stay within disk/count cap" % cap_prunes)
    if cap_notices:
        notes.append("%d incident bundle(s) skipped due to disk/severity cap (cap_notice)" % cap_notices)
    if bundle_errors:
        notes.append("%d incident bundle write/commit error(s) recorded (bundle_error)" % bundle_errors)
    if pruned_or_capped_severe:
        notes.append("%d critical/error incident(s) were pruned, capped, or failed to bundle (verdict preserved as INCIDENTS_FOUND)"
                     % pruned_or_capped_severe)
    if tail_io_errors:
        notes.append("shadow_watch reported %d tail I/O error(s)%s"
                     % (tail_io_errors, (": " + last_tail_error) if last_tail_error else ""))

    counts = {"critical": 0, "error": 0, "warning": 0, "info": 0, "total": len(incidents)}
    for inc in incidents:
        sev = inc["severity"]
        if sev in counts:
            counts[sev] += 1
        else:
            counts["warning"] += 1

    crash = bool(isinstance(exit_data, dict) and exit_data.get("crash"))
    rep_overall = rep_data.get("overall") if isinstance(rep_data, dict) else "not_run"
    corrupt_or_io_problem = bool(
        tail_io_errors > 0
        or bundle_errors > 0
        or watcher_lifecycle_problem
        or no_data_sources
        or inc_notes
        or rep_err
        or exit_err
        or raw_scan_errors > 0
        or scan_errors_seen > 0
    )

    if (counts["critical"] > 0 or counts["error"] > 0 or pruned_or_capped_severe > 0
            or crash or rep_overall == report.FAIL):
        verdict = VERDICT_INCIDENTS
    elif counts["warning"] > 0 or cap_prunes > 0 or cap_notices > 0 or malformed_jsonl > 0 or corrupt_or_io_problem:
        verdict = VERDICT_WARNINGS
    else:
        verdict = VERDICT_CLEAN

    digest = {
        "schema": SCHEMA_DIGEST,
        "verdict": verdict,
        "out_dir": out_dir,
        "build_id": build_id,
        "launch_utc": launch_utc,
        "end_utc": end_utc,
        "duration_s": round(duration_s, 3),
        "duration_hms": _fmt_hms(duration_s),
        "report_overall": rep_overall,
        "crash": crash,
        "incident_counts": counts,
        "pruned_or_capped_severe": pruned_or_capped_severe,
        "bundle_errors": bundle_errors,
        "tail_io_errors": tail_io_errors,
        "last_tail_error": last_tail_error,
        "suppressed_total": suppressed_total,
        "cap_prunes": cap_prunes,
        "cap_notices": cap_notices,
        "signal_timeline": timeline,
        "module_engagement": module_rows,
        "telemetry": telemetry,
        "incidents": incidents,
        "notes": notes,
    }

    _atomic_write_text(os.path.join(out_dir, "shadow-digest.json"), json.dumps(digest, indent=2) + "\n")
    _atomic_write_text(os.path.join(out_dir, "shadow-digest.md"), render_markdown(digest))
    return digest


def main(argv=None):
    ap = argparse.ArgumentParser(description="VideoProcessor Live Capture AI Shadow Digest")
    ap.add_argument("--out", required=True, help="Soak / shadow output directory")
    ap.add_argument("--thresholds", help="Optional thresholds.json override")
    ap.add_argument("--warmup-min", type=float, default=None)
    ap.add_argument("--log", help="Optional explicit vp.log path override")
    a = ap.parse_args(argv)

    if a.warmup_min is not None and (not sw._is_finite_float(a.warmup_min) or a.warmup_min < 0):
        print("shadow_digest: REFUSED: --warmup-min must be a finite number >= 0", file=sys.stderr)
        return 2
    if sw._is_under(a.out, r"C:\Videoprocessor"):
        print("shadow_digest: REFUSED: --out (%s) must not be under C:\\Videoprocessor" % a.out, file=sys.stderr)
        return 2
    if not os.path.isdir(a.out):
        print("shadow_digest: --out is not a directory: %s" % a.out, file=sys.stderr)
        return 2
    th_path = a.thresholds
    if th_path is None and os.path.isfile(os.path.join(_HERE, "thresholds.json")):
        th_path = os.path.join(_HERE, "thresholds.json")
    try:
        digest = generate_digest(a.out, th_path=th_path, warmup_min=a.warmup_min, log_override=a.log)
    except (OSError, ValueError) as ex:
        print("shadow_digest: error: %s" % ex, file=sys.stderr)
        return 2

    print("shadow digest verdict: %s (%d incidents)" % (digest["verdict"], digest["incident_counts"]["total"]))
    return {VERDICT_CLEAN: 0, VERDICT_INCIDENTS: 1, VERDICT_WARNINGS: 3}.get(digest["verdict"], 3)


if __name__ == "__main__":
    sys.exit(main())
