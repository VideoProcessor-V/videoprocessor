# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""B1 (camera audit 2026-11-28): score the camera PER CLIP on two yardsticks, master truth and CODED-PICTURE truth.

Usage (python -I):
  python -I yardstick.py --exe bin/camera_eval.exe --out OUT_DIR [--real-root ROOT (default: xcheck_real.DEFAULT_ROOT)]
                         [--config NAME=EXE|FLAGS ...] [--jobs 3] [--real-frames 72]

Owner ruling (lead20 verify-CE-c4.md (d), COORDINATOR-RESTART 11-21): judge the camera against the picture VP receives (the coded
copy), keep the strict 1 px rule. Truth, both yardsticks, is pinned to ONE configuration that is not under test: the master DIS and
master NVOF fits of the `truth` configuration (vector fit only, every refinement off = Config defaults of this tip, no R3).
- MASTER yardstick: xcheck_real's region truth (master DIS and NVOF fits valid, >= 50 common camera blocks, p90 difference <= 0.5 px;
  truth = mean of the two fields).
- CODED yardstick: for every coded tier, `camera_eval truth` aligns the CODED luma pair photometrically, started from each master fit
  over the blocks both master fits label camera (half size, then full size). A pair has coded truth when it has master region truth,
  BOTH starts converge (Refined or already optimal) and the two converged fields agree (p90 <= 0.5 px over the mask, the master rule);
  truth = their mean. The master tier keeps the master truth (its pixels are the master). Circularity guard: start, mask and pixels
  never come from a candidate fit.
