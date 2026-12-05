#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Mechanical C++ Statement-Count & Anti-Gaming Gate for Bill-owned seams.

Implements Section 11 of the VP-V Bill Regraft Blueprint: replaces gameable
physical line counts with a deterministic C++ statement tokenizer/counter and
five fail-closed anti-gaming rejections.

Usage:
  python -B tools/check_bill_statements.py --report [--base REF] [--root PATH] [--rev REF] [--json]
  python -B tools/check_bill_statements.py --enforce [--base REF] [--root PATH] [--rev REF]
                                           [--budget FILE] [--require-no-out-of-line] [--json]
  python -B tools/check_bill_statements.py --write-budget FILE [--base REF] [--root PATH]

Unit counting rules (applied to added/modified spans in Bill-owned files):
  S1 (exec_stmts) : Non-empty ';' at paren depth 0 inside function/lambda bodies
                    (excluding 'for (init; cond; step)' header semicolons, which
                    are at paren depth 1; extra comma-separated side-effects in
                    for-headers add +1 each). Lambdas inside expressions reset
                    their inner paren scope so their statements count honestly.
  S2 (exec_stmts) : Control-flow keywords inside function/lambda bodies:
                    if, else if (1 unit), else, for, while, do, switch, case,
                    default, try, catch.
  S3 (directives) : Preprocessor directives (#include, #define, #if, #ifdef,
                    #ifndef, #elif, #else, #endif, #pragma, #undef, #error).
                    A Bill-added #define expands its replacement list (with full
                    anti-gaming checks and per-invocation accounting) into exec_stmts.
  S4 (decls)      : Class/struct/namespace-scope declarations (friend, fields,
                    type aliases, edited class/struct headers such as removing
                    'final' or adding a base clause).
  S5 (build_units): Non-comment XML elements added to Bill MSBuild files
                    (.targets, .props, .vcxproj, .filters) or lines in .sln.

Five fail-closed anti-gaming rejections (exit 1 under --enforce):
  1. MULTI-STMT-LINE          : >1 statement or statement token after ';' on a
                                single physical line (block-local paren depth 0).
  2. OVERLONG-SEAM-LINE       : Non-comment, non-log-string code line > 160 chars.
  3. MACRO-STUFFING           : VP-authored function-like macro, or object-like
                                macro containing ; { } ? , or a call, invoked in
                                a Bill file (or H2 fragment) at file, class, OR
                                function scope.
  4. COMMA-OR-TERNARY-STUFFING: Comma operator outside calls/decls/templates/
                                for-step/initializers/captures (catches C-style
                                casts, for init/cond, subscript [...], grouping
                                parens, and top-level chains), nested ternary
                                with calls (depth > 1), ternary with comma op, or
                                bare statement-level ternary invoking calls.
  5. OUT-OF-LINE-BILL-METHOD  : Non-test src/VP-V/ file defining an out-of-line
                                method on a Bill-owned class (enforced once
                                docs/audit/regraft-landed.json exists or with
                                --require-no-out-of-line).

Exit codes:
  0 : Clean (or --report succeeded).
  1 : Gate violation or budget ceiling/ratchet mismatch under --enforce.
  2 : Usage, git, parse, invalid --base, or malformed budget error.
