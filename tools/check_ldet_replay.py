#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Parse and gate L-DET multi-clip real-clip replay logs / vstest TRX reports.

Reads one or more vstest `.trx` XML files or plain stdout logs emitted by
`RendererCaptureHarnessTests::LDETRealClipReplaySuite` and/or
`RendererCaptureHarnessTests::ComputeOnceRealClipAcceptance`.

Strict gate (exits 1 on any violation):
  - Any TRX UnitTestResult with outcome != Passed (e.g. Failed)
  - Any clip with presented != yes
  - Any clip with duplicates != 0 (computed > 1 per (frame, variant))
  - Any clip with gpu-unattributed != 0
  - Any clip with gaps != 0, hidden-copies != 0, or gpu-hidden-copies != 0
  - Any clip with gpu-private-rules-matched != 0, or with either that field or not-instrumented missing (fail closed)
  - Any clip whose logged `Compute-once not-instrumented <Unn> <name>:` units (or a replay row's not-instrumented-units=
    list) differ from the units ComputeOnceReport.h NotInstrumented() declares, or whose summary count != units logged
    (the declared list is read from --root; an unreadable list exits 2)
  - Any clip with gpu-passes <= 0 or gpu-rules-matched <= 0
  - Any clip with missing expected units (missing != none)
  - Any raw Compute-once DUPLICATE / gpu UNATTRIBUTED / HIDDEN-COPY / gap line
  - Zero executed clips (fails by default; passes only with --allow-skip AND a
    named SKIP-NO-FOOTAGE, SKIP-NO-HARDWARE, or SKIP-NO-GPU marker)

Usage:
  python -I tools/check_ldet_replay.py path/to/results.trx [--markdown] [--json] [--allow-skip] [--expected-clips N]
