# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""W2 decider: does the photometric refinement (PhotometricRefine, doc 103 R3) fix the confident-wrong region misses on the
coded luma?  Offline, CPU, single process, sequential.

  python -I photometric_study.py --exe camera_eval.exe --base RUN_DIR/new/real --out OUT_DIR [--real-root D:/codex/td-real-vectors-out]
                                 [--nvof-quantum 0.5] [--k 3]

--base is an existing fit directory (the same fits WITHOUT the refinement; its master fits also pin the truth, as in run_eval).
Stage A refits every real sequence with `camera_eval fit --photometric` (refined model applied when the status is Refined) into OUT/ph.
The A/A spread: the photometric correction (source px) of the master-tier fits, which are accurate by construction, is the noise
of the check; the demotion threshold is median + k x 1.4826 x MAD of that spread (k = --k, default 3; no literal px).
Stage B refits with --demote-px THR (a fit whose correction exceeds THR becomes invalid / Ambiguous) into OUT/dm.
Reports, per clip, the usable share and the miss counts under the current unit (clip x tier cell) and the proposed one (per clip),
for base / refined / refined+demoted, plus the correction of the baseline misses versus the other pairs.
"""
import argparse
import csv
import json
import os
import subprocess
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xcheck_real  # noqa: E402


def cases(real_root):
    return {c['id']: c for c in json.load(open(os.path.join(real_root, 'data', 'data.json')))['cases']}


def fit_all(exe, real_root, outdir, quantum, extra):
    os.makedirs(outdir, exist_ok=True)
    cs = cases(real_root)
    for clip in xcheck_real.CLIPS:
        for tier in xcheck_real.TIERS:
            seq = '%s_%s' % (clip, tier)
            # the master tier has no case of its own: its vectors come from <clip>_1080p_master.yuv (the uncompressed 1080p source)
            case = cs[clip + '_1080p'] if tier == 'master' else cs[seq]
            yuv = case['master'] if tier == 'master' else case['coded']
            for src in xcheck_real.SOURCES:
                d = os.path.join(real_root, 'vec', seq, src)
                if not os.path.isdir(d):
                    continue
                cmd = [exe, 'fit', '--vec', d, '--frames', str(case['frames']), '--w', str(case['w']), '--h', str(case['h']), '--fps', str(case['fps']),
                       '--yuv', yuv.replace('\\', '/'), '--bitdepth', '10', '--photometric',
                       '--out', os.path.join(outdir, '%s_%s.camf' % (seq, src)), '--csv', os.path.join(outdir, '%s_%s.csv' % (seq, src))] + extra
                if src == 'nvof' and quantum > 0:
                    cmd += ['--quantum', str(quantum)]
                p = subprocess.run(cmd, capture_output=True, text=True)
                if p.returncode != 0:
                    raise SystemExit('failed: %s\n%s' % (' '.join(cmd), p.stderr[-1500:]))
        print('fitted', clip, flush=True)


def corr_table(dirpath):
    """-> {(seq, src): [(t, status, corrPx, before, after, valid)]} from the CSV rows (row index = t)."""
    out = {}
    for seq in sorted({f.rsplit('_', 1)[0] for f in os.listdir(dirpath) if f.endswith('.csv')}):
        for src in xcheck_real.SOURCES:
            p = os.path.join(dirpath, '%s_%s.csv' % (seq, src))
            if not os.path.isfile(p):
                continue
            out[(seq, src)] = [(i, r['phStatus'], float(r['phCorrPx']), float(r['phBefore']), float(r['phAfter']), int(r['valid']))
                               for i, r in enumerate(csv.DictReader(open(p)))]
    return out


def report(tag, rows):
    print('--- %s' % tag)
    xcheck_real.print_units(rows)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--exe', required=True)
    ap.add_argument('--base', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--real-root', default='D:/codex/td-real-vectors-out')
    ap.add_argument('--nvof-quantum', type=float, default=0.0)
    ap.add_argument('--k', type=float, default=3.0)
    a = ap.parse_args()
    exe, out = os.path.abspath(a.exe), os.path.abspath(a.out)
    ph, dm = os.path.join(out, 'ph'), os.path.join(out, 'dm_k%g' % a.k)
    if not os.path.isfile(os.path.join(ph, 'tos_master_nvof.camf')):
        fit_all(exe, a.real_root, ph, a.nvof_quantum, [])
    base_rows, _ = xcheck_real.evaluate(a.base, a.real_root, truth_dir=a.base)
    ph_rows, _ = xcheck_real.evaluate(ph, a.real_root, truth_dir=a.base)
    report('baseline (no photometric)', base_rows)
    report('photometric refine applied', ph_rows)

    tab = corr_table(ph)
    # A/A spread of the check on the master tier (accurate fits): pairs whose refinement ran (valid fit, status not Skipped).
    aa = np.array([c for (seq, src), v in tab.items() if seq.endswith('_master') for (_, st, c, _, _, valid) in v if valid and not st.startswith('Skipped')])
    med = float(np.median(aa))
    mad = float(np.median(np.abs(aa - med)))
    thr = med + a.k * 1.4826 * mad
    print('\nA/A spread (master tier, n=%d): median %.4f px, MAD %.4f px -> demotion threshold median + %.1f x 1.4826 x MAD = %.4f px' % (len(aa), med, mad, a.k, thr))
    print('statuses (all pairs): ' + ', '.join('%s=%d' % (s, n) for s, n in sorted(
        {s: sum(1 for v in tab.values() for x in v if x[1] == s) for s in {x[1] for v in tab.values() for x in v}}.items())))

    # Correction of the baseline misses versus the other judged-valid pairs, compressed tiers.
    miss = {(m['seq'], m['src'], m['t']) for m in xcheck_real.list_misses(a.base, base_rows, a.real_root)}
    cm = [c for (seq, src), v in tab.items() for (t, st, c, _, _, valid) in v if (seq, src, t) in miss]
    co = [c for (seq, src), v in tab.items() if not seq.endswith('_master') for (t, st, c, _, _, valid) in v if valid and (seq, src, t) not in miss]
    q = lambda x: ('n=%d median %.3f p90 %.3f max %.3f' % (len(x), np.median(x), np.percentile(x, 90), max(x))) if x else 'n=0'
    print('correction (px): baseline misses  %s' % q(cm))
    print('correction (px): other compressed %s' % q(co))
    print('misses above threshold %.4f: %d / %d ; other compressed pairs above it: %d / %d' % (
        thr, sum(1 for c in cm if c > thr), len(cm), sum(1 for c in co if c > thr), len(co)))

    fit_all(exe, a.real_root, dm, a.nvof_quantum, ['--demote-px', '%.6f' % thr])
    dm_rows, _ = xcheck_real.evaluate(dm, a.real_root, truth_dir=a.base)
    report('photometric refine + demotion above %.4f px' % thr, dm_rows)
    json.dump(dict(threshold_px=thr, median=med, mad=mad, k=a.k, n=len(aa)), open(os.path.join(out, 'threshold_k%g.json' % a.k), 'w'))
    print('\nremaining misses after refine + demotion:')
    xcheck_real.print_misses(xcheck_real.list_misses(dm, dm_rows, a.real_root))


if __name__ == '__main__':
    main()
