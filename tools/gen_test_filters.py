#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Generates the vstest /TestCaseFilter that keeps GPU/hardware tests out of the CPU run.

The native test adapter cannot be trusted to select by trait alone, so the filter lists the
excluded categories AND the name clauses of every manifest entry in an excluded category.
Usage: python tools/gen_test_filters.py [--cpu] [--gpu [--categories A,B]] [--gpuwarp] [--compare "<filter>"]
  --cpu      print the CPU filter (default)
  --gpu      print the complementary selection (excluded categories and manifest entries, OR-ed)
  --categories  with --gpu: restrict to these excluded categories (e.g. GpuHardware,GpuOnScreen keeps the
             meter and projector tests out of a GPU run; UpstreamStale selects only the quarantined
             upstream-stale Bill tests, which the CPU run leaves out)
  --names-only  drop the Category= / Category!= clauses and keep only the name clauses: the text for a build-queue line, because
             tools/check_trx_coverage.py cannot match a trait (a Category term is a usage error there) and the native adapter does not
             select by trait anyway. Fails (exit 2) when no name clause is left (no test carries the category)
  --job-env CATEGORY  print the environment of that category's dedicated job as a queue-line env= value
             (Footage, Corpus, Bench: a missing clip, corpus or opt-in FAILS in that job). Pair it with
             --gpu --categories CATEGORY for the filter; the categories are in no other lane (TQ-X2)
  --gpuwarp  print the selection of the GpuWarp tests (WARP-capable GPU tests), for a run with
             VP_TEST_GPU=hardware: the owner rule is that these run on WARP (CPU run) and on the real GPU
  --emit-tests-list  enumerate every test from source and print explicit method names (comma-separated for
             vstest /Tests:, or one per line with --per-line) for the selected lane (--cpu, --gpu, --gpuwarp),
             strictly dropping all excluded categories (GpuHardware/GpuOnScreen/dedicated jobs) by both attribute
             and manifest (B11 M5)
  --expected-red  print the expected-red lane selection (UpstreamPrExpectedRed: tests asserting an unmerged upstream
             fix; they fail by design): comma-separated Class::Method, or one per line with --per-line. Used by
             tools/run_expected_red.ps1 and tools/expected_red_verdict.py
  --list-parked  print the Class/method names of the ParkedCode tests (code not in the shipping build), one per line
  --compare  compare the CPU filter's clauses with a canonical filter (set comparison)
