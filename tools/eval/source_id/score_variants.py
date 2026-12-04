# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""H1 replay scorer (SID fix 2026-11-28): per-lane / per-variant native false "upscaled" calls and upscale recall.

  python -I score_variants.py --reels <subset.json> --eval-dir <VP_SOURCE_ID_EVAL_OUT> --variant-dir <VP_SOURCE_ID_VARIANT_OUT> --out <md>

Lanes: the harness's classical lanes `off` (W1 classical, consensus off) and `on` (consensus on) from reels\\<id>\\evaluations.csv,
and every chain variant from <variant-dir>\\<reel>.<variant>.csv (ChainEvalRegistrationTests kVariantHeader).
Per axis, a row CALLS a size when the lane applies it (classical: an engaged factor < 1 on that axis; chain: the applied axis state is
CONFIDENT). A call on a native segment below the raster is a FALSE UPSCALED call. Rows within --grace-s of a segment start are skipped.
n is correct within max(4 px, 1 %). Natives are split by delivered bits (8 / 10) and by "soft" (low-rate coded natives: x264 2.5 Mb/s,
E2D qp31 / qp39). Upscaled segments shorter than --min-seg-s are not scored for recall."""
import argparse, csv, glob, json, os, re, sys
from collections import defaultdict

BITS = {'nsr': 1 << 22, 'intl': 1 << 23, 'rank': 1 << 24, 'ewa': 1 << 25}


def tol(n):
    return max(4.0, 0.01 * n)


def soft(rid):
    return bool(re.search(r'x264_8b_2500k|x264_2500k|\.qp31\.|\.qp39\.', rid))


class Seg:
    def __init__(self, r, g):
        self.start = g['out_start_frame']
        self.frames = g['out_frames']
        tn = g.get('truth_n') or {}
        self.truth = (float(tn.get('x') or r['width']), float(tn.get('y') or r['height']))
        self.raster = (float(r['width']), float(r['height']))
        self.native = bool(g.get('native_coded')) or (self.truth[0] >= self.raster[0] - 1 and self.truth[1] >= self.raster[1] - 1)
        self.bits = int(g.get('bits', 10))
        self.coded = int(g.get('coded_bits', 0) or 0)   # 0 = unknown (run-1 reels: the delivered depth is the coded one)
        self.regime = g.get('regime', 'stream')
        self.hold = bool(g.get('hold_expected'))


def seg_at(segs, frame):
    for i, s in enumerate(segs):
        if s.start <= frame < s.start + s.frames:
            return i, s
    return (len(segs) - 1, segs[-1]) if segs else (-1, None)


def rows_classical(path, lane, W, H):
    out = []
    with open(path, newline='', encoding='utf-8') as f:
        for r in csv.DictReader(f):
            if r['lane'] != lane:
                continue
            fx, fy = float(r['fx']), float(r['fy'])
            calls = [fx * W if fx < 1 - 1e-9 else None, fy * H if fy < 1 - 1e-9 else None]
            out.append((int(r['out_frame']), float(r['t']), calls, 0))
    return out


def rows_classical_declared(path, lane, W, H):
    """Owner 11-28 latency: the classical lane's DECLARED reading (tracker declared ratio < 1), engaged or not: the time to
    declaration, before the latch dwell. Both axes take the declared ratio."""
    out = []
    with open(path, newline='', encoding='utf-8') as f:
        for r in csv.DictReader(f):
            if r['lane'] != lane:
                continue
            d = float(r['declared'] or 1.0)
            calls = [d * W, d * H] if d < 0.999 else [None, None]
            out.append((int(r['out_frame']), float(r['t']), calls, 0))
    return out


def rows_chain_primary(path):
    """The harness's own chain lane (default settings): n_x / n_y hold the applied (confident) size, empty when unsure."""
    out = []
    with open(path, newline='', encoding='utf-8') as f:
        for r in csv.DictReader(f):
            if r['lane'] != 'chain':
                continue
            calls = [float(r['n_x']) if r['n_x'] else None, float(r['n_y']) if r['n_y'] else None]
            bits = int(r['reason_bits_x'] or 0) | int(r['reason_bits_y'] or 0)
            out.append((int(r['out_frame']), float(r['t']), calls, bits))
    return out


