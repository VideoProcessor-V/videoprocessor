#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""P0 Gate: Pinned host-to-VP-V call, structural hook & seam bridge inventory.

Prevents R1-style regraft losses when moving onto newer upstream Bill trees.
Pure stdlib, zero git CLI calls. Fails non-zero whenever any pinned call site,
structural hook (friend declarations, non-final LibplaceboVideoRenderer, payload
extension, atomic m_refCount, historyColorOverride), #include <VP-V/...>, or
BuildHostBridge / LvrStaticHooks field assignment disappears or drops below its
pinned count.

Usage:
  python -I -B check_host_call_inventory.py --generate [--root PATH] [--manifest FILE]
  python -I -B check_host_call_inventory.py --check    [--root PATH] [--manifest FILE] [--json]
  python -I -B check_host_call_inventory.py --selftest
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
DEFAULT_MANIFEST = os.path.join(HERE, "host-call-inventory-3891ced8c.json")

# Includes Bill's 4 host dirs plus VP-V's DirectShow renderer filter (Claude Q2a).
HOST_DIRS = (
    "src/VideoProcessor-Lib",
    "src/VideoProcessor-GUI",
    "src/VideoProcessor-Config",
    "src/VideoProcessor-VPRenderer",
    "src/VideoProcessor-VPRendererFilter",
)
THUNK_REL = "src/VP-V/host/LvrHostThunk.inl"
TARGETS_REL = "Directory.Build.targets"
SRC_EXTS = (".h", ".hpp", ".cpp", ".inl", ".c")
HOOK_TAG = "VPV-HOOK"

# Matches host-to-VP-V calls & types (incl. Vpv::TemporalHistoryColor::CacheEntry).
HOST_CALL_RE = re.compile(
    r"\b("
    r"VpvHostAccess::[A-Za-z_]\w*"
    r"|VpvGuiHost::[A-Za-z_]\w*"
    r"|VpvConfigEditorAccess::[A-Za-z_]\w*"
    r"|Vpv::(?:[A-Za-z_]\w*::)*[A-Za-z_]\w*"
    r"|VpvCalls::[A-Za-z_]\w*"
    r"|VpvConfig::[A-Za-z_]\w*"
    r"|VpvGui::[A-Za-z_]\w*"
    r"|CrashState::ScopedSession"
    r"|vpColor\.(?:Matches|Record)"
    r")\b"
)

# Symbols that also exist as Bill's own non-hook methods/calls; count ONLY on VPV-HOOK lines.
HOOK_ONLY_CALL_RE = re.compile(r"\b(SetPostStallResetTelemetrySuppressedUntil)\b")

# Structural hooks in host headers/sources whose deletion silently breaks VP-V seams.
# Mapped as name -> (exact repo-relative path, compiled regex).
STRUCTURAL_HOOK_PATTERNS = {
    "friend_VpvHostAccess_h": ("src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.h", re.compile(r"\bfriend\s+struct\s+VpvHostAccess\s*;")),
    "friend_VpvHostAccess_cpp": ("src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp", re.compile(r"\bfriend\s+struct\s+VpvHostAccess\s*;")),
    "friend_VpvGuiHost": ("src/VideoProcessor-GUI/VideoProcessorDlg.h", re.compile(r"\bfriend\s+struct\s+VpvGuiHost\s*;")),
    "friend_VpvConfigEditorAccess": ("src/VideoProcessor-Config/ConfigEditorWindow.h", re.compile(r"\bfriend\s+struct\s+VpvConfigEditorAccess\s*;")),
    # Matches non-final class declaration; fails if `final` is placed before `:` or after base class.
    "lvr_not_final": ("src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.h", re.compile(r"\bclass\s+LibplaceboVideoRenderer\s*:\s*public\s+IVideoRenderer\s*(?=\{)")),
    "lvr_payload_extension": ("src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.h", re.compile(r"\bstd::shared_ptr\s*<\s*void\s*>\s+extension\s*;")),
    "videostate_m_refCount": ("src/VideoProcessor-Lib/VideoState.h", re.compile(r"\bstd::atomic\s*<\s*ULONG\s*>\s+m_refCount\b")),
    "temporal_historyColorOverride": ("src/VideoProcessor-Lib/vprenderer/TemporalRenderer.h", re.compile(r"\bconst\s+pl_color_space\s*\*\s*historyColorOverride\b")),
}

