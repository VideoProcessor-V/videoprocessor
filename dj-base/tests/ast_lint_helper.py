"""Shared AST and source lint helper for zero clip-names, place-IDs, and hardcoded sizes."""
from __future__ import annotations

import ast
import io
import re
import tokenize
from typing import List, Optional, Sequence, Tuple, Union

FORBIDDEN_CLIPS: Tuple[str, ...] = ("Jockey", "ReadySetGo", "YachtRide", "crowd_run", "park_joy")
FORBIDDEN_CLIP_RES: Tuple[Tuple[str, re.Pattern[str]], ...] = tuple(
    (clip, re.compile(rf"(?<![A-Za-z0-9]){re.escape(clip)}(?![A-Za-z0-9])", flags=re.IGNORECASE))
    for clip in FORBIDDEN_CLIPS
)
FORBIDDEN_PLACE_RE = re.compile(r"(?<![A-Za-z0-9])(?:O(?:0[1-9]|[1-9][0-9])|B(?:0[1-9]|[1-9][0-9]))(?![A-Za-z0-9])")
FORBIDDEN_SIZES = {1080, 1920, 2160, 3840, 1088, 270, 480, 960, 540, 135, 240}
FORBIDDEN_STR_SIZE_RE = re.compile(r"(?<![0-9])(?:1920|1080|3840|2160)(?![0-9])")
_ALLOWED_HW_DESC_RE = re.compile(r"\b4K UHD \(3840x2160,\s*8\.29M px\)")
FORBIDDEN_PATH_RE = re.compile(r"(?:[A-Za-z]:[/\\]{1,2}Users[/\\]{1,2}|[Dd]:[/\\]{1,2}codex[/\\]{1,2}|/Users/)", flags=re.IGNORECASE)
FORBIDDEN_IMPORTS: Tuple[str, ...] = ("opt6_pieces", "opt6b_pieces")


def _strip_allowed_hw_desc(text: str) -> str:
    """Mask only the known 4K hardware spec descriptor prose in CardSpec."""
    return _ALLOWED_HW_DESC_RE.sub("", text)


def _eval_numeric_const(node: ast.AST) -> Optional[Union[int, float]]:
    """Constant-fold numeric literals, unary +/-, and arithmetic/bitwise BinOps."""
    if isinstance(node, ast.Constant) and isinstance(node.value, (int, float)) and not isinstance(node.value, bool):
        return node.value
    if isinstance(node, ast.UnaryOp) and isinstance(node.op, (ast.UAdd, ast.USub)):
        operand = _eval_numeric_const(node.operand)
        if operand is None:
            return None
        return +operand if isinstance(node.op, ast.UAdd) else -operand
    if isinstance(
        node,
        ast.BinOp,
    ) and isinstance(
        node.op,
        (
            ast.Add,
            ast.Sub,
            ast.Mult,
            ast.Div,
            ast.FloorDiv,
            ast.Mod,
            ast.Pow,
            ast.LShift,
            ast.RShift,
            ast.BitOr,
            ast.BitAnd,
            ast.BitXor,
        ),
    ):
        left = _eval_numeric_const(node.left)
        right = _eval_numeric_const(node.right)
        if left is None or right is None:
            return None
        if isinstance(node.op, ast.Add):
            return left + right
        if isinstance(node.op, ast.Sub):
            return left - right
        if isinstance(node.op, ast.Mult):
            return left * right
        if isinstance(node.op, ast.Div):
            if right == 0:
                return None
            return left / right
        if isinstance(node.op, ast.FloorDiv):
            if right == 0:
                return None
            return left // right
        if isinstance(node.op, ast.Mod):
            if right == 0:
                return None
            return left % right
        if isinstance(node.op, ast.Pow):
            if abs(right) > 64:
                return None
            return left ** right
        if isinstance(node.op, ast.LShift):
            if not isinstance(left, int) or not isinstance(right, int) or right < 0 or right > 64:
                return None
            return left << right
        if isinstance(node.op, ast.RShift):
            if not isinstance(left, int) or not isinstance(right, int) or right < 0 or right > 64:
                return None
            return left >> right
        if isinstance(node.op, ast.BitOr):
            if not isinstance(left, int) or not isinstance(right, int):
                return None
            return left | right
        if isinstance(node.op, ast.BitAnd):
            if not isinstance(left, int) or not isinstance(right, int):
                return None
            return left & right
        if isinstance(node.op, ast.BitXor):
            if not isinstance(left, int) or not isinstance(right, int):
                return None
            return left ^ right
    return None


