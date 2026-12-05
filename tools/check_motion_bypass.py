# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Motion-bypass checker (INTEGRATOR-RULES rule 21: one motion source).

Usage: python -I tools/check_motion_bypass.py [--json] [--root PATH]

Greps the code under src/ and shaders/ OUTSIDE src/VP-V/modules/motion/ for a NEW private
motion estimation and exits 1 on any hit that is not on the allow-list below:

  nvof    NVOF session creation (NvOFAPICreateInstance, NvOFInit, new NvOpticalFlow::...,
          NvOpticalFlow::Engine / HintedEngine use, make_unique/make_shared of an engine; a static member read
          such as NvOpticalFlow::Engine::Grid is a constant, not a session, and is not a hit)
  sad     SAD / block-match search kernels (BestShift, BlockMatch*, SearchSad*, a sad() function
          or `sad* +=`, and `+= abs(<cur ... prev/ref/last/old>)` accumulation over a search window)
  phase   phase correlation (PhaseCorrelat*, FFT cross-power / cross-spectrum)

Comments are stripped before matching (// and /* */), so prose never hits. Tests, fixtures,
3rdparty and build output are skipped. Every allow-list entry names its file, the pattern
ids it covers, a hit ceiling, the row of doc 85 (D:\\codex\\vp-handover\\85-motion-bypass-scan.md)
and the reason. Entries are per FILE (line numbers drift); a ceiling stops a second private
search growing inside an allowed file. An entry that no longer hits is reported as stale (it can
be deleted) but does not fail. Adding an entry needs the coordinator's approval (rule 21).
"""
import argparse
import json
import os
import re
import sys

SCAN_ROOTS = ["src", "shaders"]
SKIP_DIRS = {"tests", "VideoProcessor-Test", "3rdparty", "x64", "fixtures", ".git", "Debug", "Release"}
EXTS = (".h", ".hpp", ".cpp", ".cc", ".cxx", ".inl", ".glsl", ".hlsl", ".comp", ".frag", ".fx")
# SAD / phase remain exempt inside src/VP-V/modules/motion/ (matcher / fallback owner folder);
# S10J B-1 (doc 91:21 / doc 91 G): NVOF session construction is NO LONGER blanket-exempt here
# and is gated by the explicit per-file ceiling MOTION_NVOF_ALLOW below.
EXEMPT_PREFIXES = ("src/VP-V/modules/motion/",)

_F = re.IGNORECASE
PATTERNS = [
    ("nvof", re.compile(r"NvOFAPICreateInstance|\bNvOFInit\b|new\s+NvOpticalFlow::|"
                        r"NvOpticalFlow::(Hinted)?Engine\b(?!\s*::)|\bHintedEngine\b|"
                        r"make_(unique|shared)\s*<\s*(NvOpticalFlow::)?(Hinted)?Engine\b")),
    ("sad", re.compile(r"\b(BestShift|BlockMatch\w*|SearchSad\w*|BlockSad\w*)\b|"
                       r"\bsad\w*\s*(\(|\+=)|\b(float|int|uint|double)\s+sad\w*\b|\bSumAbsDiff\w*|"
                       r"\+=\s*(std::)?f?abs\s*\((?=.*cur)(?=.*(prev|ref|last|old))", _F)),
    ("phase", re.compile(r"PhaseCorrelat\w*|cross[ _-]?power\w*|cross[ _-]?spectrum\w*", _F)),
]

# S10J B-1: NVOF session construction pattern enforced INSIDE src/VP-V/modules/motion/.
NVOF_SESSION_PATTERN = (
    "nvof_session",
    re.compile(
        r"NvOFAPICreateInstance|\bNvOFInit\b|"
        r"new\s+(NvOpticalFlow::)?(Hinted)?Engine\b|"
        r"make_(unique|shared)\s*<\s*(NvOpticalFlow::)?(Hinted)?Engine\b|"
        r"\bNvOpticalFlow::(Hinted)?Engine\s+\w+\s*[;({]"
    ),
)

# file -> entry. patterns: pattern ids the file may hit; max_hits: ceiling over those patterns.
ALLOW = [
    {"file": "src/VP-V/core/lib/ContentClassifier.h", "patterns": ["sad"], "max_hits": 4, "row": 1,
     "reason": "BestShift / Measure: CPU global pan for the content classifier (luma projections, MAD +-12.5%); the engine "
               "global overrides it later (VectorEngine ServeStatistics -> MotionIntent). Planned: skip when a P2 pair is ahead, "
               "no-pair path stays as a visible fallback (next reset)."},
    {"file": "src/VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.cpp", "patterns": ["sad"], "max_hits": 1, "row": 2,
     "reason": "U7 v5 coarse 24x24 grid affine fade residual EvalIntShiftEFade across +-2 cells on P4 source stats before "
               "motion estimation runs; evaluates affine-fitted fade error eFade, not pixel/block motion estimation."},
]

# S10J B-1: explicit per-file NVOF session construction ceiling inside src/VP-V/modules/motion/ (rule 21 / doc 91 G).
MOTION_NVOF_ALLOW = [
    {"file": "src/VP-V/modules/motion/estimation/MotionAheadProducer.cpp", "patterns": ["nvof_session"], "max_hits": 1, "row": "S10J-B1-1",
     "reason": "the sole production NVOF session OWNER (shared session + its camera sub-session, owner decision P-NVOF-SPLIT "
               "2026-12-05; one construction site via the producer factory; runtime guard NvOpticalFlow::Sessions bounds one Engine "
               "+ one Camera per GPU)"},
    {"file": "src/VP-V/modules/motion/estimation/longpair/LongPairService.cpp", "patterns": ["nvof_session"], "max_hits": 1, "row": "S10J-B1-2",
     "reason": "Unwired long-pair service HintedEngine construction; tracked against doc 91 G (one NVOF session) pending TD consolidation."},
    {"file": "src/VP-V/modules/motion/estimation/NvOpticalFlow.cpp", "patterns": ["nvof_session"], "max_hits": 1, "row": "S10J-B1-3",
     "reason": "NvOpticalFlow::Engine runtime DLL loader (NvOFAPICreateInstanceD3D11) implementing the one production NVOF wrapper."},
    {"file": "src/VP-V/modules/motion/estimation/longpair/NvOpticalFlowHinted.cpp", "patterns": ["nvof_session"], "max_hits": 1, "row": "S10J-B1-4",
     "reason": "NvOpticalFlow::HintedEngine runtime DLL loader (NvOFAPICreateInstanceD3D11); unwired, tracked against doc 91 G."},
]


def _strip_comments(text, glsl_like):
    """Remove // and /* */ comments, keeping line structure. Strings are not special-cased (none matter here)."""
    out = []
    i, n = 0, len(text)
    block = False
    while i < n:
        c = text[i]
        two = text[i:i + 2]
        if block:
            if two == "*/":
                block = False
                i += 2
            else:
                if c == "\n":
                    out.append("\n")
                i += 1
            continue
        if two == "/*":
            block = True
            i += 2
            continue
        if two == "//":
            while i < n and text[i] != "\n":
                i += 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def iter_files(root, include_motion=False):
    for scan in SCAN_ROOTS:
        base = os.path.join(root, scan)
        for dp, dn, fn in os.walk(base):
            dn[:] = [d for d in dn if d not in SKIP_DIRS]
            for f in fn:
                if not f.lower().endswith(EXTS):
                    continue
                full = os.path.join(dp, f)
                rel = os.path.relpath(full, root).replace(os.sep, "/")
                if not include_motion and rel.startswith(EXEMPT_PREFIXES):
                    continue
                yield rel, full


def scan(root):
    hits = []
    for rel, full in iter_files(root, include_motion=True):
        try:
            with open(full, encoding="utf-8", errors="replace") as fh:
                text = fh.read()
        except OSError:
            continue
        in_motion = rel.startswith(EXEMPT_PREFIXES)
        active_patterns = [NVOF_SESSION_PATTERN] if in_motion else PATTERNS
        for lineno, line in enumerate(_strip_comments(text, True).splitlines(), 1):
            for pid, rx in active_patterns:
                if rx.search(line):
                    hits.append({"file": rel, "line": lineno, "pattern": pid, "text": line.strip()[:140]})
    return hits


def evaluate(hits):
    all_allow = ALLOW + MOTION_NVOF_ALLOW
    by_file = {e["file"]: e for e in all_allow}
    used = {e["file"]: 0 for e in all_allow}
    new = []
    for h in hits:
        e = by_file.get(h["file"])
        if e and h["pattern"] in e["patterns"]:
            used[e["file"]] += 1
            if used[e["file"]] <= e["max_hits"]:
                continue
            h = dict(h, over_ceiling=True)
        new.append(h)
    stale = [f for f, n in used.items() if n == 0]
    return new, used, stale


def main(argv=None):
    ap = argparse.ArgumentParser(description="Fail on a new private motion estimation (outside motion/) or extra NVOF session (inside motion/).")
    ap.add_argument("--root", default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args(argv)
    hits = scan(args.root)
    new, used, stale = evaluate(hits)
    total_allow = len(ALLOW) + len(MOTION_NVOF_ALLOW)
    if args.json:
        print(json.dumps({"hits": len(hits), "allow_list_entries": total_allow, "allowed": sum(used.values()) - sum(1 for h in new if h.get("over_ceiling")),
                          "new": new, "stale_entries": stale}, indent=2))
    else:
        print("motion bypass: %d hit(s), %d allow-list entries, %d new" % (len(hits), total_allow, len(new)))
        for f in stale:
            print("  stale allow-list entry (no hit any more, may be deleted): " + f)
        for h in new:
            print("  NEW %s %s:%d %s%s" % (h["pattern"], h["file"], h["line"], h["text"],
                                           "  (over the allowed ceiling)" if h.get("over_ceiling") else ""))
        if new:
            print("FAIL: private motion estimation or extra NVOF session detected (rule 21 / S10J B-1): consume the shared views "
                  "(P2/P3, FrameAnalysisStore motion record), or ask the coordinator for an allow-list entry with a reason.")
    return 1 if new else 0


if __name__ == "__main__":
    sys.exit(main())