INCLUDE_RE = re.compile(r'#\s*include\s*[<"](VP-V/[^>"]+)[>"]')
BRIDGE_ASSIGN_RE = re.compile(r"\bb\.([A-Za-z_]\w*(?:\.[A-Za-z_]\w*)*)\s*=")
HOOK_ASSIGN_RE = re.compile(r"\bhooks\.([A-Za-z_]\w*)\s*=")
TARGETS_IMPORT_RE = re.compile(r'Project="[^"]*?(src[\\/]VP-V[\\/][^"]+)"')

COMMENT_BLOCK_RE = re.compile(r"/\*.*?\*/", re.S)
COMMENT_LINE_RE = re.compile(r"//[^\n]*")
XML_COMMENT_RE = re.compile(r"<!--.*?-->", re.S)


def strip_cpp_comments(text):
    # Preserve newlines so line indices stay aligned with raw lines.
    def _blank(m):
        return re.sub(r"[^\n]", " ", m.group(0))

    text = COMMENT_BLOCK_RE.sub(_blank, text)
    return COMMENT_LINE_RE.sub(_blank, text)


def scan_repo(root):
    calls = {}
    includes = {}
    structural_hooks = {}
    bridge_writes = collections.Counter()
    static_hooks = collections.Counter()
    build_imports = {}

    for hdir in HOST_DIRS:
        abs_dir = os.path.join(root, *hdir.split("/"))
        if not os.path.isdir(abs_dir):
            continue
        for dp, dn, fn in os.walk(abs_dir):
            dn.sort()
            for fname in sorted(fn):
                if not fname.endswith(SRC_EXTS):
                    continue
                full = os.path.join(dp, fname)
                rel = os.path.relpath(full, root).replace(os.sep, "/")
                with open(full, "r", encoding="utf-8", errors="replace") as fh:
                    raw = fh.read()
                stripped = strip_cpp_comments(raw)
                raw_lines = raw.splitlines()
                stripped_lines = stripped.splitlines()

                f_calls = collections.Counter(m.group(1) for m in HOST_CALL_RE.finditer(stripped))
                for raw_line, code_line in zip(raw_lines, stripped_lines):
                    if HOOK_TAG in raw_line:
                        for m in HOOK_ONLY_CALL_RE.finditer(code_line):
                            f_calls[m.group(1)] += 1
                if f_calls:
                    calls[rel] = dict(sorted(f_calls.items()))

                f_incs = collections.Counter(m.group(1) for m in INCLUDE_RE.finditer(stripped))
                if f_incs:
                    includes[rel] = dict(sorted(f_incs.items()))

                f_struct = {}
                for name, (target_rel, rx) in STRUCTURAL_HOOK_PATTERNS.items():
                    if rel != target_rel:
                        continue
                    cnt = len(rx.findall(stripped))
                    if cnt:
                        f_struct[name] = cnt
                if f_struct:
                    structural_hooks[rel] = dict(sorted(f_struct.items()))

    thunk_path = os.path.join(root, *THUNK_REL.split("/"))
    if os.path.isfile(thunk_path):
        with open(thunk_path, "r", encoding="utf-8", errors="replace") as fh:
            stripped = strip_cpp_comments(fh.read())
        bridge_writes.update(m.group(1) for m in BRIDGE_ASSIGN_RE.finditer(stripped))
        static_hooks.update(m.group(1) for m in HOOK_ASSIGN_RE.finditer(stripped))

    targets_path = os.path.join(root, *TARGETS_REL.split("/"))
    if os.path.isfile(targets_path):
        with open(targets_path, "r", encoding="utf-8", errors="replace") as fh:
            raw = XML_COMMENT_RE.sub("", fh.read())
        imps = collections.Counter(
            m.group(1).replace("\\", "/") for m in TARGETS_IMPORT_RE.finditer(raw)
        )
        if imps:
            build_imports[TARGETS_REL] = dict(sorted(imps.items()))

    return {
        "schema": 2,
        "base_commit": "3891ced8c",
        "calls": dict(sorted(calls.items())),
        "includes": dict(sorted(includes.items())),
        "structural_hooks": dict(sorted(structural_hooks.items())),
        "bridge_writes": dict(sorted(bridge_writes.items())),
        "static_hooks": dict(sorted(static_hooks.items())),
        "build_imports": dict(sorted(build_imports.items())),
    }