"""

import argparse
import json
import os
import re
import sys
import xml.etree.ElementTree as ET


LDET_REPLAY_RE = re.compile(r"==\s*ldet-replay\s+(?P<fields>.+)$")
COMPUTE_ONCE_LEG_RE = re.compile(
    r"==\s*compute-once\s+(?:\[(?P<tag>[^\]]+)\]\s+)?real clip:\s+presented\s+(?P<presented>yes|NO),\s+\d+\s+report rows;\s+(?P<summary>.+)$"
)
COMPUTE_ONCE_MISSING_RE = re.compile(
    r"==\s*compute-once\s+(?:\[(?P<tag>[^\]]+)\]\s+)?(?:AFTER|BEFORE \(baseline\)):.*expected units missing:\s*(?P<missing>.+)$"
)
SUMMARY_FIELD_RE = re.compile(r"\b([a-z][a-z0-9-]*)\s+(-?\d+)\b")
RAW_VIOLATION_PATTERNS = (
    ("duplicate", re.compile(r"Compute-once\s+DUPLICATE\b")),
    ("gpu-unattributed", re.compile(r"Compute-once\s+gpu\s+UNATTRIBUTED\b")),
    ("hidden-copy", re.compile(r"Compute-once\s+HIDDEN-COPY\b")),
    ("gpu-hidden-copy", re.compile(r"Compute-once\s+gpu\s+HIDDEN-COPY\b")),
    ("gap", re.compile(r"Compute-once\s+gap\b")),
)
SKIP_MARKER_RE = re.compile(r"\b(SKIP-NO-FOOTAGE|SKIP-NO-HARDWARE|SKIP-NO-GPU)\b")
NOT_INSTRUMENTED_LINE_RE = re.compile(r"Compute-once\s+not-instrumented\s+(?P<unit>U\d+)\s+(?P<name>[A-Za-z0-9_]+):")
DECLARED_HEADER = "src/VP-V/modules/control/diagnostics/ComputeOnceReport.h"
DECLARED_ROW_RE = re.compile(r'\{\s*"(?P<unit>U\d+)"\s*,\s*"(?P<name>[A-Za-z0-9_]+)"\s*,')
DECLARED_FN_RE = re.compile(r"NotInstrumented\(\)\s*\{(?P<body>.*?)return\s+list\s*;", re.S)


def load_declared_units(root):
    """Read the declared uninstrumented units from ComputeOnceReport::NotInstrumented() under root: {unit: name}."""
    path = os.path.join(root, *DECLARED_HEADER.split("/"))
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        text = f.read()
    fn = DECLARED_FN_RE.search(text)
    if not fn:
        raise ValueError(f"NotInstrumented() not found in {path}")
    units = {m.group("unit"): m.group("name") for m in DECLARED_ROW_RE.finditer(fn.group("body"))}
    if not units:
        raise ValueError(f"NotInstrumented() in {path} declares no units")
    return units


def _parse_units_field(value):
    """`U14,U15` or `U14:trail_compose,U15:field_refine` -> {unit: name-or-None}; None when the field is absent."""
    if value is None:
        return None
    out = {}
    for item in [x for x in value.split(",") if x]:
        unit, _, name = item.partition(":")
        out[unit.strip()] = name.strip() or None
    return out


def _parse_kv_fields(text):
    fields = {}
    for token in text.strip().split():
        if "=" in token:
            key, val = token.split("=", 1)
            fields[key.strip()] = val.strip()
    return fields


def _to_int(value, default=-1):
    try:
        return int(value)
    except (TypeError, ValueError):
        return default


def _parse_summary_line(summary):
    out = {}
    for match in SUMMARY_FIELD_RE.finditer(summary):
        out[match.group(1)] = int(match.group(2))
    return out


def parse_text_lines(lines, source_name):
    """Parse stdout/log lines into clip rows, raw violations, and named skips."""
    clips = []
    raw_violations = []
    skip_markers = []
    window = {}  # units logged since the previous clip row: the log window of the next row

    for lineno, raw in enumerate(lines, start=1):
        line = raw.strip()
        if not line:
            continue

        skip_m = SKIP_MARKER_RE.search(line)
        if skip_m:
            skip_markers.append(
                {"marker": skip_m.group(1), "source": source_name, "line": lineno, "text": line}
            )

        ni = NOT_INSTRUMENTED_LINE_RE.search(line)
        if ni:
            window[ni.group("unit")] = ni.group("name")
        for kind, pat in RAW_VIOLATION_PATTERNS:
            if pat.search(line):
                raw_violations.append(
                    {"kind": kind, "source": source_name, "line": lineno, "text": line}
                )

        m = LDET_REPLAY_RE.search(line)
        if m:
            kv = _parse_kv_fields(m.group("fields"))
            logged, window = window, {}
            clips.append(
                {
                    "clip": kv.get("clip", f"unknown@{lineno}"),
                    "source": kv.get("source", ""),
                    "dims": kv.get("dims", ""),
                    "rate": kv.get("rate", ""),
                    "hdr": kv.get("hdr", ""),
                    "presented": kv.get("presented", "NO") == "yes",
                    "duplicates": _to_int(kv.get("duplicates"), -1),
                    "gpu_unattributed": _to_int(kv.get("gpu-unattributed"), -1),
                    "gpu_passes": _to_int(kv.get("gpu-passes"), -1),
                    "gaps": _to_int(kv.get("gaps"), -1),
                    "hidden_copies": _to_int(kv.get("hidden-copies"), -1),
                    "gpu_hidden_copies": _to_int(kv.get("gpu-hidden-copies"), -1),
                    "gpu_rules_matched": _to_int(kv.get("gpu-rules-matched"), -1),
                    "gpu_private_rules_matched": _to_int(kv.get("gpu-private-rules-matched"), -1),
                    "not_instrumented": _to_int(kv.get("not-instrumented"), -1),
                    "kind": "replay",
                    "ni_units": _parse_units_field(kv.get("not-instrumented-units")),
                    "ni_logged": logged,
                    "expected": kv.get("expected", "<missing-field>"),
                    "missing": kv.get("missing", "<missing-field>"),
                    "origin": source_name,
                }
            )
            continue

        cm = COMPUTE_ONCE_LEG_RE.search(line)
        if cm:
            tag = cm.group("tag") or "lane-on"
            presented = cm.group("presented") == "yes"
            summary = cm.group("summary")
            s = _parse_summary_line(summary) if "NO SUMMARY" not in summary else {}
            logged, window = window, {}
            clips.append(
                {
                    "clip": f"compute-once:{tag}",
                    "source": "tos_1920x800_24p",
                    "dims": "1920x1080",
                    "rate": "24000/1001",
                    "hdr": "sdr",
                    "presented": presented,
                    "duplicates": s.get("duplicates", -1),
                    "gpu_unattributed": s.get("gpu-unattributed", -1),
                    "gpu_passes": s.get("gpu-passes", -1),
                    "gaps": s.get("gaps", -1),
                    "hidden_copies": s.get("hidden-copies", -1),
                    "gpu_hidden_copies": s.get("gpu-hidden-copies", -1),
                    "gpu_rules_matched": s.get("gpu-rules-matched", -1),
                    "gpu_private_rules_matched": s.get("gpu-private-rules-matched", -1),
                    "not_instrumented": s.get("not-instrumented", -1),
                    "ni_units": None,
                    "ni_logged": logged,
                    "expected": "acceptance",
                    "missing": "<missing-field>",
                    "origin": source_name,
                }
            )
            continue

        mm = COMPUTE_ONCE_MISSING_RE.search(line)
        if mm:
            tag = mm.group("tag") or "lane-on"
            target = f"compute-once:{tag}"
            val = mm.group("missing").strip()
            for entry in reversed(clips):
                if entry["clip"] == target and entry["missing"] == "<missing-field>":
                    entry["missing"] = val if val else "<missing-field>"
                    break

    return clips, raw_violations, skip_markers


def parse_trx_file(path):
    """Extract stdout text and failed UnitTestResult outcomes from a vstest TRX file."""
    tree = ET.parse(path)
    root = tree.getroot()
    lines = []
    failed_tests = []
    result_count = 0

    for elem in root.iter():
        tag = elem.tag.split("}", 1)[-1]
        if tag == "UnitTestResult":
            result_count += 1
            name = elem.attrib.get("testName", "<unknown>")
            outcome = elem.attrib.get("outcome", "").strip()
            if outcome.lower() != "passed":
                err_msg = ""
                for child in elem.iter():
                    ctag = child.tag.split("}", 1)[-1]
                    if ctag == "Message" and child.text:
                        err_msg = child.text.strip()
                        break
                failed_tests.append(
                    {
                        "test": name,
                        "outcome": outcome if outcome else "<empty>",
                        "error": err_msg,
                        "origin": path,
                    }
                )
            for child in elem.iter():
                ctag = child.tag.split("}", 1)[-1]
                if ctag == "StdOut" and child.text:
                    lines.extend(child.text.splitlines())

    if result_count == 0:
        failed_tests.append(
            {
                "test": "<trx>",
                "outcome": "Empty",
                "error": "TRX contains 0 UnitTestResult elements",
                "origin": path,
            }
        )

    return lines, failed_tests


def parse_input_file(path):
    """Parse either a .trx XML report or a plain text log file."""
    if not os.path.isfile(path):
        raise FileNotFoundError(f"input file not found: {path}")
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        head = f.read(512)
    is_xml = path.lower().endswith(".trx") or head.lstrip().startswith("<")
    if is_xml:
        lines, failed_tests = parse_trx_file(path)
    else:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()
        failed_tests = []
    clips, raw_violations, skip_markers = parse_text_lines(lines, path)
    return clips, raw_violations, skip_markers, failed_tests


def _not_instrumented_failures(name, c, declared):
    out = []
    if c["not_instrumented"] < 0:
        out.append(f"clip {name}: not-instrumented field missing")
    # A replay row may carry the names itself; otherwise the units logged in its window are the evidence.
    seen = c.get("ni_units")
    source = "not-instrumented-units field"
    if c.get("kind") == "replay" and seen is None:
        out.append(f"clip {name}: not-instrumented-units field missing")
    if seen is None:
        seen, source = c.get("ni_logged", {}), "logged not-instrumented lines"
    for unit in sorted(seen):
        if unit not in declared:
            out.append(f"clip {name}: {unit} in the {source} is not declared by NotInstrumented()")
        elif seen[unit] and seen[unit] != declared[unit]:
            out.append(f"clip {name}: {unit} named {seen[unit]} in the {source}, declared {declared[unit]}")
    for unit in sorted(set(declared) - set(seen)):
        out.append(f"clip {name}: declared unit {unit} {declared[unit]} is absent from the {source}")
    if c["not_instrumented"] >= 0 and c["not_instrumented"] != len(seen):
        out.append(f"clip {name}: not-instrumented={c['not_instrumented']} but {len(seen)} unit(s) in the {source}")
    return out


def evaluate_results(clips, raw_violations, skip_markers, failed_tests, declared, allow_skip=False, expected_clips=0):
    """Evaluate all L-DET replay invariants and return list of failure messages."""
    failures = []

    for ft in failed_tests:
        detail = f": {ft['error']}" if ft["error"] else ""
        failures.append(f"TRX test {ft['test']} outcome={ft['outcome']}{detail}")

    for rv in raw_violations:
        failures.append(
            f"raw {rv['kind']} violation at {rv['source']}:{rv['line']}: {rv['text']}"
        )

    for c in clips:
        name = c["clip"]
        if not c["presented"]:
            failures.append(f"clip {name}: presented=NO")
        if c["duplicates"] != 0:
            failures.append(
                f"clip {name}: duplicates={c['duplicates']} (expected 0; computed <= 1 violated)"
            )
        if c["gpu_unattributed"] != 0:
            failures.append(
                f"clip {name}: gpu-unattributed={c['gpu_unattributed']} (expected 0)"
            )
        if c["gaps"] != 0:
            failures.append(f"clip {name}: gaps={c['gaps']} (expected 0)")
        if c["hidden_copies"] != 0:
            failures.append(f"clip {name}: hidden-copies={c['hidden_copies']} (expected 0)")
        if c["gpu_hidden_copies"] != 0:
            failures.append(
                f"clip {name}: gpu-hidden-copies={c['gpu_hidden_copies']} (expected 0)"
            )
        if c["gpu_passes"] <= 0:
            failures.append(f"clip {name}: gpu-passes={c['gpu_passes']} (expected > 0)")
        if c["gpu_rules_matched"] <= 0:
            failures.append(
                f"clip {name}: gpu-rules-matched={c['gpu_rules_matched']} (expected > 0)"
            )
        gpu_priv = c.get("gpu_private_rules_matched", -1)
        if gpu_priv < 0:
            failures.append(f"clip {name}: gpu-private-rules-matched field missing")
        elif gpu_priv != 0:
            failures.append(
                f"clip {name}: gpu-private-rules-matched={gpu_priv} (expected 0)"
            )
        failures.extend(_not_instrumented_failures(name, c, declared))
        expected_val = c.get("expected", "<missing-field>")
        if expected_val in ("", "none", "<missing-field>"):
            failures.append(f"clip {name}: expected units missing/empty ({expected_val})")
        if c["missing"] != "none":
            failures.append(f"clip {name}: missing expected units ({c['missing']})")

    # H-01 / TEST-H-04 fail-closed: ANY SKIP-NO-FOOTAGE / SKIP-NO-HARDWARE / SKIP-NO-GPU marker
    # (full OR partial) fails unless --allow-skip was explicitly requested.
    if skip_markers and not allow_skip:
        markers = sorted({s["marker"] for s in skip_markers})
        failures.append(
            f"{len(skip_markers)} named skip marker(s) observed ({', '.join(markers)}) "
            f"with {len(clips)} clip(s) executed; pass --allow-skip to permit skipped footage/hardware runs"
        )

    if not clips and not (allow_skip and skip_markers):
        if not skip_markers:
            failures.append("0 clip replay summaries found and no named SKIP marker present")

    if expected_clips > 0:
        if allow_skip and skip_markers and len(clips) == 0:
            pass  # Full-suite hardware/footage skip explicitly allowed via --allow-skip.
        else:
            accounted = len(clips) + (len(skip_markers) if allow_skip else 0)
            if accounted < expected_clips:
                failures.append(
                    f"executed {len(clips)} clip(s) (accounted {accounted}), expected at least {expected_clips}"
                )

    return failures


def render_markdown_table(clips, skip_markers, failures, declared):
    lines = [
        "| Clip | Dims | Rate | HDR | Presented | Duplicates | GPU Unattributed | GPU Passes | Hidden (CPU/GPU) | Gaps | Missing | Status |",
        "| --- | --- | --- | --- | --- | ---: | ---: | ---: | --- | ---: | --- | --- |",
    ]
    for c in clips:
        ok = (
            c["presented"]
            and c["duplicates"] == 0
            and c["gpu_unattributed"] == 0
            and c["gaps"] == 0
            and c["hidden_copies"] == 0
            and c["gpu_hidden_copies"] == 0
            and c["gpu_passes"] > 0
            and c["gpu_rules_matched"] > 0
            and c.get("gpu_private_rules_matched", -1) == 0
            and not _not_instrumented_failures(c["clip"], c, declared)
            and c.get("expected", "<missing-field>") not in ("", "none", "<missing-field>")
            and c["missing"] == "none"
        )
        lines.append(
            f"| `{c['clip']}` | {c['dims']} | {c['rate']} | {c['hdr']} "
            f"| {'yes' if c['presented'] else 'NO'} | {c['duplicates']} "
            f"| {c['gpu_unattributed']} | {c['gpu_passes']} "
            f"| {c['hidden_copies']}/{c['gpu_hidden_copies']} | {c['gaps']} "
            f"| {c['missing']} | {'PASS' if ok else 'FAIL'} |"
        )
    if skip_markers:
        markers = sorted({s["marker"] for s in skip_markers})
        lines.append("")
        lines.append(f"Named skip markers observed ({len(skip_markers)}): {', '.join(markers)}")
    if failures:
        lines.append("")
        lines.append("Failures:")
        for msg in failures:
            lines.append(f"- {msg}")
    return "\n".join(lines)


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Verify L-DET real-clip replay outputs (computed <= 1, gpu-unattributed == 0)."
    )
    parser.add_argument("inputs", nargs="+", help="vstest .trx XML or plain text log files")
    parser.add_argument("--root", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."),
                        help="source root holding the ComputeOnceReport.h that declares the uninstrumented units")
    parser.add_argument("--markdown", action="store_true", help="Print Markdown summary table")
    parser.add_argument("--json", action="store_true", dest="as_json", help="Print JSON summary")
    parser.add_argument(
        "--allow-skip",
        action="store_true",
        help="Allow 0 executed clips when a named SKIP-NO-FOOTAGE/SKIP-NO-HARDWARE/SKIP-NO-GPU marker is present",
    )
    parser.add_argument(
        "--expected-clips",
        type=int,
        default=0,
        help="Minimum number of executed clip rows required when not skipped (0 = >=1)",
    )
    args = parser.parse_args(argv)

    try:
        declared = load_declared_units(args.root)
    except (OSError, ValueError) as exc:
        print(f"FAIL: cannot read the declared uninstrumented units: {exc}", file=sys.stderr)
        return 2

    all_clips = []
    all_raw = []
    all_skips = []
    all_failed = []
    for path in args.inputs:
        try:
            clips, raw_v, skips, failed = parse_input_file(path)
        except Exception as exc:
            print(f"FAIL: could not parse {path}: {exc}", file=sys.stderr)
            return 1
        all_clips.extend(clips)
        all_raw.extend(raw_v)
        all_skips.extend(skips)
        all_failed.extend(failed)

    failures = evaluate_results(
        all_clips,
        all_raw,
        all_skips,
        all_failed,
        declared,
        allow_skip=args.allow_skip,
        expected_clips=args.expected_clips,
    )

    if args.as_json:
        payload = {
            "ok": len(failures) == 0,
            "clips": all_clips,
            "raw_violations": all_raw,
            "skip_markers": all_skips,
            "failed_tests": all_failed,
            "failures": failures,
        }
        print(json.dumps(payload, indent=2))
    elif args.markdown:
        print(render_markdown_table(all_clips, all_skips, failures, declared))
    else:
        status = "PASS" if not failures else "FAIL"
        print(
            f"L-DET replay {status}: {len(all_clips)} clip(s), "
            f"{len(all_raw)} raw violation(s), {len(all_skips)} skip marker(s)"
        )
        for c in all_clips:
            print(
                f"  {c['clip']}: presented={'yes' if c['presented'] else 'NO'} "
                f"duplicates={c['duplicates']} gpu-unattributed={c['gpu_unattributed']} "
                f"gpu-passes={c['gpu_passes']} gaps={c['gaps']} "
                f"hidden={c['hidden_copies']}/{c['gpu_hidden_copies']} missing={c['missing']}"
            )
        for msg in failures:
            print(f"  ERROR: {msg}")

    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
