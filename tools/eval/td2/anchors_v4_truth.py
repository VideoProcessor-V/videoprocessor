# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Structural truth for the anchor study (v4): the class of every displayed frame from the ENCODER'S OWN STRUCTURE, not from QP.
  I  intra / key frame            -> anchor
  P  P-slice, lowest pyramid level (all references in the past, refreshes the reference set) -> anchor
  R  ref-B: a B-type frame that is itself referenced (x265 B-SLICE, x264 B with nal_ref_idc != 0, AV1 refreshing frame with a
     future reference = deeper pyramid level). Own row, excluded from hits and false positives of the anchor rows.
  b  non-referenced B -> non-anchor
Sources:  x265 --csv (Type: I/P/B-SLICE/b-SLICE; with csv-log-level 2 the List 0 / List 1 columns decide whether a B is really
          referenced), x264 debug log (Slice, NAL ref idc, POC), AV1 trace_headers (frame_type, refresh_frame_flags,
          show_existing_frame, order_hint, ref_frame_idx -> a refreshing frame with a reference in the future is ref-B).
"""
import csv
import os
import re
import subprocess

import numpy as np

FFMPEG = os.environ.get("VP_FFMPEG_FULL", r"D:\tools\ffmpeg-full\bin\ffmpeg.exe")
FFPROBE = os.path.join(os.path.dirname(FFMPEG), "ffprobe.exe")


def _run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, errors="replace", **kw)


def av1_struct(mp4, n=None):
    """-> (classes str over displayed frames, base_q_idx/5 list). Parses ffmpeg trace_headers of the stream."""
    t = _run([FFMPEG, "-hide_banner", "-i", mp4, "-c", "copy", "-bsf:v", "trace_headers", "-f", "null", "-"])
    slots = [None] * 8
    out = []
    cur = {}
    ref_idx = {}
    pending = False
    nbits = 7
    for ln in t.stderr.splitlines():
        m = re.search(r"\]\s+\d+\s+([\w\[\]]+)\s+[01]*\s*=\s*(-?\d+)\s*$", ln)
        if not m:
            continue
        k, v = m.group(1), int(m.group(2))
        if k == "order_hint_bits_minus_1":
            nbits = v + 1
        elif k == "show_existing_frame":
            pending = bool(v)
            cur = {}
            ref_idx = {}
        elif k == "frame_to_show_map_idx" and pending:
            if slots[v] is not None:
                out.append(slots[v])
            pending = False
        elif k == "frame_type":
            cur["ft"] = v
        elif k == "show_frame":
            cur["show"] = v
        elif k == "order_hint":
            cur["oh"] = v
        elif k == "refresh_frame_flags":
            cur["refresh"] = v
        elif k.startswith("ref_frame_idx["):
            ref_idx[int(k[14:-1])] = v
        elif k == "base_q_idx":
            ft, show, oh = cur.get("ft", 1), cur.get("show", 1), cur.get("oh", 0)
            ref = cur.get("refresh", 255 if (ft == 0 and show) else 0)
            half = 1 << nbits
            fut = False
            for i in ref_idx.values():
                r = slots[i]
                if r is not None:
                    d = ((r[2] - oh + half // 2) % half) - half // 2
                    fut = fut or d > 0
            if ft == 0:
                cls = "I"
            elif ref != 0:
                cls = "R" if fut else "P"
            else:
                cls = "b"
            rec = (cls, v / 5.0, oh)
            for i in range(8):
                if ref & (1 << i):
                    slots[i] = rec
            if show:
                out.append(rec)
            cur = {}
            ref_idx = {}
    if n:
        out = out[:n]
    return "".join(r[0] for r in out), [r[1] for r in out]


def x264_struct(log, n=None):
    """x264 debug log -> (classes, qp). Display index = GOP base + POC/2 (POC restarts at each IDR)."""
    rows = []
    base = 0
    gop_max = -1
    for m in re.finditer(r"frame=\s*(\d+) QP=([\d.]+) NAL=(\d) Slice:(\w) Poc:(\d+)", log):
        poc = int(m.group(5)) // 2
        if poc == 0 and gop_max >= 0:
            base += gop_max + 1
            gop_max = -1
        gop_max = max(gop_max, poc)
        rows.append((base + poc, float(m.group(2)), int(m.group(3)), m.group(4)))
    rows.sort()
    if n:
        rows = rows[:n]
    cls = "".join("I" if r[3] == "I" else "P" if r[3] == "P" else ("R" if r[2] else "b") for r in rows)
    return cls, [r[1] for r in rows]


def x265_struct(csvp, n=None):
    """x265 --csv (csv-log-level 1 or 2) -> (classes, qp) in display order (closed GOPs: POC restarts at each I/IDR).
    With the List 0 / List 1 columns (level 2) a B-SLICE counts as ref-B only when some later frame lists its POC."""
    rows, hdr = [], None
    with open(csvp, encoding="utf8", errors="replace") as f:
        for row in csv.reader(f):
            row = [x.strip() for x in row]
            if not row:
                continue
            if hdr is None:
                if "POC" in row:
                    hdr = row
                continue
            if len(row) >= len(hdr):
                rows.append(dict(zip(hdr, row)))
    has_lists = bool(rows) and ("List 0" in rows[0] or "List0" in rows[0])
    by_disp = {}
    base = 0
    gop = []          # (display, row) of the current GOP, for the reference lists
    refd = set()
    for k, r in enumerate(rows):
        try:
            if k > 0 and r["Type"][:1] in ("I", "i") and r["Type"][:1] == "I":
                base = k
            d = base + int(r["POC"])
            by_disp[d] = r
            r["_base"] = base
            if has_lists:
                for key in ("List 0", "List0", "List 1", "List1"):
                    for tok in re.findall(r"-?\d+", r.get(key, "")):
                        refd.add((base, int(tok)))
        except (KeyError, ValueError):
            pass
    cls, qp = "", []
    total = len(by_disp) if n is None else n
    for t in range(total):
        r = by_disp.get(t)
        if r is None:
            cls += "?"
            qp.append(None)
            continue
        ty = r.get("Type", "?")
        if ty[:1] in ("I", "i"):          # I-SLICE (IDR) and i-SLICE (non-IDR scenecut intra)
            c = "I"
        elif ty.startswith("P"):
            c = "P"
        elif ty == "B-SLICE":
            c = "R" if (not has_lists or (r["_base"], int(r["POC"])) in refd) else "b"
        else:
            c = "b"
        cls += c
        try:
            qp.append(float(r.get("QP", "nan")))
        except ValueError:
            qp.append(None)
    return cls, qp


def corpus_struct(case, enc_dir):
    """class string (per ORIGINAL frame index) for a corpus case: x265/x264 from ref_types (I/P/B=ref-B/b), AV1 re-parsed from the
    stream; scaled / overlay rows inherit from the case they were built from (ref_types already carries the base's classes)."""
    rt = case["ref_types"]
    cls = "".join({"B": "R"}.get(ch, ch) for ch in rt)
    src = case.get("src_case") or case["id"]
    codec = case.get("codec", "x265")
    mp4 = os.path.join(enc_dir, src + ".mp4")
    if codec == "av1":
        if os.path.isfile(mp4):
            c2, _ = av1_struct(mp4, len(rt))
            if len(c2) == len(rt):
                return c2
            raise RuntimeError("AV1 structure length %d != %d for %s" % (len(c2), len(rt), case["id"]))
    return cls