def _diff_nested_map(kind, pinned, actual):
    missing, dropped, added = [], [], []
    for fpath, syms in sorted(pinned.items()):
        act_syms = actual.get(fpath, {})
        for sym, pin_n in sorted(syms.items()):
            act_n = act_syms.get(sym, 0)
            if act_n == 0:
                missing.append(f"MISSING {kind}: {fpath} -> {sym} (pinned {pin_n}, found 0)")
            elif act_n < pin_n:
                dropped.append(f"DROPPED {kind}: {fpath} -> {sym} (pinned {pin_n}, found {act_n})")
    for fpath, syms in sorted(actual.items()):
        pin_syms = pinned.get(fpath, {})
        for sym, act_n in sorted(syms.items()):
            if sym not in pin_syms:
                added.append(f"ADDED {kind}: {fpath} -> {sym} (count {act_n})")
    return missing, dropped, added


def _diff_flat_map(kind, pinned, actual):
    missing, dropped, added = [], [], []
    for key, pin_n in sorted(pinned.items()):
        act_n = actual.get(key, 0)
        if act_n == 0:
            missing.append(f"MISSING {kind}: {key} (pinned {pin_n}, found 0)")
        elif act_n < pin_n:
            dropped.append(f"DROPPED {kind}: {key} (pinned {pin_n}, found {act_n})")
    for key, act_n in sorted(actual.items()):
        if key not in pinned:
            added.append(f"ADDED {kind}: {key} (count {act_n})")
    return missing, dropped, added


def compare(pinned, actual):
    missing, dropped, added = [], [], []
    for kind in ("calls", "includes", "structural_hooks", "build_imports"):
        m, d, a = _diff_nested_map(kind, pinned.get(kind, {}), actual.get(kind, {}))
        missing.extend(m)
        dropped.extend(d)
        added.extend(a)
    for kind in ("bridge_writes", "static_hooks"):
        m, d, a = _diff_flat_map(kind, pinned.get(kind, {}), actual.get(kind, {}))
        missing.extend(m)
        dropped.extend(d)
        added.extend(a)
    return {"ok": not (missing or dropped), "missing": missing, "dropped": dropped, "added": added}


def _write_file(root, rel, text):
    full = os.path.join(root, *rel.split("/"))
    os.makedirs(os.path.dirname(full), exist_ok=True)
    with open(full, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)


