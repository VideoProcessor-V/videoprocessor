# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Single-beta libplacebo-388.dll renderer layout and runtime loading verification (Bill v2.0.11+).

Bill consolidated libplacebo onto the single Beta renderer (`vprenderer-beta/VideoProcessorVPRendererBeta.dll`
linked against `libplacebo-388.dll`, retiring legacy dual-variant loading in commit 73020cc22). This suite checks:
  1. The host ABI header (`LibplaceboRendererPluginApi.h`), `OptionalRendererLayout.h` beta contract, and
     `3rdparty/libplacebo-beta/bin/` all agree on a single `libplacebo-388.dll` and all 9 private runtime DLLs;
  2. `3rdparty/libplacebo-beta/bin/libplacebo-388.dll` loads cleanly in an isolated child process from its exact
     private path and exports a valid `pl_version()` string;
  3. Missing packaged renderer artifacts fail closed when a build root is checked (negative control);
  4. When an x64 Release build is present (or `VP_BUILD_ROOT` / `VP_TEST_REQUIRE_ALL=1` is set — as in the PY lane
     and `run_chain_gate.ps1 --no-skips`), `vprenderer-beta/VideoProcessorVPRendererBeta.dll` loads in an isolated
     child process, reports `VideoProcessorLibplaceboIsBeta() == True` and `VP_LIBPLACEBO_PLUGIN_API_VERSION`,
     resolves `libplacebo-388.dll` strictly from its own `vprenderer-beta` folder, and matches the SHA-256 of
     `src/VP-V/third_party/libplacebo-vpv/bin/libplacebo-388.dll` plus every companion runtime DLL in
     `3rdparty/libplacebo-beta/bin/`.
"""
import hashlib
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
API_HEADER = REPO / "src/VideoProcessor-Lib/vprenderer/LibplaceboRendererPluginApi.h"
LAYOUT_HEADER = REPO / "src/VideoProcessor-Lib/vprenderer/OptionalRendererLayout.h"
BUNDLED_BETA_BIN = REPO / "3rdparty/libplacebo-beta/bin"
VPV_PATCHED_LIBPLACEBO_BIN = REPO / "src/VP-V/third_party/libplacebo-vpv/bin"
BETA_DIR_NAME = "vprenderer-beta"
BETA_PLUGIN = "VideoProcessorVPRendererBeta.dll"
BETA_LIBPLACEBO = "libplacebo-388.dll"

_CHILD_LOAD_LIBPLACEBO = r"""
import ctypes, sys
from pathlib import Path

lib_dir = Path(sys.argv[1]).resolve()
lib_name = sys.argv[2]
lib_path = (lib_dir / lib_name).resolve()
kernel = ctypes.WinDLL("kernel32", use_last_error=True)
kernel.GetModuleHandleW.argtypes = [ctypes.c_wchar_p]
kernel.GetModuleHandleW.restype = ctypes.c_void_p
kernel.GetModuleFileNameW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p, ctypes.c_uint]
kernel.GetModuleFileNameW.restype = ctypes.c_uint

library = ctypes.CDLL(str(lib_path), winmode=0x100 | 0x800)
handle = kernel.GetModuleHandleW(lib_name)
assert handle, f"GetModuleHandleW failed for {lib_name}"
buf = ctypes.create_unicode_buffer(32768)
assert kernel.GetModuleFileNameW(handle, buf, len(buf)), "GetModuleFileNameW failed"
loaded = Path(buf.value).resolve()
assert loaded == lib_path, f"expected {lib_path}, loaded {loaded}"
library.pl_version.restype = ctypes.c_char_p
version = library.pl_version().decode("utf-8", "replace").strip()
assert version, "empty pl_version()"
print(f"PASS {lib_name}; {version}")
"""

_CHILD_LOAD_PLUGIN = r"""
import ctypes, sys
from pathlib import Path

beta_dir = Path(sys.argv[1]).resolve()
plugin_name = sys.argv[2]
lib_name = sys.argv[3]
expected_api = int(sys.argv[4])

plugin_path = (beta_dir / plugin_name).resolve()
lib_path = (beta_dir / lib_name).resolve()

kernel = ctypes.WinDLL("kernel32", use_last_error=True)
kernel.GetModuleHandleW.argtypes = [ctypes.c_wchar_p]
kernel.GetModuleHandleW.restype = ctypes.c_void_p
kernel.GetModuleFileNameW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p, ctypes.c_uint]
kernel.GetModuleFileNameW.restype = ctypes.c_uint