def _eval_str_const(node: ast.AST, str_bindings: Optional[dict[str, str]] = None) -> Optional[str]:
    """Constant-fold string literals, simple local string bindings, f-strings, and Add concatenations."""
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        return node.value
    if isinstance(node, ast.Name) and str_bindings is not None and node.id in str_bindings:
        return str_bindings[node.id]
    if isinstance(node, ast.JoinedStr):
        parts: List[str] = []
        for val in node.values:
            if isinstance(val, ast.Constant) and isinstance(val.value, str):
                parts.append(val.value)
            elif isinstance(val, ast.FormattedValue):
                fv = _eval_str_const(val.value, str_bindings)
                if fv is None:
                    return None
                parts.append(fv)
            else:
                return None
        return "".join(parts)
    if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add):
        left = _eval_str_const(node.left, str_bindings)
        right = _eval_str_const(node.right, str_bindings)
        if left is not None and right is not None:
            return left + right
    return None


def _collect_import_and_str_bindings(tree: ast.AST) -> Tuple[set[str], dict[str, str]]:
    """Collect `from importlib import import_module as alias` names and simple constant-string bindings."""
    import_fn_aliases: set[str] = {"__import__", "import_module"}
    str_bindings: dict[str, str] = {}
    for node in ast.walk(tree):
        if isinstance(node, ast.ImportFrom) and node.module == "importlib":
            for alias in node.names:
                if alias.name == "import_module":
                    import_fn_aliases.add(alias.asname or alias.name)
        elif isinstance(node, ast.Assign) and len(node.targets) == 1 and isinstance(node.targets[0], ast.Name):
            val = _eval_str_const(node.value, str_bindings)
            if val is not None:
                str_bindings[node.targets[0].id] = val
    return import_fn_aliases, str_bindings


def _is_dynamic_import_call(node: ast.Call, import_fn_aliases: set[str]) -> bool:
    """Return True for `__import__(...)`, `importlib.import_module(...)`, and imported aliases."""
    fn = node.func
    if isinstance(fn, ast.Name) and fn.id in import_fn_aliases:
        return True
    if isinstance(fn, ast.Attribute) and fn.attr == "import_module":
        return True
    return False


def _extract_dynamic_import_target(node: ast.Call, str_bindings: dict[str, str]) -> Optional[str]:
    """Extract target module name from positional arg 0 or `name=` keyword argument."""
    if node.args:
        mod_name = _eval_str_const(node.args[0], str_bindings)
        if mod_name is not None:
            return mod_name
    for kw in node.keywords:
        if kw.arg == "name":
            mod_name = _eval_str_const(kw.value, str_bindings)
            if mod_name is not None:
                return mod_name
    return None