def run_selftest():
    """Rule 3 red-green self-test covering calls, counts, comments, non-hook isolation, structural hooks, bridge."""
    tmp = tempfile.mkdtemp(prefix="vpv_host_inv_test_")
    try:
        lvr_h = (
            "class LibplaceboVideoRenderer : public IVideoRenderer // VPV-HOOK\n"
            "{\n"
            "  friend struct VpvHostAccess; // VPV-HOOK\n"
            "  std::shared_ptr<void> extension; // VPV-HOOK\n"
            "};\n"
        )
        lvr_src = (
            '#include <VP-V/host/VpvLvrSeam.h>\n'
            'void BillOwn() { SetPostStallResetTelemetrySuppressedUntil(1); }\n'
            'void Render() {\n'
            '  VpvHostAccess::OnEntrance(*this);\n'
            '  int p1 = VpvHostAccess::PlanPresentInterval(*this);\n'
            '  int p2 = VpvHostAccess::PlanPresentInterval(*this);\n'
            '  m_r->SetPostStallResetTelemetrySuppressedUntil(2); // VPV-HOOK\n'
            '}\n'
        )
        gui_h = "class Dlg { friend struct VpvGuiHost; };\n"
        cfg_h = "class Cfg { friend struct VpvConfigEditorAccess; };\n"
        vs_h = "class VS { std::atomic<ULONG> m_refCount{ 0 }; };\n"
        tr_h = (
            "struct P { Vpv::TemporalHistoryColor::CacheEntry vpColor{}; };\n"
            "struct T { const pl_color_space* historyColorOverride = nullptr; };\n"
        )
        filt_src = "void F() { Vpv::PluginGuard::Check(m, r); }\n"
        thunk_src = (
            'void Build() {\n'
            '  b.appliedPresentationDepth = &h.appliedPresentationDepth;\n'
            '  hooks.buildHostBridge = &Build;\n'
            '}\n'
        )
        targets_src = '<Project><Import Project="src\\VP-V\\build\\Vpv.Directory.Build.targets" /></Project>\n'

        files = {
            "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.h": lvr_h,
            "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp": lvr_src,
            "src/VideoProcessor-GUI/VideoProcessorDlg.h": gui_h,
            "src/VideoProcessor-Config/ConfigEditorWindow.h": cfg_h,
            "src/VideoProcessor-Lib/VideoState.h": vs_h,
            "src/VideoProcessor-Lib/vprenderer/TemporalRenderer.h": tr_h,
            "src/VideoProcessor-VPRendererFilter/Filter.cpp": filt_src,
            THUNK_REL: thunk_src,
            TARGETS_REL: targets_src,
        }
        for rel, body in files.items():
            _write_file(tmp, rel, body)

        pinned = scan_repo(tmp)
        lvr_rel = "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp"
        assert pinned["calls"][lvr_rel]["SetPostStallResetTelemetrySuppressedUntil"] == 1, pinned["calls"][lvr_rel]
        assert pinned["calls"]["src/VideoProcessor-Lib/vprenderer/TemporalRenderer.h"]["Vpv::TemporalHistoryColor::CacheEntry"] == 1
        assert pinned["calls"]["src/VideoProcessor-VPRendererFilter/Filter.cpp"]["Vpv::PluginGuard::Check"] == 1

        # 1. Baseline GREEN
        assert compare(pinned, scan_repo(tmp))["ok"]

        # 2. Removing Bill's non-hook SetPostStallResetTelemetrySuppressedUntil stays GREEN (not miscounted)
        _write_file(tmp, lvr_rel, lvr_src.replace("void BillOwn() { SetPostStallResetTelemetrySuppressedUntil(1); }\n", ""))
        assert compare(pinned, scan_repo(tmp))["ok"]
        _write_file(tmp, lvr_rel, lvr_src)

        # 3. Deleted VPV-HOOK call -> RED
        _write_file(tmp, lvr_rel, lvr_src.replace("  VpvHostAccess::OnEntrance(*this);\n", ""))
        res = compare(pinned, scan_repo(tmp))
        assert not res["ok"] and any("OnEntrance" in m for m in res["missing"]), res

        # 4. Commented-out host call -> RED
        _write_file(tmp, lvr_rel, lvr_src.replace("  VpvHostAccess::OnEntrance", "  // VpvHostAccess::OnEntrance"))
        res = compare(pinned, scan_repo(tmp))
        assert not res["ok"] and any("OnEntrance" in m for m in res["missing"]), res

        # 5. Dropped repeated count (2 -> 1) -> RED
        _write_file(tmp, lvr_rel, lvr_src.replace("  int p2 = VpvHostAccess::PlanPresentInterval(*this);\n", ""))
        res = compare(pinned, scan_repo(tmp))
        assert not res["ok"] and any("PlanPresentInterval" in d for d in res["dropped"]), res
        _write_file(tmp, lvr_rel, lvr_src)

        # 6. Deleting each structural hook fails RED (including re-adding `final` in either position)
        struct_mutations = [
            ("src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.h",
             "LibplaceboVideoRenderer : public IVideoRenderer", "LibplaceboVideoRenderer final : public IVideoRenderer", "lvr_not_final"),
            ("src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.h",
             "LibplaceboVideoRenderer : public IVideoRenderer", "LibplaceboVideoRenderer : public IVideoRenderer final", "lvr_not_final"),
            ("src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.h",
             "friend struct VpvHostAccess;", "", "friend_VpvHostAccess_h"),
            ("src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.h",
             "std::shared_ptr<void> extension;", "", "lvr_payload_extension"),
            ("src/VideoProcessor-GUI/VideoProcessorDlg.h",
             "friend struct VpvGuiHost;", "", "friend_VpvGuiHost"),
            ("src/VideoProcessor-Config/ConfigEditorWindow.h",
             "friend struct VpvConfigEditorAccess;", "", "friend_VpvConfigEditorAccess"),
            ("src/VideoProcessor-Lib/VideoState.h",
             "std::atomic<ULONG> m_refCount{ 0 };", "ULONG m_refCount = 0;", "videostate_m_refCount"),
            ("src/VideoProcessor-Lib/vprenderer/TemporalRenderer.h",
             "const pl_color_space* historyColorOverride = nullptr;", "", "temporal_historyColorOverride"),
        ]
        for rel, old, new, expected in struct_mutations:
            _write_file(tmp, rel, files[rel].replace(old, new))
            res = compare(pinned, scan_repo(tmp))
            assert not res["ok"] and any(expected in m for m in res["missing"]), (expected, res)
            _write_file(tmp, rel, files[rel])

        # 7. Deleted VPRendererFilter call -> RED
        _write_file(tmp, "src/VideoProcessor-VPRendererFilter/Filter.cpp", "void F() {}\n")
        res = compare(pinned, scan_repo(tmp))
        assert not res["ok"] and any("PluginGuard::Check" in m for m in res["missing"]), res
        _write_file(tmp, "src/VideoProcessor-VPRendererFilter/Filter.cpp", filt_src)

        # 8. Dropped HostBridge field write -> RED, then restored -> GREEN
        _write_file(tmp, THUNK_REL, thunk_src.replace("  b.appliedPresentationDepth = &h.appliedPresentationDepth;\n", ""))
        res = compare(pinned, scan_repo(tmp))
        assert not res["ok"] and any("appliedPresentationDepth" in m for m in res["missing"]), res
        _write_file(tmp, THUNK_REL, thunk_src)
        assert compare(pinned, scan_repo(tmp))["ok"]

        print("SELFTEST OK: 8/8 suites passed (baseline, non-hook isolation, delete/comment/drop, 8 structural-hook mutations, VPRendererFilter, bridge write, restore)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main(argv=None):
    ap = argparse.ArgumentParser(description="Pinned host-to-VP-V call, structural hook & bridge written-value gate.")
    mode = ap.add_mutually_exclusive_group(required=False)
    mode.add_argument("--generate", action="store_true", help="Write pinned manifest from --root.")
    mode.add_argument("--check", action="store_true", help="Verify --root against pinned --manifest (default).")
    mode.add_argument("--selftest", action="store_true", help="Run built-in red-green self-test.")
    ap.add_argument("--root", default=DEFAULT_ROOT, help="Repository root path.")
    ap.add_argument("--manifest", default=DEFAULT_MANIFEST, help="Pinned JSON manifest path.")
    ap.add_argument("--json", action="store_true", help="Emit JSON output on --check.")
    args = ap.parse_args(argv)

    if args.selftest:
        return run_selftest()

    root = os.path.abspath(args.root)
    actual = scan_repo(root)

    if args.generate:
        os.makedirs(os.path.dirname(os.path.abspath(args.manifest)), exist_ok=True)
        with open(args.manifest, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(actual, fh, indent=2, sort_keys=True)
            fh.write("\n")
        total_calls = sum(sum(v.values()) for v in actual["calls"].values())
        total_struct = sum(sum(v.values()) for v in actual["structural_hooks"].values())
        print(f"GENERATED {args.manifest}: {len(actual['calls'])} files, {total_calls} host call sites, "
              f"{total_struct} structural hooks, {len(actual['bridge_writes'])} bridge writes, "
              f"{len(actual['static_hooks'])} static hooks")
        return 0

    if not os.path.isfile(args.manifest):
        print(f"ERROR: manifest not found: {args.manifest}", file=sys.stderr)
        return 2

    with open(args.manifest, "r", encoding="utf-8") as fh:
        pinned = json.load(fh)

    res = compare(pinned, actual)
    if args.json:
        print(json.dumps(res, indent=2))
    else:
        for line in res["missing"] + res["dropped"]:
            print("  FAIL: " + line)
        for line in res["added"]:
            print("  INFO: " + line)
        status = "OK" if res["ok"] else "FAIL"
        print(f"host call inventory: {len(res['missing'])} missing, {len(res['dropped'])} dropped, "
              f"{len(res['added'])} added; {status}")
    return 0 if res["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