"""
import argparse
import collections
import importlib.util
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
_fp_spec = importlib.util.spec_from_file_location("vp_footprint", os.path.join(HERE, "vp_footprint.py"))
vp_footprint = importlib.util.module_from_spec(_fp_spec)
_fp_spec.loader.exec_module(vp_footprint)

VPV_PREFIX = "src/VP-V/"
REGRAFT_MARKER = "docs/audit/regraft-landed.json"
DEFAULT_BUDGET_PATH = "docs/audit/seam-statements-budget.json"
HOOK_LINES_BASELINE = "docs/audit/hook-lines-baseline.json"
FALLBACK_BASES = ("a591ad3b5", "origin/v2.0.11-beta")
MAX_SEAM_LINE_CHARS = 160   # rule 13: no line packing (> 160 chars)
REQUIRED_BUDGET_METRICS = ("call_sites", "exec_stmts", "decls_and_directives", "build_units")

CPP_EXT = (".h", ".hpp", ".hh", ".hxx", ".cpp", ".cc", ".cxx", ".inl", ".c")
XML_BUILD_EXT = (".targets", ".props", ".vcxproj", ".filters")
BUILD_EXT = XML_BUILD_EXT + (".sln",)
RENDERER_FILES = (
    "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp",
    "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.h",
    "src/VideoProcessor-VPRenderer/LibplaceboPluginExports.cpp",
    "src/VideoProcessor-Lib/vprenderer/LibplaceboPluginVideoRenderer.cpp",
    "src/VideoProcessor-Lib/vprenderer/LibplaceboPluginVideoRenderer.h",
)

# Canonical Bill-owned classes explicitly named in Blueprint Sections 9 & 11.
# Note: bare "Impl" is intentionally NOT listed here — it is scoped strictly to
# unqualified `Impl::` or `LibplaceboVideoRenderer::Impl::` in find_out_of_line_bill_methods
# so VP-V Pimpl classes (`namespace Vpv { void MyObj::Impl::Run() {} }`) never false-positive.
CANONICAL_BILL_CLASSES = frozenset({
    "LibplaceboVideoRenderer",
    "CVideoProcessorDlg",
    "CVideoProcessorApp",
    "ConfigEditorWindow",
    "ConfigEditorCore",
    "AnalysisLumaSource",
    "MagewellCaptureDevice",
    "BlackMagicDeckLinkCaptureDevice",
    "LibplaceboPluginVideoRenderer",
    "UnifiedProfileRuntime",
    "VideoState",
    "ConfigFile",
    "MainConfigSchema",
    "RendererProfileConfig",
    "SubtitleBoxDetector",
    "ActivePictureEvidence",
    "AlphaSourceCropPolicy",
    "SceneDetector",
    "MadVRShaderLoader",
    "ConfigurationRpcClient",
    "ConfigurationRpcServer",
    "FullscreenVideoWindow",
    "StatsOverlayWindow",
})

GENERIC_NESTED_NAMES = frozenset({
    "Impl", "State", "Config", "Options", "Result", "Entry", "Node", "Item", "Info",
    "Metrics", "Stats", "Params", "Context", "Header", "Frame", "Mode", "Rule",
    "Field", "Key", "Value", "Row", "Point", "Rect", "Size", "Range", "Span",
    "Buffer", "View", "Guard", "Scope", "Lock", "Host", "Policy", "Plan",
    "Step", "Table", "Report", "Summary", "Window", "Dialog", "Settings",
    "Profile", "Status", "Error", "Data", "Record", "Sample", "Spec", "Case",
    "Target", "Source", "Output", "Input", "Stage", "Chain", "Pass", "Slot",
    "Layout", "Mapping", "Decision", "Outcome", "Snapshot", "Version", "Build",
    "Observer", "Callback", "Listener", "Factory", "Helper", "Adapter", "Bridge",
    "Loader", "Parser", "Writer", "Reader", "Runner", "Driver", "Worker", "Task",
    "Queue", "Ring", "Pool", "Cache", "Store", "Registry", "Manager", "Controller",
    "Service", "Client", "Server", "Channel", "Pipe", "Socket", "Handle", "Token",
    "Event", "Signal", "Action", "Command", "Request", "Response", "Message",
    "Log", "Trace", "Diag", "Counter", "Timer", "Clock", "Rate",
    "Format", "Color", "Colour", "Curve", "Matrix", "Vector", "Plane", "Line",
    "Box", "Grid", "Tile", "Block", "Chunk", "Packet", "Segment", "Section",
    "Group", "List", "Set", "Map", "Pair", "Tuple", "Array", "Slice",
    "Type", "Kind", "Id", "Tag", "Name", "Path", "File", "Dir", "Text", "String",
    "Detail", "Facts", "Limits", "Bounds", "Defaults", "Overrides", "Changes",
    "Patch", "Diff", "Fix", "Check", "Test", "Mock", "Stub", "Fake", "Probe",
    "Display", "Screen", "Monitor", "Device", "Render", "Renderer", "Shader",
    "Hook", "Seam", "Module", "Plugin", "Extension", "Interface", "Base",
    "Derived", "Wrapper", "Proxy", "Holder", "Owner", "Ref", "Ptr", "Iter",
    "Iterator", "Comparator", "Hasher", "Allocator", "Deleter", "Traits",
    "Binding", "Registration", "Subscription", "Session", "Instance", "Singleton",
    "Engine", "Model", "Runtime", "Builder", "Planner", "Tracker", "Detector",
    "Estimator", "Filter", "Formatter", "Converter", "Decoder", "Encoder",
    "Packer", "Unpacker", "Presenter", "Scheduler", "Arbiter", "Monitor",
    "Governor", "Analyzer", "Evaluator", "Classifier", "Validator", "Migrator",
    "Serializer", "Accumulator", "Calculator", "Processor", "Pipeline",
    "Surface", "Texture", "Camera", "Scene",
})

_RAW_PREFIXES = ("R", "u8R", "uR", "UR", "LR")
_CONTROL_KEYWORDS = frozenset({
    "if", "else", "for", "while", "do", "switch", "case", "default", "try", "catch",
})
_NON_CALL_PAREN_KEYWORDS = frozenset({
    "if", "while", "switch", "return", "co_return", "co_yield", "case", "throw",
    "delete", "sizeof", "alignof", "typeid", "decltype", "noexcept", "catch",
    "and", "or", "not", "xor", "bitand", "bitor", "compl", "new",
})
_NON_SUBSCRIPT_KEYWORDS = frozenset({
    "return", "co_return", "co_yield", "co_await", "throw", "case", "delete", "new",
    "else", "do", "try", "and", "or", "not", "xor", "bitand", "bitor", "compl",
    "auto", "const", "volatile", "constexpr", "static", "thread_local",
})
_CALLING_CONV_SPECIFIERS = frozenset({
    "__cdecl", "__stdcall", "__fastcall", "__vectorcall", "__thiscall", "__clrcall",
    "CALLBACK", "WINAPI", "APIENTRY", "STDMETHODCALLTYPE", "PASCAL", "CDECL",
})
_EXPR_LITERAL_KEYWORDS = frozenset({
    "true", "false", "nullptr", "this",
})
_STATEMENT_EXPR_INTRO_KEYWORDS = frozenset({
    "return", "co_return", "co_yield", "throw", "delete", "case",
})
_DECL_SPECIFIERS = frozenset({
    "const", "constexpr", "consteval", "constinit", "volatile", "static",
    "extern", "mutable", "inline", "thread_local", "register",
    "struct", "class", "enum", "union", "typename",
})
_DECL_TYPE_KEYWORDS = frozenset({
    "unsigned", "signed", "short", "long",
    "auto", "void", "bool", "char", "wchar_t", "char8_t", "char16_t", "char32_t",
    "int", "float", "double", "size_t", "ptrdiff_t", "int8_t", "uint8_t",
    "int16_t", "uint16_t", "int32_t", "uint32_t", "int64_t", "uint64_t",
    "intptr_t", "uintptr_t", "BYTE", "WORD", "DWORD", "UINT", "UINT32", "UINT64",
    "INT", "LONG", "ULONG", "BOOL", "HRESULT", "HWND", "HMODULE", "HANDLE",
    "TCHAR", "WCHAR", "LPCTSTR", "LPCSTR", "LPCWSTR", "CString", "CStringA",
})
_DECL_QUALIFIERS = _DECL_SPECIFIERS | _DECL_TYPE_KEYWORDS
_NON_DECL_IDENT_KEYWORDS = frozenset({
    "return", "co_return", "co_yield", "co_await", "throw", "goto",
    "if", "else", "for", "while", "do", "switch", "case", "default",
    "try", "catch", "break", "continue",
    "true", "false", "nullptr", "this",
    "sizeof", "alignof", "typeid", "new", "delete", "noexcept",
    "static_cast", "dynamic_cast", "reinterpret_cast", "const_cast",
    "and", "and_eq", "bitand", "bitor", "compl",
    "not", "not_eq", "or", "or_eq", "xor", "xor_eq",
})
_EXPR_SPLIT_OPS = frozenset({
    "&&", "||", "==", "!=", "<=", ">=", "<<",
    "+", "-", "*", "/", "%", "&", "|", "^", "!", "~",
    "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>=",
})
_EXPR_SPLIT_KWS = frozenset({
    "return", "co_return", "co_yield", "co_await", "throw",
    "sizeof", "new", "delete",
    "and", "or", "not", "xor", "bitand", "bitor", "compl",
    "and_eq", "or_eq", "xor_eq", "not_eq",
})
_IDENT_RE = re.compile(r"\b[A-Za-z_]\w*\b")
_TEMPLATE_PREFIX_KEYWORDS = frozenset({
    "template", "static_cast", "dynamic_cast", "reinterpret_cast", "const_cast",
})
_NAMED_CPP_CAST_KWS = frozenset({
    "static_cast", "dynamic_cast", "reinterpret_cast", "const_cast",
})
_DOUBLE_PAREN_LOG_MACROS = frozenset({
    "DbgLog", "NOTE", "NOTE1", "NOTE2", "NOTE3", "NOTE4", "NOTE5", "MSR_NOTE",
})
_HOOK_CALL_RE = re.compile(
    r"\b(?:VpvHostAccess|VpvConfigEditorAccess|VpvCalls|Vpv|RendererExtension|"
    r"RendererSettingsHooks|ConfigPageHost|SettingsExtension|DialogExtension|"
    r"CaptureDeliveryHook|CrashState|ProfileSchemaHooks|MainSchemaHooks)::\w+\s*\("
)
_HOOK_COMMENT_RE = re.compile(r"//\s*VPV-HOOK(?![-\w])")
_LOG_CALL_LINE_RE = re.compile(
    r"\b(?:DebugLog::Log\w*|Logger::WriteMessage|OutputDebugString[AW]?|"
    r"snprintf|_snprintf|sprintf_s|fprintf|printf|Log\w*)\s*\("
)
_DEFINE_RE = re.compile(r"^\s*#\s*define\s+([A-Za-z_]\w*)(\()?(.*)$", re.S)
_PREPROC_DIRECTIVE_RE = re.compile(
    r"^\s*#\s*(include|define|undef|if|ifdef|ifndef|elif|else|endif|pragma|error|warning|line)\b"
)
_STUFF_CALL_RE = re.compile(r"\b[A-Za-z_]\w*\s*\(")
_XML_COMMENT_RE = re.compile(r"<!--.*?-->", re.S)
_XML_OPEN_TAG_RE = re.compile(r"<\s*([A-Za-z_][\w:.-]*)(?=[\s/>])")
_OBJECT_MACRO_RE = re.compile(r"^\s*#\s*define\s+([A-Za-z_]\w*)(?![\w(])(?:\s+(.*?))?\s*$")

_CPP_TOK_RE = re.compile(
    r'"[^"\n]*"'
    r"|'[^'\n]*'"
    r"|[A-Za-z_]\w*"
    r"|\d[\w.']*"
    r"|>>=|<<=|->\*|\.\.\.|::|->|\.\*|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||[+\-*/%&|^]=|##"
    r"|[^\s]"
)

Token = collections.namedtuple("Token", ("kind", "value", "line", "col"))


# ---------------------------------------------------------------------------
# Git & Repo Helpers
# ---------------------------------------------------------------------------

class GateError(RuntimeError):
    """Raised on configuration, git, or parse errors (exit code 2)."""


def _git(args, root):
    cmd = ["git", "-C", root] + args
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if proc.returncode != 0:
        raise GateError("git %s failed: %s" % (" ".join(args), proc.stderr.decode("utf-8", "replace").strip()))
    return proc.stdout.decode("utf-8", "replace")


def _git_ok(args, root):
    proc = subprocess.run(["git", "-C", root] + args, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return proc.returncode == 0


def resolve_base_ref(root, explicit_base=None):
    """Resolve and fail-closed validate the Bill base ref (must NOT contain src/VP-V/)."""
    cand = explicit_base
    if not cand:
        cand = os.environ.get("VP_BILL_BASE_REF", "").strip() or None
    if not cand:
        regraft_path = os.path.join(root, *REGRAFT_MARKER.split("/"))
        if os.path.isfile(regraft_path):
            try:
                with open(regraft_path, encoding="utf-8") as fh:
                    data = json.load(fh)
                cand = (data.get("bill_base") or data.get("base_ref") or "").strip() or None
            except (OSError, ValueError):
                cand = None
            if not cand and _git_ok(["rev-parse", "--verify", "origin/v2.0.11-beta^{commit}"], root):
                cand = "origin/v2.0.11-beta"
    if not cand:
        hl_path = os.path.join(root, *HOOK_LINES_BASELINE.split("/"))
        if os.path.isfile(hl_path):
            try:
                with open(hl_path, encoding="utf-8") as fh:
                    data = json.load(fh)
                cand = (data.get("base_ref") or "").strip() or None
            except (OSError, ValueError):
                cand = None
    if not cand:
        for ref in FALLBACK_BASES:
            if _git_ok(["rev-parse", "--verify", ref + "^{commit}"], root):
                cand = ref
                break
    if not cand:
        raise GateError("cannot resolve Bill --base ref (tried hook-lines-baseline.json, a591ad3b5, origin/v2.0.11-beta)")
    if not _git_ok(["rev-parse", "--verify", cand + "^{commit}"], root):
        raise GateError("invalid --base ref %r: not a commit in %s" % (cand, root))
    vpv_tree = _git(["ls-tree", "-d", cand, "src/VP-V"], root).strip()
    if vpv_tree:
        raise GateError("refusing --base %r: tree contains src/VP-V/ (must be an unmodified Bill commit)" % cand)
    return cand


class RepoTree:
    """Reads files from either the working tree or a specific git revision."""

    def __init__(self, root, rev=None):
        self.root = root
        self.rev = rev
        self._cache = {}

    def prefetch(self, rels):
        if not self.rev:
            return
        want = [r for r in rels if r not in self._cache]
        if not want:
            return
        proc = subprocess.run(
            ["git", "-C", self.root, "cat-file", "--batch"],
            input="".join("%s:%s\n" % (self.rev, r) for r in want).encode("utf-8"),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        data = proc.stdout
        pos = 0
        for r in want:
            nl = data.find(b"\n", pos)
            if nl < 0:
                self._cache[r] = None
                continue
            header = data[pos:nl].decode("utf-8", "replace")
            pos = nl + 1
            parts = header.split()
            if len(parts) < 3 or parts[-1] == "missing":
                self._cache[r] = None
                continue
            size = int(parts[2])
            self._cache[r] = data[pos:pos + size].decode("utf-8", "replace")
            pos += size + 1

    def read(self, rel):
        if self.rev:
            if rel not in self._cache:
                self.prefetch([rel])
            return self._cache.get(rel)
        full = os.path.join(self.root, *rel.split("/"))
        if not os.path.isfile(full):
            return None
        try:
            with open(full, encoding="utf-8", errors="replace") as fh:
                return fh.read()
        except OSError:
            return None

    def exists(self, rel):
        if self.rev:
            return _git_ok(["cat-file", "-e", "%s:%s" % (self.rev, rel)], self.root)
        return os.path.isfile(os.path.join(self.root, *rel.split("/")))

    def list_files(self, prefix=None):
        if self.rev:
            args = ["ls-tree", "-r", "--name-only", self.rev]
            if prefix:
                args += ["--", prefix]
            return _git(args, self.root).splitlines()
        out = []
        base = os.path.join(self.root, *prefix.split("/")) if prefix else self.root
        if not os.path.isdir(base):
            return []
        skip = {".git", "x64", "Debug", "Release", "3rdparty", "__pycache__", ".vs"}
        for dp, dn, fn in os.walk(base):
            dn[:] = sorted(d for d in dn if d not in skip)
            for name in sorted(fn):
                rel = os.path.relpath(os.path.join(dp, name), self.root).replace(os.sep, "/")
                out.append(rel)
        return out


# ---------------------------------------------------------------------------
# Unified C++ Preprocessor-Aware Comment/String/Raw-String Stripper & Lexer
# ---------------------------------------------------------------------------

def _prev_non_cr(text, idx):
    """Return the character immediately preceding idx, skipping '\\r'."""
    j = idx - 1
    while j >= 0 and text[j] == "\r":
        j -= 1
    return text[j] if j >= 0 else ""


def strip_cpp_and_extract_preproc(text):
    """Single-pass lexer-accurate C++ comment/string/raw-string stripper.

    Returns (no_comments_text, no_strings_text, preproc_by_line):
      - no_comments_text : Comments blanked to spaces; strings & raw strings kept;
                           exact 1-based line numbers preserved.
      - no_strings_text  : Comments AND all string/char/raw-string contents blanked.
                           NEVER leaves an unmatched quote on a multi-line raw string
                           or backslash-continued string (emits balanced "" / '' on
                           the opening line and spaces on all remaining/closing chars).
      - preproc_by_line  : {start_1based_line: joined_comment_free_directive_text}
                           extracted ONLY when '#' starts a real preprocessor line
                           outside comments, raw strings, and backslash-continued
                           strings (handles `/* comment */ #define ...`).
                           Preprocessor lines are blanked in no_strings_text's code view
                           when requested by tokenize_cpp.
    """
    text = text or ""
    nc_out = []
    ns_out = []
    preproc_by_line = {}

    i, n = 0, len(text)
    line_no = 1
    state = None  # None, "line", "block", '"', "'", "raw"
    raw_close = None
    at_line_start = True  # True while only whitespace & /*...*/ seen on current physical line
    in_preproc = False
    pp_start_line = 0
    pp_buf = []
    pp_line_set = set()

    while i < n:
        c = text[i]
        if c == "\r":
            i += 1
            continue

        if c == "\n":
            prev_ch = _prev_non_cr(text, i)
            if state == "line":
                if prev_ch != "\\":
                    state = None
            elif state in ('"', "'"):
                # Backslash-escaped newline continues the string/char literal across lines!
                if prev_ch != "\\":
                    state = None
            # Close or continue active preprocessor directive INDEPENDENT of whether a // comment
            # or string just ended on this line (fixes #727 BLOCKER-1).
            if in_preproc:
                if state in ("block", "raw", "line"):
                    pp_line_set.add(line_no + 1)
                    if state == "raw":
                        pp_buf.append("\n")
                elif state in ('"', "'"):
                    pp_line_set.add(line_no + 1)
                    if pp_buf and pp_buf[-1] == "\\":
                        pp_buf.pop()
                else:
                    # state is None: check if logical preprocessor line continues with trailing '\'
                    if prev_ch == "\\":
                        while pp_buf and pp_buf[-1] == " ":
                            pp_buf.pop()
                        if pp_buf and pp_buf[-1] == "\\":
                            pp_buf.pop()
                        pp_buf.append(" ")
                        pp_line_set.add(line_no + 1)
                    else:
                        preproc_by_line[pp_start_line] = "".join(pp_buf).strip()
                        in_preproc = False
                        pp_buf = []
            nc_out.append("\n")
            ns_out.append("\n")
            line_no += 1
            if state in (None, "block") and not in_preproc:
                at_line_start = True
            else:
                at_line_start = False
            i += 1
            continue

        if state == "line":
            nc_out.append(" ")
            ns_out.append(" ")
            i += 1
            continue

        if state == "block":
            if text.startswith("*/", i):
                state = None
                nc_out.append("  ")
                ns_out.append("  ")
                if in_preproc:
                    pp_buf.append(" ")
                i += 2
            else:
                nc_out.append(" ")
                ns_out.append(" ")
                i += 1
            continue

        if state == "raw":
            if text.startswith(raw_close, i):
                nc_out.append(raw_close)
                if in_preproc:
                    pp_buf.append(raw_close)
                # Closing delimiter of raw string becomes spaces so NO lone '"' ever remains!
                ns_out.append(" " * len(raw_close))
                i += len(raw_close)
                state = None
            else:
                nc_out.append(c)
                if in_preproc:
                    pp_buf.append(c)
                ns_out.append(" ")
                i += 1
            continue

        if state in ('"', "'"):
            if c == "\\" and i + 1 < n and text[i + 1] not in "\r\n":
                pair = text[i:i + 2]
                nc_out.append(pair)
                ns_out.append("  ")
                if in_preproc:
                    pp_buf.append(pair)
                i += 2
                continue
            if c == state:
                state = None
                nc_out.append(c)
                # Balanced empty literal "" / '' was already emitted at open; blank closing quote!
                ns_out.append(" ")
                if in_preproc:
                    pp_buf.append(c)
            else:
                nc_out.append(c)
                ns_out.append(" ")
                if in_preproc:
                    pp_buf.append(c)
            i += 1
            continue

        # state is None
        if text.startswith("//", i):
            state = "line"
            nc_out.append("  ")
            ns_out.append("  ")
            i += 2
            continue
        if text.startswith("/*", i):
            state = "block"
            nc_out.append("  ")
            ns_out.append("  ")
            # Block comment before '#' at line start preserves at_line_start!
            i += 2
            continue

        if at_line_start and c == "#":
            in_preproc = True
            pp_start_line = line_no
            pp_buf = ["#"]
            pp_line_set.add(line_no)
            at_line_start = False
            nc_out.append("#")
            ns_out.append("#")
            i += 1
            continue

        if not c.isspace():
            at_line_start = False

        if c == '"':
            j = i - 1
            while j >= 0 and (text[j].isalnum() or text[j] == "_"):
                j -= 1
            prefix = text[j + 1:i]
            if prefix in _RAW_PREFIXES:
                k = text.find("(", i + 1)
                delim = text[i + 1:k] if k >= 0 else None
                if delim is not None and len(delim) <= 16 and not re.search(r'[\s()\\"]', delim):
                    raw_close = ")" + delim + '"'
                    state = "raw"
                    nc_out.append(text[i:k + 1])
                    if in_preproc:
                        pp_buf.append(text[i:k + 1])
                    # Emit balanced "" on opening line (width >= 2 since `"(` is 2 chars)
                    ns_out.append('""' + " " * (k - i - 1))
                    i = k + 1
                    continue
            state = '"'
            nc_out.append('"')
            if in_preproc:
                pp_buf.append('"')
            # Emit balanced "" on opening line so multi-line strings NEVER leave a stray quote!
            ns_out.append('""')
            i += 1
            continue

        if c == "'":
            # Digit separator (1'000'000, 0x1'F) is NOT a char literal.
            j = i - 1
            while j >= 0 and (text[j].isalnum() or text[j] in "_'"):
                j -= 1
            if i > 0 and i + 1 < n and text[i + 1].isalnum() and text[j + 1:i][:1].isdigit():
                nc_out.append(c)
                ns_out.append(c)
                if in_preproc:
                    pp_buf.append(c)
                i += 1
                continue
            state = "'"
            nc_out.append("'")
            if in_preproc:
                pp_buf.append("'")
            ns_out.append("''")
            i += 1
            continue

        nc_out.append(c)
        ns_out.append(c)
        if in_preproc:
            pp_buf.append(c)
        i += 1

    if in_preproc and pp_buf:
        preproc_by_line[pp_start_line] = "".join(pp_buf).strip()

    return "".join(nc_out), "".join(ns_out), preproc_by_line, pp_line_set


def strip_cpp_comments_and_strings(text, keep_strings=False):
    """Strip comments and optionally strings/raw-strings while preserving 1-based line numbers."""
    nc, ns, _, _ = strip_cpp_and_extract_preproc(text or "")
    return nc if keep_strings else ns


def tokenize_cpp(text):
    """Lex C++ source into a stream of Tokens with exact originating 1-based line numbers.

    Uses strip_cpp_and_extract_preproc first so:
      - '#' inside raw strings or block comments NEVER creates phantom directives.
      - '/* comment */ #define ...' IS extracted cleanly as a real directive.
      - Multi-line raw strings and backslash-continued strings NEVER swallow trailing code.
    """
    _nc, ns, preproc_by_line, pp_line_set = strip_cpp_and_extract_preproc(text or "")
    ns_lines = ns.splitlines()
    # Blank out real preprocessor lines from code pass so only PREPROC tokens carry them.
    for pno in pp_line_set:
        if 1 <= pno <= len(ns_lines):
            ns_lines[pno - 1] = ""

    # Splice backslash line continuations in non-preprocessor code while mapping back to originating line.
    logical_lines = []
    li = 0
    while li < len(ns_lines):
        orig_no = li + 1
        seg = ns_lines[li]
        while seg.rstrip().endswith("\\") and li + 1 < len(ns_lines):
            li += 1
            seg = seg.rstrip()[:-1] + ns_lines[li]
        logical_lines.append((orig_no, seg))
        li += 1

    tokens = []
    preproc_lines_sorted = sorted(preproc_by_line)
    pp_ptr = 0

    def emit_preproc_up_to(target_line):
        nonlocal pp_ptr
        while pp_ptr < len(preproc_lines_sorted) and preproc_lines_sorted[pp_ptr] <= target_line:
            pno = preproc_lines_sorted[pp_ptr]
            tokens.append(Token("PREPROC", preproc_by_line[pno], pno, 1))
            pp_ptr += 1

    for ln, seg in logical_lines:
        if not seg or seg.isspace():
            continue
        emit_preproc_up_to(ln)
        matches = list(_CPP_TOK_RE.finditer(seg))
        mi = 0
        nm = len(matches)
        while mi < nm:
            m = matches[mi]
            val = m.group(0)
            col = m.start() + 1
            c0 = val[0]
            if c0 == '"':
                tokens.append(Token("STRING", '""', ln, col))
            elif c0 == "'":
                tokens.append(Token("CHAR", "''", ln, col))
            elif c0.isalpha() or c0 == "_":
                if (
                    val in _RAW_PREFIXES
                    and mi + 1 < nm
                    and matches[mi + 1].group(0).startswith('"')
                    and matches[mi + 1].start() == m.end()
                ):
                    mi += 1
                    tokens.append(Token("STRING", '""', ln, col))
                else:
                    tokens.append(Token("IDENT", val, ln, col))
            elif c0.isdigit():
                tokens.append(Token("NUMBER", val, ln, col))
            else:
                tokens.append(Token("OP", val, ln, col))
            mi += 1
    emit_preproc_up_to(10**9)
    return tokens


# ---------------------------------------------------------------------------
# Brace / Scope / Cast / Template Helpers
# ---------------------------------------------------------------------------

def _skip_angle_in_header(tokens, start_idx):
    """Return index of closing `>` / `>>` for balanced `<...>` starting at `start_idx`, honoring `(...)`."""
    n = len(tokens)
    if start_idx >= n or tokens[start_idx].kind != "OP" or tokens[start_idx].value != "<":
        return None
    angle = 0
    paren = 0
    k = start_idx
    while k < n:
        t = tokens[k]
        if t.kind == "OP":
            if t.value == "(":
                paren += 1
            elif t.value == ")":
                if paren > 0:
                    paren -= 1
            elif paren == 0:
                if t.value == "<":
                    angle += 1
                elif t.value == ">":
                    angle -= 1
                    if angle == 0:
                        return k
                elif t.value == ">>":
                    angle -= 2
                    if angle <= 0:
                        return k
        k += 1
    return None


def _strip_template_angles(tokens):
    """Return subset of `tokens` outside balanced `template<...>` and `<...>` template lists."""
    out = []
    i = 0
    n = len(tokens)
    paren = 0
    while i < n:
        t = tokens[i]
        if t.kind == "IDENT" and t.value == "template" and paren == 0:
            if i + 1 < n and tokens[i + 1].kind == "OP" and tokens[i + 1].value == "<":
                end_a = _skip_angle_in_header(tokens, i + 1)
                if end_a is not None:
                    out.append(t)
                    i = end_a + 1
                    continue
        if t.kind == "OP":
            if t.value == "(":
                paren += 1
            elif t.value == ")":
                paren = max(0, paren - 1)
            elif t.value == "<" and paren == 0:
                prev = tokens[i - 1] if i > 0 else None
                if prev is not None and prev.kind == "IDENT" and prev.value != "operator":
                    end_a = _match_template_angle(tokens, i)
                    if end_a is not None:
                        i = end_a + 1
                        continue
        out.append(t)
        i += 1
    return out


def _trailing_expr_tokens(header_tokens):
    """Return the current trailing primary/lambda sub-expression after unmatched delims and binary/unary ops."""
    if not header_tokens:
        return []
    # Phase 1: isolate the slice after the last unmatched `(`, `[`, `{` or top-level `,`, `=`, `;`, `?`, `:`
    pd = 0
    bd = 0
    ad = 0
    br = 0
    raw_start = 0
    pos = len(header_tokens) - 1
    while pos >= 0:
        t = header_tokens[pos]
        if t.kind == "OP":
            v = t.value
            if v == ")":
                pd += 1
            elif v == "(":
                if pd == 0:
                    raw_start = pos + 1
                    break
                pd -= 1
            elif v == "]":
                bd += 1
            elif v == "[":
                if bd == 0:
                    raw_start = pos + 1
                    break
                bd -= 1
            elif v == "}":
                br += 1
            elif v == "{":
                if br == 0:
                    raw_start = pos + 1
                    break
                br -= 1
            elif pd == 0 and bd == 0 and br == 0:
                if v == ">":
                    ad += 1
                elif v == ">>":
                    ad += 2
                elif v == "<":
                    if ad > 0:
                        ad -= 1
                elif ad == 0 and v in (",", "=", ";", "?", ":"):
                    raw_start = pos + 1
                    break
        pos -= 1

    raw_expr = header_tokens[raw_start:]
    if not raw_expr:
        return []

    # Phase 2: walk left-to-right to split across binary/unary ops (`&&`, `||`, `+`, `!`, `>`, etc.)
    # and leading C-style casts while preserving an active lambda header (`[...] (...) -> Ret& requires ...`).
    m = len(raw_expr)
    expr_start = 0
    in_lambda_tail = False
    j = 0
    while j < m:
        t = raw_expr[j]
        if t.kind == "OP" and t.value == "(":
            depth = 0
            k = j
            while k < m:
                if raw_expr[k].kind == "OP" and raw_expr[k].value == "(":
                    depth += 1
                elif raw_expr[k].kind == "OP" and raw_expr[k].value == ")":
                    depth -= 1
                    if depth == 0:
                        break
                k += 1
            if not in_lambda_tail and depth == 0 and _is_c_style_cast_tokens(raw_expr[j + 1:k]):
                expr_start = k + 1
            j = k + 1
            continue
        if t.kind == "OP" and t.value == "[":
            is_attr = j + 1 < m and raw_expr[j + 1].kind == "OP" and raw_expr[j + 1].value == "["
            depth = 0
            k = j
            while k < m:
                if raw_expr[k].kind == "OP" and raw_expr[k].value == "[":
                    depth += 1
                elif raw_expr[k].kind == "OP" and raw_expr[k].value == "]":
                    depth -= 1
                    if depth == 0:
                        break
                k += 1
            if is_attr:
                if j == expr_start:
                    expr_start = k + 1
            elif j == expr_start:
                in_lambda_tail = True
            j = k + 1
            continue
        if t.kind == "OP" and t.value == "{":
            depth = 0
            k = j
            while k < m:
                if raw_expr[k].kind == "OP" and raw_expr[k].value == "{":
                    depth += 1
                elif raw_expr[k].kind == "OP" and raw_expr[k].value == "}":
                    depth -= 1
                    if depth == 0:
                        break
                k += 1
            # A completed `{...}` body ends any prior lambda (e.g. `[&](){...}() + Foo{1, 2}`).
            in_lambda_tail = False
            j = k + 1
            continue
        if in_lambda_tail:
            if t.kind == "IDENT" and t.value == "requires":
                # Trailing lambda `requires` clause may contain `&&`/`||`/`!` — keep attached to lambda!
                break
            if t.kind == "OP" and t.value == "<":
                end_a = _skip_angle_in_header(raw_expr, j)
                if end_a is not None:
                    j = end_a + 1
                    continue
        else:
            if t.kind == "OP" and t.value == "<":
                end_a = _match_template_angle(raw_expr, j)
                if end_a is not None:
                    j = end_a + 1
                    continue
                expr_start = j + 1
            elif t.kind == "OP" and (t.value in _EXPR_SPLIT_OPS or t.value in (">", ">>")):
                expr_start = j + 1
            elif t.kind == "IDENT" and t.value in _EXPR_SPLIT_KWS:
                expr_start = j + 1
        j += 1

    return raw_expr[expr_start:]


def _starts_like_lambda(elem_tokens):
    """True when `elem_tokens` begins with a C++ lambda capture introducer `[...]`."""
    i = 0
    n = len(elem_tokens)
    while i < n:
        t = elem_tokens[i]
        if (t.kind == "IDENT" and t.value in ("return", "co_return")) or (
            t.kind == "OP" and t.value in ("+", "!", "~", "*")
        ):
            i += 1
            continue
        break
    if i + 1 >= n:
        return False
    if not (elem_tokens[i].kind == "OP" and elem_tokens[i].value == "["):
        return False
    if elem_tokens[i + 1].kind == "OP" and elem_tokens[i + 1].value == "[":
        return False
    return any(t.kind == "OP" and t.value == "]" for t in elem_tokens[i + 1:])


def _has_trailing_return_arrow(header_tokens):
    """True when header_tokens ends with a lambda trailing return type (`-> Type`)."""
    pos = len(header_tokens) - 1
    angle = 0
    while pos >= 0:
        t = header_tokens[pos]
        if t.kind == "OP":
            if t.value == "->" and angle == 0:
                return True
            if t.value == ">":
                angle += 1
            elif t.value == ">>":
                angle += 2
            elif t.value == "<":
                if angle <= 0:
                    return False
                angle -= 1
            elif angle > 0 or t.value in ("::", "*", "&", "&&"):
                pass
            else:
                return False
        elif t.kind == "IDENT" or angle > 0:
            pass
        else:
            return False
        pos -= 1
    return False


def _classify_open_brace(header_tokens, parent_scope):
    """Classify the scope opened by '{': 'ns', 'class', 'enum', 'function', or 'init'."""
    elem = _trailing_expr_tokens(header_tokens)
    if parent_scope == "function":
        if header_tokens:
            last = header_tokens[-1]
            if last.kind == "OP" and last.value in ("=", ",", "(", "[", "?", ":"):
                return "init"
            if last.kind == "IDENT" and last.value in ("return", "co_return"):
                return "init"
            if _starts_like_lambda(elem) or _has_trailing_return_arrow(elem):
                return "function"
            if last.kind == "OP" and last.value in (">", ">>"):
                return "init"
            if last.kind == "OP" and last.value == "]":
                # Single `]` (not `[[attr]]` and not lambda `[...]`, already handled above) is array brace-init!
                if not (len(header_tokens) >= 2 and header_tokens[-2].kind == "OP" and header_tokens[-2].value == "]"):
                    return "init"
            if last.kind == "IDENT" and last.value not in ("else", "do", "try"):
                if last.value not in ("const", "override", "final", "noexcept", "mutable", "volatile", "constexpr", "consteval", "static"):
                    prev = header_tokens[-2] if len(header_tokens) >= 2 else None
                    if prev is not None and prev.kind == "IDENT" and prev.value == "enum":
                        return "enum"
                    if prev is not None and prev.kind == "IDENT" and prev.value in ("class", "struct", "union"):
                        return "class"
                    return "init"
        return "function"
    if parent_scope == "init":
        # Only classify as lambda when the CURRENT initializer element starts like `[...]...{`
        # (prevents FP on `S{ p->v[0], Foo{ 1, 2 } }` while catching `consteval`/`requires`/trailing-return lambdas).
        if _starts_like_lambda(elem):
            return "function"
        return "init"

    vals = [t.value for t in header_tokens]
    if not vals:
        return "init"
    if vals[-1] == "=" or vals[-1] == ",":
        return "init"
    if _starts_like_lambda(elem):
        return "function"

    # Strip balanced `template<...>` and `<...>` template lists so default template arguments
    # like `template<typename T = int> void CVideoProcessorDlg::Foo() {}` never poison `=` checks!
    top_tokens = _strip_template_angles(header_tokens)
    top_vals = [t.value for t in top_tokens]
    top_has_assign_eq = any(
        t.kind == "OP"
        and t.value == "="
        and not (idx > 0 and top_tokens[idx - 1].kind == "IDENT" and top_tokens[idx - 1].value == "operator")
        for idx, t in enumerate(top_tokens)
    )
    joined = " ".join(top_vals)
    if re.search(r"(?:^|\s)(?:inline\s+)?namespace\b", joined) and not top_has_assign_eq:
        return "ns"
    if len(top_vals) >= 2 and top_vals[0] == "extern" and top_tokens[1].kind == "STRING":
        return "ns"

    paren_depth = 0
    last_close_paren = -1
    first_open_paren = -1
    for idx, tok in enumerate(top_tokens):
        if tok.kind == "OP" and tok.value == "(":
            if first_open_paren < 0:
                first_open_paren = idx
            paren_depth += 1
        elif tok.kind == "OP" and tok.value == ")":
            paren_depth -= 1
            if paren_depth == 0:
                last_close_paren = idx
    if last_close_paren >= 0:
        # Constructor member brace-initializer: `Foo() : member{...} { ... }` has a top-level `:`
        # after `)` and ends with the member/base identifier (or `>`), not `)` / `}` / qualifier.
        has_ctor_colon = any(
            t.kind == "OP" and t.value == ":" for t in top_tokens[last_close_paren + 1:]
        )
        if has_ctor_colon:
            last_raw = header_tokens[-1]
            if (
                (last_raw.kind == "IDENT" and last_raw.value not in (
                    "const", "override", "final", "noexcept", "mutable", "volatile", "try"
                ))
                or (last_raw.kind == "OP" and last_raw.value in (">", ">>"))
            ):
                return "init"
        has_eq_before_paren = any(
            t.kind == "OP"
            and t.value == "="
            and not (i > 0 and top_tokens[i - 1].kind == "IDENT" and top_tokens[i - 1].value == "operator")
            for i, t in enumerate(top_tokens[:first_open_paren])
        )
        if not has_eq_before_paren:
            return "function"
        if any(t.kind == "OP" and t.value == "]" for t in top_tokens[:first_open_paren]):
            return "function"
    if vals[-1] == "try":
        return "function"
    for idx, tok in enumerate(top_tokens):
        if tok.kind == "IDENT" and tok.value == "enum" and not top_has_assign_eq:
            return "enum"
        if tok.kind == "IDENT" and tok.value in ("class", "struct", "union"):
            if idx > 0 and top_tokens[idx - 1].value in ("<", ","):
                continue
            if not top_has_assign_eq:
                return "class"
    return "init"


_NON_CAST_MACRO_GUARD_FUNCS = frozenset({
    "min", "max", "clamp", "swap", "abs", "fabs", "floor", "ceil", "round", "lround", "llround",
})


_TEMPLATE_QUERY_KWS = frozenset({
    "decltype", "sizeof", "alignof", "noexcept", "typeid", "typeof", "__typeof__",
})
_VALUE_EXPR_PREV_KWS = frozenset({
    "return", "co_return", "co_yield", "co_await", "throw", "case",
    "and", "or", "not", "xor", "bitand", "bitor", "compl",
})
_VALUE_EXPR_PREV_OPS = frozenset({
    "=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>=",
    "?", ":", "&&", "||", "==", "!=", "<=", ">=", "+", "-", "*", "/", "%", "&", "|", "^", "!", "~",
})


def _is_abstract_ptr_declarator(sub_tokens):
    """True when `sub_tokens` inside `(...)` of a C-style cast is an abstract ptr/ref/member-ptr declarator.

    Matches `(*)`, `(&)`, `(__cdecl*)`, `(WINAPI*)`, `(MyClass::*)`, `(*const)`, `(*(*)(int))`.
    Rejects expression arguments like `()`, `(1)`, `(*p)`, `(a, b)`.
    """
    if not sub_tokens:
        return False
    n = len(sub_tokens)
    i = 0
    saw_ptr = False
    while i < n:
        t = sub_tokens[i]
        if t.kind == "OP":
            if t.value in ("*", "&", "&&"):
                saw_ptr = True
                i += 1
                continue
            if t.value == "::":
                i += 1
                continue
            if t.value == "(":
                depth = 0
                k = i
                while k < n:
                    if sub_tokens[k].kind == "OP" and sub_tokens[k].value == "(":
                        depth += 1
                    elif sub_tokens[k].kind == "OP" and sub_tokens[k].value == ")":
                        depth -= 1
                        if depth == 0:
                            break
                    k += 1
                if depth != 0:
                    return False
                inner = sub_tokens[i + 1:k]
                if not saw_ptr:
                    if not _is_abstract_ptr_declarator(inner):
                        return False
                    saw_ptr = True
                # After seeing `*`, a trailing `(...)` can be a nested abstract declarator or param list
                i = k + 1
                continue
            if t.value == "[":
                if not saw_ptr:
                    return False
                depth = 0
                k = i
                while k < n:
                    if sub_tokens[k].kind == "OP" and sub_tokens[k].value == "[":
                        depth += 1
                    elif sub_tokens[k].kind == "OP" and sub_tokens[k].value == "]":
                        depth -= 1
                        if depth == 0:
                            break
                    k += 1
                if depth != 0:
                    return False
                i = k + 1
                continue
            return False
        elif t.kind == "IDENT":
            if t.value in _CALLING_CONV_SPECIFIERS or t.value in _DECL_SPECIFIERS:
                i += 1
                continue
            # Class/namespace qualifier before `::` (e.g. `MyClass::*`)
            if i + 1 < n and sub_tokens[i + 1].kind == "OP" and sub_tokens[i + 1].value == "::":
                i += 1
                continue
            return False
        else:
            return False
    return saw_ptr


def _is_named_cpp_cast_close(tokens, close_angle_idx):
    """True when `tokens[close_angle_idx]` (`>` or `>>`) closes `static_cast<...>` / `reinterpret_cast<...>` / etc."""
    if close_angle_idx < 2 or tokens[close_angle_idx].kind != "OP":
        return False
    val = tokens[close_angle_idx].value
    if val not in (">", ">>"):
        return False
    angle = 2 if val == ">>" else 1
    paren = 0
    pos = close_angle_idx - 1
    while pos >= 0 and angle > 0:
        t = tokens[pos]
        if t.kind == "OP":
            if t.value == ")":
                paren += 1
            elif t.value == "(":
                if paren > 0:
                    paren -= 1
            elif paren == 0:
                if t.value == ">":
                    angle += 1
                elif t.value == ">>":
                    angle += 2
                elif t.value == "<":
                    angle -= 1
                    if angle == 0:
                        return (
                            pos > 0
                            and tokens[pos - 1].kind == "IDENT"
                            and tokens[pos - 1].value in _NAMED_CPP_CAST_KWS
                        )
        pos -= 1
    return False


def _is_c_style_cast_tokens(inner_tokens):
    """True when `inner_tokens` (inside a closed `(...)`) represents a C-style type cast.

    Matches `(void)`, `(int)`, `(const char*)`, `(unsigned long)`, `(std::size_t)`,
    `(MyType&)`, `(const MyNs::Foo<int>*)`, `(decltype(0))`, `(const decltype(x)*)`,
    `(std::decay_t<decltype(0)>)`, `(void(*)())`, `(void(__cdecl*)(int))`, `(int(*)[4])`, etc.
    Returns False for parenthesized expressions like `(*fnPtr)`, `(getFn())`,
    `(obj.fn)`, `([&](int a){...})`, `(a < b ? fn1 : fn2)`, Windows macro-guard calls
    `(std::min)` / `(std::max)` / `(std::max<double>)`, function-pointer declarators
    `(__cdecl*)`, member-pointer declarators `(MyClass::*)`, or empty `()`.
    """
    if not inner_tokens:
        return False
    # Leading unary `*` (like `(*fnPtr)(a, b)`) is a dereference, NOT a type cast.
    if inner_tokens[0].kind == "OP" and inner_tokens[0].value != "::":
        return False
    saw_type_ident = False
    has_ptr_or_ref = False
    has_decl_kw = False
    saw_abstract_decl = False
    saw_param_list = False
    last_top_ident = None
    angle = 0
    n = len(inner_tokens)
    ti = 0
    while ti < n:
        tok = inner_tokens[ti]
        if tok.kind == "IDENT":
            if angle == 0 and tok.value in _CALLING_CONV_SPECIFIERS:
                # Standalone calling-convention declarator `(__cdecl*)` / `(WINAPI *fn)` is NOT a cast!
                return False
            if (
                angle == 0
                and tok.value in ("decltype", "typeof", "__typeof__")
                and ti + 1 < n
                and inner_tokens[ti + 1].kind == "OP"
                and inner_tokens[ti + 1].value == "("
            ):
                depth = 0
                k = ti + 1
                while k < n:
                    if inner_tokens[k].kind == "OP" and inner_tokens[k].value == "(":
                        depth += 1
                    elif inner_tokens[k].kind == "OP" and inner_tokens[k].value == ")":
                        depth -= 1
                        if depth == 0:
                            break
                    k += 1
                if depth != 0:
                    return False
                saw_type_ident = True
                has_decl_kw = True
                last_top_ident = tok.value
                ti = k + 1
                continue
            if angle == 0 and saw_param_list and tok.value == "noexcept":
                if ti + 1 < n and inner_tokens[ti + 1].kind == "OP" and inner_tokens[ti + 1].value == "(":
                    depth = 0
                    k = ti + 1
                    while k < n:
                        if inner_tokens[k].kind == "OP" and inner_tokens[k].value == "(":
                            depth += 1
                        elif inner_tokens[k].kind == "OP" and inner_tokens[k].value == ")":
                            depth -= 1
                            if depth == 0:
                                break
                        k += 1
                    if depth != 0:
                        return False
                    ti = k + 1
                    continue
                ti += 1
                continue
            saw_type_ident = True
            if angle == 0:
                last_top_ident = tok.value
                if tok.value in _DECL_QUALIFIERS:
                    has_decl_kw = True
            ti += 1
        elif tok.kind == "OP":
            if tok.value == "<":
                angle += 1
                ti += 1
            elif tok.value == ">":
                if angle <= 0:
                    return False
                angle -= 1
                ti += 1
            elif tok.value == ">>":
                if angle < 2:
                    return False
                angle -= 2
                ti += 1
            elif angle > 0:
                # Inside `<...>` template args: allow balanced `(...)`/`[...]` and non-ternary/non-stmt expr ops
                # so `(std::decay_t<decltype(0)>)` & `(std::enable_if_t<(sizeof(T) > 0), int>)` pass!
                if tok.value == "(":
                    depth = 0
                    k = ti
                    while k < n:
                        if inner_tokens[k].kind == "OP" and inner_tokens[k].value == "(":
                            depth += 1
                        elif inner_tokens[k].kind == "OP" and inner_tokens[k].value == ")":
                            depth -= 1
                            if depth == 0:
                                break
                        k += 1
                    if depth != 0:
                        return False
                    ti = k + 1
                elif tok.value == "[":
                    depth = 0
                    k = ti
                    while k < n:
                        if inner_tokens[k].kind == "OP" and inner_tokens[k].value == "[":
                            depth += 1
                        elif inner_tokens[k].kind == "OP" and inner_tokens[k].value == "]":
                            depth -= 1
                            if depth == 0:
                                break
                        k += 1
                    if depth != 0:
                        return False
                    ti = k + 1
                elif tok.value in (";", "{", "}", "=", "?", ":"):
                    return False
                else:
                    ti += 1
            elif tok.value == "::":
                # Member-pointer declarator `(MyClass::*)(...)` at top level is NOT a C-style cast
                if ti + 1 < n and inner_tokens[ti + 1].kind == "OP" and inner_tokens[ti + 1].value == "*":
                    return False
                ti += 1
            elif tok.value in ("*", "&", "&&"):
                has_ptr_or_ref = True
                ti += 1
            elif tok.value == "(" and saw_type_ident:
                depth = 0
                k = ti
                while k < n:
                    if inner_tokens[k].kind == "OP" and inner_tokens[k].value == "(":
                        depth += 1
                    elif inner_tokens[k].kind == "OP" and inner_tokens[k].value == ")":
                        depth -= 1
                        if depth == 0:
                            break
                    k += 1
                if depth != 0:
                    return False
                sub = inner_tokens[ti + 1:k]
                if not saw_abstract_decl:
                    if not _is_abstract_ptr_declarator(sub):
                        return False
                    saw_abstract_decl = True
                    has_ptr_or_ref = True
                else:
                    saw_param_list = True
                ti = k + 1
            elif tok.value == "[" and saw_type_ident:
                depth = 0
                k = ti
                while k < n:
                    if inner_tokens[k].kind == "OP" and inner_tokens[k].value == "[":
                        depth += 1
                    elif inner_tokens[k].kind == "OP" and inner_tokens[k].value == "]":
                        depth -= 1
                        if depth == 0:
                            break
                    k += 1
                if depth != 0:
                    return False
                has_ptr_or_ref = True
                ti = k + 1
            else:
                return False
        else:
            # NUMBER, STRING, CHAR outside template args cannot be a C-style type cast
            if angle <= 0:
                return False
            ti += 1
    if not saw_type_ident or angle != 0:
        return False
    if (not has_ptr_or_ref) and (not has_decl_kw) and last_top_ident in _NON_CAST_MACRO_GUARD_FUNCS:
        return False
    return True


def _match_template_angle(tokens, start_idx, outer_template_depth=0):
    """If tokens[start_idx] ('<') opens a template argument list, return index of matching '>'/'>>'; else None."""
    if start_idx <= 0 or tokens[start_idx].kind != "OP" or tokens[start_idx].value != "<":
        return None
    prev = tokens[start_idx - 1]
    if prev.kind != "IDENT":
        return None
    if prev.value in _CONTROL_KEYWORDS or (
        prev.value in _NON_DECL_IDENT_KEYWORDS and prev.value not in _TEMPLATE_PREFIX_KEYWORDS
    ):
        return None

    # Walk back across `A::B::prev` to see whether this `<` occurs in a pure value-expression context
    head_idx = start_idx - 1
    has_qual_prefix = False
    while head_idx >= 2 and tokens[head_idx - 1].kind == "OP" and tokens[head_idx - 1].value == "::":
        if tokens[head_idx - 2].kind == "IDENT":
            head_idx -= 2
            has_qual_prefix = True
        else:
            break
    if head_idx >= 1 and tokens[head_idx - 1].kind == "OP" and tokens[head_idx - 1].value == "::":
        head_idx -= 1
        has_qual_prefix = True
    head_prev = tokens[head_idx - 1] if head_idx > 0 else None
    in_value_expr = head_prev is not None and (
        (head_prev.kind == "IDENT" and head_prev.value in _VALUE_EXPR_PREV_KWS)
        or (head_prev.kind == "OP" and head_prev.value in _VALUE_EXPR_PREV_OPS)
    )

    depth = 0
    paren = 0
    query_paren_stack = []  # paren depths entered via `decltype`/`sizeof`/`alignof`/`noexcept`/`typeid`
    has_top_comma = False
    has_suspicious_call = False
    has_bare_group_paren = False
    has_type_kw_inside = False
    n = len(tokens)
    limit = min(n, start_idx + 120)

    def _valid_close(close_idx):
        if has_top_comma and has_suspicious_call:
            return False
        nxt = tokens[close_idx + 1] if close_idx + 1 < n else None
        if prev.value in _TEMPLATE_PREFIX_KEYWORDS:
            return True
        if nxt is None:
            return False
        if nxt.kind == "IDENT":
            return not in_value_expr
        if nxt.kind == "OP" and nxt.value == "(":
            if in_value_expr and has_top_comma:
                # Reject `return x < (a), (b) > (0);` while allowing `return std::make_pair<int, double>(1, 2.0);`
                if has_bare_group_paren and not has_type_kw_inside:
                    return False
                if not has_qual_prefix and not prev.value[0].isupper() and not has_type_kw_inside:
                    return False
            return True
        return nxt.kind == "OP" and nxt.value in (
            "::", "{", "*", "&", "&&", ",", ">", ">>", ")", "[", ";", "="
        )

    for k in range(start_idx, limit):
        t = tokens[k]
        if t.kind == "PREPROC":
            return None
        if t.kind == "IDENT":
            if depth == 1 and paren == 0 and t.value in _DECL_QUALIFIERS:
                has_type_kw_inside = True
        elif t.kind == "OP":
            in_query = bool(query_paren_stack)
            # Assignment/mutating/statement ops are NEVER valid in template args outside query parens (`decltype`/`noexcept`)!
            if not in_query and t.value in (
                ";", "{", "}", "=", "++", "--",
                "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>=",
            ):
                return None
            if paren == 0 and t.value in ("&&", "||", "==", "!=", "->", "."):
                return None
            if t.value == "(":
                prev_k = tokens[k - 1] if k > start_idx else None
                if prev_k is not None and prev_k.kind == "IDENT":
                    call_id = prev_k.value
                    if call_id in _TEMPLATE_QUERY_KWS:
                        query_paren_stack.append(paren + 1)
                    elif not in_query and depth == 1:
                        # Check calls at ANY paren depth inside `<...>` (catches `x < (a()), (b()) > y;`
                        # and `return x < (a()), (b()) > (0);` while preserving `size_t(Enum::Count)` & `bool(C::*)()`)!
                        pd = 0
                        m = k
                        while m < limit:
                            if tokens[m].kind == "OP" and tokens[m].value == "(":
                                pd += 1
                            elif tokens[m].kind == "OP" and tokens[m].value == ")":
                                pd -= 1
                                if pd == 0:
                                    break
                            m += 1
                        inner_p = tokens[k + 1:m] if pd == 0 else []
                        is_ptr_decl = pd == 0 and paren == 0 and _is_abstract_ptr_declarator(inner_p)
                        is_const_type_cast = (
                            pd == 0
                            and paren == 0
                            and call_id in _DECL_TYPE_KEYWORDS
                            and bool(inner_p)
                            and not any(x.kind == "OP" and x.value == "(" for x in inner_p)
                        )
                        if not is_ptr_decl and not is_const_type_cast:
                            has_suspicious_call = True
                elif not in_query and depth == 1 and paren == 0:
                    has_bare_group_paren = True
                paren += 1
            elif t.value == ")":
                if paren == 0:
                    return None
                if query_paren_stack and query_paren_stack[-1] == paren:
                    query_paren_stack.pop()
                paren -= 1
            elif paren == 0:
                if t.value == "<":
                    depth += 1
                elif t.value == "," and depth == 1:
                    has_top_comma = True
                elif t.value == ">":
                    depth -= 1
                    if depth == 0:
                        return k if _valid_close(k) else None
                elif t.value == ">>":
                    if depth >= 2:
                        depth -= 2
                        if depth == 0:
                            return k if _valid_close(k) else None
                    else:
                        if outer_template_depth <= 0:
                            return None
                        if has_top_comma and has_suspicious_call:
                            return None
                        return k
    return None


def _is_declarator_continuation(tokens, start_idx, allow_paren_init=True):
    """True when `tokens[start_idx:]` (immediately after `,`) starts a valid C++ declarator segment.

    Accepts `y = 2`, `*q = nullptr`, `* const q`, `&s = y`, `G[3]`, `file[MAX_PATH]{}`,
    `q(2)` (only when `allow_paren_init` is True and args are non-empty).
    Rejects calls/expressions like `a()`, `obj.f()`, `p->f()`, `ns::f()`, `++x`, `a + b`.
    """
    n = len(tokens)
    i = start_idx
    while i < n and tokens[i].kind == "PREPROC":
        i += 1
    # Skip optional `[[...]]` attributes
    while (
        i + 1 < n
        and tokens[i].kind == "OP"
        and tokens[i].value == "["
        and tokens[i + 1].kind == "OP"
        and tokens[i + 1].value == "["
    ):
        bd = 0
        while i < n:
            if tokens[i].kind == "OP" and tokens[i].value == "[":
                bd += 1
            elif tokens[i].kind == "OP" and tokens[i].value == "]":
                bd -= 1
                if bd == 0:
                    i += 1
                    break
            i += 1
        else:
            return False
    # Skip leading `*`, `&`, `&&`, `const`, `volatile`, `__restrict`
    saw_ptr_prefix = False
    while i < n:
        t = tokens[i]
        if t.kind == "OP" and t.value in ("*", "&", "&&"):
            saw_ptr_prefix = True
            i += 1
            continue
        if t.kind == "IDENT" and t.value in ("const", "volatile", "restrict", "__restrict"):
            i += 1
            continue
        break
    if i >= n:
        return False
    name_tok = tokens[i]
    if name_tok.kind != "IDENT":
        return False
    if name_tok.value in _DECL_QUALIFIERS or name_tok.value in _NON_DECL_IDENT_KEYWORDS:
        return False
    i += 1
    # Skip optional balanced array bounds `[...]`
    while i < n and tokens[i].kind == "OP" and tokens[i].value == "[":
        bd = 0
        j = i
        while j < n:
            if tokens[j].kind == "OP":
                if tokens[j].value in (";", "{", "}"):
                    return False
                if tokens[j].value == "[":
                    bd += 1
                elif tokens[j].value == "]":
                    bd -= 1
                    if bd == 0:
                        break
            j += 1
        if bd != 0:
            return False
        i = j + 1
    if i >= n:
        return True
    nxt = tokens[i]
    if nxt.kind == "OP":
        if nxt.value in (",", ";", ")", "=", "{"):
            return True
        if nxt.value == "(":
            # Reject 0-arg calls `a()` unconditionally; require `allow_paren_init` or pointer prefix for `q(1)`
            if not (allow_paren_init or saw_ptr_prefix):
                return False
            if i + 1 < n and tokens[i + 1].kind == "OP" and tokens[i + 1].value == ")":
                return False
            return True
    return False


def _is_declaration_statement(stmt_tokens, next_tokens=None, next_idx=0):
    """True when stmt_tokens (inside a function body or for-init) is a variable/type declaration.

    Hardened against expression disguises (`true && a(), b()`, `x * y, a()`,
    `TRUE & FALSE, a(), b()`, `X * y, a(), b()`, `void(a()), b()`, `int{0}, a()`,
    `sizeof x, a()`, `new Foo(), a()`, `not a(), b()`, `x and a(), b()`,
    `for (x && a(), b(); ...)`) while allowing C-array multi-decls
    (`double R[3], G[3], B[3], W[3];`) and global-qualified types (`::Dejudder::Planes a, b;`).
    """
    if not stmt_tokens:
        return False
    i = 0
    n = len(stmt_tokens)
    # Skip leading C++11 attributes `[[...]]` if present
    while (
        i + 1 < n
        and stmt_tokens[i].kind == "OP"
        and stmt_tokens[i].value == "["
        and stmt_tokens[i + 1].kind == "OP"
        and stmt_tokens[i + 1].value == "["
    ):
        bd = 0
        while i < n:
            if stmt_tokens[i].kind == "OP" and stmt_tokens[i].value == "[":
                bd += 1
            elif stmt_tokens[i].kind == "OP" and stmt_tokens[i].value == "]":
                bd -= 1
                if bd == 0:
                    i += 1
                    break
            i += 1
        else:
            return False
    if i >= n:
        return False
    # Allow leading `::` for global-qualified types (`::Dejudder::Planes b, c;`)
    if stmt_tokens[i].kind == "OP" and stmt_tokens[i].value == "::":
        i += 1
        if i >= n:
            return False
    first = stmt_tokens[i]
    if first.kind != "IDENT":
        return False
    if first.value in _NON_DECL_IDENT_KEYWORDS:
        return False
    if first.value in ("using", "typedef", "friend", "static_assert"):
        return True

    start_i = i
    saw_spec_kw = False
    saw_type_kw = False
    non_qual_words = 0
    last_ident_is_decl_name = False
    saw_ptr_or_ref = None  # None, "*", "&", "&&"
    saw_scope_or_tmpl = False
    saw_array = False
    term_op = None

    def _has_valid_declarator():
        if not last_ident_is_decl_name:
            return False
        if saw_type_kw:
            return non_qual_words >= 1
        return non_qual_words >= 2

    while i < n:
        t = stmt_tokens[i]
        if t.kind == "OP":
            if t.value in ("=", ",", ";", "{"):
                term_op = t.value
                break
            if t.value == "(":
                if not _has_valid_declarator():
                    return False
                saw_decl_kw = saw_spec_kw or saw_type_kw
                # `x && a()` or `x * f()` without a declaration keyword is ALWAYS an expression, not a decl!
                if saw_ptr_or_ref is not None and not saw_decl_kw:
                    return False
                if next_tokens is not None and not _is_declarator_continuation(
                    next_tokens, next_idx, allow_paren_init=(saw_decl_kw or saw_ptr_or_ref is None)
                ):
                    return False
                return True
            if t.value == "[":
                # C-array declarator bounds (`double R[3], G[3];`, `double m[3][3], n[3][3];`)
                # are ONLY valid after a real non-qualifier declarator identifier has been seen!
                if not _has_valid_declarator():
                    return False
                bd = 0
                j = i
                while j < n:
                    if stmt_tokens[j].kind == "OP":
                        if stmt_tokens[j].value in (";", "{", "}"):
                            return False
                        if stmt_tokens[j].value == "[":
                            bd += 1
                        elif stmt_tokens[j].value == "]":
                            bd -= 1
                            if bd == 0:
                                break
                    j += 1
                if bd != 0:
                    return False
                saw_array = True
                i = j + 1
                continue
            if saw_array:
                return False
            if t.value == "<":
                end = _match_template_angle(stmt_tokens, i)
                if end is not None:
                    saw_scope_or_tmpl = True
                    last_ident_is_decl_name = False
                    i = end + 1
                    continue
                return False
            if t.value == "::":
                saw_scope_or_tmpl = True
                last_ident_is_decl_name = False
                i += 1
                continue
            if t.value in ("*", "&", "&&"):
                if saw_type_kw or non_qual_words >= 1:
                    saw_ptr_or_ref = t.value
                    last_ident_is_decl_name = False
                    i += 1
                    continue
                return False
            return False
        elif t.kind == "IDENT":
            if saw_array:
                return False
            if t.value in _NON_DECL_IDENT_KEYWORDS:
                return False
            if t.value in _DECL_SPECIFIERS:
                saw_spec_kw = True
                last_ident_is_decl_name = False
            elif t.value in _DECL_TYPE_KEYWORDS:
                saw_type_kw = True
                last_ident_is_decl_name = False
            else:
                after_scope = (i > start_i and stmt_tokens[i - 1].kind == "OP" and stmt_tokens[i - 1].value == "::")
                if not after_scope:
                    non_qual_words += 1
                last_ident_is_decl_name = not after_scope
            i += 1
        else:
            return False

    if not _has_valid_declarator():
        return False

    saw_decl_kw = saw_spec_kw or saw_type_kw
    if next_tokens is not None and not _is_declarator_continuation(
        next_tokens, next_idx, allow_paren_init=(saw_decl_kw or saw_ptr_or_ref is None)
    ):
        return False

    if saw_decl_kw:
        return True
    if saw_ptr_or_ref is None:
        # Two adjacent non-qualifier identifiers (`Foo a`, `std::string s`, `ErrVal lms[3]`)
        # cannot be a binary op in C++.
        return True
    # Without a declaration keyword, `IDENT1 (*|&|&&) IDENT2`:
    # - Local lvalue `&` and rvalue `&&` refs MUST be initialized (`=` or `{`); uninitialized `A & B,` is
    #   invalid C++ as a declaration and is ALWAYS bitwise-AND!
    # - `*` without `=` or `{` requires a genuinely type-shaped LHS (::, <...>, *_t, or PascalCase — NOT `X` / `TRUE`)
    if saw_ptr_or_ref in ("&", "&&"):
        return term_op in ("=", "{")
    if term_op in ("=", "{"):
        return True
    first_name = first.value
    is_pascal_case = len(first_name) >= 2 and first_name[0].isupper() and not first_name.isupper()
    looks_like_type = saw_scope_or_tmpl or is_pascal_case or first_name.endswith("_t")
    return looks_like_type


# ---------------------------------------------------------------------------
# Macro Extraction & Bill-Local Macro Body Analyzer
# ---------------------------------------------------------------------------

def _is_stuffing_macro(is_func_like, raw_body):
    """Section 11.2.B MACRO-STUFFING predicate for a VP-authored macro."""
    body = strip_cpp_comments_and_strings(raw_body or "", keep_strings=False)
    if is_func_like:
        return True
    if re.search(r"[;{}?,]", body):
        return True
    if _STUFF_CALL_RE.search(body):
        return True
    return False


def _propagate_stuffing_aliases(all_defs):
    """Fixed-point closure of `stuffing` across macro alias chains (`#define VPV_ALIAS VPV_DO_STUFF`).

    `all_defs` maps macro name -> list of definition dicts (`func_like`, `body`, `stuffing`, ...).
    Returns `{name: info}` for every stuffing macro (direct or transitive alias), setting
    `func_like = False` on object-like aliases so both `VPV_ALIAS(1);` and `VPV_FIELDS_ALIAS;`
    are caught under MACRO-STUFFING.
    """
    stuffing = {}
    body_refs = {}  # name -> list of (def_dict, set_of_ident_refs)
    for name, defs in all_defs.items():
        per_def = []
        for d in defs:
            b_ns = strip_cpp_comments_and_strings(d.get("body") or "", keep_strings=False)
            refs = set(_IDENT_RE.findall(b_ns))
            refs.discard(name)
            per_def.append((d, refs))
            if d.get("stuffing"):
                if name not in stuffing:
                    stuffing[name] = dict(d)
                elif not d.get("func_like"):
                    stuffing[name]["func_like"] = False
        body_refs[name] = per_def

    changed = True
    while changed:
        changed = False
        for name, per_def in body_refs.items():
            if name in stuffing:
                if stuffing[name].get("func_like"):
                    for d, refs in per_def:
                        if not d.get("func_like") and (refs & stuffing.keys()):
                            stuffing[name]["func_like"] = False
                            changed = True
                            break
                continue
            chosen = None
            for d, refs in per_def:
                if refs & stuffing.keys():
                    chosen = d
                    if not d.get("func_like"):
                        break
            if chosen is not None:
                entry = dict(chosen)
                entry["stuffing"] = True
                if not chosen.get("func_like"):
                    entry["func_like"] = False
                stuffing[name] = entry
                changed = True
    return stuffing


def collect_macros_from_text(text):
    """Comment/raw-string-safe macro extraction with intra-file alias closure: {name: {...}}."""
    out = {}
    all_defs = collections.defaultdict(list)
    _nc, _ns, preproc_by_line, _pp_set = strip_cpp_and_extract_preproc(text or "")
    for start_no, directive in sorted(preproc_by_line.items()):
        m = _DEFINE_RE.match(directive)
        if not m:
            continue
        name = m.group(1)
        func_like = bool(m.group(2))
        rest = m.group(3)
        if func_like:
            rp = rest.find(")")
            body = rest[rp + 1:].strip() if rp >= 0 else ""
        else:
            body = rest.strip()
        entry = {
            "func_like": func_like,
            "body": body,
            "line": start_no,
            "stuffing": _is_stuffing_macro(func_like, body),
        }
        all_defs[name].append(entry)
        out[name] = entry
    closed = _propagate_stuffing_aliases(all_defs)
    for name, sinfo in closed.items():
        out[name]["stuffing"] = True
        if not sinfo["func_like"]:
            out[name]["func_like"] = False
    return out


def _analyze_local_define_body(body_text, rel_path, define_line, vp_macros=None, bill_macros=None):
    """Analyze a Bill-local #define replacement list for hidden statements and anti-gaming cheats.

    Also detects indirection/aliasing of VP-authored stuffing macros (`#define W() VPV_DO_STUFF(1)`
    or `#define W VPV_DO_STUFF`, fixes #727 BLOCKER-2).
    Returns (exec_stmts, ends_with_semi_or_brace, violations).
    """
    stripped = (body_text or "").strip()
    if not stripped:
        return 0, False, []
    body_ns = strip_cpp_comments_and_strings(stripped, keep_strings=False).strip()

    viols = []
    # Check for ANY direct invocation or bare alias reference to a VP-authored stuffing macro!
    if vp_macros:
        bill_owned = set(bill_macros or ())
        vp_refs = sorted({
            m.group(0)
            for m in re.finditer(r"\b[A-Za-z_]\w*\b", body_ns)
            if m.group(0) in vp_macros and m.group(0) not in bill_owned
        })
        if vp_refs:
            viols.append({
                "gate": "MACRO-STUFFING",
                "file": rel_path,
                "line": define_line,
                "detail": "Bill-local #define references VP-authored macro %s" % ", ".join(vp_refs),
            })

    # Check whether the body is a pure value/constant expression with no statements/calls/comma/ternary.
    has_code_stuff = bool(
        re.search(r"[;{}?,]", body_ns)
        or _STUFF_CALL_RE.search(body_ns)
        or re.search(r"\b(?:if|else|for|while|do|switch|try|catch|return)\b", body_ns)
    )
    if not has_code_stuff:
        return 0, False, viols

    ends_terminated = body_ns.endswith((";", "}"))
    # Append ';' if the replacement has a trailing unterminated expression (e.g. `a(), b(), c()` or `a(); b()`).
    synthetic_body = stripped if ends_terminated else (stripped + ";")
    wrapped = "void __vpv_macro_body__() {\n" + synthetic_body + "\n}\n"
    res = analyze_cpp_text(
        wrapped,
        rel_path=rel_path,
        target_lines=None,
        check_anti_gaming=True,
        check_overlong=False,
    )
    # Propagate COMMA-OR-TERNARY-STUFFING violations onto the #define's originating line.
    for v in res["violations"]:
        if v["gate"] == "COMMA-OR-TERNARY-STUFFING":
            viols.append({
                "gate": v["gate"],
                "file": rel_path,
                "line": define_line,
                "detail": "inside Bill-local #define body: " + v["detail"],
            })
    return res["exec_stmts"], ends_terminated, viols


# ---------------------------------------------------------------------------
# Statement Counter & Per-File Anti-Gaming Analyzer
# ---------------------------------------------------------------------------

def analyze_cpp_text(
    text,
    rel_path="<memory>",
    target_lines=None,
    check_anti_gaming=True,
    check_overlong=True,
    vp_macros=None,
    bill_macros=None,
    scan_only_function_bodies=False,
    initial_scope="ns",
):
    """Analyze a C++ file (or diff lines `target_lines`) for statement counts & anti-gaming gates."""
    raw_lines = (text or "").splitlines()
    nc_text, ns_text, _preproc_map, _pp_lines = strip_cpp_and_extract_preproc(text or "")
    no_comments_lines = nc_text.splitlines()
    no_str_lines = ns_text.splitlines()
    tokens = tokenize_cpp(text or "")

    def line_selected(lineno):
        return target_lines is None or lineno in target_lines

    exec_stmts = 0
    directives = 0
    decls = 0
    macro_expanded_exec_stmts = 0
    call_sites = 0
    violations = []
    local_added_defines = {}  # name -> {'func_like', 'exec_stmts', 'ends_terminated', 'line'}

    # 1. Count call_sites on selected lines (ignoring comments)
    for lineno, nc_ln in enumerate(no_comments_lines, 1):
        if not line_selected(lineno):
            continue
        calls = _HOOK_CALL_RE.findall(nc_ln)
        if calls:
            call_sites += len(calls)
        elif lineno <= len(raw_lines) and _HOOK_COMMENT_RE.search(raw_lines[lineno - 1]):
            code_part = no_str_lines[lineno - 1] if lineno <= len(no_str_lines) else ""
            if not code_part.lstrip().startswith("#") and "(" in code_part and ";" in code_part:
                call_sites += 1

    # 2. Walk token stream with per-block saved delimiter state (fixes BLOCKER-1 lambdas-in-parens!)
    scope_stack = [initial_scope if initial_scope in ("ns", "class", "function") else "ns"]
    brace_is_do_body = []
    block_state_stack = []

    header_tokens = []
    stmt_tokens = []
    stmt_has_selected = False
    # Unified innermost delimiter stack: entries are ("paren", tag, open_tok_idx) or ("bracket", tag, open_tok_idx)
    delim_stack = []
    paren_depth = 0
    for_header_semis = []
    for_clause_tokens = []  # parallel list of token lists for each active for_header's current clause
    last_closed_paren_tokens = []
    template_stack = []  # entries: (end_k, open_ddepth)
    expect_for_paren = False
    expect_do_while_semi = False
    ternary_stack = []
    seen_class_header_lines = set()

    per_line_tokens = collections.defaultdict(list)
    function_body_lines = set()

    def current_scope():
        return scope_stack[-1] if scope_stack else "ns"

    def in_function_scope():
        return any(s == "function" for s in scope_stack)

    def current_delim_depth():
        return len(delim_stack)

    def innermost_delim():
        return delim_stack[-1] if delim_stack else None

    def finalize_ternary(entry, end_line):
        if not check_anti_gaming:
            return
        if not line_selected(entry["line"]) and not line_selected(end_line) and not entry.get("any_selected"):
            return
        if entry["has_comma"]:
            violations.append({
                "gate": "COMMA-OR-TERNARY-STUFFING",
                "file": rel_path,
                "line": entry["line"],
                "detail": "ternary branch contains comma-operator side-effect packing",
            })
        elif entry["max_depth"] > 1 and entry["has_call"]:
            violations.append({
                "gate": "COMMA-OR-TERNARY-STUFFING",
                "file": rel_path,
                "line": entry["line"],
                "detail": "nested ternary (depth=%d) with function call(s) in branches" % entry["max_depth"],
            })
        elif entry["bare_stmt"] and entry["has_call"]:
            violations.append({
                "gate": "COMMA-OR-TERNARY-STUFFING",
                "file": rel_path,
                "line": entry["line"],
                "detail": "bare statement-level ternary invoking function call(s)",
            })

    def flush_ternaries(end_line):
        while ternary_stack:
            finalize_ternary(ternary_stack.pop(), end_line)

    def flush_ternaries_at_or_above(end_line, ddepth, sdepth, only_false=False, include_equal=False):
        while ternary_stack:
            top = ternary_stack[-1]
            if (top["ddepth"], top["sdepth"]) > (ddepth, sdepth):
                finalize_ternary(ternary_stack.pop(), end_line)
            elif (top["ddepth"], top["sdepth"]) == (ddepth, sdepth) and (include_equal or (only_false and top["phase"] == "false")):
                finalize_ternary(ternary_stack.pop(), end_line)
            else:
                break

    n_toks = len(tokens)
    idx = 0
    while idx < n_toks:
        tok = tokens[idx]
        ln = tok.line
        in_fn = in_function_scope()
        if in_fn:
            function_body_lines.add(ln)

        # Preprocessor directive token
        if tok.kind == "PREPROC":
            if line_selected(ln) and _PREPROC_DIRECTIVE_RE.match(tok.value):
                directives += 1
                dm = _DEFINE_RE.match(tok.value)
                if dm:
                    dname = dm.group(1)
                    func_like = bool(dm.group(2))
                    rest = dm.group(3)
                    if func_like:
                        rp = rest.find(")")
                        body = rest[rp + 1:].strip() if rp >= 0 else ""
                    else:
                        body = rest.strip()
                    expanded, ends_term, bviols = _analyze_local_define_body(
                        body, rel_path, ln, vp_macros=vp_macros, bill_macros=bill_macros
                    )
                    if check_anti_gaming and bviols:
                        violations.extend(bviols)
                    if expanded > 0:
                        local_added_defines[dname] = {
                            "func_like": func_like,
                            "exec_stmts": expanded,
                            "ends_terminated": ends_term,
                            "line": ln,
                        }
            idx += 1
            continue

        # Record physical-line token with block-local paren_depth (so lambdas inside parens get pdepth=0!)
        per_line_tokens[ln].append((tok, paren_depth, current_scope(), in_fn))

        if template_stack:
            template_stack = [entry for entry in template_stack if entry[0] != idx]

        if line_selected(ln):
            stmt_has_selected = True

        # Track template '<' (pass outer template depth & record opening delim depth)
        if tok.kind == "OP" and tok.value == "<" and in_fn:
            end_k = _match_template_angle(tokens, idx, outer_template_depth=len(template_stack))
            if end_k is not None:
                template_stack.append((end_k, current_delim_depth()))

        # Track brackets '[' / ']' (distinguish subscript `arr[...]`, `"x"[...]`, `'\0'[...]`, `0[...]` vs
        # lambda capture `[a, b]` and C++17 structured bindings `auto [a, b]`)
        if tok.kind == "OP" and tok.value == "[":
            prev = tokens[idx - 1] if idx > 0 else None
            is_subscript = prev is not None and (
                (prev.kind == "IDENT" and prev.value not in _NON_SUBSCRIPT_KEYWORDS)
                or prev.kind in ("STRING", "NUMBER", "CHAR")
                or (prev.kind == "OP" and prev.value in (")", "]", "}"))
            )
            delim_stack.append(("bracket", "subscript" if is_subscript else "capture", idx))
            if for_clause_tokens:
                for_clause_tokens[-1].append(tok)
            header_tokens.append(tok)
            stmt_tokens.append(tok)
            idx += 1
            continue

        if tok.kind == "OP" and tok.value == "]":
            if delim_stack and delim_stack[-1][0] == "bracket":
                delim_stack.pop()
            flush_ternaries_at_or_above(ln, current_delim_depth(), len(scope_stack), only_false=False)
            if for_clause_tokens:
                for_clause_tokens[-1].append(tok)
            header_tokens.append(tok)
            stmt_tokens.append(tok)
            idx += 1
            continue

        # Track parentheses '(' / ')' (C-style cast & named C++ cast detection!)
        if tok.kind == "OP" and tok.value == "(":
            prev = tokens[idx - 1] if idx > 0 else None
            if expect_for_paren:
                delim_stack.append(("paren", "for_header", idx))
                for_header_semis.append(0)
                for_clause_tokens.append([])
                expect_for_paren = False
            elif prev is not None and prev.kind == "IDENT" and prev.value not in _NON_CALL_PAREN_KEYWORDS:
                delim_stack.append(("paren", "call_or_params", idx))
                if in_fn and ternary_stack:
                    for entry in ternary_stack:
                        entry["has_call"] = True
            elif prev is not None and prev.kind == "OP" and prev.value in (">", ">>"):
                # Named C++ cast `static_cast<T>(...)` / `reinterpret_cast<T>(...)` is GROUPING, not a call!
                if _is_named_cpp_cast_close(tokens, idx - 1):
                    delim_stack.append(("paren", "grouping", idx))
                elif prev.value == ">":
                    delim_stack.append(("paren", "call_or_params", idx))
                    if in_fn and ternary_stack:
                        for entry in ternary_stack:
                            entry["has_call"] = True
                else:
                    # `>>` closing a nested template call like `make<std::pair<int, int>>(a, b)`
                    delim_stack.append(("paren", "call_or_params", idx))
                    if in_fn and ternary_stack:
                        for entry in ternary_stack:
                            entry["has_call"] = True
            elif prev is not None and prev.kind == "OP" and prev.value == "]":
                delim_stack.append(("paren", "call_or_params", idx))
                if in_fn and ternary_stack:
                    for entry in ternary_stack:
                        entry["has_call"] = True
            elif prev is not None and prev.kind == "OP" and prev.value == ")":
                # C-style cast `(void)(a(), b())` or `(decltype(0))(a(), b())` is GROUPING, NOT a call!
                if _is_c_style_cast_tokens(last_closed_paren_tokens):
                    delim_stack.append(("paren", "grouping", idx))
                else:
                    delim_stack.append(("paren", "call_or_params", idx))
                    if in_fn and ternary_stack:
                        for entry in ternary_stack:
                            entry["has_call"] = True
            elif (
                prev is not None
                and prev.kind == "OP"
                and prev.value == "("
                and delim_stack
                and delim_stack[-1][0] == "paren"
                and delim_stack[-1][1] == "call_or_params"
                and delim_stack[-1][2] > 0
                and tokens[delim_stack[-1][2] - 1].kind == "IDENT"
                and tokens[delim_stack[-1][2] - 1].value in _DOUBLE_PAREN_LOG_MACROS
            ):
                # DirectShow double-paren debug log macro `DbgLog((LOG_TRACE, 1, TEXT(...), arg))`
                delim_stack.append(("paren", "call_or_params", idx))
            else:
                delim_stack.append(("paren", "grouping", idx))
            paren_depth += 1
            if for_clause_tokens and delim_stack[-1][1] != "for_header":
                for_clause_tokens[-1].append(tok)
            header_tokens.append(tok)
            stmt_tokens.append(tok)
            idx += 1
            continue

        if tok.kind == "OP" and tok.value == ")":
            closed_ctrl_header = False
            if delim_stack and delim_stack[-1][0] == "paren":
                _, ptag, open_idx = delim_stack.pop()
                last_closed_paren_tokens = tokens[open_idx + 1:idx]
                if ptag == "for_header" and for_header_semis:
                    for_header_semis.pop()
                    for_clause_tokens.pop()
                    closed_ctrl_header = True
                elif (
                    ptag == "grouping"
                    and open_idx > 0
                    and tokens[open_idx - 1].kind == "IDENT"
                    and tokens[open_idx - 1].value in ("if", "while", "switch", "catch")
                ):
                    closed_ctrl_header = True
            else:
                last_closed_paren_tokens = []
            paren_depth = max(0, paren_depth - 1)
            flush_ternaries_at_or_above(ln, current_delim_depth(), len(scope_stack), only_false=False)
            if for_clause_tokens:
                for_clause_tokens[-1].append(tok)
            header_tokens.append(tok)
            if closed_ctrl_header and paren_depth == 0 and not delim_stack:
                stmt_tokens = []
                stmt_has_selected = False
            else:
                stmt_tokens.append(tok)
            idx += 1
            continue

        # Track braces '{' / '}' — save & reset delimiter state for non-init blocks (BLOCKER-1!)
        if tok.kind == "OP" and tok.value == "{":
            parent_sc = current_scope()
            kind = _classify_open_brace(header_tokens, parent_sc)
            if kind in ("class", "enum") and header_tokens:
                head_lines = {t.line for t in header_tokens if line_selected(t.line)}
                for hl in sorted(head_lines):
                    if hl not in seen_class_header_lines:
                        seen_class_header_lines.add(hl)
                        decls += 1
            was_do = bool(header_tokens and header_tokens[-1].kind == "IDENT" and header_tokens[-1].value == "do")
            scope_stack.append(kind)
            brace_is_do_body.append(was_do)
            if kind != "init":
                # Save outer block/expression state so a lambda inside `(...)` starts at paren_depth=0!
                elem_here = _trailing_expr_tokens(header_tokens)
                is_expr_block = (
                    kind == "function"
                    and (
                        paren_depth > 0
                        or bool(delim_stack)
                        or parent_sc == "init"
                        or _starts_like_lambda(elem_here)
                        or _has_trailing_return_arrow(elem_here)
                    )
                )
                block_state_stack.append((
                    delim_stack,
                    paren_depth,
                    for_header_semis,
                    for_clause_tokens,
                    ternary_stack,
                    stmt_tokens,
                    stmt_has_selected,
                    expect_for_paren,
                    expect_do_while_semi,
                    last_closed_paren_tokens,
                    header_tokens,
                    is_expr_block,
                ))
                header_tokens = []
                delim_stack = []
                paren_depth = 0
                for_header_semis = []
                for_clause_tokens = []
                ternary_stack = []
                stmt_tokens = []
                stmt_has_selected = False
                expect_for_paren = False
                expect_do_while_semi = False
                last_closed_paren_tokens = []
            else:
                delim_stack.append(("brace", "init", idx))
                if for_clause_tokens:
                    for_clause_tokens[-1].append(tok)
                header_tokens.append(tok)
                stmt_tokens.append(tok)
            idx += 1
            continue

        if tok.kind == "OP" and tok.value == "}":
            popped_scope = scope_stack.pop() if len(scope_stack) > 1 else "ns"
            was_do = brace_is_do_body.pop() if brace_is_do_body else False
            if popped_scope == "init":
                if delim_stack and delim_stack[-1][0] == "brace":
                    delim_stack.pop()
                flush_ternaries_at_or_above(ln, current_delim_depth(), len(scope_stack), only_false=False)
                if for_clause_tokens:
                    for_clause_tokens[-1].append(tok)
                header_tokens.append(tok)
                stmt_tokens.append(tok)
            else:
                flush_ternaries(ln)
                if block_state_stack:
                    (
                        delim_stack,
                        paren_depth,
                        for_header_semis,
                        for_clause_tokens,
                        ternary_stack,
                        stmt_tokens,
                        stmt_has_selected,
                        expect_for_paren,
                        expect_do_while_semi,
                        last_closed_paren_tokens,
                        saved_header_tokens,
                        is_expr_block,
                    ) = block_state_stack.pop()
                    if is_expr_block:
                        header_tokens = saved_header_tokens + [Token("OP", "{", ln, tok.col), tok]
                        if line_selected(ln):
                            stmt_has_selected = True
                    else:
                        header_tokens = []
                        stmt_tokens = []
                        stmt_has_selected = False
                else:
                    header_tokens = []
                    stmt_tokens = []
                    stmt_has_selected = False
                if was_do:
                    expect_do_while_semi = True
            idx += 1
            continue

        # Control-flow keywords (Rule S2) inside function/lambda bodies
        if tok.kind == "IDENT" and tok.value in _CONTROL_KEYWORDS and in_fn and paren_depth == 0 and not delim_stack:
            kw = tok.value
            if kw == "else":
                nxt = tokens[idx + 1] if idx + 1 < n_toks else None
                if nxt is not None and nxt.kind == "IDENT" and nxt.value == "if":
                    header_tokens.append(tok)
                    stmt_tokens.append(tok)
                    idx += 1
                    continue
                if line_selected(ln):
                    exec_stmts += 1
            elif kw == "if":
                prev = tokens[idx - 1] if idx > 0 else None
                prev_else_selected = (
                    prev is not None and prev.kind == "IDENT" and prev.value == "else" and line_selected(prev.line)
                )
                if line_selected(ln) or prev_else_selected:
                    exec_stmts += 1
            elif kw == "for":
                expect_for_paren = True
                if line_selected(ln):
                    exec_stmts += 1
            elif kw == "while":
                if line_selected(ln):
                    exec_stmts += 1
            else:
                if line_selected(ln):
                    exec_stmts += 1
            header_tokens.append(tok)
            stmt_tokens.append(tok)
            idx += 1
            continue

        # Semicolon ';' (Rule S1 / Rule S4)
        if tok.kind == "OP" and tok.value == ";":
            top_d = innermost_delim()
            if top_d is not None and top_d[0] == "paren" and top_d[1] == "for_header":
                flush_ternaries_at_or_above(ln, current_delim_depth(), len(scope_stack), include_equal=True)
                if for_header_semis:
                    for_header_semis[-1] += 1
                    for_clause_tokens[-1] = []
                header_tokens.append(tok)
                stmt_tokens.append(tok)
                idx += 1
                continue
            if not delim_stack:
                flush_ternaries(ln)
                non_empty = any(
                    not (t.kind == "OP" and t.value in ("{", "}", ";"))
                    for t in stmt_tokens
                )
                if non_empty and stmt_has_selected:
                    if expect_do_while_semi:
                        expect_do_while_semi = False
                    elif in_fn:
                        exec_stmts += 1
                    else:
                        decls += 1
                else:
                    expect_do_while_semi = False
                header_tokens = []
                stmt_tokens = []
                stmt_has_selected = False
                idx += 1
                continue

        # Comma ',' check (Rule S1 for-header + Rule G4 COMMA-OR-TERNARY-STUFFING across ALL contexts!)
        if tok.kind == "OP" and tok.value == "," and in_fn:
            cur_ddepth = current_delim_depth()
            cur_sdepth = len(scope_stack)
            # Only commas at the exact opening delim depth of an active template `<...>` are template
            # argument separators; commas inside nested grouping parens `Foo<(a(), b())>` MUST still be checked!
            in_template_arg_list = any(open_dd == cur_ddepth for _, open_dd in template_stack)
            if not in_template_arg_list:
                # In C++, `cond ? expr : assign_expr` parses a full comma-expression between `?` and `:`.
                # Check active `phase == "true"` ternary at current depth BEFORE allowing decl/arg/init/capture!
                active_true_ternaries = [
                    ent for ent in ternary_stack
                    if ent["phase"] == "true" and (ent["ddepth"], ent["sdepth"]) == (cur_ddepth, cur_sdepth)
                ]
                top_d = innermost_delim()
                cur_sc = current_scope()
                if active_true_ternaries:
                    for ent in active_true_ternaries:
                        ent["has_comma"] = True
                        if line_selected(ln):
                            ent["any_selected"] = True
                    if top_d is not None and top_d[0] == "paren" and top_d[1] == "for_header":
                        if line_selected(ln):
                            exec_stmts += 1
                elif top_d is not None:
                    dkind, dtag, _ = top_d
                    if dkind == "paren" and dtag == "call_or_params":
                        flush_ternaries_at_or_above(ln, cur_ddepth, cur_sdepth, only_false=True)
                    elif dkind == "paren" and dtag == "for_header":
                        flush_ternaries_at_or_above(ln, cur_ddepth, cur_sdepth, only_false=True)
                        semi_cnt = for_header_semis[-1] if for_header_semis else 0
                        clause_toks = for_clause_tokens[-1] if for_clause_tokens else []
                        if semi_cnt == 0:
                            # for-init: legal if variable declaration (`int i = 0, j = 0`), else comma-operator stuffing!
                            if not _is_declaration_statement(clause_toks, next_tokens=tokens, next_idx=idx + 1):
                                if line_selected(ln):
                                    exec_stmts += 1
                                    if check_anti_gaming:
                                        violations.append({
                                            "gate": "COMMA-OR-TERNARY-STUFFING",
                                            "file": rel_path,
                                            "line": ln,
                                            "detail": "comma operator chaining expressions in for-init clause",
                                        })
                        elif semi_cnt == 1:
                            # for-cond: comma in condition is ALWAYS comma-operator stuffing!
                            if line_selected(ln):
                                exec_stmts += 1
                                if check_anti_gaming:
                                    violations.append({
                                        "gate": "COMMA-OR-TERNARY-STUFFING",
                                        "file": rel_path,
                                        "line": ln,
                                        "detail": "comma operator chaining expressions in for-condition clause",
                                    })
                        else:
                            # for-step: legal syntax, but count +1 exec_stmt per extra comma side-effect (Rule S1)
                            if line_selected(ln):
                                exec_stmts += 1
                    elif dkind == "paren" and dtag == "grouping":
                        if ternary_stack:
                            for entry in ternary_stack:
                                entry["has_comma"] = True
                                if line_selected(ln):
                                    entry["any_selected"] = True
                        elif check_anti_gaming and line_selected(ln):
                            violations.append({
                                "gate": "COMMA-OR-TERNARY-STUFFING",
                                "file": rel_path,
                                "line": ln,
                                "detail": "comma operator inside grouping parentheses or C-style cast",
                            })
                    elif dkind == "bracket" and dtag == "subscript":
                        if ternary_stack:
                            for entry in ternary_stack:
                                entry["has_comma"] = True
                                if line_selected(ln):
                                    entry["any_selected"] = True
                        elif check_anti_gaming and line_selected(ln):
                            violations.append({
                                "gate": "COMMA-OR-TERNARY-STUFFING",
                                "file": rel_path,
                                "line": ln,
                                "detail": "comma operator inside subscript expression [...]",
                            })
                    elif dkind == "brace" and dtag == "init":
                        flush_ternaries_at_or_above(ln, cur_ddepth, cur_sdepth, only_false=True)
                    # dkind == "bracket" and dtag == "capture": lambda capture `[a, b]` -> allowed
                elif cur_sc == "init":
                    flush_ternaries_at_or_above(ln, cur_ddepth, cur_sdepth, only_false=True)
                elif cur_sc == "function":
                    if not _is_declaration_statement(stmt_tokens, next_tokens=tokens, next_idx=idx + 1):
                        if ternary_stack:
                            for entry in ternary_stack:
                                entry["has_comma"] = True
                                if line_selected(ln):
                                    entry["any_selected"] = True
                        elif check_anti_gaming and line_selected(ln):
                            violations.append({
                                "gate": "COMMA-OR-TERNARY-STUFFING",
                                "file": rel_path,
                                "line": ln,
                                "detail": "comma operator chaining multiple expressions in one statement",
                            })
                    else:
                        flush_ternaries_at_or_above(ln, cur_ddepth, cur_sdepth, only_false=True)

        # Ternary ':' closes matching innermost 'true' branch and enters 'false' branch
        if tok.kind == "OP" and tok.value == ":" and in_fn and ternary_stack:
            for k in range(len(ternary_stack) - 1, -1, -1):
                ent = ternary_stack[k]
                if ent["phase"] == "true" and (ent["ddepth"], ent["sdepth"]) == (current_delim_depth(), len(scope_stack)):
                    ent["phase"] = "false"
                    break

        # Ternary '?' tracking inside function bodies
        if tok.kind == "OP" and tok.value == "?" and in_fn:
            new_depth = len(ternary_stack) + 1
            for entry in ternary_stack:
                entry["max_depth"] = max(entry["max_depth"], new_depth)
            # Bare grouping / C-style cast parens `(c ? a() : b());` or `(void)(c ? a() : b());`
            # do NOT confer value context unless anchored by a call/for/subscript/init or control condition!
            has_non_grouping_delim = any(not (dk == "paren" and dt == "grouping") for dk, dt, _ in delim_stack)
            in_control_cond = (
                bool(delim_stack)
                and delim_stack[0][0] == "paren"
                and delim_stack[0][1] == "grouping"
                and delim_stack[0][2] > 0
                and (
                    (
                        tokens[delim_stack[0][2] - 1].kind == "IDENT"
                        and tokens[delim_stack[0][2] - 1].value in (
                            "if", "while", "switch", "sizeof", "alignof", "decltype", "noexcept", "typeid"
                        )
                    )
                    or (
                        tokens[delim_stack[0][2] - 1].kind == "OP"
                        and tokens[delim_stack[0][2] - 1].value == "<<"
                    )
                )
            )
            has_value_ctx = (
                has_non_grouping_delim
                or in_control_cond
                or current_scope() == "init"
                or any(t.kind == "OP" and t.value in ("=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>=") for t in stmt_tokens)
                or any(t.kind == "IDENT" and t.value in _STATEMENT_EXPR_INTRO_KEYWORDS for t in stmt_tokens)
            )
            ternary_stack.append({
                "line": ln,
                "has_call": False,
                "has_comma": False,
                "any_selected": line_selected(ln),
                "max_depth": new_depth,
                "bare_stmt": (not has_value_ctx) and len(ternary_stack) == 0,
                "phase": "true",
                "ddepth": current_delim_depth(),
                "sdepth": len(scope_stack),
            })

        if for_clause_tokens:
            for_clause_tokens[-1].append(tok)
        header_tokens.append(tok)
        stmt_tokens.append(tok)
        idx += 1

    flush_ternaries(len(raw_lines))

    # Non-preprocessor code token stream for multi-line-safe macro invocation detection (fixes #748 #1!)
    code_tokens = [t for t in tokens if t.kind != "PREPROC"]
    n_code = len(code_tokens)

    # 2b. Account for Bill-local #define expansions (per-invocation across single- & multi-line calls!)
    if local_added_defines:
        for dname, dinfo in sorted(local_added_defines.items()):
            invocations = 0
            semi_invocations = 0
            credited_semis = set()
            is_fn_macro = dinfo["func_like"]
            for ci, ctok in enumerate(code_tokens):
                if ctok.kind != "IDENT" or ctok.value != dname or ctok.line == dinfo["line"]:
                    continue
                if is_fn_macro:
                    if ci + 1 >= n_code or code_tokens[ci + 1].kind != "OP" or code_tokens[ci + 1].value != "(":
                        continue
                    if not line_selected(ctok.line) and not line_selected(code_tokens[ci + 1].line):
                        continue
                    # Advance to matching closing `)` to check whether the invocation ends with `;`
                    pd = 0
                    end_ci = ci + 1
                    while end_ci < n_code:
                        if code_tokens[end_ci].kind == "OP" and code_tokens[end_ci].value == "(":
                            pd += 1
                        elif code_tokens[end_ci].kind == "OP" and code_tokens[end_ci].value == ")":
                            pd -= 1
                            if pd == 0:
                                break
                        end_ci += 1
                    invocations += 1
                    if (
                        end_ci + 1 < n_code
                        and code_tokens[end_ci + 1].kind == "OP"
                        and code_tokens[end_ci + 1].value == ";"
                        and (end_ci + 1) not in credited_semis
                    ):
                        credited_semis.add(end_ci + 1)
                        semi_invocations += 1
                else:
                    if not line_selected(ctok.line):
                        continue
                    invocations += 1
                    if (
                        ci + 1 < n_code
                        and code_tokens[ci + 1].kind == "OP"
                        and code_tokens[ci + 1].value == ";"
                        and (ci + 1) not in credited_semis
                    ):
                        credited_semis.add(ci + 1)
                        semi_invocations += 1
            per_call = dinfo["exec_stmts"]
            if invocations == 0:
                effective_added = per_call
            else:
                effective_added = max(0, invocations * per_call - semi_invocations)
            macro_expanded_exec_stmts += effective_added
            exec_stmts += effective_added

    # 3. Gate 1: MULTI-STMT-LINE
    if check_anti_gaming:
        for ln in sorted(per_line_tokens):
            if not line_selected(ln):
                continue
            if scan_only_function_bodies and ln not in function_body_lines:
                continue
            ltoks = per_line_tokens[ln]
            for pos, (t, pdepth, sc, in_fn_here) in enumerate(ltoks):
                if t.kind == "OP" and t.value == ";" and pdepth == 0:
                    bad_after = False
                    for nxt_pos in range(pos + 1, len(ltoks)):
                        nt = ltoks[nxt_pos][0]
                        if nt.kind == "OP" and nt.value in ("}", ")", "]", ","):
                            continue
                        if nt.kind == "OP" and nt.value == ";":
                            prev_nt = ltoks[nxt_pos - 1][0]
                            if prev_nt.kind == "OP" and prev_nt.value in ("}", ")"):
                                continue
                        bad_after = True
                        break
                    if bad_after:
                        snippet = raw_lines[ln - 1].strip()[:120] if ln <= len(raw_lines) else ""
                        violations.append({
                            "gate": "MULTI-STMT-LINE",
                            "file": rel_path,
                            "line": ln,
                            "detail": "multiple statements or trailing statement tokens on one line: %s" % snippet,
                        })
                        break

    # 4. Gate 2: OVERLONG-SEAM-LINE (> 160 chars, excluding pure comments & genuine log-string calls)
    if check_anti_gaming and check_overlong:
        for ln, raw in enumerate(raw_lines, 1):
            if not line_selected(ln):
                continue
            if scan_only_function_bodies and ln not in function_body_lines:
                continue
            if len(raw) <= MAX_SEAM_LINE_CHARS:
                continue
            nc = no_comments_lines[ln - 1] if ln <= len(no_comments_lines) else ""
            if not nc.strip():
                continue
            code_len = len(nc.rstrip())
            if code_len <= MAX_SEAM_LINE_CHARS:
                continue
            ns = no_str_lines[ln - 1] if ln <= len(no_str_lines) else nc
            # Collapse blanked string regions to "" (and search ns_collapsed, NOT nc, for _LOG_CALL_LINE_RE!)
            ns_collapsed = re.sub(r'""\s+', '"" ', ns).rstrip()
            has_string = '"' in nc
            is_log_or_str_only = bool(_LOG_CALL_LINE_RE.search(ns_collapsed)) or (
                ns_collapsed.strip() in ('""', '"" +', '+ ""', '"" ;', '"";', '"" ,', '"",')
            )
            if has_string and is_log_or_str_only and len(ns_collapsed) <= MAX_SEAM_LINE_CHARS:
                continue
            violations.append({
                "gate": "OVERLONG-SEAM-LINE",
                "file": rel_path,
                "line": ln,
                "detail": "code line is %d chars (> %d limit): %s" % (code_len, MAX_SEAM_LINE_CHARS, nc.strip()[:100]),
            })

    # 5. Gate 3: MACRO-STUFFING (VP-authored macros referenced/invoked at file, class, OR function scope)
    # Flags ANY non-Bill-owned reference to a stuffing VP macro (including multi-line calls like
    # `VPV_STUFF\n(1);` and higher-order macro wrappers like `APPLY(VPV_STUFF, 1);`)!
    if check_anti_gaming and vp_macros:
        bill_owned = set(bill_macros or ())
        own_defs = collect_macros_from_text(text)
        vp_stuff_set = {k for k in vp_macros if k not in bill_owned}
        if vp_stuff_set:
            selected_by_line = collections.defaultdict(list)
            local_bill_names = set()
            for ci, ctok in enumerate(code_tokens):
                if ctok.kind != "IDENT" or ctok.value not in vp_stuff_set:
                    continue
                mname = ctok.value
                has_paren = ci + 1 < n_code and code_tokens[ci + 1].kind == "OP" and code_tokens[ci + 1].value == "("
                is_sel = line_selected(ctok.line) or (has_paren and line_selected(code_tokens[ci + 1].line))
                if is_sel:
                    selected_by_line[ctok.line].append(mname)
                elif target_lines is not None:
                    local_bill_names.add(mname)
            if selected_by_line:
                scopes = vp_footprint.scope_map(text or "")
                for ln in sorted(selected_by_line):
                    used = []
                    for mname in selected_by_line[ln]:
                        if mname in local_bill_names:
                            continue
                        if mname in own_defs and target_lines is not None and own_defs[mname]["line"] not in target_lines:
                            continue
                        used.append(mname)
                    if used:
                        sc = scopes[ln - 1] if ln <= len(scopes) else "file"
                        violations.append({
                            "gate": "MACRO-STUFFING",
                            "file": rel_path,
                            "line": ln,
                            "detail": "%s-scope invocation of VP-authored macro %s: %s" % (
                                sc, ", ".join(sorted(set(used))), raw_lines[ln - 1].strip()[:100] if ln <= len(raw_lines) else ""
                            ),
                        })

    deduped = []
    seen_v = set()
    for v in violations:
        key = (v["gate"], v["file"], v["line"])
        if key not in seen_v:
            seen_v.add(key)
            deduped.append(v)

    return {
        "exec_stmts": exec_stmts,
        "call_sites": call_sites,
        "directives": directives,
        "decls": decls,
        "decls_and_directives": decls + directives,
        "build_units": 0,
        "total_units": exec_stmts + decls + directives,
        "macro_expanded_exec_stmts": macro_expanded_exec_stmts,
        "violations": deduped,
    }


def analyze_build_file_text(text, rel_path, target_lines=None):
    """Rule S5: count added XML elements in .targets/.props/.vcxproj/.filters or non-blank lines in .sln."""
    low = rel_path.lower()
    if low.endswith(".sln"):
        lines = (text or "").splitlines()
        units = 0
        for ln, raw in enumerate(lines, 1):
            if target_lines is not None and ln not in target_lines:
                continue
            s = raw.strip()
            if s and not s.startswith("#"):
                units += 1
        return {
            "exec_stmts": 0, "call_sites": 0, "directives": 0, "decls": 0,
            "decls_and_directives": 0, "build_units": units, "total_units": units,
            "macro_expanded_exec_stmts": 0, "violations": [],
        }

    def _blank_xml_comment(match):
        return "".join("\n" if ch == "\n" else " " for ch in match.group(0))

    cleaned = _XML_COMMENT_RE.sub(_blank_xml_comment, text or "")
    lines = cleaned.splitlines()
    units = 0
    for ln, raw in enumerate(lines, 1):
        if target_lines is not None and ln not in target_lines:
            continue
        units += len(_XML_OPEN_TAG_RE.findall(raw))
    return {
        "exec_stmts": 0, "call_sites": 0, "directives": 0, "decls": 0,
        "decls_and_directives": 0, "build_units": units, "total_units": units,
        "macro_expanded_exec_stmts": 0, "violations": [],
    }


# ---------------------------------------------------------------------------
# Gate 5: Token-Based OUT-OF-LINE-BILL-METHOD Detector (HIGH-5 Hardened)
# ---------------------------------------------------------------------------

def is_test_path(rel):
    low = rel.lower()
    parts = low.split("/")
    base = parts[-1]
    return "tests" in parts or base.endswith(("tests.cpp", "test.cpp", "tests.h", "test.h", "tests.inl", "test.inl"))


def collect_bill_classes(base_tree_reader, bill_files):
    """Build Bill-owned class set: canonical list + top-level classes harvested from Bill headers.

    Classes declared at true global scope are recorded as bare names (`CVideoProcessorDlg`);
    classes declared inside a Bill namespace (`namespace CpuFeatures { struct Diagnostics {}; }`)
    are recorded qualified (`CpuFeatures::Diagnostics`) so out-of-line definitions on those Bill
    classes are still caught while unrelated VP-V namespaces/classes (`Vpv::Diagnostics`,
    `RenderedWarp::Warp`) never false-positive.
    """
    classes = set(CANONICAL_BILL_CLASSES)
    for rel in sorted(bill_files or ()):
        if not rel.startswith("src/") or not rel.lower().endswith((".h", ".hpp")):
            continue
        if is_test_path(rel):
            continue
        text = base_tree_reader(rel)
        if not text:
            continue
        tokens = tokenize_cpp(text)
        scope_stack = ["ns"]
        ns_stack = []
        header_tokens = []
        for tok in tokens:
            if tok.kind == "PREPROC":
                continue
            cur_scope = scope_stack[-1]
            if tok.kind == "OP" and tok.value == ";":
                header_tokens = []
                continue
            if tok.kind == "OP" and tok.value == "{":
                kind = _classify_open_brace(header_tokens, cur_scope)
                if cur_scope == "ns" and kind == "ns":
                    ns_parts = []
                    saw_ns_kw = False
                    for ht in header_tokens:
                        if ht.kind == "IDENT" and ht.value == "namespace":
                            saw_ns_kw = True
                        elif saw_ns_kw and ht.kind == "IDENT":
                            ns_parts.append(ht.value)
                    scope_stack.append("ns")
                    ns_stack.append(ns_parts if ns_parts else None)
                elif cur_scope == "ns" and kind == "class":
                    cname, _bases = _extract_class_and_bases(header_tokens)
                    if cname and cname not in GENERIC_NESTED_NAMES and len(cname) >= 4:
                        enclosing_ns = [nm for parts in ns_stack if parts for nm in parts]
                        if enclosing_ns:
                            classes.add("::".join(enclosing_ns + [cname]))
                        else:
                            classes.add(cname)
                    scope_stack.append("class")
                    ns_stack.append(None)
                else:
                    scope_stack.append(kind)
                    ns_stack.append(None)
                header_tokens = []
                continue
            if tok.kind == "OP" and tok.value == "}":
                if len(scope_stack) > 1:
                    scope_stack.pop()
                    ns_stack.pop()
                header_tokens = []
                continue
            if cur_scope == "ns":
                header_tokens.append(tok)
    return classes


def _extract_func_qualifiers(header_tokens, _depth=0):
    """Extract (qualifiers_list, def_line) from a file/namespace-scope function definition header.

    Handles:
      - Multi-line headers (`CVideoProcessorDlg::\\nFoo()`)
      - Spaced qualifiers (`CVideoProcessorDlg :: Foo()`)
      - Arbitrary-length parameter lists & constructor initializer lists before `{`
      - Explicit template specializations (`CVideoProcessorDlg::Foo<int>()`)
      - Destructors (`~Foo`) and `operator...` methods
      - Parenthesized & function-pointer/array-returning declarators
        (`void (CVideoProcessorDlg::Bar)()`, `int (*CVideoProcessorDlg::Baz())(int)`)
    Returns ([], None) if the header is a free function with no `::` qualifiers.
    """
    n = len(header_tokens)
    if n < 3 or _depth > 6:
        return [], None

    # Find the top-level '(' opening the function's parameter list (skip leading template<...>,
    # decltype(...), __declspec(...), alignas(...), noexcept(...)).
    i = 0
    while i < n:
        t = header_tokens[i]
        if t.kind == "IDENT" and t.value == "template":
            if i + 1 < n and header_tokens[i + 1].kind == "OP" and header_tokens[i + 1].value == "<":
                end_a = _skip_angle_in_header(header_tokens, i + 1)
                if end_a is not None:
                    i = end_a + 1
                    continue
        break

    param_open = -1
    k = i
    last_non_attr_tok = None
    last_non_attr_idx = -1
    while k < n:
        t = header_tokens[k]
        # Skip C++11 attributes `[[ ... ]]` (e.g. `[[nodiscard("x")]]` or `Foo [[nodiscard]] ()`)
        if t.kind == "OP" and t.value == "[" and k + 1 < n and header_tokens[k + 1].kind == "OP" and header_tokens[k + 1].value == "[":
            bd = 0
            while k < n:
                if header_tokens[k].kind == "OP" and header_tokens[k].value == "[":
                    bd += 1
                elif header_tokens[k].kind == "OP" and header_tokens[k].value == "]":
                    bd -= 1
                    if bd == 0:
                        k += 1
                        break
                k += 1
            continue
        if t.kind == "OP" and t.value == "<":
            # Skip template argument lists inside return type or qualified name
            end_ang = _match_template_angle(header_tokens, k)
            if end_ang is not None:
                last_non_attr_tok = header_tokens[end_ang]
                last_non_attr_idx = end_ang
                k = end_ang + 1
                continue
        if t.kind == "OP" and t.value == "(":
            prev = last_non_attr_tok
            prev_idx = last_non_attr_idx
            is_operator_overload = prev_idx >= 0 and any(
                header_tokens[b].kind == "IDENT" and header_tokens[b].value == "operator"
                for b in range(max(0, prev_idx - 3), prev_idx + 1)
            )
            is_non_decl_kw_paren = (
                prev is not None
                and prev.kind == "IDENT"
                and prev.value in ("__declspec", "decltype", "alignas", "noexcept", "requires", "static_assert")
            )
            # Check `operator()` — the `()` is part of the name, actual params are the next `(`
            if (
                prev is not None
                and prev.kind == "IDENT"
                and prev.value == "operator"
                and k + 2 < n
                and header_tokens[k + 1].kind == "OP"
                and header_tokens[k + 1].value == ")"
                and header_tokens[k + 2].kind == "OP"
                and header_tokens[k + 2].value == "("
            ):
                param_open = k + 2
                break
            # Detect parenthesized / fn-ptr / array-ref declarators BEFORE skip_paren:
            # e.g. `void (CVideoProcessorDlg::Bar)()`, `void* (CVideoProcessorDlg::Bar)()`,
            # `int (*CVideoProcessorDlg::Baz())(int)`, `int (&CVideoProcessorDlg::Arr())[4]`!
            if not is_non_decl_kw_paren and not is_operator_overload:
                pd = 0
                close_p = k
                while close_p < n:
                    if header_tokens[close_p].kind == "OP" and header_tokens[close_p].value == "(":
                        pd += 1
                    elif header_tokens[close_p].kind == "OP" and header_tokens[close_p].value == ")":
                        pd -= 1
                        if pd == 0:
                            break
                    close_p += 1
                if pd == 0 and close_p > k + 1:
                    after_p = close_p + 1
                    while (
                        after_p + 1 < n
                        and header_tokens[after_p].kind == "OP"
                        and header_tokens[after_p].value == "["
                        and header_tokens[after_p + 1].kind == "OP"
                        and header_tokens[after_p + 1].value == "["
                    ):
                        bd = 0
                        while after_p < n:
                            if header_tokens[after_p].kind == "OP" and header_tokens[after_p].value == "[":
                                bd += 1
                            elif header_tokens[after_p].kind == "OP" and header_tokens[after_p].value == "]":
                                bd -= 1
                                if bd == 0:
                                    after_p += 1
                                    break
                            after_p += 1
                    is_paren_declarator = (
                        after_p < n
                        and header_tokens[after_p].kind == "OP"
                        and (
                            header_tokens[after_p].value == "("
                            or (
                                header_tokens[after_p].value == "["
                                and not (
                                    after_p + 1 < n
                                    and header_tokens[after_p + 1].kind == "OP"
                                    and header_tokens[after_p + 1].value == "["
                                )
                            )
                        )
                    )
                    if is_paren_declarator:
                        inner = header_tokens[k + 1:close_p]
                        # Strip redundant outer parens `((CVideoProcessorDlg::Bar))`
                        while (
                            len(inner) >= 2
                            and inner[0].kind == "OP"
                            and inner[0].value == "("
                            and inner[-1].kind == "OP"
                            and inner[-1].value == ")"
                        ):
                            d2 = 0
                            wraps_all = True
                            for ti2, t2 in enumerate(inner):
                                if t2.kind == "OP" and t2.value == "(":
                                    d2 += 1
                                elif t2.kind == "OP" and t2.value == ")":
                                    d2 -= 1
                                    if d2 == 0 and ti2 < len(inner) - 1:
                                        wraps_all = False
                                        break
                            if wraps_all and d2 == 0:
                                inner = inner[1:-1]
                            else:
                                break
                        has_inner_paren = any(x.kind == "OP" and x.value == "(" for x in inner)
                        if has_inner_paren:
                            return _extract_func_qualifiers(inner, _depth + 1)
                        return _extract_func_qualifiers(
                            inner + [Token("OP", "(", t.line, t.col), Token("OP", ")", t.line, t.col)],
                            _depth + 1,
                        )
            # Skip non-parameter-list parens: `__declspec(...)`, `decltype(...)`, `alignas(...)`,
            # `noexcept(...)`, `requires (...)`, or parenthesized constraint exprs after `&&`/`||`/`!`
            skip_paren = (
                is_non_decl_kw_paren
                or (
                    not is_operator_overload
                    and prev is not None
                    and prev.kind == "OP"
                    and prev.value not in (">", ">>")
                )
            )
            if skip_paren:
                pd = 0
                while k < n:
                    if header_tokens[k].kind == "OP" and header_tokens[k].value == "(":
                        pd += 1
                    elif header_tokens[k].kind == "OP" and header_tokens[k].value == ")":
                        pd -= 1
                        if pd == 0:
                            break
                    k += 1
                if k < n:
                    last_non_attr_tok = header_tokens[k]
                    last_non_attr_idx = k
                k += 1
                continue
            param_open = k
            break
        last_non_attr_tok = t
        last_non_attr_idx = k
        k += 1

    if param_open <= 0:
        return [], None

    # Step back from `param_open - 1` across any `[[...]]` attributes and/or explicit template args `<...>`
    pos = param_open - 1
    while pos >= 0:
        if (
            header_tokens[pos].kind == "OP"
            and header_tokens[pos].value == "]"
            and pos >= 1
            and header_tokens[pos - 1].kind == "OP"
            and header_tokens[pos - 1].value == "]"
        ):
            bd = 0
            while pos >= 0:
                if header_tokens[pos].kind == "OP" and header_tokens[pos].value == "]":
                    bd += 1
                elif header_tokens[pos].kind == "OP" and header_tokens[pos].value == "[":
                    bd -= 1
                    if bd == 0:
                        pos -= 1
                        break
                pos -= 1
            continue
        if (
            header_tokens[pos].kind == "OP"
            and header_tokens[pos].value in (">", ">>")
            and not (pos >= 1 and header_tokens[pos - 1].kind == "IDENT" and header_tokens[pos - 1].value == "operator")
        ):
            depth = 2 if header_tokens[pos].value == ">>" else 1
            pos -= 1
            while pos >= 0 and depth > 0:
                if header_tokens[pos].kind == "OP" and header_tokens[pos].value == ">":
                    depth += 1
                elif header_tokens[pos].kind == "OP" and header_tokens[pos].value == ">>":
                    depth += 2
                elif header_tokens[pos].kind == "OP" and header_tokens[pos].value == "<":
                    depth -= 1
                pos -= 1
            continue
        break

    # Step back past the method name (`Foo`, `~Foo`, or `operator <op>`)
    if pos < 0:
        return [], None
    def_line = header_tokens[pos].line
    # Check for `operator ...`
    op_idx = -1
    for back in range(pos, max(-1, pos - 5), -1):
        if header_tokens[back].kind == "IDENT" and header_tokens[back].value == "operator":
            op_idx = back
            break
    if op_idx >= 0:
        pos = op_idx - 1
    elif header_tokens[pos].kind == "IDENT":
        pos -= 1
        if pos >= 0 and header_tokens[pos].kind == "OP" and header_tokens[pos].value == "~":
            pos -= 1
    else:
        return [], None

    # Collect `Q0 :: Q1 :: ... ::` chain immediately before the method name (skipping class template args `<...>`)
    quals = []
    while pos >= 0 and header_tokens[pos].kind == "OP" and header_tokens[pos].value == "::":
        pos -= 1
        # Skip optional class template argument list `Class<T>::Method`
        if pos >= 0 and header_tokens[pos].kind == "OP" and header_tokens[pos].value in (">", ">>"):
            depth = 2 if header_tokens[pos].value == ">>" else 1
            pos -= 1
            while pos >= 0 and depth > 0:
                if header_tokens[pos].kind == "OP" and header_tokens[pos].value == ">":
                    depth += 1
                elif header_tokens[pos].kind == "OP" and header_tokens[pos].value == ">>":
                    depth += 2
                elif header_tokens[pos].kind == "OP" and header_tokens[pos].value == "<":
                    depth -= 1
                pos -= 1
        if pos >= 0 and header_tokens[pos].kind == "IDENT":
            quals.append(header_tokens[pos].value)
            def_line = header_tokens[pos].line
            pos -= 1
        else:
            break
    quals.reverse()
    return quals, def_line


def _extract_top_level_qual_idents(toks):
    """Extract top-level qualified type/namespace identifiers, skipping template `<...>` & `(...)` args."""
    out = []
    angle = 0
    paren = 0
    for t in toks:
        if t.kind == "OP":
            if t.value == "<":
                angle += 1
            elif t.value == ">":
                angle = max(0, angle - 1)
            elif t.value == ">>":
                angle = max(0, angle - 2)
            elif t.value == "(":
                paren += 1
            elif t.value == ")":
                paren = max(0, paren - 1)
        elif t.kind == "IDENT" and angle == 0 and paren == 0:
            if t.value not in ("class", "struct", "union", "enum", "typename", "const", "volatile"):
                out.append(t.value)
    return out


def _parse_type_alias(stmt_tokens):
    """Parse `[template<...>] using Alias = Qual::Target;`, `typedef Qual::Target Alias;`, or `namespace Alias = Target;`."""
    if len(stmt_tokens) < 3:
        return None, None
    i = 0
    n = len(stmt_tokens)
    while i < n and stmt_tokens[i].kind == "IDENT" and stmt_tokens[i].value == "template":
        if i + 1 < n and stmt_tokens[i + 1].kind == "OP" and stmt_tokens[i + 1].value == "<":
            end_a = _skip_angle_in_header(stmt_tokens, i + 1)
            if end_a is not None:
                i = end_a + 1
                continue
        break
    if i < n and stmt_tokens[i].kind == "IDENT" and stmt_tokens[i].value == "requires":
        for j in range(i + 1, n):
            if stmt_tokens[j].kind == "IDENT" and stmt_tokens[j].value == "using":
                i = j
                break
    toks = stmt_tokens[i:]
    if len(toks) < 3:
        return None, None
    first_val = toks[0].value if toks[0].kind == "IDENT" else ""
    if first_val in ("using", "namespace"):
        if len(toks) >= 4 and toks[1].kind == "IDENT":
            eq_idx = 2
            # Skip optional `[[...]]` attribute between alias name and `=`
            while (
                eq_idx + 1 < len(toks)
                and toks[eq_idx].kind == "OP"
                and toks[eq_idx].value == "["
                and toks[eq_idx + 1].kind == "OP"
                and toks[eq_idx + 1].value == "["
            ):
                bd = 0
                while eq_idx < len(toks):
                    if toks[eq_idx].kind == "OP" and toks[eq_idx].value == "[":
                        bd += 1
                    elif toks[eq_idx].kind == "OP" and toks[eq_idx].value == "]":
                        bd -= 1
                        if bd == 0:
                            eq_idx += 1
                            break
                    eq_idx += 1
            if eq_idx < len(toks) and toks[eq_idx].kind == "OP" and toks[eq_idx].value == "=":
                alias = toks[1].value
                rhs = _extract_top_level_qual_idents(toks[eq_idx + 1:])
                if rhs:
                    return alias, rhs
    elif first_val == "typedef":
        if toks[-1].kind == "IDENT":
            alias = toks[-1].value
            rhs = _extract_top_level_qual_idents(toks[1:-1])
            if rhs:
                return alias, rhs
    return None, None


def _extract_class_and_bases(header_tokens):
    """Extract (class_name, list_of_base_qual_tuples) from class/struct/union `header_tokens` before `{`."""
    top = _strip_template_angles(header_tokens)
    n = len(top)
    i = 0
    while i < n:
        if top[i].kind == "IDENT" and top[i].value in ("class", "struct", "union"):
            i += 1
            break
        i += 1
    else:
        return None, []
    name = None
    colon_idx = -1
    while i < n:
        t = top[i]
        if t.kind == "OP":
            if t.value == ":":
                colon_idx = i
                break
            if t.value == "[" and i + 1 < n and top[i + 1].kind == "OP" and top[i + 1].value == "[":
                bd = 0
                while i < n:
                    if top[i].kind == "OP" and top[i].value == "[":
                        bd += 1
                    elif top[i].kind == "OP" and top[i].value == "]":
                        bd -= 1
                        if bd == 0:
                            i += 1
                            break
                    i += 1
                continue
            if t.value == "(":
                pd = 0
                while i < n:
                    if top[i].kind == "OP" and top[i].value == "(":
                        pd += 1
                    elif top[i].kind == "OP" and top[i].value == ")":
                        pd -= 1
                        if pd == 0:
                            i += 1
                            break
                    i += 1
                continue
        elif t.kind == "IDENT":
            if t.value == "final":
                pass
            elif t.value not in ("__declspec", "alignas"):
                name = t.value
        i += 1
    bases = []
    if colon_idx >= 0:
        seg = []
        for t in top[colon_idx + 1:]:
            if t.kind == "OP" and t.value == ",":
                if seg:
                    bases.append(tuple(seg))
                    seg = []
            elif t.kind == "IDENT" and t.value not in ("public", "private", "protected", "virtual"):
                seg.append(t.value)
        if seg:
            bases.append(tuple(seg))
    return name, bases


def find_out_of_line_bill_methods(text, rel_path, bill_classes):
    """Token-based detector for out-of-line method definitions targeting any Bill-owned class.

    Defeats multi-line headers, spaces around `::`, >12-line param/ctor-init lists,
    explicit template specializations, `#define` qualifier/method-header macros,
    `using`/`typedef` aliases (including class-scoped & inherited `struct Der : Base`),
    and parenthesized/fn-ptr declarators while scoping bare `Impl` strictly to unqualified
    `Impl::` or `LibplaceboVideoRenderer::Impl::` (zero false positives on VP-V Pimpl classes).
    """
    tokens = tokenize_cpp(text or "")
    raw_lines = (text or "").splitlines()
    unqualified_bill_classes = {c for c in bill_classes if "::" not in c}
    qualified_bill_classes = [tuple(c.split("::")) for c in bill_classes if "::" in c]

    def _match_bill_chain(enclosing_ns, quals):
        for nm in enclosing_ns:
            if nm in unqualified_bill_classes:
                return nm
        for q in quals:
            if q in unqualified_bill_classes:
                return q
        if qualified_bill_classes:
            full = tuple(enclosing_ns) + tuple(quals)
            nfull = len(full)
            for qparts in qualified_bill_classes:
                k = len(qparts)
                if k <= nfull:
                    for idx in range(0, nfull - k + 1):
                        if full[idx:idx + k] == qparts:
                            return "::".join(qparts)
        return None
    aliases = {}  # alias_name -> list of target qualifier tokens
    scoped_aliases = {}  # tuple(enclosing_class_or_ns_quals + (alias,)) -> list of target qualifier tokens
    class_bases = {}  # tuple(class_quals) -> list of base_qual_tuples
    macro_header_bill_cls = {}  # macro_name -> Bill class when `#define M(...) Ret BillClass::...`
    macro_full_bill_defs = {}  # macro_name -> Bill class when `#define M(...) Ret BillClass::... { ... }`

    def _lookup_scoped_alias(key_tuple):
        if key_tuple in scoped_aliases:
            return scoped_aliases[key_tuple]
        if len(key_tuple) < 2:
            return None
        # Walk single/multi inheritance chains for the owner class prefix: `Der::D` -> `Base::D`!
        owner = key_tuple[:-1]
        member = key_tuple[-1]
        visited = {owner}
        queue = collections.deque([owner])
        while queue:
            cur = queue.popleft()
            for base_t in class_bases.get(cur, ()):
                exp_base = tuple(expand_qual_chain(list(base_t)))
                cand = exp_base + (member,)
                if cand in scoped_aliases:
                    return scoped_aliases[cand]
                if exp_base not in visited:
                    visited.add(exp_base)
                    queue.append(exp_base)
        return None

    def expand_qual_chain(quals, depth=0):
        if depth > 6:
            return list(quals)
        # 1. Expand single-ident namespace/macro aliases
        step1 = []
        changed = False
        for q in quals:
            if q in aliases:
                step1.extend(aliases[q])
                changed = True
            else:
                step1.append(q)
        # 2. Expand scoped & inherited class aliases (`Box::D` / `Der::D` -> `CVideoProcessorDlg`)
        out = []
        i = 0
        m = len(step1)
        while i < m:
            matched = False
            for end in range(m, i + 1, -1):
                key = tuple(step1[i:end])
                hit = _lookup_scoped_alias(key)
                if hit is not None:
                    out.extend(hit)
                    i = end
                    matched = True
                    changed = True
                    break
            if not matched:
                out.append(step1[i])
                i += 1
        if changed:
            return expand_qual_chain(out, depth + 1)
        return out

    def _record_hit(matched_cls, def_line):
        if matched_cls and def_line not in seen_lines:
            seen_lines.add(def_line)
            snippet = raw_lines[def_line - 1].strip()[:100] if 1 <= def_line <= len(raw_lines) else ""
            hits.append({
                "gate": "OUT-OF-LINE-BILL-METHOD",
                "file": rel_path,
                "line": def_line,
                "bill_class": matched_cls,
                "detail": "out-of-line definition on Bill class '%s': %s" % (matched_cls, snippet),
            })

    scope_stack = ["ns"]
    ns_stack = []  # parallel list of namespace names (None for non-ns or anonymous ns)
    class_stack = []  # parallel list of class/struct/union names (None for non-class)
    header_tokens = []
    hits = []
    seen_lines = set()

    for tok in tokens:
        if tok.kind == "PREPROC":
            dm = _DEFINE_RE.match(tok.value)
            if dm:
                mname = dm.group(1)
                is_fn_macro = bool(dm.group(2))
                rest = dm.group(3)
                if is_fn_macro:
                    rp = rest.find(")")
                    rhs = rest[rp + 1:].strip() if rp >= 0 else ""
                else:
                    rhs = rest.strip()
                if not is_fn_macro:
                    parts = [p for p in re.split(r"\s*::\s*", rhs) if p and re.match(r"^[A-Za-z_]\w*$", p)]
                    if parts and re.match(r"^[A-Za-z_]\w*(?:\s*::\s*[A-Za-z_]\w*)*$", rhs):
                        aliases[mname] = parts
                        continue
                # Check `#define DEF_M(n) void CVideoProcessorDlg::n()` / `#define BILL_FOO void CVideoProcessorDlg::Foo`
                if "::" in rhs:
                    btoks = [bt for bt in tokenize_cpp(rhs) if bt.kind != "PREPROC"]
                    matched_macro_cls = None
                    for bi, bt in enumerate(btoks):
                        if bt.kind == "OP" and bt.value == "::" and bi > 0 and btoks[bi - 1].kind == "IDENT":
                            chain = []
                            bj = bi - 1
                            while bj >= 0 and btoks[bj].kind == "IDENT":
                                chain.append(btoks[bj].value)
                                if bj >= 2 and btoks[bj - 1].kind == "OP" and btoks[bj - 1].value == "::":
                                    bj -= 2
                                else:
                                    break
                            chain.reverse()
                            matched_macro_cls = _match_bill_chain([], expand_qual_chain(chain))
                            if matched_macro_cls:
                                break
                    if matched_macro_cls:
                        has_brace = any(bt.kind == "OP" and bt.value == "{" for bt in btoks)
                        if has_brace:
                            macro_full_bill_defs[mname] = matched_macro_cls
                        else:
                            macro_header_bill_cls[mname] = matched_macro_cls
            continue

        cur_scope = scope_stack[-1]
        if cur_scope == "ns" and tok.kind == "IDENT" and tok.value in macro_full_bill_defs:
            _record_hit(macro_full_bill_defs[tok.value], tok.line)

        if cur_scope == "class" and tok.kind == "OP" and tok.value == ":":
            if len(header_tokens) == 1 and header_tokens[0].kind == "IDENT" and header_tokens[0].value in ("public", "private", "protected"):
                header_tokens = []
                continue

        if tok.kind == "OP" and tok.value == ";":
            if cur_scope == "ns" and header_tokens:
                alias, rhs = _parse_type_alias(header_tokens)
                if alias and rhs:
                    aliases[alias] = rhs
            elif cur_scope == "class" and header_tokens:
                alias, rhs = _parse_type_alias(header_tokens)
                if alias and rhs:
                    cls_prefix = tuple(c for c in class_stack if c)
                    if cls_prefix:
                        scoped_aliases[cls_prefix + (alias,)] = rhs
                        enclosing_ns = tuple(nm for parts in ns_stack if parts for nm in parts)
                        if enclosing_ns:
                            scoped_aliases[enclosing_ns + cls_prefix + (alias,)] = rhs
            header_tokens = []
            continue

        if tok.kind == "OP" and tok.value == "{":
            kind = _classify_open_brace(header_tokens, cur_scope)
            # Catch `#define BILL_DEF void CVideoProcessorDlg::Foo()` invoked as `BILL_DEF {}` (no parens at call site)
            macro_hit_cls = None
            macro_hit_line = None
            if cur_scope == "ns" and header_tokens:
                for ht in header_tokens:
                    if ht.kind == "OP" and ht.value in ("(", "="):
                        break
                    if ht.kind == "IDENT" and ht.value in macro_header_bill_cls:
                        macro_hit_cls = macro_header_bill_cls[ht.value]
                        macro_hit_line = ht.line
                        break
            if cur_scope == "ns" and kind == "ns":
                # Extract namespace name(s): `namespace A::B {`
                ns_parts = []
                saw_ns_kw = False
                for ht in header_tokens:
                    if ht.kind == "IDENT" and ht.value == "namespace":
                        saw_ns_kw = True
                    elif saw_ns_kw and ht.kind == "IDENT":
                        ns_parts.append(ht.value)
                scope_stack.append("ns")
                ns_stack.append(ns_parts if ns_parts else None)
                class_stack.append(None)
                header_tokens = []
            elif cur_scope == "ns" and (kind == "function" or macro_hit_cls is not None):
                quals, def_line = _extract_func_qualifiers(header_tokens)
                if quals:
                    expanded_quals = expand_qual_chain(quals)
                    enclosing_ns = [nm for parts in ns_stack if parts for nm in parts]
                    # 1 & 2. Enclosing Bill namespace, global Bill class, or qualified Bill namespace::Class
                    matched_cls = _match_bill_chain(enclosing_ns, expanded_quals)
                    # 3. Bare unqualified `Impl::Foo()` (e.g. inside `.inl` fragments included into LVR.cpp).
                    #    VP-V Pimpl `namespace Vpv { void MyObj::Impl::Run() {} }` has expanded_quals=['MyObj','Impl']
                    #    and enclosing_ns=['Vpv'], so it does NOT match here!
                    if not matched_cls and expanded_quals == ["Impl"] and not enclosing_ns:
                        matched_cls = "Impl"
                    _record_hit(matched_cls, def_line)
                elif macro_hit_cls is not None:
                    _record_hit(macro_hit_cls, macro_hit_line)
                else:
                    # Check `#define BILL_FOO CVideoProcessorDlg::Foo` used directly as `void BILL_FOO() {}`
                    first_p = next((pi for pi, ht in enumerate(header_tokens) if ht.kind == "OP" and ht.value == "("), -1)
                    if first_p > 0 and header_tokens[first_p - 1].kind == "IDENT":
                        m_tok = header_tokens[first_p - 1]
                        if m_tok.value in aliases:
                            exp_m = expand_qual_chain(aliases[m_tok.value])
                            if len(exp_m) >= 2:
                                enclosing_ns = [nm for parts in ns_stack if parts for nm in parts]
                                hit_m = _match_bill_chain(enclosing_ns, exp_m[:-1])
                                if hit_m:
                                    _record_hit(hit_m, m_tok.line)
                scope_stack.append("function")
                ns_stack.append(None)
                class_stack.append(None)
                header_tokens = []
            elif kind == "class":
                cname, bases = _extract_class_and_bases(header_tokens)
                if cname and bases:
                    cls_prefix = tuple(c for c in class_stack if c) + (cname,)
                    class_bases[cls_prefix] = bases
                    enclosing_ns = tuple(nm for parts in ns_stack if parts for nm in parts)
                    if enclosing_ns:
                        class_bases[enclosing_ns + cls_prefix] = bases
                scope_stack.append("class")
                ns_stack.append(None)
                class_stack.append(cname)
                header_tokens = []
            elif kind == "init" and cur_scope == "ns":
                scope_stack.append("init")
                ns_stack.append(None)
                class_stack.append(None)
                header_tokens.append(tok)
            else:
                scope_stack.append(kind)
                ns_stack.append(None)
                class_stack.append(None)
                header_tokens = []
            continue

        if tok.kind == "OP" and tok.value == "}":
            popped = "ns"
            if len(scope_stack) > 1:
                popped = scope_stack.pop()
                ns_stack.pop()
                class_stack.pop()
            if popped == "init" and scope_stack[-1] == "ns":
                header_tokens.append(tok)
            else:
                header_tokens = []
            continue

        if cur_scope in ("ns", "class"):
            header_tokens.append(tok)

    return hits


# ---------------------------------------------------------------------------
# Whole-Repository Scan & Strict Budget Ratchet
# ---------------------------------------------------------------------------

def _iter_h2_fragments(frag_list, parent_scope="ns", seen=None):
    """Recursively yield every (fragment_path, effective_scope) H2 VP fragment (including nested)."""
    if seen is None:
        seen = set()
    for frag in frag_list or ():
        fscope = frag.get("scope") or parent_scope
        if fscope not in ("function", "class", "ns"):
            fscope = parent_scope
        fpath = frag.get("fragment")
        if fpath and fpath not in seen:
            seen.add(fpath)
            yield fpath, fscope
        for sub in _iter_h2_fragments(frag.get("nested"), parent_scope=fscope, seen=seen):
            yield sub


def _collect_vp_macros(tree, bill_tree):
    """Collect all stuffing-capable macros defined in VP-authored C++ files (with fixed-point alias closure)."""
    all_defs = collections.defaultdict(list)
    all_files = tree.list_files("src")
    vp_code = [
        f for f in all_files
        if f.lower().endswith(CPP_EXT) and vp_footprint.is_vp_authored(f, bill_tree) and not is_test_path(f)
    ]
    tree.prefetch(vp_code)
    for rel in vp_code:
        text = tree.read(rel)
        if not text:
            continue
        for name, info in collect_macros_from_text(text).items():
            entry = dict(info)
            entry["file"] = rel
            all_defs[name].append(entry)
    closed = _propagate_stuffing_aliases(all_defs)
    return {
        name: {"func_like": info["func_like"], "file": info["file"], "line": info["line"]}
        for name, info in closed.items()
    }


def _collect_bill_base_macros(base_tree, bill_tree):
    """Collect macro names already defined in Bill's base tree so they are never flagged as VP macros."""
    names = set()
    hdrs = [f for f in sorted(bill_tree) if f.startswith("src/") and f.lower().endswith((".h", ".hpp"))]
    base_tree.prefetch(hdrs)
    for rel in hdrs:
        text = base_tree.read(rel)
        if not text:
            continue
        names.update(collect_macros_from_text(text).keys())
    return names


def scan_repo(root, base_ref=None, rev=None, require_no_out_of_line=False):
    """Scan all modified Bill files, H2/tu VP-V headers, and src/VP-V/ out-of-line methods."""
    root = os.path.abspath(root)
    resolved_base = resolve_base_ref(root, base_ref)
    tree = RepoTree(root, rev=rev)
    base_tree = RepoTree(root, rev=resolved_base)

    bill_tree = set(_git(["ls-tree", "-r", "--name-only", resolved_base], root).splitlines())
    diff_cmd = ["diff", "-U0"] + vp_footprint.DIFF_ARGS + ([resolved_base, rev] if rev else [resolved_base])
    diff_text = _git(diff_cmd, root)
    parsed_diff = vp_footprint.parse_diff(diff_text)

    bill_diff = {p: d for p, d in parsed_diff.items() if p in bill_tree and not p.startswith(VPV_PREFIX)}

    all_files = tree.list_files()
    build_files = [
        f for f in all_files
        if f.lower().endswith((".vcxproj", ".props", ".targets", ".sln"))
        and "/x64/" not in f and "/3rdparty/" not in f
    ]
    tree.prefetch(build_files)
    build_texts = {f: (tree.read(f) or "") for f in build_files}
    build_macros = vp_footprint.build_include_macros(build_texts.values())
    preproc_defs = vp_footprint.build_preprocessor_defines(build_texts)

    vp_cpp_sources = [f for f in all_files if vp_footprint.is_compiled_vp_source(f, bill_tree)]
    compiled_vp_sources = vp_footprint.build_listed_sources(build_texts, vp_cpp_sources)
    bill_classes = collect_bill_classes(base_tree.read, bill_tree)
    shared_headers = vp_footprint.shared_vp_headers(
        compiled_vp_sources, tree.read, bill_tree, bill_classes=bill_classes, preproc_defs=preproc_defs
    )

    vp_macros = _collect_vp_macros(tree, bill_tree)
    bill_macros = _collect_bill_base_macros(base_tree, bill_tree)

    per_file = {}
    all_violations = []
    tu_headers_to_scan = {}

    bill_paths = sorted(bill_diff)
    tree.prefetch(bill_paths)

    for rel in bill_paths:
        d = bill_diff[rel]
        added_lines = set(d["nonblank_added_lines"])
        if not added_lines:
            continue
        text = tree.read(rel)
        if text is None:
            continue
        bucket = vp_footprint.bucket_of(rel)
        low = rel.lower()

        if low.endswith(CPP_EXT):
            row = analyze_cpp_text(
                text,
                rel_path=rel,
                target_lines=added_lines,
                check_anti_gaming=True,
                check_overlong=True,
                vp_macros=vp_macros,
                bill_macros=bill_macros,
            )
            inc_lines = d["include_lines"]
            if inc_lines:
                h2_found, h2_errs, _ = vp_footprint.vp_included_lines(
                    rel, text, tree.read, bill_tree, consider=set(inc_lines)
                )
                for err in h2_errs:
                    all_violations.append({"gate": "UNRESOLVED-INCLUDE", "file": rel, "line": 0, "detail": err})
                # Recurse through ALL nested H2 class/function-scope fragments (HIGH-6 fix!)
                for fpath, fscope in _iter_h2_fragments(h2_found):
                    info = tu_headers_to_scan.setdefault(
                        fpath, {"shared": False, "includers": set(), "h2": True, "initial_scope": fscope}
                    )
                    info["includers"].add(rel)
                    info["h2"] = True
                    info["shared"] = False
                    if fscope == "function":
                        info["initial_scope"] = "function"
                    ftext = tree.read(fpath)
                    if ftext:
                        fres = analyze_cpp_text(
                            ftext,
                            rel_path=fpath,
                            target_lines=None,
                            check_anti_gaming=False,
                            initial_scope=fscope,
                        )
                        row["exec_stmts"] += fres["exec_stmts"]
                        row["decls"] += fres["decls"]
                        row["directives"] += fres["directives"]
                        row["decls_and_directives"] += fres["decls_and_directives"]
                        row["total_units"] += fres["total_units"]
                _tu_n, tu_files, tu_errs = vp_footprint.tu_row(
                    rel, inc_lines, tree.read, bill_tree, shared_headers, text=text, macros=build_macros
                )
                for err in tu_errs:
                    all_violations.append({"gate": "UNRESOLVED-INCLUDE", "file": rel, "line": 0, "detail": err})
                for tpath, tlines in tu_files.items():
                    if tlines > 0:
                        info = tu_headers_to_scan.setdefault(
                            tpath, {"shared": tpath in shared_headers, "includers": set(), "h2": False}
                        )
                        info["includers"].add(rel)
                        if tpath not in shared_headers:
                            info["shared"] = False
        elif low.endswith(BUILD_EXT):
            row = analyze_build_file_text(text, rel_path=rel, target_lines=added_lines)
        else:
            row = {
                "exec_stmts": 0, "call_sites": 0, "directives": 0, "decls": 0,
                "decls_and_directives": 0, "build_units": 0, "total_units": 0,
                "non_code_lines": len(added_lines),
                "macro_expanded_exec_stmts": 0, "violations": [],
            }

        row["bucket"] = bucket
        row["added_lines"] = len(added_lines)
        per_file[rel] = {k: v for k, v in row.items() if k != "violations"}
        all_violations.extend(row["violations"])

    # Scan every H2 fragment & tu header for anti-gaming (pass vp_macros for H2 fragments too — HIGH-6!)
    tu_paths = sorted(tu_headers_to_scan)
    tree.prefetch(tu_paths)
    tu_violations = []
    for tpath in tu_paths:
        ftext = tree.read(tpath)
        if not ftext:
            continue
        info = tu_headers_to_scan[tpath]
        fres = analyze_cpp_text(
            ftext,
            rel_path=tpath,
            target_lines=None,
            check_anti_gaming=True,
            check_overlong=True,
            vp_macros=vp_macros if info["h2"] else None,
            bill_macros=bill_macros if info["h2"] else None,
            scan_only_function_bodies=info["shared"] and not info["h2"],
            initial_scope=info.get("initial_scope", "ns"),
        )
        for v in fres["violations"]:
            v["scope_kind"] = "H2-fragment" if info["h2"] else "tu-header"
            tu_violations.append(v)
    all_violations.extend(tu_violations)

    # Gate 5: OUT-OF-LINE-BILL-METHOD across all non-test files under src/VP-V/
    regraft_landed = tree.exists(REGRAFT_MARKER)
    out_of_line_blocking = regraft_landed or require_no_out_of_line
    vpv_code = [
        f for f in tree.list_files("src/VP-V")
        if f.lower().endswith(CPP_EXT) and not is_test_path(f)
    ]
    tree.prefetch(vpv_code)
    out_of_line_hits = []
    for rel in vpv_code:
        text = tree.read(rel)
        if not text:
            continue
        out_of_line_hits.extend(find_out_of_line_bill_methods(text, rel, bill_classes))

    totals = {
        "exec_stmts": sum(r["exec_stmts"] for r in per_file.values()),
        "call_sites": sum(r["call_sites"] for r in per_file.values()),
        "decls_and_directives": sum(r["decls_and_directives"] for r in per_file.values()),
        "build_units": sum(r["build_units"] for r in per_file.values()),
        "total_units": sum(r["total_units"] for r in per_file.values()),
        "renderer_exec_stmts": sum(per_file[f]["exec_stmts"] for f in RENDERER_FILES if f in per_file),
        "renderer_total_units": sum(per_file[f]["total_units"] for f in RENDERER_FILES if f in per_file),
        "production_exec_stmts": sum(r["exec_stmts"] for r in per_file.values() if r["bucket"] == "production"),
        "production_total_units": sum(r["total_units"] for r in per_file.values() if r["bucket"] == "production"),
        "tests_exec_stmts": sum(r["exec_stmts"] for r in per_file.values() if r["bucket"] == "tests"),
        "project_build_units": sum(r["build_units"] for r in per_file.values() if r["bucket"] == "project"),
    }

    return {
        "base_ref": resolved_base,
        "rev": rev or "working-tree",
        "regraft_landed": regraft_landed,
        "out_of_line_blocking": out_of_line_blocking,
        "files": per_file,
        "totals": totals,
        "tu_headers_scanned": len(tu_paths),
        "violations": all_violations,
        "out_of_line_bill_methods": out_of_line_hits,
    }


def check_budget(scan_result, budget_data):
    """Compare measured per-file counts against a strict measure == ceiling ratchet."""
    if not isinstance(budget_data, dict) or not isinstance(budget_data.get("files"), dict):
        raise GateError("malformed budget JSON: expected object with 'files' dict")
    over = []
    ratchet = []
    measured_files = scan_result["files"]
    budget_files = budget_data["files"]
    for rel, b in sorted(budget_files.items()):
        if not isinstance(b, dict):
            raise GateError("malformed budget entry for %s: expected dict" % rel)
        missing = [m for m in REQUIRED_BUDGET_METRICS if m not in b]
        if missing:
            raise GateError("malformed budget entry for %s: missing required metric key(s) %s" % (rel, ", ".join(missing)))
        for metric in REQUIRED_BUDGET_METRICS:
            v = b[metric]
            if type(v) is not int or v < 0:
                raise GateError(
                    "malformed budget entry for %s: metric %r must be a non-negative integer (got %r)"
                    % (rel, metric, v)
                )
    for rel in sorted(set(measured_files) | set(budget_files)):
        m = measured_files.get(rel, {
            "exec_stmts": 0, "call_sites": 0, "decls_and_directives": 0, "build_units": 0, "total_units": 0,
        })
        if m.get("total_units", 0) == 0 and m.get("call_sites", 0) == 0 and rel not in budget_files:
            continue
        b = budget_files.get(rel, {k: 0 for k in REQUIRED_BUDGET_METRICS})
        for metric in REQUIRED_BUDGET_METRICS:
            val = int(m.get(metric, 0))
            lim = int(b[metric])
            if val > lim:
                over.append("%s %s %d > ceiling %d" % (rel, metric, val, lim))
            elif val < lim:
                ratchet.append("%s %s %d < ceiling %d (ratchet down)" % (rel, metric, val, lim))
    return over, ratchet


def make_budget_payload(scan_result):
    files_out = {}
    for rel, row in sorted(scan_result["files"].items()):
        if row["total_units"] == 0 and row["call_sites"] == 0:
            continue
        files_out[rel] = {
            "call_sites": row["call_sites"],
            "exec_stmts": row["exec_stmts"],
            "decls_and_directives": row["decls_and_directives"],
            "build_units": row["build_units"],
        }
    return {
        "schema": 1,
        "base_ref": scan_result["base_ref"],
        "totals": scan_result["totals"],
        "files": files_out,
    }


def format_report(scan_result, budget_over=None, budget_ratchet=None, enforce=False):
    lines = []
    t = scan_result["totals"]
    lines.append(
        "Bill statement-count report (base=%s, target=%s, regraft_landed=%s):"
        % (scan_result["base_ref"], scan_result["rev"], "yes" if scan_result["regraft_landed"] else "no")
    )
    lines.append(
        "  TOTALS: exec_stmts=%d, call_sites=%d, decls+directives=%d, build_units=%d, total_units=%d"
        % (t["exec_stmts"], t["call_sites"], t["decls_and_directives"], t["build_units"], t["total_units"])
    )
    lines.append(
        "  BUCKETS: production_exec=%d (renderer_exec=%d, renderer_total=%d), tests_exec=%d, project_build=%d, tu_headers_scanned=%d"
        % (
            t["production_exec_stmts"], t["renderer_exec_stmts"], t["renderer_total_units"],
            t["tests_exec_stmts"], t["project_build_units"], scan_result["tu_headers_scanned"],
        )
    )

    ranked = sorted(
        ((rel, r) for rel, r in scan_result["files"].items() if r["total_units"] > 0 or r["call_sites"] > 0),
        key=lambda kv: (-kv[1]["total_units"], -kv[1]["exec_stmts"], kv[0]),
    )
    lines.append("  PER-FILE BILL STATEMENT COUNTS (%d code/build files):" % len(ranked))
    lines.append("    %-66s %6s %6s %6s %5s %6s" % ("File", "Exec", "Sites", "Decl+D", "Build", "Total"))
    for rel, r in ranked:
        lines.append(
            "    %-66s %6d %6d %6d %5d %6d"
            % (rel, r["exec_stmts"], r["call_sites"], r["decls_and_directives"], r["build_units"], r["total_units"])
        )

    by_gate = collections.Counter(v["gate"] for v in scan_result["violations"])
    ool = scan_result["out_of_line_bill_methods"]
    ool_files = sorted({h["file"] for h in ool})
    lines.append(
        "  ANTI-GAMING GATES: MULTI-STMT-LINE=%d, OVERLONG-SEAM-LINE=%d, MACRO-STUFFING=%d, "
        "COMMA-OR-TERNARY-STUFFING=%d, OUT-OF-LINE-BILL-METHOD=%d (%d files, %s)"
        % (
            by_gate["MULTI-STMT-LINE"],
            by_gate["OVERLONG-SEAM-LINE"],
            by_gate["MACRO-STUFFING"],
            by_gate["COMMA-OR-TERNARY-STUFFING"],
            len(ool),
            len(ool_files),
            "BLOCKING" if scan_result["out_of_line_blocking"] else "advisory pre-regraft",
        )
    )
    for v in scan_result["violations"]:
        tag = (" [%s]" % v["scope_kind"]) if v.get("scope_kind") else ""
        lines.append("    FAIL %s%s %s:%d %s" % (v["gate"], tag, v["file"], v["line"], v["detail"]))
    if ool:
        prefix = "FAIL" if scan_result["out_of_line_blocking"] else "INFO"
        for h in ool[:30]:
            lines.append("    %s OUT-OF-LINE-BILL-METHOD %s:%d %s" % (prefix, h["file"], h["line"], h["detail"]))
        if len(ool) > 30:
            lines.append("    ... and %d more OUT-OF-LINE-BILL-METHOD definitions across %d files" % (len(ool) - 30, len(ool_files)))
    if budget_over:
        lines.append("  BUDGET CEILING EXCEEDED (%d):" % len(budget_over))
        for item in budget_over:
            lines.append("    FAIL BUDGET %s" % item)
    if budget_ratchet:
        lines.append("  BUDGET RATCHET-DOWN REQUIRED (%d):" % len(budget_ratchet))
        for item in budget_ratchet:
            lines.append("    FAIL RATCHET %s" % item)

    blocking_count = (
        len(scan_result["violations"])
        + (len(ool) if scan_result["out_of_line_blocking"] else 0)
        + len(budget_over or ())
        + len(budget_ratchet or ())
    )
    rc = 1 if (enforce and blocking_count > 0) else 0
    lines.append(
        "statement gate (%s): %d exec_stmts, %d total_units, %d anti-gaming hits, %d out-of-line Bill methods; exit %d"
        % ("enforce" if enforce else "report", t["exec_stmts"], t["total_units"], len(scan_result["violations"]), len(ool), rc)
    )
    return "\n".join(lines), rc


def main(argv=None):
    ap = argparse.ArgumentParser(description="Mechanical C++ statement-count and anti-gaming gate for Bill seams")
    ap.add_argument("--root", default=os.path.dirname(HERE), help="Repository root path")
    ap.add_argument("--base", default=None, help="Bill baseline git ref (default: auto-resolved Bill fork base)")
    ap.add_argument("--rev", default=None, help="Target git revision to check (default: working tree)")
    ap.add_argument("--report", action="store_true", help="Print per-file statement counts and flag packers (exit 0)")
    ap.add_argument("--enforce", action="store_true", help="Fail-closed enforcement mode (exit 1 on any violation)")
    ap.add_argument("--budget", default=None, help="Path to seam-statements-budget.json ratchet file")
    ap.add_argument("--write-budget", default=None, help="Write measured counts as a budget JSON file and exit 0")
    ap.add_argument("--require-no-out-of-line", action="store_true", help="Enforce OUT-OF-LINE-BILL-METHOD even without regraft-landed.json")
    ap.add_argument("--json", action="store_true", help="Emit JSON output")
    args = ap.parse_args(argv)

    if not args.report and not args.enforce and not args.write_budget:
        args.report = True

    try:
        scan = scan_repo(
            args.root,
            base_ref=args.base,
            rev=args.rev,
            require_no_out_of_line=args.require_no_out_of_line,
        )
        if args.write_budget:
            payload = make_budget_payload(scan)
            out_path = args.write_budget if os.path.isabs(args.write_budget) else os.path.join(args.root, args.write_budget)
            os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
            with open(out_path, "w", encoding="utf-8", newline="\n") as fh:
                json.dump(payload, fh, indent=1)
                fh.write("\n")
            print("wrote budget to %s (%d files, %d exec_stmts)" % (out_path, len(payload["files"]), payload["totals"]["exec_stmts"]))
            return 0

        budget_over, budget_ratchet = [], []
        budget_path = args.budget
        if budget_path is None and args.enforce:
            default_b = os.path.join(args.root, *DEFAULT_BUDGET_PATH.split("/"))
            if os.path.isfile(default_b):
                budget_path = default_b
        if budget_path is not None:
            bpath = budget_path if os.path.isabs(budget_path) else os.path.join(args.root, budget_path)
            try:
                with open(bpath, encoding="utf-8") as fh:
                    bdata = json.load(fh)
            except (OSError, ValueError) as exc:
                raise GateError("cannot read budget %s: %s" % (bpath, exc))
            budget_over, budget_ratchet = check_budget(scan, bdata)

        text_report, rc = format_report(scan, budget_over=budget_over, budget_ratchet=budget_ratchet, enforce=args.enforce)
        if args.json:
            payload = dict(scan, budget_over=budget_over, budget_ratchet=budget_ratchet, exit_code=rc)
            print(json.dumps(payload, indent=1))
        else:
            print(text_report)
        return rc
    except GateError as exc:
        sys.stderr.write("ERROR check_bill_statements: %s\n" % exc)
        return 2


if __name__ == "__main__":
    sys.exit(main())