def scan_algorithm_source(
    src: str,
    filename: str,
    *,
    extra_forbidden_imports: Sequence[str] = (),
    forbid_numpy_attr: bool = False,
    ast_only_imports: bool = False,
) -> List[str]:
    """Scan Python source text for forbidden clip names, place IDs, module refs, paths, and hardcoded sizes."""
    violations: List[str] = []
    for clip, clip_re in FORBIDDEN_CLIP_RES:
        if clip_re.search(src):
            violations.append(f"{filename}: forbidden clip name {clip!r}")
    for m in FORBIDDEN_PLACE_RE.finditer(src):
        violations.append(f"{filename}: forbidden place ID {m.group(0)!r}")
    for m in FORBIDDEN_PATH_RE.finditer(src):
        violations.append(f"{filename}: forbidden personal/Windows path {m.group(0)!r}")

    all_forbidden_imports = tuple(FORBIDDEN_IMPORTS) + tuple(extra_forbidden_imports)
    if not ast_only_imports:
        for mod_bad in all_forbidden_imports:
            if mod_bad in src:
                violations.append(f"{filename}: forbidden module reference {mod_bad!r}")

    # Scan comments for hardcoded size literals (1920/1080/3840/2160).
    try:
        for tok in tokenize.generate_tokens(io.StringIO(src).readline):
            if tok.type == tokenize.COMMENT:
                for m in FORBIDDEN_STR_SIZE_RE.finditer(_strip_allowed_hw_desc(tok.string)):
                    violations.append(f"{filename}:{tok.start[0]}: hardcoded size {m.group(0)} in comment")
    except tokenize.TokenError:
        pass

    tree = ast.parse(src, filename=filename)
    import_fn_aliases, str_bindings = _collect_import_and_str_bindings(tree)
    reported_folded_lines: set[Tuple[int, int]] = set()
    reported_str_concat: set[Tuple[int, str]] = set()
    src_lines = src.splitlines()
    for node in ast.walk(tree):
        lineno = getattr(node, "lineno", 0)
        # Numeric literals and constant-folded numeric BinOp/UnaryOp expressions.
        if isinstance(node, (ast.Constant, ast.BinOp, ast.UnaryOp)):
            num_val = _eval_numeric_const(node)
            if num_val is not None and int(num_val) == num_val and int(num_val) in FORBIDDEN_SIZES:
                key = (lineno, int(num_val))
                if key not in reported_folded_lines:
                    reported_folded_lines.add(key)
                    if isinstance(node, ast.Constant):
                        violations.append(f"{filename}:{lineno}: hardcoded size {num_val}")
                    else:
                        violations.append(f"{filename}:{lineno}: hardcoded size {int(num_val)} (constant-folded)")

        # String/bytes literals, f-string literal fragments, and folded string concatenations.
        if isinstance(node, ast.Constant) and isinstance(node.value, str):
            for m in FORBIDDEN_STR_SIZE_RE.finditer(_strip_allowed_hw_desc(node.value)):
                violations.append(f"{filename}:{lineno}: hardcoded size {m.group(0)} in string literal")
        elif isinstance(node, ast.Constant) and isinstance(node.value, bytes):
            decoded = node.value.decode("latin-1", errors="ignore")
            for m in FORBIDDEN_STR_SIZE_RE.finditer(_strip_allowed_hw_desc(decoded)):
                violations.append(f"{filename}:{lineno}: hardcoded size {m.group(0)} in bytes literal")
        elif isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add):
            folded = _eval_str_const(node, str_bindings)
            if folded is not None:
                cur_line = src_lines[lineno - 1] if 0 < lineno <= len(src_lines) else ""
                for clip, clip_re in FORBIDDEN_CLIP_RES:
                    if clip_re.search(folded) and not clip_re.search(cur_line):
                        skey = (lineno, f"clip:{clip}")
                        if skey not in reported_str_concat:
                            reported_str_concat.add(skey)
                            violations.append(f"{filename}:{lineno}: forbidden clip name {clip!r} (string concat)")
                for m in FORBIDDEN_PLACE_RE.finditer(folded):
                    skey = (lineno, f"place:{m.group(0)}")
                    if skey not in reported_str_concat:
                        reported_str_concat.add(skey)
                        violations.append(f"{filename}:{lineno}: forbidden place ID {m.group(0)!r} (string concat)")
                for m in FORBIDDEN_STR_SIZE_RE.finditer(_strip_allowed_hw_desc(folded)):
                    skey = (lineno, f"size:{m.group(0)}")
                    if skey not in reported_str_concat:
                        reported_str_concat.add(skey)
                        violations.append(f"{filename}:{lineno}: hardcoded size {m.group(0)} (string concat)")
                for m in FORBIDDEN_PATH_RE.finditer(folded):
                    skey = (lineno, f"path:{m.group(0)}")
                    if skey not in reported_str_concat:
                        reported_str_concat.add(skey)
                        violations.append(f"{filename}:{lineno}: forbidden personal/Windows path {m.group(0)!r} (string concat)")

        if isinstance(node, ast.Import):
            if ast_only_imports:
                for alias in node.names:
                    for bad in all_forbidden_imports:
                        if alias.name == bad or alias.name.startswith(bad + "."):
                            violations.append(f"{filename}: forbidden import {alias.name!r}")
        elif isinstance(node, ast.ImportFrom) and node.module:
            if ast_only_imports:
                for bad in all_forbidden_imports:
                    if node.module == bad or node.module.startswith(bad + "."):
                        violations.append(f"{filename}: forbidden import {node.module!r}")
        elif isinstance(node, ast.Call) and _is_dynamic_import_call(node, import_fn_aliases):
            mod_name = _extract_dynamic_import_target(node, str_bindings)
            if mod_name is not None:
                for bad in all_forbidden_imports:
                    if mod_name == bad or mod_name.startswith(bad + "."):
                        violations.append(f"{filename}:{lineno}: forbidden dynamic import {mod_name!r}")
        if forbid_numpy_attr and isinstance(node, ast.Attribute) and node.attr == "numpy":
            violations.append(f"{filename}:{lineno}: forbidden .numpy() call in GPU-native module")
    return violations
