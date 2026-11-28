# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""SOTA #2-#5 raw-score review (owner 11-28): reads the <reel>.<variant>.raw.csv files the replay writes with
VP_SOURCE_ID_SOTA_RAW=1, aggregates each detector's raw statistics per SEGMENT (rows inside a segment are correlated), and
measures each detector in four roles, always held out by MASTER (leave-one-master-out: the same footage appears native and
upscaled):

  separate : AUC of the raw score alone, native vs upscaled segments (0.5 = no information; < 0.5 = inverted)
  refined  : the same score with thresholds fitted per (coded depth, delivered depth) and per tested ratio in the training folds
  voter    : logistic model classical-declared + chain-min-LLR (baseline) vs baseline + the detector's features; recall at zero
             native false segments in the held-out fold
  gate     : as a native-confirmer veto on the baseline's upscale calls: upscale segments wrongly vetoed vs native segments confirmed

  python -I sota_raw_analysis.py --reels <subset.json> [...] --eval-dir <dir> [...] --out <md>
"""
import argparse
import csv
import glob
import json
import math
import os
import sys
from collections import defaultdict

import numpy as np
from sklearn.linear_model import LogisticRegression
from sklearn.metrics import roc_auc_score

DET = {
    'nsr': ['nsr_bicoh', 'nsr_e2i', 'nsr_kurt', 'nsr_drop'],
    'intl': ['bob_vh', 'bob_hsnr', 'weave_comb', 'weave_flat_edge'],
    'rank': ['rank_cliff', 'rank_trail', 'rank_eff'],
    'ewa': ['ewa_margin', 'ewa_stat', 'ewa_sep_l3', 'ewa_sep_bc'],
}
RAN = {'nsr': 'nsr_ran', 'intl': 'intl_bob', 'rank': 'rank_valid', 'ewa': 'ewa_ran'}


def segs_of(r):
    out = []
    for g in r.get('segments', []):
        tn = g.get('truth_n') or {}
        tx, ty = float(tn.get('x') or r['width']), float(tn.get('y') or r['height'])
        native = bool(g.get('native_coded')) or (tx >= r['width'] - 1 and ty >= r['height'] - 1)
        out.append(dict(start=g['out_start_frame'], frames=g['out_frames'], native=native, bits=int(g.get('bits', 10)),
                        coded=int(g.get('coded_bits', 0) or 0) or int(g.get('bits', 10)), ratio=round(ty / r['height'], 3),
                        regime=g.get('regime', 'stream')))
    return out


def seg_index(segs, frame):
    for i, s in enumerate(segs):
        if s['start'] <= frame < s['start'] + s['frames']:
            return i
    return -1


def num(v):
    try:
        x = float(v)
        return x if math.isfinite(x) else None
    except (TypeError, ValueError):
        return None


def load(reels_files, eval_dirs):
    reels = {}
    for f in reels_files:
        for r in json.load(open(f, encoding='utf-8'))['reels']:
            reels[r['id']] = r
    segs = {}   # (reel, seg) -> record
    for ev in eval_dirs:
        for rid, r in reels.items():
            if not os.path.exists(os.path.join(ev, 'reels', rid, 'done.csv')):
                continue
            ss = segs_of(r)
            fps = r['fps'][0] / r['fps'][1]
            master = r.get('master') or rid.split('.')[1]
            # baseline per segment from the classical W1 lane and the default chain lane
            base = defaultdict(lambda: {'declared': [], 'conf': [], 'llr': []})
            with open(os.path.join(ev, 'reels', rid, 'evaluations.csv'), newline='', encoding='utf-8') as fh:
                for row in csv.DictReader(fh):
                    si = seg_index(ss, int(row['out_frame']))
                    if si < 0 or (int(row['out_frame']) - ss[si]['start']) / fps < 2.0:
                        continue
                    if row['lane'] == 'off':
                        base[si]['declared'].append(1.0 - float(row['declared'] or 1.0))
                        base[si]['conf'].append(float(row['conf'] or 0.0))
                    elif row['lane'] == 'chain':
                        lx, ly = num(row.get('llr_x')), num(row.get('llr_y'))
                        if lx is not None and ly is not None:
                            base[si]['llr'].append(min(lx, ly))
            feats = defaultdict(lambda: defaultdict(list))
            for det in DET:
                for p in glob.glob(os.path.join(ev, 'variants', rid + '.' + det + '.raw.csv')):
                    with open(p, newline='', encoding='utf-8') as fh:
                        for row in csv.DictReader(fh):
                            si = int(row['seg'])
                            if si < 0 or si >= len(ss):
                                continue
                            for ax in ('x', 'y'):
                                ran = row.get(RAN[det] + '_' + ax, row.get(RAN[det]))
                                if ran not in ('1', 'true'):
                                    continue
                                for k in DET[det]:
                                    v = num(row.get(k + '_' + ax, row.get(k)))
                                    if v is not None:
                                        feats[si][det + ':' + k].append(v)
            for si, s in enumerate(ss):
                if s['regime'] != 'stream' or s['frames'] / fps < 10.0:
                    continue
                b = base.get(si)
                if not b or not b['declared']:
                    continue
                rec = dict(reel=rid, master=master, native=s['native'], bits=s['bits'], coded=s['coded'], ratio=s['ratio'],
                           declared_mean=float(np.mean(b['declared'])), declared_max=float(np.max(b['declared'])),
                           conf_max=float(np.max(b['conf'])), llr_min=float(np.median(b['llr'])) if b['llr'] else 0.0)
                for det in DET:
                    for k in DET[det]:
                        vals = feats[si].get(det + ':' + k, [])
                        rec[det + ':' + k + ':med'] = float(np.median(vals)) if vals else float('nan')
                        rec[det + ':' + k + ':p90'] = float(np.percentile(vals, 90)) if vals else float('nan')
                    rec[det + ':n'] = len(feats[si].get(det + ':' + DET[det][0], []))
                segs[(rid, si)] = rec
    return list(segs.values())


def auc(y, s):
    y, s = np.asarray(y), np.asarray(s)
    m = np.isfinite(s)
    if m.sum() < 4 or len(set(y[m])) < 2:
        return float('nan')
    return float(roc_auc_score(y[m], s[m]))


def loo_masters(rows, fit, score):
    """held-out scores per row: fit on all masters but one, score that master's rows"""
    out = np.full(len(rows), np.nan)
    masters = sorted(set(r['master'] for r in rows))
    for m in masters:
        tr = [r for r in rows if r['master'] != m]
        te = [i for i, r in enumerate(rows) if r['master'] == m]
        if not te or len(set(r['native'] for r in tr)) < 2:
            continue
        model = fit(tr)
        for i in te:
            out[i] = score(model, rows[i])
    return out