plugin = ctypes.CDLL(str(plugin_path), winmode=0x100 | 0x800)
plugin.VideoProcessorLibplaceboIsBeta.restype = ctypes.c_bool
plugin.VideoProcessorLibplaceboGetApiVersion.restype = ctypes.c_uint32
assert plugin.VideoProcessorLibplaceboIsBeta() is True, f"{plugin_name} reported IsBeta=False"
actual_api = plugin.VideoProcessorLibplaceboGetApiVersion()
assert actual_api == expected_api, f"{plugin_name} API {actual_api} != expected {expected_api}"

handle = kernel.GetModuleHandleW(lib_name)
assert handle, f"{lib_name} not loaded alongside {plugin_name}"
buf = ctypes.create_unicode_buffer(32768)
assert kernel.GetModuleFileNameW(handle, buf, len(buf)), "GetModuleFileNameW failed"
loaded = Path(buf.value).resolve()
assert loaded == lib_path, f"expected private {lib_path}, loaded {loaded}"

library = ctypes.CDLL(str(lib_path), winmode=0x100 | 0x800)
library.pl_version.restype = ctypes.c_char_p
version = library.pl_version().decode("utf-8", "replace").strip()
assert version, "empty pl_version()"
print(f"PASS {plugin_name}: API {actual_api}; {lib_name}; {version}")
"""


def build_root():
    return Path(os.environ.get("VP_BUILD_ROOT") or (REPO / "x64" / "Release"))


def resolve_beta_dir(root):
    """Locate vprenderer-beta under root (or root.parent when VP_BUILD_ROOT points at x64/Release/tests-beta)."""
    direct = root / BETA_DIR_NAME
    if direct.is_dir():
        return direct
    if root.name.lower() == "tests-beta" and (root.parent / BETA_DIR_NAME).is_dir():
        return root.parent / BETA_DIR_NAME
    return direct


def expected_api_version():
    """The renderer ABI version from the host's source header."""
    versions = re.findall(
        r"^\s*static\s+constexpr\s+uint32_t\s+VP_LIBPLACEBO_PLUGIN_API_VERSION\s*=\s*(\d+)\s*;",
        API_HEADER.read_text(encoding="utf-8"),
        re.MULTILINE,
    )
    assert len(versions) == 1, "Expected one renderer ABI version in the host header"
    return int(versions[0])


def expected_beta_dependencies():
    """Exact DLL names declared in OptionalRendererLayout::PrivateDependencies(true)."""
    text = LAYOUT_HEADER.read_text(encoding="utf-8")
    m = re.search(r"betaDependencies\s*=\s*\{([^}]*)\}", text, re.S)
    assert m is not None, "betaDependencies not found in OptionalRendererLayout.h"
    deps = re.findall(r'L"([^"]+)"', m.group(1))
    assert deps, "betaDependencies list is empty"
    return deps


def _sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def verify_packaged_beta_build(root):
    """Validate packaged vprenderer-beta layout and load VideoProcessorVPRendererBeta.dll in a child process."""
    beta_dir = resolve_beta_dir(root)
    plugin_path = beta_dir / BETA_PLUGIN
    if not plugin_path.is_file():
        raise AssertionError(f"missing {plugin_path}: build x64 Release first (VP_BUILD_ROOT={root})")
    deps = expected_beta_dependencies()
    for name in deps:
        dep_path = beta_dir / name
        if not dep_path.is_file():
            raise AssertionError(f"missing {dep_path}: build x64 Release first (VP_BUILD_ROOT={root})")
    libplacebo_dlls = sorted(p.name for p in beta_dir.glob("libplacebo-*.dll"))
    if libplacebo_dlls != [BETA_LIBPLACEBO]:
        raise AssertionError(f"expected single {BETA_LIBPLACEBO} in {beta_dir}, found {libplacebo_dlls}")
    for name in deps:
        if name == BETA_LIBPLACEBO:
            bundled = VPV_PATCHED_LIBPLACEBO_BIN / name
            if not bundled.is_file():
                raise AssertionError(f"missing VP-V patched {BETA_LIBPLACEBO}: {bundled}")
        else:
            bundled = BUNDLED_BETA_BIN / name
        staged = beta_dir / name
        if _sha256(staged) != _sha256(bundled):
            raise AssertionError(f"staged runtime mismatch for {name}: {staged} != {bundled}")
    api = expected_api_version()
    cmd = [sys.executable, "-I", "-B", "-c", _CHILD_LOAD_PLUGIN, str(beta_dir), BETA_PLUGIN, BETA_LIBPLACEBO, str(api)]
    done = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    if done.returncode != 0:
        raise AssertionError(f"child rc {done.returncode}\n{done.stdout}\n{done.stderr}")
    lines = [ln for ln in done.stdout.splitlines() if ln.startswith(f"PASS {BETA_PLUGIN}: API {api}; {BETA_LIBPLACEBO}; ")]
    if len(lines) != 1:
        raise AssertionError(f"unexpected child output:\n{done.stdout}\n{done.stderr}")
    version = lines[0].split("; ", 2)[2].strip()
    if not version:
        raise AssertionError(f"empty libplacebo version in: {lines[0]}")
    return lines[0]