"""
import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import categories_lib as lib  # noqa: E402


BETA_HOST_ONLY_DIRS = (
    'src/vp-v/tests/beta_gpu/',
    'src/videoprocessor-betatests/',
)


def _is_beta_host_only_path(path):
    """True for test sources compiled only into VideoProcessor-BetaTestsHost.dll (never VideoProcessor-Test.dll)."""
    norm = (path or '').replace('\\', '/').lower()
    return any(norm.startswith(d) or ('/' + d) in norm for d in BETA_HOST_ONLY_DIRS)


def _is_beta_host_only_entry(entry):
    """True for manifest entries whose source lives in the Beta host (never VideoProcessor-Test.dll)."""
    return _is_beta_host_only_path(entry.get('file', ''))


def _native_test_sources(root):
    """Test sources belonging to VideoProcessor-Test.dll (excludes all Beta-host-only test sources)."""
    for path in lib.test_sources(root):
        if not _is_beta_host_only_path(path):
            yield path


def clause(entry, negate):
    kind, value = entry['kind'], entry['value']
    bang = '!' if negate else ''
    if kind in ('class', 'classPrefix'):
        return f'FullyQualifiedName{bang}~{value}'
    if kind == 'method':
        return f'Name{bang}={value.split("::")[-1]}'
    return f'Name{bang}~{value}'


def _effective_categories(entries, t):
    """Return (effective_set, best_manifest_entry, attr_cats) for one scanned test."""
    cls, method = t['cls'], t['method']
    attr_cats = t.get('categories') or ([t['category']] if t['category'] else [])
    best = lib.best_entry(entries, cls, method)
    effective = set(attr_cats)
    if best:
        effective.add(best['category'])
    return effective, best, attr_cats


def _shadowed_out_of_gpu_cats(entries, t, cats):
    """True when test t must not run in a --gpu lane restricted to `cats`.

    Dedicated-job categories (Footage, Corpus, Bench, LoopRig, ParkedNets) own the test unless
    explicitly requested in `cats`, preventing dual-tagged GpuHardware+Bench/Corpus/Footage tests
    from leaking into default GPU runs and skip-passing. GpuOnScreen tests likewise stay out unless
    GpuOnScreen is requested. More-specific method/methodPrefix overrides (e.g. Cpu inside a
    GpuHardware class) or non-matching Category attributes also shadow broader class/prefix entries.
    """
    cat_set = set(cats)
    effective, best, attr_cats = _effective_categories(entries, t)
    if any(c in lib.DEDICATED_JOB_ONLY and c not in cat_set for c in effective):
        return True
    if 'GpuOnScreen' in effective and 'GpuOnScreen' not in cat_set:
        return True
    if best and best['kind'] in ('method', 'methodPrefix') and best['category'] not in cat_set:
        if not any(c in cat_set for c in attr_cats):
            return True
    if attr_cats and not any(c in cat_set for c in attr_cats):
        return True
    return False


def attribute_names(manifest, cats, exclude_shadowed=True):
    """Methods carrying a Category attribute in cats that no native manifest entry of cats already covers."""
    native_entries = [e for e in manifest['entries'] if not _is_beta_host_only_entry(e)]
    names = []
    for path in _native_test_sources(lib.repo_root()):
        for t in lib.scan_file(path):
            t_cats = t.get('categories') or ([t['category']] if t['category'] else [])
            if not any(c in cats for c in t_cats):
                continue
            if exclude_shadowed and _shadowed_out_of_gpu_cats(native_entries, t, cats):
                continue
            if any(e['category'] in cats and lib.entry_matches(e, t['cls'], t['method'])
                   for e in native_entries):
                continue
            if t['method'] not in names:
                names.append(t['method'])
    return sorted(names)


def clauses(manifest, negate, cats=None):
    cats = lib.EXCLUDED_FROM_CPU if cats is None else cats
    out = []
    for e in manifest['entries']:
        if _is_beta_host_only_entry(e):
            continue
        if e['category'] in cats:
            c = clause(e, negate)
            if c not in out:
                out.append(c)
    bang = '!' if negate else ''
    for n in attribute_names(manifest, cats, exclude_shadowed=not negate):
        out.append(f'Name{bang}={n}')
    return out


def cpu_filter(manifest):
    parts = clauses(manifest, True) + [f'Category!={c}' for c in lib.EXCLUDED_FROM_CPU]
    return '&'.join(parts)


def shadowed_in_gpu_entries(manifest, cats):
    """Map manifest entry index -> (kept_count, sorted unique (cls, method) shadowed out of `cats`)."""
    native_entries = [e for e in manifest['entries'] if not _is_beta_host_only_entry(e)]
    selected = [(i, e) for i, e in enumerate(native_entries) if e['category'] in cats]
    kept = {i: 0 for i, _ in selected}
    shadowed = {i: set() for i, _ in selected}
    for path in _native_test_sources(lib.repo_root()):
        for t in lib.scan_file(path):
            cls, method = t['cls'], t['method']
            for i, e in selected:
                if not lib.entry_matches(e, cls, method):
                    continue
                if _shadowed_out_of_gpu_cats(native_entries, t, cats):
                    shadowed[i].add((cls, method))
                else:
                    kept[i] += 1
    return {i: (kept[i], sorted(shadowed[i])) for i, _ in selected}


def gpu_filter(manifest, cats=None):
    cats = lib.GPU_DEFAULT_EXCLUDED if cats is None else cats
    cat_set = set(cats)
    native_entries = [e for e in manifest['entries'] if not _is_beta_host_only_entry(e)]
    entry_shadow = shadowed_in_gpu_entries(manifest, cats)
    disallowed_cats = sorted((set(lib.DEDICATED_JOB_ONLY) | {'GpuOnScreen'}) - cat_set)
    cat_guards = [f'Category!={ex}' for ex in disallowed_cats]
    parts = []
    for i, e in enumerate(native_entries):
        if e['category'] not in cats:
            continue
        kept_count, shadowed = entry_shadow[i]
        # Drop an entry whose matched native tests are ALL shadowed out of `cats` (e.g. a class
        # where every method is dual-tagged Footage), so check_trx_coverage never sees a 0-executed term.
        if shadowed and kept_count == 0:
            continue
        c = clause(e, False)
        if shadowed:
            exclusions = [
                f'FullyQualifiedName!~{cls}::{m}' if cls else f'Name!={m}'
                for cls, m in shadowed
            ]
            c = '&'.join([c] + sorted(set(exclusions)))
        if c not in parts:
            parts.append(c)
    for n in attribute_names(manifest, cats, exclude_shadowed=True):
        c = f'Name={n}'
        if c not in parts:
            parts.append(c)
    for c in cats:
        # Broad non-dedicated category clauses (e.g. Category=GpuHardware) must never override
        # per-method exclusions and pull in dual-tagged Bench/Corpus/Footage/GpuOnScreen tests.
        if c not in lib.DEDICATED_JOB_ONLY and c != 'GpuOnScreen' and cat_guards:
            parts.append('&'.join([f'Category={c}'] + cat_guards))
        else:
            parts.append(f'Category={c}')
    return '|'.join(parts)


def names_filter(manifest, names, allow_cats=()):
    """Build vstest OR-clauses for -Names tokens, excluding unrequested DEDICATED_JOB_ONLY and GpuOnScreen tests."""
    native_entries = [e for e in manifest['entries'] if not _is_beta_host_only_entry(e)]
    disallowed = sorted((set(lib.DEDICATED_JOB_ONLY) | {'GpuOnScreen'}) - set(allow_cats or ()))
    cat_guards = [f'Category!={c}' for c in disallowed]
    scanned = [t for path in _native_test_sources(lib.repo_root()) for t in lib.scan_file(path)]
    parts = []
    for raw in names:
        name = (raw or '').strip()
        if not name:
            continue
        nl = name.lower()
        kept = 0
        shadowed = set()
        for t in scanned:
            cls, method = t['cls'], t['method']
            fqn = f'{cls}::{method}' if cls else method
            if nl not in fqn.lower():
                continue
            effective, _best, _attrs = _effective_categories(native_entries, t)
            if any(c in disallowed for c in effective):
                shadowed.add((cls, method))
            else:
                kept += 1
        if shadowed and kept == 0:
            continue
        exclusions = [
            f'FullyQualifiedName!~{cls}::{m}' if cls else f'Name!={m}'
            for cls, m in sorted(shadowed)
        ]
        c = '&'.join([f'FullyQualifiedName~{name}'] + exclusions + cat_guards)
        if c not in parts:
            parts.append(c)
    return '|'.join(parts)


def names_only(filter_text, sep):
    """filter_text without its Category=/Category!= terms (terms are separated by sep: '|' for a selection, '&' for the CPU run)."""
    if sep == '|':
        out = []
        for or_part in filter_text.split('|'):
            and_parts = [p for p in or_part.split('&') if p and not p.startswith(('Category=', 'Category!='))]
            if and_parts:
                out.append('&'.join(and_parts))
        return '|'.join(out)
    return sep.join(t for t in filter_text.split(sep) if not t.startswith(('Category=', 'Category!=')))


def shadowed_in_warp_classes(manifest):
    """(class, method, entry) for each test inside a class that a GpuWarp class entry selects but whose most specific
    classification is another excluded category (a Slow methodPrefix, a GpuHardware attribute): it must leave the GpuWarp run
    (TQ-RG-C4: WholeHookChainCombinationMatrix is Slow inside the GpuWarp class WholeHookChainHookTests)."""
    entries = [e for e in manifest['entries'] if not _is_beta_host_only_entry(e)]
    warp_classes = [e for e in entries if e['category'] == 'GpuWarp' and e['kind'] in ('class', 'classPrefix')]
    out = []
    for path in _native_test_sources(lib.repo_root()):
        for t in lib.scan_file(path):
            cls, method = t['cls'], t['method']
            if not any(lib.entry_matches(e, cls, method) for e in warp_classes):
                continue
            best = lib.best_entry(entries, cls, method)
            t_cats = t.get('categories') or ([t['category']] if t['category'] else [])
            if best and best['kind'] in ('method', 'methodPrefix'):
                effective_excluded = best['category'] in lib.EXCLUDED_FROM_CPU
            else:
                effective_excluded = any(c in lib.EXCLUDED_FROM_CPU for c in t_cats)
            if effective_excluded and (cls, method) not in [(c, m) for c, m, _ in out]:
                out.append((cls, method, best))
    return out


def gpuwarp_filter(manifest):
    """The GpuWarp selection: the class entries stay, each ANDed with FullyQualifiedName!~Class::method for every test of the
    class that is classified in another excluded category (the AND binds tighter than the OR of the clauses)."""
    shadow = {}
    for cls, method, _entry in shadowed_in_warp_classes(manifest):
        shadow.setdefault(cls, []).append(method)
    parts = []
    for c in clauses(manifest, False, ['GpuWarp']):
        value = c.split('~', 1)[-1]
        if c.startswith('FullyQualifiedName~'):
            exclusions = [f'FullyQualifiedName!~{cls}::{m}' for cls, methods in shadow.items()
                          if cls == value or cls.startswith(value) for m in methods]
            c = '&'.join([c] + sorted(set(exclusions)))
        parts.append(c)
    parts.append('Category=GpuWarp')
    return '|'.join(parts)


def explicit_tests_list(manifest, mode='cpu', cats=None):
    """Explicit sorted unique Class::Method tokens for vstest /Tests: (B11 M5).

    Enumerates every native TEST_METHOD from source (excluding all Beta-host-only sources/entries) and applies both
    in-code Category attributes and the most specific manifest entry (best_entry), guaranteeing that excluded
    categories (GpuHardware, GpuOnScreen, MeterHardware, ProjectorHardware, Slow, LoopRig, Footage, Corpus, Bench,
    ParkedNets, UpstreamStale) never appear in a CPU or GpuWarp explicit list. Emits Class::Method (never bare
    unqualified method names) and fails closed with ScanError if any emitted token is a case-insensitive substring
    of any excluded test's Class::Method or method name under vstest /Tests: matching.
    """
    entries = [e for e in manifest['entries'] if not _is_beta_host_only_entry(e)]
    target_cats = set(lib.GPU_DEFAULT_EXCLUDED if cats is None else cats)
    selected = []
    excluded = []
    seen = set()
    for path in _native_test_sources(lib.repo_root()):
        for t in lib.scan_file(path):
            cls, method = t['cls'], t['method']
            token = f'{cls}::{method}' if cls else method
            attr_cats = t.get('categories') or ([t['category']] if t['category'] else [])
            best = lib.best_entry(entries, cls, method)
            effective = set(attr_cats)
            if best:
                effective.add(best['category'])
            excluded_from_cpu = any(c in lib.EXCLUDED_FROM_CPU for c in effective)
            if mode == 'cpu':
                keep = not excluded_from_cpu
            elif mode == 'gpuwarp':
                keep = ('GpuWarp' in effective) and not excluded_from_cpu
            elif mode == 'expected_red':
                keep = any(c in lib.EXPECTED_RED for c in effective)
            elif mode == 'gpu':
                keep = any(c in target_cats for c in effective) and not _shadowed_out_of_gpu_cats(entries, t, target_cats)
            else:
                raise ValueError(f'unknown mode {mode!r}')
            if keep:
                if token not in seen:
                    seen.add(token)
                    selected.append(token)
            else:
                excluded.append((token, method))
    selected.sort()
    # Fail-closed guard: vstest /Tests: matches by case-insensitive substring, so no emitted token may
    # substring-match any excluded test's Class::Method or bare method name.
    excluded_lower = [(fqn.lower(), meth.lower(), fqn) for fqn, meth in excluded]
    for tok in selected:
        tl = tok.lower()
        for ex_fqn_l, ex_meth_l, ex_fqn in excluded_lower:
            if tl in ex_fqn_l or tl in ex_meth_l:
                raise lib.ScanError(
                    f'explicit /Tests: token {tok!r} is a case-insensitive substring of excluded test {ex_fqn!r}'
                )
    return selected


def parked_names(manifest):
    """Names of the ParkedCode tests: manifest entry values (class, prefix or method) plus Category-attributed methods."""
    names = [e['value'] for e in manifest['entries'] if e['category'] == 'ParkedCode']
    for path in _native_test_sources(lib.repo_root()):
        for t in lib.scan_file(path):
            cats = t.get('categories') or ([t['category']] if t['category'] else [])
            if 'ParkedCode' in cats:
                token = f"{t['cls']}::{t['method']}" if t['cls'] else t['method']
                if token not in names:
                    names.append(token)
    return sorted(names)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--cpu', action='store_true')
    ap.add_argument('--gpu', action='store_true')
    ap.add_argument('--gpuwarp', action='store_true')
    ap.add_argument('--categories')
    ap.add_argument('--names')
    ap.add_argument('--allow-categories')
    ap.add_argument('--compare')
    ap.add_argument('--job-env')
    ap.add_argument('--names-only', action='store_true')
    ap.add_argument('--emit-tests-list', action='store_true')
    ap.add_argument('--per-line', action='store_true')
    ap.add_argument('--expected-red', action='store_true')
    ap.add_argument('--list-parked', action='store_true')
    a = ap.parse_args()
    if a.categories and not a.gpu:
        ap.error('--categories needs --gpu')
    if a.allow_categories and not a.names:
        ap.error('--allow-categories needs --names')
    if a.job_env:
        if a.job_env not in lib.JOB_ENV:
            ap.error(f'--job-env takes {sorted(lib.JOB_ENV)}, not {a.job_env}')
        print(';'.join(f'{k}={v}' for k, v in lib.JOB_ENV[a.job_env].items()))
        return 0
    manifest = lib.load_manifest()
    if a.list_parked:
        print('\n'.join(parked_names(manifest)))
        return 0
    if a.expected_red:
        names = explicit_tests_list(manifest, mode='expected_red')
        if not names:
            print('gen_test_filters: error: --expected-red matched no tests', file=sys.stderr)
            return 2
        print('\n'.join(names) if a.per_line else ','.join(names))
        return 0
    if a.names is not None:
        allow_cats = []
        if a.allow_categories:
            allow_cats = [c for c in a.allow_categories.split(',') if c]
            bad = [c for c in allow_cats if c not in lib.EXCLUDED_FROM_CPU]
            if bad:
                ap.error(f'--allow-categories takes excluded categories {lib.EXCLUDED_FROM_CPU}, not {bad}')
        text = names_filter(manifest, [n for n in a.names.split('|') if n], allow_cats=allow_cats)
        if a.names_only:
            text = names_only(text, '|')
        print(text)
        return 0
    if a.emit_tests_list:
        cats = None
        if a.gpu and a.categories:
            cats = [c for c in a.categories.split(',') if c]
            bad = [c for c in cats if c not in lib.EXCLUDED_FROM_CPU]
            if bad:
                ap.error(f'--categories takes excluded categories {lib.EXCLUDED_FROM_CPU}, not {bad}')
        mode = 'gpuwarp' if a.gpuwarp else ('gpu' if a.gpu else 'cpu')
        names = explicit_tests_list(manifest, mode=mode, cats=cats)
        if not names:
            print('gen_test_filters: error: --emit-tests-list matched no tests', file=sys.stderr)
            return 2
        print('\n'.join(names) if a.per_line else ','.join(names))
        return 0
    if a.compare:
        have = set(cpu_filter(manifest).split('&'))
        want = set(a.compare.split('&'))
        print('missing from generated:', sorted(want - have) or 'none')
        print('extra in generated:', sorted(have - want) or 'none')
        return 1 if want - have else 0
    def emit(text, sep):
        if a.names_only:
            text = names_only(text, sep)
            if not text:
                print('gen_test_filters: error: --names-only left no name clause (no test or manifest entry carries the category)',
                      file=sys.stderr)
                return 2
        print(text)
        return 0
    if a.gpuwarp:
        return emit(gpuwarp_filter(manifest), '|')
    elif a.gpu:
        cats = None
        if a.categories:
            cats = [c for c in a.categories.split(',') if c]
            bad = [c for c in cats if c not in lib.EXCLUDED_FROM_CPU]
            if bad:
                ap.error(f'--categories takes excluded categories {lib.EXCLUDED_FROM_CPU}, not {bad}')
        return emit(gpu_filter(manifest, cats), '|')
    else:
        return emit(cpu_filter(manifest), '&')


if __name__ == '__main__':
    try:
        sys.exit(main())
    except lib.ScanError as e:
        # No filter is printed: test_filters.ps1 then throws, so no run uses a filter built on a misread source.
        print(f'gen_test_filters: error: {e}', file=sys.stderr)
        sys.exit(2)
