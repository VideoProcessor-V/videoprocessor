#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Fails when a test that uses the GPU has neither a Category attribute nor a manifest entry.

CPU only, seconds. Also fails on a manifest entry that matches no test (stale), an unknown
category, an entry whose category disagrees with a Category attribute on the same test, and a Category
attribute that names no known category (a typo such as Footge would leave the test in the CPU run, TQ-X2).
Footage, Corpus and Bench are excluded categories: their tests run only in a dedicated job (see
tools/gen_test_filters.py --job-env).
A ParkedCode entry (tests of VP-V code that is not in the shipping build) must carry unit=<path> and register=<id>
in its note, and fails when its unit now has a production caller (a stale park: remove the category).
UpstreamPrPending (the rejected old name of UpstreamPrExpectedRed) fails wherever it is used.
Usage: python tools/check_test_categories.py
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import categories_lib as lib  # noqa: E402


PRODUCTION_EXT = ('.cpp', '.h', '.hpp', '.inl', '.c')
UNIT_RE = re.compile(r'\bunit=([^\s;,]+)')
REGISTER_RE = re.compile(r'\bregister=([^\s;,]+)')


def _is_test_path(rel):
    low = rel.lower()
    return ('/tests/' in low or 'videoprocessor-test' in low or low.endswith('tests.cpp') or '/beta_gpu/' in low
            or 'betatests' in low)


def unit_callers(root, unit):
    """Production files outside the unit that include the unit's header (the unit is a file or a directory)."""
    unit = unit.replace('\\', '/').rstrip('/')
    full = os.path.join(root, unit)
    is_dir = os.path.isdir(full)
    stem = os.path.splitext(os.path.basename(unit))[0]
    needle = re.compile(r'#\s*include\s*[<"][^>"]*\b' + re.escape(stem) + r'\.(?:h|hpp|inl)[>"]')
    callers = []
    for dirpath, _dirs, files in os.walk(os.path.join(root, 'src')):
        for f in files:
            if not f.endswith(PRODUCTION_EXT):
                continue
            path = os.path.join(dirpath, f)
            rel = os.path.relpath(path, root).replace('\\', '/')
            if _is_test_path(rel) or rel == unit or (is_dir and rel.startswith(unit + '/')):
                continue
            if not is_dir and os.path.splitext(f)[0] == stem:
                continue
            with open(path, encoding='utf-8', errors='replace') as fh:
                text = fh.read()
            if is_dir:
                inc = re.compile(r'#\s*include\s*[<"][^>"]*' + re.escape(unit.split('src/', 1)[-1]) + r'/')
                if inc.search(text):
                    callers.append(rel)
            elif needle.search(text):
                callers.append(rel)
    return callers


def parked_problems(root, entries):
    problems = []
    for e in entries:
        if e['category'] != 'ParkedCode':
            continue
        note = e.get('note', '') or ''
        unit, register = UNIT_RE.search(note), REGISTER_RE.search(note)
        if not unit or not register:
            problems.append(f'manifest entry {e["value"]}: ParkedCode note needs unit=<path> and register=<id>')
            continue
        callers = unit_callers(root, unit.group(1))
        if callers:
            problems.append(f'manifest entry {e["value"]}: stale park, unit {unit.group(1)} has a production caller '
                            f'({callers[0]}); remove the ParkedCode category')
    return problems


def main():
    root = lib.repo_root()
    manifest = lib.load_manifest()
    problems = []
    used = set()
    total = gpu = 0
    for path in lib.test_sources(root):
        rel = os.path.relpath(path, root).replace('\\', '/')
        for t in lib.scan_file(path):
            total += 1
            cls, method = t['cls'], t['method']
            for i, e in enumerate(manifest['entries']):
                if lib.entry_matches(e, cls, method):
                    used.add(i)
            best = lib.best_entry(manifest['entries'], cls, method)   # the most specific entry wins, not the first (TQ-RG-C4)
            mapped = best['category'] if best else None
            cats = t.get('categories') or ([t['category']] if t['category'] else [])
            for c in cats:
                if c in lib.LEGACY_REJECTED_CATEGORIES:
                    problems.append(f'{rel}: {cls}::{method} uses the rejected category {c}; use UpstreamPrExpectedRed')
                elif c not in lib.KNOWN_CATEGORIES:
                    problems.append(f'{rel}: {cls}::{method} has an unknown Category attribute {c}')
            if t['gpu']:
                gpu += 1
                if not cats and not mapped:
                    problems.append(f'{rel}: {cls}::{method} uses the GPU and has no category (attribute or manifest entry)')
            if cats and mapped and mapped not in cats:
                problems.append(f'{rel}: {cls}::{method} attribute {cats} disagrees with the manifest ({mapped})')
            for rk in t.get('require_kinds', ()):
                if rk not in cats:
                    problems.append(
                        f'{rel}: {cls}::{method} calls RequireOrSkip(Kind::{rk}) without '
                        f'TEST_METHOD_ATTRIBUTE(L"Category", L"{rk}")'
                    )
    problems.extend(parked_problems(root, manifest['entries']))
    for i, e in enumerate(manifest['entries']):
        if e['category'] in lib.LEGACY_REJECTED_CATEGORIES:
            problems.append(f'manifest entry {e["value"]}: {e["category"]} is rejected; use UpstreamPrExpectedRed')
        elif e['category'] not in lib.KNOWN_CATEGORIES:
            problems.append(f'manifest entry {e["value"]}: unknown category {e["category"]}')
        if e.get('file') and not os.path.isfile(os.path.join(root, e['file'])):
            problems.append(f'manifest entry {e["value"]}: missing file {e["file"]}')
        if i not in used:
            problems.append(f'manifest entry {e["kind"]} {e["value"]} matches no test')
    print(f'{total} tests scanned, {gpu} use the GPU, {len(manifest["entries"])} manifest entries')
    for p in problems:
        print('FAIL ' + p)
    return 1 if problems else 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except lib.ScanError as e:
        print(f'FAIL {e}')
        sys.exit(2)