def recall_at_zero_native(rows, s):
    s = np.asarray(s)
    nat = [s[i] for i, r in enumerate(rows) if r['native'] and np.isfinite(s[i])]
    ups = [s[i] for i, r in enumerate(rows) if not r['native'] and np.isfinite(s[i])]
    if not nat or not ups:
        return 'n/a'
    thr = max(nat)
    return '%d/%d' % (sum(1 for u in ups if u > thr), len(ups))


def logistic_fit(keys):
    def fit(tr):
        X = np.array([[r[k] if np.isfinite(r[k]) else 0.0 for k in keys] for r in tr])
        y = np.array([0 if r['native'] else 1 for r in tr])
        mu, sd = X.mean(0), X.std(0) + 1e-9
        m = LogisticRegression(C=0.5, max_iter=2000).fit((X - mu) / sd, y)
        return (m, mu, sd)

    def score(model, r):
        m, mu, sd = model
        x = np.array([[r[k] if np.isfinite(r[k]) else 0.0 for k in keys]])
        return float(m.decision_function((x - mu) / sd)[0])
    return fit, score


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--reels', action='append', required=True)
    ap.add_argument('--eval-dir', action='append', required=True)
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    rows = load(a.reels, a.eval_dir)
    y = [0 if r['native'] else 1 for r in rows]
    nn, nu = sum(1 for r in rows if r['native']), sum(1 for r in rows if not r['native'])
    L = ['# SOTA #2-#5 raw-score review (held out by master)', '',
         'Segments: %d native, %d upscaled (>= 10 s, 2 s grace), %d masters. Unit = segment (rows inside a segment are correlated).' % (
             nn, nu, len(set(r['master'] for r in rows))), '']
    base_keys = ['declared_mean', 'declared_max', 'conf_max', 'llr_min']
    bf, bs = logistic_fit(base_keys)
    base_held = loo_masters(rows, bf, bs)
    L += ['Baseline (classical declared + confidence + chain LLR, logistic, held out): AUC %.3f, recall at zero native false segments %s.' % (
        auc(y, base_held), recall_at_zero_native(rows, base_held)), '']
    L += ['| detector | segments with scores | best raw feature (AUC, sign-free) | refined by depth + ratio (held-out AUC) | voter: baseline + detector (AUC / recall @ 0 native) | gate: native-confirmer (upscale calls wrongly vetoed / native segments confirmed) | verdict data |',
          '|---|---|---|---|---|---|---|']
    js = {}
    for det, ks in DET.items():
        have = [r for r in rows if r[det + ':n'] > 0]
        if len(have) < 6 or len(set(r['native'] for r in have)) < 2:
            L.append('| %s | %d | n/a | n/a | n/a | n/a | not enough scored segments |' % (det, len(have)))
            continue
        yy = [0 if r['native'] else 1 for r in have]
        best = None
        for k in ks:
            for st in ('med', 'p90'):
                key = '%s:%s:%s' % (det, k, st)
                v = auc(yy, [r[key] for r in have])
                if np.isfinite(v) and (best is None or abs(v - 0.5) > abs(best[1] - 0.5)):
                    best = (key, v)
        # refined: per (coded, delivered, ratio) group, the training folds pick the sign / threshold that maximises balanced accuracy
        key = best[0]

        def rfit(tr, key=key):
            groups = defaultdict(list)
            for r in tr:
                if np.isfinite(r[key]):
                    groups[(r['coded'], r['bits'])].append(r)
            model = {}
            for g, rs in groups.items():
                vals = sorted(set(r[key] for r in rs))
                bestg = (0.5, 1, 0.0)
                for thr in vals:
                    for sign in (1, -1):
                        tp = sum(1 for r in rs if not r['native'] and sign * r[key] > sign * thr)
                        tn = sum(1 for r in rs if r['native'] and not sign * r[key] > sign * thr)
                        npos = sum(1 for r in rs if not r['native']) or 1
                        nneg = sum(1 for r in rs if r['native']) or 1
                        ba = 0.5 * (tp / npos + tn / nneg)
                        if ba > bestg[0]:
                            bestg = (ba, sign, thr)
                model[g] = bestg
            return model

        def rscore(model, r, key=key):
            g = model.get((r['coded'], r['bits']))
            if g is None or not np.isfinite(r[key]):
                return float('nan')
            return g[1] * (r[key] - g[2])
        ref = loo_masters(have, rfit, rscore)
        vkeys = base_keys + ['%s:%s:med' % (det, k) for k in ks]
        vf, vs = logistic_fit(vkeys)
        bf2, bs2 = logistic_fit(base_keys)
        vheld = loo_masters(have, vf, vs)
        bheld = loo_masters(have, bf2, bs2)
        # gate: baseline upscale calls (held-out baseline score above the strongest native) vetoed when the detector says native
        # (the refined held-out score <= 0 means "native side")
        bh = np.asarray(bheld)
        nat_scores = [bh[i] for i, r in enumerate(have) if r['native'] and np.isfinite(bh[i])]
        thr = max(nat_scores) if nat_scores else float('inf')
        called = [i for i, r in enumerate(have) if not r['native'] and np.isfinite(bh[i]) and bh[i] > thr]
        vetoed = sum(1 for i in called if np.isfinite(ref[i]) and ref[i] <= 0)
        conf_nat = sum(1 for i, r in enumerate(have) if r['native'] and np.isfinite(ref[i]) and ref[i] <= 0)
        row = dict(n=len(have), best=best, refined_auc=auc(yy, ref), voter_auc=auc(yy, vheld), voter_recall=recall_at_zero_native(have, vheld),
                   base_auc=auc(yy, bheld), base_recall=recall_at_zero_native(have, bheld), vetoed='%d/%d' % (vetoed, len(called)),
                   confirmed='%d/%d' % (conf_nat, sum(1 for r in have if r['native'])))
        js[det] = row
        L.append('| %s | %d (%d nat / %d up) | %s %.3f | %.3f | %.3f / %s (baseline on the same segments %.3f / %s) | %s / %s | |' % (
            det, len(have), sum(1 for r in have if r['native']), sum(1 for r in have if not r['native']), best[0], best[1],
            row['refined_auc'], row['voter_auc'], row['voter_recall'], row['base_auc'], row['base_recall'], row['vetoed'], row['confirmed']))
    # #3 as a 2x-vertical witness: integer-2x upscales vs natives only
    two = [r for r in rows if r['intl:n'] > 0 and (r['native'] or abs(r['ratio'] - 0.5) < 0.01)]
    if two:
        L += ['', '#3 as a 2x vertical witness (2x upscales vs natives): best feature AUC %s over %d segments.' % (
            ', '.join('%s %.3f' % (k, auc([0 if r['native'] else 1 for r in two], [r['intl:%s:med' % k] for r in two]))
                      for k in DET['intl']), len(two))]
    open(a.out, 'w', encoding='utf-8').write('\n'.join(L) + '\n')
    json.dump(js, open(a.out + '.json', 'w', encoding='utf-8'), indent=1, default=str)
    print('\n'.join(L))


if __name__ == '__main__':
    sys.exit(main())
