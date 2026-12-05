#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Verdict for the expected-red lane (UpstreamPrExpectedRed tests, run by tools/run_expected_red.ps1).

These tests assert an unmerged Bill-upstream fix, so each must FAIL with its expected failure message (assertion
message, or 'Unhandled C++ Exception' when explicitly pinned via manifest `expectedMessage`, `--fragments`, or
`--use-pinned-fragments`). Exit 0 only when the TRX result count equals the manifest count and every expected test
is Failed with the expected message.
Messages:  count <n> != <m> | missing: <name> | Bill fixed <name> upstream: move it to Cpu |
           <name>: <outcome> without an assertion message | <name>: failure message missing expected fragment '<frag>' |
           <name>: no expected message fragment pinned
Usage: python tools/expected_red_verdict.py <trx> [--manifest <test-categories.json>]
              [--fragments <json>] [--use-pinned-fragments] [--require-fragments]
"""
import argparse
import json
import os
import sys
import xml.etree.ElementTree as ET

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import categories_lib as lib  # noqa: E402
import gen_test_filters as gen  # noqa: E402

EXCEPTION_FRAGMENT = 'unhandled c++ exception'

# RA4-L2: Per-test expected failure message fragments observed on the untouched Bill upstream code for each
# UpstreamPrExpectedRed test. Three throw std::runtime_error (MSVC CppUnitTest reports 'Unhandled C++ Exception');
# six fail assertions. Entries carrying `expectedMessage` in the manifest (or `--fragments`) take precedence.
PINNED_EXPECTED_MESSAGES = {
    'CaptureLayerAuditTests::DisplayModeConstructorFollowsRefreshPolicy': 'Unhandled C++ Exception',
    'CaptureLayerAuditTests::BitsPerPixelCoversEveryDeckLinkRgbPacking': 'Unhandled C++ Exception',
    'FileFrameFormatterTests::NoopFormatterDeclaresTheFileContracts': 'Unhandled C++ Exception',
    'DisplayRuleExpressionAuditTests::ExponentNumbersAreNotSplitAsRanges': 'Assert failed',
    'BugHunt20261017CaptureTests::DeckLinkRec601MapsActiveLinesToTheStandard': 'Assert failed',
    'DisplayRuleExpressionAuditTests::UnknownVariableIsConsistentAcrossNotEqualAndNegation':
        '!(==) must agree with != while the EOTF is unknown',
    'DisplayRuleExpressionAuditTests::SourceRateRoundsToTheNearestWholeRate': 'Expected:<60> Actual:<59>',
    'QueueTimingFixesTests::TimingClockDiffKeepsTheFraction': 'Expected:<8.333> Actual:<8>',
    'BugHunt2CaptureTests::TimingClockDiffKeepsSubMillisecondPrecision': 'Expected:<8.333> Actual:<8> - was 8',
}


def _local(tag):
    return tag.rsplit('}', 1)[-1]


def read_results(trx_path):
    """{Class::Method (or testName when no TestDefinitions match): (outcome, message)} from a TRX file."""
    root = ET.parse(trx_path).getroot()
    id_to_token = {}
    for el in root.iter():
        if _local(el.tag) != 'UnitTest':
            continue
        tid = el.get('id') or ''
        for sub in el.iter():
            if _local(sub.tag) == 'TestMethod':
                raw_name = sub.get('name') or ''
                parts = [p for p in raw_name.split('::') if p]
                if len(parts) >= 2:
                    id_to_token[tid] = f'{parts[-2]}::{parts[-1]}'
                elif sub.get('className') and el.get('name'):
                    cls = sub.get('className').split('.')[-1]
                    id_to_token[tid] = f'{cls}::{el.get("name")}'
                break
    results = {}
    for el in root.iter():
        if _local(el.tag) != 'UnitTestResult':
            continue
        message = ''
        for sub in el.iter():
            if _local(sub.tag) == 'Message' and sub.text:
                message = sub.text
                break
        tid = el.get('testId') or ''
        key = id_to_token.get(tid) or (el.get('testName') or '')
        results[key] = (el.get('outcome') or '', message)
    return results


def _validate_fragment(token, frag, source):
    if not isinstance(frag, str) or not frag.strip():
        raise lib.ScanError(f'{source}: expectedMessage for {token!r} must be a non-empty string')
    return frag


def manifest_fragments(manifest):
    """{token: expectedMessage} for UpstreamPrExpectedRed entries that pin an expectedMessage in the manifest."""
    out = {}
    for entry in manifest.get('entries', ()):
        if entry.get('category') != 'UpstreamPrExpectedRed':
            continue
        if 'expectedMessage' not in entry or entry['expectedMessage'] is None:
            continue
        token = entry.get('value') or ''
        out[token] = _validate_fragment(token, entry['expectedMessage'], 'manifest')
    return out


def load_fragments(path):
    """Load {token: fragment} from a JSON file (flat dict or {"fragments": {...}})."""
    try:
        with open(path, encoding='utf-8') as f:
            data = json.load(f)
    except json.JSONDecodeError as e:
        raise lib.ScanError(f'fragments file {path}: {e}') from e
    if isinstance(data, dict) and 'fragments' in data and isinstance(data['fragments'], dict):
        raw = data['fragments']
    elif isinstance(data, dict):
        raw = data
    else:
        raise lib.ScanError(f'fragments file {path}: expected a JSON object')
    return {k: _validate_fragment(k, v, path) for k, v in raw.items() if not str(k).startswith('_')}


def _lookup_fragment(fragments, token):
    """Exact Class::Method fragment lookup (never silently collides on bare method names across classes)."""
    if not fragments:
        return None
    return fragments.get(token)


def _lookup_result(results, token):
    """Exact Class::Method result lookup; falls back to a bare method-name key only when the result has no class."""
    if token in results:
        return results[token]
    method = token.split('::')[-1]
    return results.get(method)


def verdict(results, expected, expected_fragments=None, require_fragments=False):
    problems = []
    if len(results) != len(expected):
        problems.append(f'count {len(results)} != {len(expected)}')
    for token in expected:
        hit = _lookup_result(results, token)
        if hit is None:
            problems.append(f'missing: {token}')
        elif hit[0] == 'Passed':
            problems.append(f'Bill fixed {token} upstream: move it to Cpu')
        elif hit[0] != 'Failed':
            problems.append(f'{token}: {hit[0]} without an assertion message')
        else:
            msg_lower = hit[1].lower()
            frag = _lookup_fragment(expected_fragments, token)
            if frag is None:
                if require_fragments:
                    problems.append(f'{token}: no expected message fragment pinned')
                elif 'assert' not in msg_lower:
                    problems.append(f'{token}: {hit[0]} without an assertion message')
            elif frag.strip().lower() == EXCEPTION_FRAGMENT:
                if EXCEPTION_FRAGMENT not in msg_lower:
                    problems.append(f'{token}: failure message missing expected fragment {frag!r}')
            else:
                if 'assert' not in msg_lower:
                    problems.append(f'{token}: {hit[0]} without an assertion message')
                elif frag.lower() not in msg_lower:
                    problems.append(f'{token}: failure message missing expected fragment {frag!r}')
    return problems


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('trx')
    ap.add_argument('--manifest')
    ap.add_argument('--fragments', help='JSON map of Class::Method -> expected assertion message fragment')
    ap.add_argument('--use-pinned-fragments', action='store_true',
                    help='use built-in PINNED_EXPECTED_MESSAGES for tests without a manifest expectedMessage')
    ap.add_argument('--require-fragments', action='store_true',
                    help='fail when any expected-red test lacks a pinned expected message fragment')
    a = ap.parse_args()
    manifest = lib.load_manifest(a.manifest)
    expected = gen.explicit_tests_list(manifest, mode='expected_red')
    fragments = dict(PINNED_EXPECTED_MESSAGES) if a.use_pinned_fragments else {}
    fragments.update(manifest_fragments(manifest))
    if a.fragments:
        fragments.update(load_fragments(a.fragments))
    problems = verdict(read_results(a.trx), expected, expected_fragments=fragments,
                       require_fragments=a.require_fragments)
    for p in problems:
        print(p)
    print(f'expected-red verdict: {"FAIL" if problems else "ok"} ({len(expected)} tests)')
    return 1 if problems else 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (lib.ScanError, OSError, ET.ParseError) as e:
        print(f'expected_red_verdict: error: {e}', file=sys.stderr)
        sys.exit(2)
