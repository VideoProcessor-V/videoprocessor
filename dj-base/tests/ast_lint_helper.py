"""Shared AST and source lint helper for zero clip-names, place-IDs, and hardcoded sizes."""
from __future__ import annotations

import ast
import re
from typing import List, Sequence, Tuple

FORBIDDEN_CLIPS: Tuple[str, ...] = ("Jockey", "ReadySetGo", "YachtRide", "crowd_run", "park_joy")
FORBIDDEN_PLACE_RE = re.compile(r"(?<![A-Za-z0-9])(?:O(?:0[1-9]|1[0-8])|B(?:0[1-9]|1[0-9]|2[0-6]))(?![A-Za-z0-9])")
FORBIDDEN_SIZES = {1080, 1920, 2160, 3840, 1088, 270, 480, 960, 540, 135, 240}
FORBIDDEN_IMPORTS: Tuple[str, ...] = ("opt6_pieces", "opt6b_pieces")


def scan_algorithm_source(
    src: str,
    filename: str,
    *,
    extra_forbidden_imports: Sequence[str] = (),
    forbid_numpy_attr: bool = False,
    ast_only_imports: bool = False,
) -> List[str]:
    """Scan Python source text for forbidden clip names, place IDs, module refs, and hardcoded sizes."""
    violations: List[str] = []
    for clip in FORBIDDEN_CLIPS:
        if re.search(rf"(?<![A-Za-z0-9]){re.escape(clip)}(?![A-Za-z0-9])", src, flags=re.IGNORECASE):
            violations.append(f"{filename}: forbidden clip name {clip!r}")
    for m in FORBIDDEN_PLACE_RE.finditer(src):
        violations.append(f"{filename}: forbidden place ID {m.group(0)!r}")

    all_forbidden_imports = tuple(FORBIDDEN_IMPORTS) + tuple(extra_forbidden_imports)
    if not ast_only_imports:
        for mod_bad in all_forbidden_imports:
            if mod_bad in src:
                violations.append(f"{filename}: forbidden module reference {mod_bad!r}")

    tree = ast.parse(src, filename=filename)
    for node in ast.walk(tree):
        if isinstance(node, ast.Constant) and isinstance(node.value, (int, float)):
            if not isinstance(node.value, bool) and int(node.value) == node.value and int(node.value) in FORBIDDEN_SIZES:
                violations.append(f"{filename}:{getattr(node, 'lineno', 0)}: hardcoded size {node.value}")
        elif ast_only_imports and isinstance(node, ast.Import):
            for alias in node.names:
                for bad in all_forbidden_imports:
                    if alias.name == bad or alias.name.startswith(bad + "."):
                        violations.append(f"{filename}: forbidden import {alias.name!r}")
        elif ast_only_imports and isinstance(node, ast.ImportFrom) and node.module:
            for bad in all_forbidden_imports:
                if node.module == bad or node.module.startswith(bad + "."):
                    violations.append(f"{filename}: forbidden import {node.module!r}")
        if forbid_numpy_attr and isinstance(node, ast.Attribute) and node.attr == "numpy":
            violations.append(f"{filename}:{getattr(node, 'lineno', 0)}: forbidden .numpy() call in GPU-native module")
    return violations
