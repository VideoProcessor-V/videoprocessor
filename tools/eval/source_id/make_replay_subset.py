# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""H1 replay subset (SID fix 2026-11-28): writes a reels.json holding a chosen subset of an existing reels.json, each reel truncated
to a maximum length by appending an ffmpeg trim to its filter graph (the media on disk is untouched, nothing is re-encoded).

  python -I make_replay_subset.py --reels <reels.json> --out <subset.json> --native-s 60 --upscale-s 40 --pattern <regex> [...]

A reel is selected when its id matches any --pattern. Natives (every segment native_coded / truth_n == raster) are cut to --native-s,
everything else to --upscale-s. Segments past the cut are dropped, the last kept one is shortened; masters and top-level keys are
copied so the harness and the chain registration read the same truth."""
import argparse, json, re, sys


def is_native(r):
    for g in r.get('segments', []):
        tn = g.get('truth_n') or {}
        if not (g.get('native_coded') or (tn.get('x') == r['width'] and tn.get('y') == r['height'])):
            return False
    return True


def truncate(r, frames):
    if r['frames'] <= frames:
        return r
    fc = r['filter_complex']
    if fc.count('[vout]') != 1:
        raise SystemExit('reel %s: [vout] must appear exactly once' % r['id'])
    r = dict(r)
    r['filter_complex'] = fc.replace('[vout]', '[vsubsetpre]') + ';[vsubsetpre]trim=end_frame=%d,setpts=PTS-STARTPTS[vout]' % frames
    segs = []
    for g in r.get('segments', []):
        if g['out_start_frame'] >= frames:
            break
        g = dict(g)
        g['out_frames'] = min(g['out_frames'], frames - g['out_start_frame'])
        segs.append(g)
    r['segments'] = segs
    r['events'] = [e for e in r.get('events', []) if e.get('frame', 0) < frames]
    r['frames'] = frames
    r['subset_truncated'] = True
    return r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--reels', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--native-s', type=float, default=60.0)
    ap.add_argument('--upscale-s', type=float, default=40.0)
    ap.add_argument('--pattern', action='append', required=True)
    ap.add_argument('--every', type=int, default=1, help='keep every k-th match of a pattern (k >= 1)')
    a = ap.parse_args()
    doc = json.load(open(a.reels, encoding='utf-8'))
    pats = [re.compile(p) for p in a.pattern]
    hits = {i: 0 for i in range(len(pats))}
    out = []
    for r in doc['reels']:
        for i, p in enumerate(pats):
            if p.search(r['id']):
                hits[i] += 1
                if (hits[i] - 1) % a.every == 0:
                    fps = r['fps'][0] / r['fps'][1]
                    secs = a.native_s if is_native(r) else a.upscale_s
                    out.append(truncate(r, int(round(secs * fps))))
                break
    new = dict(doc)
    new['reels'] = out
    new['subset_of'] = a.reels
    json.dump(new, open(a.out, 'w', encoding='utf-8'), indent=1)
    nat = sum(1 for r in out if is_native(r))
    secs = sum(r['frames'] / (r['fps'][0] / r['fps'][1]) for r in out)
    print('%d reels (%d native), %.1f media minutes -> %s' % (len(out), nat, secs / 60, a.out))


if __name__ == '__main__':
    sys.exit(main())