class LibplaceboSingleBetaLayoutTests(unittest.TestCase):
    """Checks for Bill v2.0.11's single-beta libplacebo-388.dll layout and isolated DLL loading."""

    def test_api_header_and_optional_renderer_layout_specify_single_beta_388(self):
        api = expected_api_version()
        self.assertGreaterEqual(api, 34)
        layout = LAYOUT_HEADER.read_text(encoding="utf-8")
        self.assertIn(f'L"{BETA_DIR_NAME}"', layout)
        self.assertIn(f'L"{BETA_PLUGIN}"', layout)
        deps = expected_beta_dependencies()
        self.assertEqual(len(deps), 9, deps)
        self.assertEqual([d for d in deps if d.startswith("libplacebo-")], [BETA_LIBPLACEBO])
        bundled_libplacebo = sorted(p.name for p in BUNDLED_BETA_BIN.glob("libplacebo-*.dll"))
        self.assertEqual(bundled_libplacebo, [BETA_LIBPLACEBO])
        for name in deps:
            self.assertTrue((BUNDLED_BETA_BIN / name).is_file(), f"missing bundled beta dependency: {name}")
        self.assertTrue(
            (VPV_PATCHED_LIBPLACEBO_BIN / BETA_LIBPLACEBO).is_file(),
            f"missing VP-V patched libplacebo DLL: {VPV_PATCHED_LIBPLACEBO_BIN / BETA_LIBPLACEBO}",
        )

    def test_bundled_libplacebo_388_loads_isolated_in_child_process(self):
        cmd = [sys.executable, "-I", "-B", "-c", _CHILD_LOAD_LIBPLACEBO, str(BUNDLED_BETA_BIN), BETA_LIBPLACEBO]
        done = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        self.assertEqual(done.returncode, 0, f"child rc {done.returncode}\n{done.stdout}\n{done.stderr}")
        lines = [ln for ln in done.stdout.splitlines() if ln.startswith(f"PASS {BETA_LIBPLACEBO}; ")]
        self.assertEqual(len(lines), 1, done.stdout)
        version = lines[0].split("; ", 1)[1].strip()
        self.assertIn("388", version, lines[0])

    def test_missing_packaged_build_fails_closed(self):
        deps = expected_beta_dependencies()
        with tempfile.TemporaryDirectory() as tmp:
            empty_root = Path(tmp)
            with self.assertRaisesRegex(AssertionError, re.escape(BETA_PLUGIN)):
                verify_packaged_beta_build(empty_root)
            beta_dir = empty_root / BETA_DIR_NAME
            beta_dir.mkdir(parents=True)
            (beta_dir / BETA_PLUGIN).write_bytes(b"placeholder")
            for name in deps:
                if name != BETA_LIBPLACEBO:
                    (beta_dir / name).write_bytes(b"placeholder")
            with self.assertRaisesRegex(AssertionError, re.escape(BETA_LIBPLACEBO)):
                verify_packaged_beta_build(empty_root)
            (beta_dir / BETA_LIBPLACEBO).write_bytes(b"corrupted")
            with self.assertRaisesRegex(AssertionError, r"staged runtime mismatch"):
                verify_packaged_beta_build(empty_root)

    def test_packaged_beta_renderer_loads_and_matches_3rdparty_runtime(self):
        root = build_root()
        explicit = bool(os.environ.get("VP_BUILD_ROOT")) or os.environ.get("VP_TEST_REQUIRE_ALL") == "1"
        beta_dir = resolve_beta_dir(root)
        if not explicit and not beta_dir.is_dir():
            self.skipTest(f"no x64 Release build at {beta_dir} (set VP_BUILD_ROOT after building x64 Release)")
        line = verify_packaged_beta_build(root)
        self.assertIn(BETA_LIBPLACEBO, line)


if __name__ == "__main__":
    unittest.main()