A candidate is WRONG on a judged pair when its p90 block error over the truth's camera blocks exceeds max(1 px, 10 % of the p90 truth
magnitude) (xcheck_real's region metric); '>1.5' uses max(1.5 px, 10 %). usable = valid and confidence >= 0.5.
Configurations: NAME=EXE|FLAGS, FLAGS space-separated camera_eval fit flags; the token LUMA adds --luma <the tier's own pixels>
(R3 as it ships: the producer's HalfLuma8 pair). Writes OUT/summary.md, OUT/perclip.csv, OUT/pairs.csv; .camf / .csv per fit.
Only reads --real-root. No pixels are written.
"""
import argparse
import concurrent.futures as cf
import csv
import json
import os
import subprocess
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from score_synth import read_camf  # noqa: E402
import xcheck_real  # noqa: E402
from xcheck_real import disp_at  # noqa: E402

CLIPS = ['boat', 'crowd', 'sol', 'tos']
TIERS = ['master', '1080p', '1080p_low', '1080p_vlow', '1080p_low_gop12', '1080p_low_gop250']
SOURCES = ['disref', 'nvof']
AGREE_PX = 0.5
NOISE_TIER_PX = 1.5


def run(cmd):
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        raise SystemExit('command failed (%d): %s\n%s' % (p.returncode, ' '.join(cmd), p.stderr[-2000:]))


def cases(root):
    return {c['id']: c for c in json.load(open(os.path.join(root, 'data', 'data.json')))['cases']}


def tier_case(cs, clip, tier):
    """The data.json case of a tier ('master' -> the clip's 1080p case, whose `master` file is the master)."""
    return cs.get('%s_%s' % (clip, '1080p' if tier == 'master' else tier))


def pixels_of(c, tier):
    return (c['master'] if tier == 'master' else c['coded']).replace('\\', '/')


def region_truth(md, mn, W, H, confident=False):
    """xcheck_real's master region truth: {t: (tx, ty, cam)}. confident: both master fits must also be USABLE (confidence >= 0.5,
    the candidates' own usable rule); without it a pair whose master fits both say "not sure" still defines the truth."""
    gw, gh, blk = md[0], md[1], md[2]
    rt = {}
    for t, (a, b) in enumerate(zip(md[3], mn[3])):
        cam = (a['label'] == 1) & (b['label'] == 1)
        if not (a['valid'] and b['valid']) or cam.sum() < 50:
            continue
        if confident and not (a['conf'] >= 0.5 and b['conf'] >= 0.5):
            continue
        fa, fb = disp_at(a['h'], gw, gh, blk, W, H), disp_at(b['h'], gw, gh, blk, W, H)
        if np.percentile(np.hypot(fa[0] - fb[0], fa[1] - fb[1])[cam], 90) > AGREE_PX:
            continue
        rt[t] = ((fa[0] + fb[0]) / 2, (fa[1] + fb[1]) / 2, cam)
    return rt


def coded_truth(ca, cb, master_rt, W, H):
    """Coded truth from the two converged starts: {t: (tx, ty, cam)}, plus counts."""
    gw, gh, blk = ca[0], ca[1], ca[2]
    rt, agree_fail = {}, 0
    for t, (a, b) in enumerate(zip(ca[3], cb[3])):
        if t not in master_rt or not (a['valid'] and b['valid']):
            continue
        cam = master_rt[t][2] & (a['label'] == 1)
        fa, fb = disp_at(a['h'], gw, gh, blk, W, H), disp_at(b['h'], gw, gh, blk, W, H)
        if cam.sum() < 50 or np.percentile(np.hypot(fa[0] - fb[0], fa[1] - fb[1])[cam], 90) > AGREE_PX:
            agree_fail += 1
            continue
        rt[t] = ((fa[0] + fb[0]) / 2, (fa[1] + fb[1]) / 2, cam)
    return rt, agree_fail


def score(c, rt, W, H):
    """-> usable, judged, wrong, wrong15, [(t, p90, thr, ok)]"""
    gw, gh, blk = c[0], c[1], c[2]
    usable = judged = wrong = wrong15 = 0
    pairs = []
    for t, x in enumerate(c[3]):
        u = x['valid'] and x['conf'] >= 0.5
        usable += u
        if not (u and t in rt):
            continue
        tx, ty, cam = rt[t]
        gx, gy = disp_at(x['h'], gw, gh, blk, W, H)
        e = np.hypot(gx - tx, gy - ty)
        mag = np.percentile(np.hypot(tx, ty)[cam], 90)
        thr, thr15 = max(1.0, 0.1 * mag), max(NOISE_TIER_PX, 0.1 * mag)
        p90 = float(np.percentile(e[cam], 90))
        judged += 1
        wrong += p90 > thr
        wrong15 += p90 > thr15
        pairs.append((t, p90, thr, p90 <= thr))
    return usable, len(c[3]), judged, wrong, wrong15, pairs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--exe', required=True, help='camera_eval.exe of this tip (truth fits + truth mode)')
    ap.add_argument('--out', required=True)
    ap.add_argument('--real-root', default=xcheck_real.DEFAULT_ROOT)
    ap.add_argument('--config', action='append', default=[], help='NAME=EXE|FLAGS (FLAGS may contain LUMA)')
    ap.add_argument('--jobs', type=int, default=3)
    ap.add_argument('--real-frames', type=int, default=72)
    ap.add_argument('--clips', default=','.join(CLIPS))
    a = ap.parse_args()
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    cs = cases(a.real_root)
    clips = a.clips.split(',')
    vec = os.path.join(a.real_root, 'vec')
    configs = [('truth', os.path.abspath(a.exe), [])]
    for spec in a.config:
        name, rest = spec.split('=', 1)
        exe, flags = rest.split('|', 1) if '|' in rest else (rest, '')
        configs.append((name, os.path.abspath(exe), flags.split()))

    jobs = []   # (clip, tier, src, dir, case)
    for clip in clips:
        for tier in TIERS:
            c = tier_case(cs, clip, tier)
            if c is None:
                continue
            for src in SOURCES:
                d = os.path.join(vec, '%s_%s' % (clip, tier), src)
                if os.path.isdir(d):
                    jobs.append((clip, tier, src, d, c))

    def fit(cfg, job):
        name, exe, flags = cfg
        clip, tier, src, d, c = job
        o = os.path.join(out, name, '%s_%s_%s' % (clip, tier, src))
        if os.path.isfile(o + '.camf'):
            return
        fl = []
        for x in flags:
            fl += ['--luma', pixels_of(c, tier)] if x == 'LUMA' else [x]
        run([exe, 'fit', '--vec', d, '--frames', str(a.real_frames), '--w', str(c['w']), '--h', str(c['h']), '--fps', str(c['fps']),
             '--bitdepth', '10', '--out', o + '.camf', '--csv', o + '.csv'] + fl)

    with cf.ThreadPoolExecutor(a.jobs) as ex:
        for cfg in configs:
            os.makedirs(os.path.join(out, cfg[0]), exist_ok=True)
        list(ex.map(lambda p: fit(*p), [(cfg, j) for cfg in configs for j in jobs]))
        print('fits done', flush=True)

        # coded truth per coded tier (needs the truth configuration's master fits)
        def truth(clip, tier):
            c = tier_case(cs, clip, tier)
            td = os.path.join(out, 'truth')
            o = os.path.join(out, 'coded_truth', '%s_%s' % (clip, tier))
            if os.path.isfile(o + '_B.camf'):
                return
            run([os.path.abspath(a.exe), 'truth', '--yuv', pixels_of(c, tier), '--w', str(c['w']), '--h', str(c['h']), '--bitdepth', '10',
                 '--frames', str(a.real_frames), '--ta', os.path.join(td, '%s_master_disref.camf' % clip),
                 '--tb', os.path.join(td, '%s_master_nvof.camf' % clip), '--out', o])
        os.makedirs(os.path.join(out, 'coded_truth'), exist_ok=True)
        tj = sorted({(j[0], j[1]) for j in jobs if j[1] != 'master'})
        list(ex.map(lambda p: truth(*p), tj))
        print('coded truth done', flush=True)

    # scoring
    perclip, pair_rows, truth_rows, calibration = {}, [], [], {}
    for clip in clips:
        c0 = tier_case(cs, clip, 'master')
        W, H = c0['w'], c0['h']
        md = read_camf(os.path.join(out, 'truth', '%s_master_disref.camf' % clip))
        mn = read_camf(os.path.join(out, 'truth', '%s_master_nvof.camf' % clip))
        mrt = region_truth(md, mn, W, H)
        mconf = region_truth(md, mn, W, H, confident=True)
        # R-M2 calibration (fix review 2026-11-28): pairs whose truth is AMBIGUOUS (both master fits valid, not both confident).
        ambiguous = {t for t, (a, b) in enumerate(zip(md[3], mn[3])) if a['valid'] and b['valid'] and not (a['conf'] >= 0.5 and b['conf'] >= 0.5)}
        crt_by_tier = {}
        for tier in TIERS:
            if tier == 'master':
                crt_by_tier[tier] = mrt
                continue
            p = os.path.join(out, 'coded_truth', '%s_%s' % (clip, tier))
            if not os.path.isfile(p + '_A.camf'):
                continue
            crt, af = coded_truth(read_camf(p + '_A.camf'), read_camf(p + '_B.camf'), mrt, W, H)
            crt_by_tier[tier] = crt
            # truth shift: coded truth vs master truth (how far the coded picture moved from the master)
            sh = [float(np.percentile(np.hypot(crt[t][0] - mrt[t][0], crt[t][1] - mrt[t][1])[crt[t][2]], 90)) for t in crt]
            truth_rows.append(dict(clip=clip, tier=tier, master_truth=len(mrt), coded_truth=len(crt), agree_fail=af,
                                   shift_med=float(np.median(sh)) if sh else None, shift_p90=float(np.percentile(sh, 90)) if sh else None,
                                   shift_gt05=sum(1 for v in sh if v > 0.5), shift_gt1=sum(1 for v in sh if v > 1.0)))
        for name, _, _ in configs:
            for clip_, tier, src, d, c in jobs:
                if clip_ != clip:
                    continue
                cand = read_camf(os.path.join(out, name, '%s_%s_%s.camf' % (clip, tier, src)))
                crt = crt_by_tier.get(tier, {})
                cal = calibration.setdefault((name, clip), [0, 0])
                for t in ambiguous:
                    if t < len(cand[3]):
                        cal[1] += 1
                        cal[0] += bool(cand[3][t]['valid'] and cand[3][t]['conf'] >= 0.5)
                for ys, rt in (('master', mrt), ('coded', crt), ('master_conf', {t: v for t, v in mrt.items() if t in mconf}),
                               ('coded_conf', {t: v for t, v in crt.items() if t in mconf})):
                    u, n, j, w, w15, pr = score(cand, rt, W, H)
                    k = (name, clip, ys)
                    agg = perclip.setdefault(k, dict(u=0, n=0, j=0, w=0, w15=0, worst=[]))
                    agg['u'] += u; agg['n'] += n; agg['j'] += j; agg['w'] += w; agg['w15'] += w15
                    for t, p90, thr, ok in pr:
                        if not ok:
                            agg['worst'].append('%s/%s/t%d:%.2f' % (tier, src, t + 1, p90))
                        pair_rows.append(dict(config=name, yardstick=ys, clip=clip, tier=tier, src=src, pair=t + 1, p90=round(p90, 4), thr=round(thr, 4), ok=int(ok)))

    with open(os.path.join(out, 'pairs.csv'), 'w', newline='') as f:
        wr = csv.DictWriter(f, fieldnames=['config', 'yardstick', 'clip', 'tier', 'src', 'pair', 'p90', 'thr', 'ok'])
        wr.writeheader()
        wr.writerows(pair_rows)
    rows = []
    for (name, clip, ys), g in sorted(perclip.items()):
        rows.append(dict(config=name, clip=clip, yardstick=ys, usable=round(g['u'] / g['n'], 4) if g['n'] else None, judged=g['j'], wrong=g['w'],
                         wrong_rate=round(g['w'] / g['j'], 4) if g['j'] else None, wrong15=g['w15'], passes_1pct=int(g['j'] > 0 and g['w'] / g['j'] <= 0.01)))
    with open(os.path.join(out, 'perclip.csv'), 'w', newline='') as f:
        wr = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        wr.writeheader()
        wr.writerows(rows)
    L = ['# Camera yardstick (B1): per clip, master truth vs coded-picture truth', '',
         'Pooled per clip over tiers %s and sources %s; truth pinned to the `truth` configuration (vector fit, Config defaults, no R3). '
         'WRONG = p90 block error over the truth camera blocks > max(1 px, 10 %%); limit 1 %% per clip.' % (', '.join(TIERS), ', '.join(SOURCES)), '',
         '## Truth coverage (coded tiers)', '', '| clip | tier | master-truth pairs | coded-truth pairs | starts disagree | coded vs master p90 shift median / p90 px | pairs shifted > 0.5 / > 1 px |',
         '|---|---|---|---|---|---|---|']
    for r in truth_rows:
        L.append('| %s | %s | %d | %d | %d | %s / %s | %d / %d |' % (r['clip'], r['tier'], r['master_truth'], r['coded_truth'], r['agree_fail'],
                 '-' if r['shift_med'] is None else '%.2f' % r['shift_med'], '-' if r['shift_p90'] is None else '%.2f' % r['shift_p90'], r['shift_gt05'], r['shift_gt1']))
    def cell(g):
        return '%d / %d (%.2f %%)' % (g['w'], g['j'], 100.0 * g['w'] / max(1, g['j']))
    L += ['', '## Per clip', '', 'Four yardsticks: master / coded truth as specified, and the same restricted to pairs whose two master fits are both USABLE '
          '(confidence >= 0.5; "_conf"). Verdict column = coded as specified; coded_conf in the next one.', '',
          'CALIBRATION column: among the records of pairs whose truth is AMBIGUOUS (both master fits valid, not both confident), the share the '
          'candidate calls usable (the owner rule "never confidently wrong" needs no truth here: near 0 is the target).', '',
          '| config | clip | usable | master | >1.5 | coded | >1.5 | coded <= 1 % | master_conf | coded_conf | coded_conf <= 1 % | usable where truth ambiguous |', '|---|---|---|---|---|---|---|---|---|---|---|---|']
    for name, _, flags in configs:
        for clip in clips:
            m, cd = perclip.get((name, clip, 'master')), perclip.get((name, clip, 'coded'))
            mc, cc = perclip.get((name, clip, 'master_conf')), perclip.get((name, clip, 'coded_conf'))
            if not m or not cd:
                continue
            ca = calibration.get((name, clip), [0, 0])
            L.append('| %s | %s | %.3f | %s | %d | %s | %d | %s | %s | %s | %s | %d / %d (%.2f) |' % (
                name, clip, m['u'] / m['n'], cell(m), m['w15'], cell(cd), cd['w15'], 'PASS' if cd['j'] and cd['w'] / cd['j'] <= 0.01 else 'FAIL',
                cell(mc), cell(cc), 'PASS' if cc['j'] and cc['w'] / cc['j'] <= 0.01 else 'FAIL', ca[0], ca[1], ca[0] / max(1, ca[1])))
    L += ['', '## Configurations', '']
    for name, exe, flags in configs:
        L.append('- %s: %s %s' % (name, exe, ' '.join(flags)))
    L += ['', '## Coded-yardstick misses (tier/src/pair: p90 px)', '']
    for name, _, _ in configs:
        for clip in clips:
            cd = perclip.get((name, clip, 'coded'))
            if cd and cd['worst']:
                L.append('- %s %s: %s' % (name, clip, ', '.join(cd['worst'])))
    open(os.path.join(out, 'summary.md'), 'w').write('\n'.join(L) + '\n')
    print('\n'.join(L))


if __name__ == '__main__':
    main()
