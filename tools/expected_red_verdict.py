#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Verdict for the expected-red lane (UpstreamPrExpectedRed tests, run by tools/run_expected_red.ps1).

These tests assert an unmerged Bill-upstream fix, so each must FAIL with an assertion message. Exit 0 only when the
number of results in the TRX equals the manifest count and every expected test is Failed with an assertion message.
Messages:  count <n> != <m> | missing: <name> | Bill fixed <name> upstream: move it to Cpu | <name>: failed without an assertion
Usage: python tools/expected_red_verdict.py <trx> [--manifest <test-categories.json>]
"""
import argparse
import os
import sys
import xml.etree.ElementTree as ET

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import categories_lib as lib  # noqa: E402
import gen_test_filters as gen  # noqa: E402


def _local(tag):
    return tag.rsplit('}', 1)[-1]


def read_results(trx_path):
    """{test name: (outcome, message)} from the UnitTestResult elements of a TRX file."""
    results = {}
    for el in ET.parse(trx_path).getroot().iter():
        if _local(el.tag) != 'UnitTestResult':
            continue
        message = ''
        for sub in el.iter():
            if _local(sub.tag) == 'Message' and sub.text:
                message = sub.text
                break
        results[el.get('testName') or ''] = (el.get('outcome') or '', message)
    return results


def verdict(results, expected):
    problems = []
    if len(results) != len(expected):
        problems.append(f'count {len(results)} != {len(expected)}')
    for token in expected:
        method = token.split('::')[-1]
        hit = next((v for k, v in results.items() if k == token or k.split('::')[-1] == method), None)
        if hit is None:
            problems.append(f'missing: {token}')
        elif hit[0] == 'Passed':
            problems.append(f'Bill fixed {token} upstream: move it to Cpu')
        elif hit[0] != 'Failed' or 'assert' not in hit[1].lower():
            problems.append(f'{token}: {hit[0]} without an assertion message')
    return problems


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('trx')
    ap.add_argument('--manifest')
    a = ap.parse_args()
    manifest = lib.load_manifest(a.manifest)
    expected = gen.explicit_tests_list(manifest, mode='expected_red')
    problems = verdict(read_results(a.trx), expected)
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
