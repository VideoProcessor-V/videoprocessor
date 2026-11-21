# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Camera confident-wrong gate (K10 ladder, B6): turns the camera_eval region metric into pass/fail.

Usage (python -I):
  python -I gate_ladder.py --eval-out OUT_DIR [--tag new] [--real-root D:/codex/td-real-vectors-out] [--synth-tag new]
                           [--baseline-usable clip=0.80,...] [--json F]
  python -I gate_ladder.py --selftest

Reads the stored output of run_eval.py (OUT_DIR/<tag>/real/*.csv + .camf; truth pinned to OUT_DIR/new/real like run_eval) and
checks, per real clip and per tier (master, 1080p, 1080p_low, 1080p_vlow; both sources pooled):
  - confident-wrong at > 1 px (region_wrong / region_judged) <= THRESHOLDS[tier]['wrong1'];
  - confident-wrong at > 1.5 px (the noise tier, counted SEPARATELY) <= THRESHOLDS[tier]['wrong15'];
  - the synthetic WRONG-confident pairs == 0 (OUT_DIR/<synth-tag>/synth/*.camf, via score_synth);
  - optional: usable share per clip not lower than the baseline by more than USABLE_DROP (Q-CE3: 0.03).
Prints one table, exits 0 on PASS, 1 on any FAIL, 2 on missing input. The ladder (K10) calls it per step.
"""
import argparse
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

# Per-tier threshold table (share of judged pairs). 1 px and 1.5 px are counted separately; the doc 61 s3.7 / Q-CE3 bound is 1 % on
# every real set. The noise tier is looser on the degraded tiers only, where a near-threshold miss is vector noise; never on master.
THRESHOLDS = {
    'master':     {'wrong1': 0.01, 'wrong15': 0.005},
    '1080p':      {'wrong1': 0.01, 'wrong15': 0.005},
    '1080p_low':  {'wrong1': 0.01, 'wrong15': 0.01},
    '1080p_vlow': {'wrong1': 0.01, 'wrong15': 0.01},
}
USABLE_DROP = 0.03
MIN_JUDGED = 1   # a cell with no judged pair reports n/a and does not fail (no evidence)


def tier_of(seq):
    return seq.split('_', 1)[1] if '_' in seq else seq


def gate(rows, synth_wrong, thresholds=THRESHOLDS, baseline_usable=None, usable_drop=USABLE_DROP):
    """rows: xcheck_real.evaluate rows. Returns (ok, cells, notes)."""
    cells, notes, ok, use = {}, [], True, {}
    for r in rows:
        clip, tier = r['seq'].split('_', 1)[0], tier_of(r['seq'])
        c = cells.setdefault((clip, tier), dict(judged=0, w1=0, w15=0))
        c['judged'] += r['region_judged']
        c['w1'] += r['region_wrong']
        c['w15'] += r['region_wrong15']
        use.setdefault(clip, []).append(r['usable'])
    out = []
    for (clip, tier), c in sorted(cells.items()):
        th = thresholds.get(tier, thresholds['1080p'])
        j = c['judged']
        r1 = c['w1'] / j if j >= MIN_JUDGED else None
        r15 = c['w15'] / j if j >= MIN_JUDGED else None
        bad = (r1 is not None and r1 > th['wrong1']) or (r15 is not None and r15 > th['wrong15'])
        ok = ok and not bad
        out.append(dict(clip=clip, tier=tier, judged=j, wrong1=c['w1'], wrong15=c['w15'], rate1=r1, rate15=r15,
                        limit1=th['wrong1'], limit15=th['wrong15'], fail=bad))
    for clip, u in sorted(use.items()):
        m = sum(u) / len(u)
        if baseline_usable and clip in baseline_usable and m < baseline_usable[clip] - usable_drop:
            ok = False
            notes.append('FAIL usable %s %.3f < baseline %.3f - %.2f' % (clip, m, baseline_usable[clip], usable_drop))
        notes.append('usable %s %.3f' % (clip, m))
    if synth_wrong:
        ok = False
        notes.append('FAIL synthetic WRONG-confident pairs: %d (must be 0)' % synth_wrong)
    return ok, out, notes


def fmt(x):
    return '   n/a' if x is None else '%6.3f' % x


def report(ok, cells, notes):
    L = ['clip   tier        judged  >1px  >1.5px   rate1 rate1.5  limits(1/1.5)  verdict']
    for c in cells:
        L.append('%-6s %-11s %6d %5d %6d  %s  %s   %.3f/%.3f   %s' % (
            c['clip'], c['tier'], c['judged'], c['wrong1'], c['wrong15'], fmt(c['rate1']), fmt(c['rate15']),
            c['limit1'], c['limit15'], 'FAIL' if c['fail'] else 'ok'))
    L += notes
    L.append('GATE ' + ('PASS' if ok else 'FAIL'))
    return '\n'.join(L)


def selftest():
    def row(seq, judged, w1, w15, usable=0.9):
        return dict(seq=seq, src='disref', region_judged=judged, region_wrong=w1, region_wrong15=w15, usable=usable)
    good = [row('boat_master', 200, 1, 0), row('crowd_1080p_low', 300, 2, 2)]
    ok, _, _ = gate(good, 0)
    assert ok, 'good rows must pass'
    ok, cells, _ = gate([row('boat_master', 100, 3, 0)], 0)
    assert not ok and cells[0]['fail'], '3 % at 1 px must fail'
    # A > 1.5 px miss is also a > 1 px miss (xcheck_real: thr15 >= thr), so fixtures keep wrong15 <= wrong1.
    ok, cells, _ = gate([row('sol_master', 400, 3, 3)], 0)
    assert not ok and cells[0]['fail'] and cells[0]['rate1'] <= 0.01, 'noise-tier-only failure is counted separately'
    ok, _, _ = gate([row('sol_1080p_low', 400, 3, 3)], 0)
    assert ok, 'degraded tier allows 1 % at 1.5 px'
    ok, cells, _ = gate([row('sol_1080p', 400, 3, 3)], 0)
    assert not ok and cells[0]['limit15'] == 0.005, 'the standard 1080p tier keeps the strict 0.5 % noise-tier limit'
    ok, _, _ = gate([row('boat_master', 100, 1, 0)], 0)
    assert ok, 'exactly 1 % at 1 px passes (<= 1 %)'
    ok, _, _ = gate([row('boat_master', 100, 2, 0)], 0)
    assert not ok, '2 % at 1 px fails'
    ok, _, _ = gate([row('boat_master', 200, 1, 1)], 0)
    assert ok, 'exactly 0.5 % at 1.5 px on master passes (<= 0.5 %)'
    ok, cells, _ = gate([row('crowd_1080p_vlow', 100, 1, 0), dict(row('crowd_1080p_vlow', 100, 2, 0), src='nvof')], 0)
    assert not ok and len(cells) == 1 and cells[0]['judged'] == 200 and cells[0]['wrong1'] == 3, 'both sources pool into one cell'
    ok, cells, _ = gate([row('boat_master', 100, 0, 0), row('boat_1080p_low', 100, 2, 0)], 0)
    assert not ok and [c['fail'] for c in cells] == [True, False] or [c['fail'] for c in cells] == [False, True], \
        'one failing tier fails the gate while the other tier passes'
    ok, cells, _ = gate([row('boat_odd', 1000, 6, 6)], 0)
    assert not ok and cells[0]['limit15'] == THRESHOLDS['1080p']['wrong15'], 'an unknown tier gets the strict 1080p limits'
    ok, _, n = gate(good, 2)
    assert not ok and any('synthetic' in x for x in n), 'synthetic wrong must fail'
    ok, _, n = gate([row('tos_master', 100, 0, 0, 0.70)], 0, baseline_usable={'tos': 0.80})
    assert not ok and any(x.startswith('FAIL usable tos') for x in n), 'usable drop > 0.03 must fail'
    ok, _, _ = gate([row('tos_master', 100, 0, 0, 0.78)], 0, baseline_usable={'tos': 0.80})
    assert ok, 'usable drop within 0.03 passes'
    ok, cells, _ = gate([row('boat_master', 0, 0, 0)], 0)
    assert ok and cells[0]['rate1'] is None, 'no judged pair: n/a, no fail'
    print('gate_ladder selftest: ok')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--eval-out')
    ap.add_argument('--tag', default='new')
    ap.add_argument('--synth-tag', default=None)
    ap.add_argument('--real-root', default='D:/codex/td-real-vectors-out')
    ap.add_argument('--baseline-usable', default='')
    ap.add_argument('--json')
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args()
    if a.selftest:
        selftest()
        return 0
    if not a.eval_out or not os.path.isdir(os.path.join(a.eval_out, a.tag, 'real')):
        print('gate_ladder: no run_eval output at %s/%s/real' % (a.eval_out, a.tag), file=sys.stderr)
        return 2
    import xcheck_real
    import score_synth
    import synth_fields
    out = os.path.abspath(a.eval_out)
    rows, _ = xcheck_real.evaluate(os.path.join(out, a.tag, 'real'), a.real_root, truth_dir=os.path.join(out, 'new', 'real'))
    synth_wrong = 0
    sd = os.path.join(out, a.synth_tag or a.tag, 'synth')
    sroot = os.path.join(out, 'synth_fields')
    if os.path.isdir(sd) and os.path.isdir(sroot):
        for n in synth_fields.SCENARIOS:
            if os.path.isfile(os.path.join(sd, n + '.camf')):
                synth_wrong += score_synth.score(os.path.join(sroot, n), os.path.join(sd, n + '.camf'))['wrong']
    base = {}
    for kv in filter(None, a.baseline_usable.split(',')):
        k, v = kv.split('=')
        base[k] = float(v)
    ok, cells, notes = gate(rows, synth_wrong, baseline_usable=base)
    print(report(ok, cells, notes))
    if a.json:
        json.dump(dict(ok=ok, cells=cells, notes=notes, synth_wrong=synth_wrong), open(a.json, 'w'), indent=1)
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