def rows_variant(path):
    out = []
    with open(path, newline='', encoding='utf-8') as f:
        for r in csv.DictReader(f):
            if not r.get('meas_bits_y'):
                continue   # a truncated last row
            calls = []
            for a in 'xy':
                calls.append(float(r['app_n_' + a]) if r['app_state_' + a] in ('CONFIDENT', 'LATCHED') and float(r['app_n_' + a]) > 0 else None)
            bits = int(r['meas_bits_x']) | int(r['meas_bits_y'])
            out.append((int(r['out_frame']), float(r['t']), calls, bits))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--reels', required=True)
    ap.add_argument('--eval-dir', required=True)
    ap.add_argument('--variant-dir', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--grace-s', type=float, default=2.0)
    ap.add_argument('--min-seg-s', type=float, default=15.0)
    ap.add_argument('--json', default='')
    a = ap.parse_args()
    reels = {r['id']: r for r in json.load(open(a.reels, encoding='utf-8'))['reels']}
    # stats[lane][group] = dict
    nat = defaultdict(lambda: defaultdict(lambda: defaultdict(float)))
    ups = defaultdict(lambda: defaultdict(lambda: defaultdict(float)))
    fire = defaultdict(lambda: defaultdict(float))   # lane -> {'nat_rows', 'nat_hit', 'up_rows', 'up_hit'}
    examples = defaultdict(list)
    lanes_seen = set()
    for rid, r in reels.items():
        segs = [Seg(r, g) for g in r.get('segments', [])]
        if not segs:
            continue
        fps = r['fps'][0] / r['fps'][1]
        if not os.path.exists(os.path.join(a.eval_dir, 'reels', rid, 'done.csv')):
            continue   # only reels the harness finished (a reel in progress has a .tmp directory and partial variant rows)
        sources = []
        ev = os.path.join(a.eval_dir, 'reels', rid, 'evaluations.csv')
        if os.path.exists(ev):
            for lane in ('off', 'on'):
                sources.append(('classical_' + lane, rows_classical(ev, lane, r['width'], r['height'])))
            sources.append(('classical_off_declared', rows_classical_declared(ev, 'off', r['width'], r['height'])))
            sources.append(('chain_base', rows_chain_primary(ev)))
        for p in glob.glob(os.path.join(a.variant_dir, rid.replace(':', '_') + '.*.csv')):
            v = os.path.basename(p)[len(rid) + 1:-4]
            if '.' in v:
                continue
            sources.append(('chain_' + v, rows_variant(p)))
        for lane, rows in sources:
            if not rows:
                continue
            lanes_seen.add(lane)
            dt = 0.5
            seg_state = {}
            prev_false = [False, False]
            for frame, t, calls, bits in rows:
                si, s = seg_at(segs, frame)
                if s is None or s.regime != 'stream' or s.hold:
                    prev_false = [False, False]
                    continue
                if frame / fps - s.start / fps < a.grace_s:
                    prev_false = [False, False]
                    continue
                if s.native:
                    groups = ['all', 'b%d' % s.bits, 'c%d_d%d' % (s.coded or s.bits, s.bits)] + (['soft'] if soft(rid) else [])
                    falses = [calls[k] is not None and calls[k] < s.raster[k] - tol(s.raster[k]) for k in range(2)]
                    for gname in groups:
                        st = nat[lane][gname]
                        st['sec'] += dt
                        if any(falses):
                            st['false_sec'] += dt
                        for k in range(2):
                            if falses[k] and not prev_false[k]:
                                st['episodes'] += 1
                        st.setdefault('reels', set())
                        if any(falses):
                            st['reels'].add(rid)
                    if any(falses) and len(examples[lane]) < 12 and not any(prev_false):
                        examples[lane].append('%s t=%.1f calls=%s' % (rid, t, calls))
                    prev_false = falses
                    fire[lane]['nat_rows'] += 1
                    if bits & sum(BITS.values()):
                        fire[lane]['nat_hit'] += 1
                else:
                    prev_false = [False, False]
                    key = (rid, si)
                    ss = seg_state.setdefault(key, {'sec': 0.0, 'correct_sec': 0.0, 'wrong_sec': 0.0, 'first': None, 'bits': s.bits,
                                                    'coded': s.coded or s.bits, 'len': s.frames / fps})
                    ss['sec'] += dt
                    ok = [calls[k] is not None and abs(calls[k] - s.truth[k]) <= tol(s.truth[k]) for k in range(2)]
                    wrong = any(calls[k] is not None and abs(calls[k] - s.truth[k]) > tol(s.truth[k]) for k in range(2))
                    if all(ok):
                        ss['correct_sec'] += dt
                        if ss['first'] is None:
                            ss['first'] = frame / fps - s.start / fps
                    if wrong:
                        ss['wrong_sec'] += dt
                    fire[lane]['up_rows'] += 1
                    if bits & sum(BITS.values()):
                        fire[lane]['up_hit'] += 1
            for (rid2, si), ss in seg_state.items():
                if ss['len'] < a.min_seg_s:
                    continue
                for gname in ('all', 'b%d' % ss['bits'], 'c%d_d%d' % (ss['coded'], ss['bits'])):
                    st = ups[lane][gname]
                    st['segs'] += 1
                    st['recalled'] += 1 if ss['first'] is not None else 0
                    st['sec'] += ss['sec']
                    st['correct_sec'] += ss['correct_sec']
                    st['wrong_sec'] += ss['wrong_sec']
                    if ss['first'] is not None:
                        st.setdefault('ttf', []).append(ss['first'])
                    if ss['wrong_sec'] > 0:
                        st['wrong_segs'] += 1
    lanes = sorted(lanes_seen, key=lambda l: (not l.startswith('classical'), l))
    L = ['# H1 replay: per-lane native false "upscaled" calls and upscale recall', '',
         'Reels: `%s`; eval dir `%s`; variant dir `%s`. Rows at the harness 0.5 s cadence; %.1f s grace after each segment start.' % (
             a.reels, a.eval_dir, a.variant_dir, a.grace_s), '',
         '## Natives (false upscaled = an axis applied below the raster)', '',
         '| lane | group | native min | false episodes | per native hour | false time % | reels with a false call |',
         '|---|---|---|---|---|---|---|']
    js = {'natives': {}, 'upscales': {}, 'fire': {}}
    for lane in lanes:
        for gname in ['all', 'b8', 'b10', 'b12', 'soft'] + sorted(g for g in nat[lane] if g.startswith('c')):
            st = nat[lane].get(gname)
            if not st or st['sec'] <= 0:
                continue
            h = st['sec'] / 3600.0
            L.append('| %s | %s | %.1f | %d | %.1f | %.2f | %d |' % (lane, gname, st['sec'] / 60, st['episodes'], st['episodes'] / h,
                                                               100 * st['false_sec'] / st['sec'], len(st.get('reels', ()))))
            js['natives'].setdefault(lane, {})[gname] = {'min': st['sec'] / 60, 'episodes': st['episodes'], 'per_hour': st['episodes'] / h,
                                                         'false_pct': 100 * st['false_sec'] / st['sec'], 'reels': sorted(st.get('reels', ()))}
    L += ['', '## Upscales (recall = both axes applied at the true size at some point in the segment)', '',
          '| lane | group | segments | recalled | recall % | median time to first (s) | correct time % | wrong-size time % | segments with a wrong size |',
          '|---|---|---|---|---|---|---|---|---|']
    for lane in lanes:
        for gname in ['all', 'b8', 'b10', 'b12'] + sorted(g for g in ups[lane] if g.startswith('c')):
            st = ups[lane].get(gname)
            if not st or st['segs'] <= 0:
                continue
            ttf = sorted(st.get('ttf', []))
            med = ttf[len(ttf) // 2] if ttf else float('nan')
            L.append('| %s | %s | %d | %d | %.1f | %.1f | %.1f | %.2f | %d |' % (
                lane, gname, st['segs'], st['recalled'], 100 * st['recalled'] / st['segs'], med, 100 * st['correct_sec'] / max(st['sec'], 1e-9),
                100 * st['wrong_sec'] / max(st['sec'], 1e-9), st['wrong_segs']))
            js['upscales'].setdefault(lane, {})[gname] = {'segs': st['segs'], 'recalled': st['recalled'], 'median_ttf': med,
                                                          'ttf': ttf,
                                                          'correct_pct': 100 * st['correct_sec'] / max(st['sec'], 1e-9),
                                                          'wrong_pct': 100 * st['wrong_sec'] / max(st['sec'], 1e-9), 'wrong_segs': st['wrong_segs']}
    L += ['', '## SOTA reason bits (#2 nsr, #3 intl, #4 rank, #5 ewa): share of rows with the bit set', '',
          '| lane | native rows | native fire % | upscale rows | upscale fire % |', '|---|---|---|---|---|']
    for lane in lanes:
        f = fire[lane]
        if f['nat_hit'] + f['up_hit'] == 0 and not any(lane.endswith(k) for k in BITS):
            continue
        L.append('| %s | %d | %.2f | %d | %.2f |' % (lane, f['nat_rows'], 100 * f['nat_hit'] / max(f['nat_rows'], 1), f['up_rows'],
                                                   100 * f['up_hit'] / max(f['up_rows'], 1)))
        js['fire'][lane] = dict(f)
    L += ['', '## First false native calls (up to 12 per lane)', '']
    for lane in lanes:
        for e in examples[lane]:
            L.append('- %s: %s' % (lane, e))
    open(a.out, 'w', encoding='utf-8').write('\n'.join(L) + '\n')
    if a.json:
        json.dump(js, open(a.json, 'w', encoding='utf-8'), indent=1)
    print('\n'.join(L[:60]))


if __name__ == '__main__':
    sys.exit(main())
