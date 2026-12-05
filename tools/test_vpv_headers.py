# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""CF-C SMALL S4/S5 (conformance smalls, 2026-12-05): VP-V copyright headers and shipped shader wording.

S4: every VP-V-authored production source (.h/.hpp/.cpp/.inl/.glsl/.py) under src/VP-V and the VP-V-authored
projects (VideoProcessor-VPRendererFilter, -DvLoopback, -StreamRecorder, -FakeSpotread) carries
"Copyright(C) 2026 VP-V contributors" in its first 15 lines. Tests are excluded (any "tests" directory,
*Tests.cpp/.inl/.h/.hpp, test_*.py, conftest.py). A file that exists in Bill's tree at 246353416 is Bill's and is
listed in tools/vpv_header_exemptions.txt (a missing list is empty); every listed path must really exist there, or (a
vendored copy) its comment names "Bill file at 246353416: <bill path>", that path exists there and has the same basename.
S5: shipped shaders (shaders/*.glsl) name no projector model: the owner-display rule of tools/check_public_hygiene.py
(case-insensitive "fl", optional space/hyphen, "35").
Run: python -I -m pytest tools/test_vpv_headers.py
"""
import os
import re
import subprocess
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BILL_COMMIT = "246353416"
MARK = "Copyright(C) 2026 VP-V contributors"
HEAD_LINES = 15
ROOTS = (
    "src/VP-V",
    "src/VideoProcessor-VPRendererFilter",
    "src/VideoProcessor-DvLoopback",
    "src/VideoProcessor-StreamRecorder",
    "src/VideoProcessor-FakeSpotread",
)
EXTENSIONS = (".h", ".hpp", ".cpp", ".inl", ".glsl", ".py")
# The same pattern as tools/check_public_hygiene.py "owner-display" (mirrors tools/master_settings_common.py).
PROJECTOR_MODEL = re.compile(r"fl\s*-?\s*35", re.I)
TEST_FILE = re.compile(r"(Tests\.(cpp|inl|h|hpp)|^test_.*\.py|^conftest\.py)$")


def is_test_path(rel):
    parts = rel.split("/")
    return "tests" in parts[:-1] or TEST_FILE.search(parts[-1]) is not None


def production_sources(root):
    """Repo-relative (forward-slash) paths of the production sources under ROOTS."""
    out = []
    for top in ROOTS:
        for dirpath, _dirs, files in os.walk(os.path.join(root, top)):
            for name in files:
                if not name.endswith(EXTENSIONS):
                    continue
                rel = os.path.relpath(os.path.join(dirpath, name), root).replace("\\", "/")
                if not is_test_path(rel):
                    out.append(rel)
    return sorted(out)


def has_mark(path):
    with open(path, encoding="utf-8", errors="replace") as fh:
        for _ in range(HEAD_LINES):
            line = fh.readline()
            if not line:
                return False
            if MARK in line:
                return True
    return False


# A vendored copy names the Bill path it came from: "<repo path>  # ...; Bill file at 246353416: <bill path>".
BILL_PATH_NOTE = re.compile(r"Bill file at " + BILL_COMMIT + r":\s*(\S.*?)\s*$")


def load_exemption_entries(root):
    """(path, comment) pairs of tools/vpv_header_exemptions.txt ('#' starts the comment); missing file = empty."""
    path = os.path.join(root, "tools", "vpv_header_exemptions.txt")
    if not os.path.exists(path):
        return []
    out = []
    with open(path, encoding="utf-8") as fh:
        for line in fh:
            parts = line.split("#", 1)
            entry = parts[0].strip().replace("\\", "/")
            if entry:
                out.append((entry, parts[1].strip() if len(parts) > 1 else ""))
    return out


def load_exemptions(root):
    """The exempted paths of tools/vpv_header_exemptions.txt."""
    return [entry for entry, _comment in load_exemption_entries(root)]


def missing_headers(root, exemptions):
    exempt = set(exemptions)
    return [rel for rel in production_sources(root)
            if rel not in exempt and not has_mark(os.path.join(root, rel))]


def in_bill_tree(root, rel):
    r = subprocess.run(["git", "-C", root, "cat-file", "-e", BILL_COMMIT + ":" + rel], capture_output=True)
    return r.returncode == 0


def not_in_bill(root, entries):
    """The exemption paths (from (path, comment) pairs) that are not Bill's at BILL_COMMIT: the path itself is not in
    Bill's tree, and no "Bill file at BILL_COMMIT: <bill path>" note names an existing Bill file with the same basename."""
    bad = []
    for rel, comment in entries:
        if in_bill_tree(root, rel):
            continue
        note = BILL_PATH_NOTE.search(comment)
        if note:
            bill = note.group(1).replace("\\", "/")
            if bill.rsplit("/", 1)[-1] == rel.rsplit("/", 1)[-1] and in_bill_tree(root, bill):
                continue
        bad.append(rel)
    return bad


def shaders_naming(root, pattern):
    folder = os.path.join(root, "shaders")
    hits = []
    for name in sorted(os.listdir(folder)):
        if not name.endswith(".glsl"):
            continue
        with open(os.path.join(folder, name), encoding="utf-8", errors="replace") as fh:
            for number, line in enumerate(fh, 1):
                if pattern.search(line):
                    hits.append("shaders/%s:%d" % (name, number))
    return hits


def _write(root, rel, text):
    full = os.path.join(root, rel)
    os.makedirs(os.path.dirname(full), exist_ok=True)
    with open(full, "w", newline="\n", encoding="utf-8") as fh:
        fh.write(text)


class VpvHeaderTests(unittest.TestCase):
    def test_every_vpv_production_source_carries_the_vpv_header(self):
        missing = missing_headers(REPO, load_exemptions(REPO))
        self.assertEqual([], missing, "%d VP-V production file(s) lack '%s' in their first %d lines:\n%s"
                         % (len(missing), MARK, HEAD_LINES, "\n".join(missing)))

    def test_every_exemption_is_a_bill_file_at_246353416(self):
        bad = not_in_bill(REPO, load_exemption_entries(REPO))
        self.assertEqual([], bad, "exempted paths that are not in Bill's tree at %s:\n%s" % (BILL_COMMIT, "\n".join(bad)))

    def test_the_scan_covers_every_vpv_project(self):
        # Guards the checker itself: a renamed or emptied root would make the header test pass vacuously.
        sources = production_sources(REPO)
        for top in ROOTS:
            self.assertTrue(any(rel.startswith(top + "/") for rel in sources), "no production source found under " + top)

    def test_negative_control_planted_file_without_header_is_reported(self):
        with tempfile.TemporaryDirectory() as tmp:
            _write(tmp, "src/VP-V/core/Planted.h", "#pragma once\n// no notice here\n")
            _write(tmp, "src/VP-V/core/Marked.h", "// Copyright(C) 2026 VP-V contributors\n#pragma once\n")
            late = "".join("// line %d\n" % i for i in range(HEAD_LINES)) + "// " + MARK + "\n"
            _write(tmp, "src/VideoProcessor-DvLoopback/Late.cpp", late)
            _write(tmp, "src/VP-V/core/tests/PlantedTests.cpp", "// a test file is not checked\n")
            _write(tmp, "src/VP-V/modules/x/OtherTests.cpp", "// a test file is not checked\n")
            _write(tmp, "src/VP-V/modules/x/README.md", "not a source\n")
            _write(tmp, "src/VideoProcessor-Lib/Bill.cpp", "// outside the VP-V roots\n")
            self.assertEqual(["src/VP-V/core/Planted.h", "src/VideoProcessor-DvLoopback/Late.cpp"],
                             sorted(missing_headers(tmp, [])))
            self.assertEqual(["src/VideoProcessor-DvLoopback/Late.cpp"],
                             missing_headers(tmp, ["src/VP-V/core/Planted.h"]), "an exemption removes only that path")
            self.assertEqual([], load_exemptions(tmp), "a missing exemption list is empty")

    def test_negative_control_exemption_parsing_and_bill_check(self):
        with tempfile.TemporaryDirectory() as tmp:
            _write(tmp, "tools/vpv_header_exemptions.txt",
                   "# header comment\n\nsrc/VP-V/a.h  # Bill file at 246353416\nsrc\\VP-V\\b.cpp\n")
            self.assertEqual(["src/VP-V/a.h", "src/VP-V/b.cpp"], load_exemptions(tmp))
            self.assertEqual([("src/VP-V/a.h", "Bill file at 246353416"), ("src/VP-V/b.cpp", "")],
                             load_exemption_entries(tmp))
        # A path Bill's tree has passes; a VP-V-only path (VideoProcessor-VPRendererFilter is not in Bill's tree) fails.
        self.assertEqual([], not_in_bill(REPO, [("src/VideoProcessor-Lib/ACaptureDevice.h", "")]))
        fake = "src/VideoProcessor-VPRendererFilter/VPRendererFilter.cpp"
        self.assertEqual([fake], not_in_bill(REPO, [(fake, "")]))

    def test_negative_control_vendored_exemption_names_an_existing_bill_path(self):
        vendored = "src/VP-V/third_party/planted/ACaptureDevice.h"   # not in Bill's tree at this path
        note = "vendored third party; Bill file at 246353416: "
        self.assertEqual([], not_in_bill(REPO, [(vendored, note + "src/VideoProcessor-Lib/ACaptureDevice.h")]),
                         "a vendored copy whose note names an existing Bill file with the same basename passes")
        self.assertEqual([vendored], not_in_bill(REPO, [(vendored, note + "src/VideoProcessor-Lib/NoSuchBillFile.h")]),
                         "a note naming a non-existent Bill path fails")
        self.assertEqual([vendored], not_in_bill(REPO, [(vendored, note + "src/VideoProcessor-Lib/ACaptureDevice.cpp")]),
                         "a note naming a Bill file with another basename fails")
        self.assertEqual([vendored], not_in_bill(REPO, [(vendored, "vendored third party")]),
                         "no note and not in Bill's tree fails")
        with tempfile.TemporaryDirectory() as tmp:
            _write(tmp, "tools/vpv_header_exemptions.txt", vendored + "  # " + note + "src/VideoProcessor-Lib/ACaptureDevice.h\n")
            self.assertEqual([], not_in_bill(REPO, load_exemption_entries(tmp)), "the file line format parses")

    def test_shipped_shaders_name_no_projector_model(self):
        hits = shaders_naming(REPO, PROJECTOR_MODEL)
        self.assertEqual([], hits, "shipped shaders naming the projector model:\n" + "\n".join(hits))

    def test_negative_control_shader_scan_finds_a_planted_name(self):
        with tempfile.TemporaryDirectory() as tmp:
            # PUBLIC-HYGIENE-OK synthetic planted model name for the negative control
            _write(tmp, "shaders/a.glsl", "// fine\n// (FL35 light-meter fit)\n// (projector light-meter fit)\n")
            # PUBLIC-HYGIENE-OK synthetic planted model name for the negative control
            _write(tmp, "shaders/b.glsl", "// tuned on fl-35\n")
            # PUBLIC-HYGIENE-OK synthetic planted model name for the negative control
            _write(tmp, "shaders/notes.txt", "FL35 in a non-shader file is not scanned\n")
            self.assertEqual(["shaders/a.glsl:2", "shaders/b.glsl:1"], shaders_naming(tmp, PROJECTOR_MODEL))


if __name__ == "__main__":
    unittest.main()
