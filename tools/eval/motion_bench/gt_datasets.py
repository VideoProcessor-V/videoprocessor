# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Ground-truth optical-flow datasets (MPI-Sintel training, KITTI 2012 / 2015 flow) for the offline motion matrix.

INTERNAL non-commercial evaluation only. The datasets are read from a path argument (never copied into the repository);
the derived luma sequences / predictions live under --data and are never committed. Run with the D:\\hfr\\venv python -I.

  gt_datasets.py prep   --data D --gt-root D:\\testclips\\ground-truth [--sintel-frames 12] [--kitti-pairs 0] [--only-set ...]
  gt_datasets.py report --data D --out R                       (summary.md / summary.csv)
Scoring of one sequence is called from offline_matrix.py cpu (truth == 'gt'): score_seq_gt(s, pred_path, contenders).

Sequences use the offline_matrix registry (D/sequences.json, 16-bit LE 4:2:0 holding 10-bit luma, chroma neutral):
  Sintel: scene = one sequence, first --sintel-frames frames, pairs 2..N-1 judged (the camera plan needs a pair of history).
  KITTI : one sequence per image pair, padded to 3 frames [a0, a0, a1]; judged pair 2 = a0 -> a1. A two-frame pair has no
          real history, so engine_camera is not scored on KITTI (the plan has nothing to be built from).
Frames are cropped (top-left) to a multiple of 8 so the 4 px NVOF cells and the 16 px camera blocks tile the raster.
Metrics (pixel-pooled): EPE all (valid GT), noc (valid and not occluded), s0-10 / s10-40 / s40+ (valid GT, by |gt|),
KITTI Fl-all (EPE > 3 px and > 5 % of |gt|, valid GT incl. occluded). Sintel valid = not in the 'invalid' mask.
"""
import argparse
import csv
import glob
import json
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import score_flow  # noqa: E402

CATS = ['all', 'noc', 's0_10', 's10_40', 's40p']
CAT_LABEL = {'all': 'EPE all', 'noc': 'EPE noc', 's0_10': 's0-10', 's10_40': 's10-40', 's40p': 's40+'}
CONTENDERS = ['nvof_seed', 'engine', 'engine_camera', 'raft']


def _cv2():
    import cv2
    return cv2


def luma10(img):
    """uint8 gray (H,W) or BGR (H,W,3) -> uint16 limited-range 10-bit luma (BT.709 weights on the coded values)."""
    if img.ndim == 3:
        b, g, r = (img[..., i].astype(np.float32) for i in (0, 1, 2))
        y = 0.2126 * r + 0.7152 * g + 0.0722 * b
    else:
        y = img.astype(np.float32)
    return np.rint(64.0 + 876.0 * y / 255.0).astype(np.uint16)


def write_yuv(path, lumas):
    H, W = lumas[0].shape
    chroma = np.full((H // 2, W // 2), 512, '<u2').tobytes()
    with open(path, 'wb') as f:
        for y in lumas:
            f.write(np.ascontiguousarray(y, '<u2').tobytes())
            f.write(chroma)
            f.write(chroma)


def crop8(*arrs):
    H, W = arrs[0].shape[:2]
    h, w = H // 8 * 8, W // 8 * 8
    return [a[:h, :w] for a in arrs]


def read_png(path, flags=-1):
    img = _cv2().imread(path, flags)
    if img is None:
        raise IOError('cannot read ' + path)
    return img


def kitti_flow(path):
    """KITTI 16-bit png -> flow (H,W,2) float32, valid (H,W) bool."""
    im = read_png(path, -1)
    u = (im[..., 2].astype(np.float32) - 32768.0) / 64.0
    v = (im[..., 1].astype(np.float32) - 32768.0) / 64.0
    return np.stack([u, v], -1), im[..., 0] > 0


def save_pair_gt(d, t, flow, valid, noc):
    """gt/pair_%06d.flo (invalid -> 1e10 'unknown'), msk/pair_%06d.npz (valid, noc)."""
    os.makedirs(os.path.join(d, 'gt'), exist_ok=True)
    os.makedirs(os.path.join(d, 'msk'), exist_ok=True)
    g = flow.astype(np.float32).copy()
    g[~valid] = 1e10
    score_flow.write_flo(os.path.join(d, 'gt', 'pair_%06d.flo' % t), g)
    np.savez_compressed(os.path.join(d, 'msk', 'pair_%06d.npz' % t), valid=valid, noc=noc)


def prep_sintel(a, reg):
    root = os.path.join(a.gt_root, 'sintel')
    train = os.path.join(root, 'training')
    if not os.path.isdir(train):
        hits = glob.glob(os.path.join(root, '*', 'training'))
        train = hits[0] if hits else train
    scenes = sorted(os.listdir(os.path.join(train, 'flow')))
    for pas in ('clean', 'final'):
        if a.only_set and ('sintel_' + pas) not in a.only_set:
            continue
        for sc in scenes:
            name = 'sintel_%s_%s' % (pas, sc)
            d = os.path.join(a.data, 'seqs', name)
            os.makedirs(d, exist_ok=True)
            n_all = len(glob.glob(os.path.join(train, pas, sc, 'frame_*.png')))
            N = min(a.sintel_frames, n_all)
            lumas = []
            for k in range(1, N + 1):
                lumas.append(crop8(luma10(read_png(os.path.join(train, pas, sc, 'frame_%04d.png' % k), 1)))[0])
            for t in range(1, N):  # pair t = frame t-1 -> t (0-based) = flow/frame_{t:04d}.flo
                f = score_flow.read_flo(os.path.join(train, 'flow', sc, 'frame_%04d.flo' % t)).astype(np.float32)
                occ = read_png(os.path.join(train, 'occlusions', sc, 'frame_%04d.png' % t), 0) > 0
                inv = read_png(os.path.join(train, 'invalid', sc, 'frame_%04d.png' % t), 0) > 0
                f, occ, inv = crop8(f, occ, inv)
                save_pair_gt(d, t, f, ~inv, ~inv & ~occ)
            H, W = lumas[0].shape
            write_yuv(os.path.join(d, 'seq.yuv'), lumas)
            reg.append(dict(name=name, set='sintel_' + pas, dir=d, yuv=os.path.join(d, 'seq.yuv'), W=W, H=H, N=N, fps=24.0, truth='gt'))
            print('sintel', name, N, 'frames', W, 'x', H, flush=True)


def prep_kitti(a, reg):
    for key, imgdir in (('kitti2015', 'image_2'), ('kitti2012', 'image_0')):
        if a.only_set and key not in a.only_set:
            continue
        base = os.path.join(a.gt_root, key, 'training')
        if not os.path.isdir(base):
            hits = glob.glob(os.path.join(a.gt_root, key, '*', 'training'))
            if not hits:
                print('skip', key, '(not extracted)')
                continue
            base = hits[0]
        ids = sorted(os.path.basename(p)[:-7] for p in glob.glob(os.path.join(base, imgdir, '*_10.png')))
        if a.kitti_pairs:
            ids = ids[:a.kitti_pairs]
        for sid in ids:
            name = '%s_%s' % (key, sid)
            d = os.path.join(a.data, 'seqs', name)
            os.makedirs(d, exist_ok=True)
            f0 = luma10(read_png(os.path.join(base, imgdir, sid + '_10.png'), 1))
            f1 = luma10(read_png(os.path.join(base, imgdir, sid + '_11.png'), 1))
            fo, vo = kitti_flow(os.path.join(base, 'flow_occ', sid + '_10.png'))
            fn, vn = kitti_flow(os.path.join(base, 'flow_noc', sid + '_10.png'))
            h = min(f0.shape[0], f1.shape[0], fo.shape[0]) // 8 * 8
            w = min(f0.shape[1], f1.shape[1], fo.shape[1]) // 8 * 8
            f0, f1, fo, vo, vn = f0[:h, :w], f1[:h, :w], fo[:h, :w], vo[:h, :w], vn[:h, :w]
            save_pair_gt(d, 2, fo, vo, vo & vn)
            write_yuv(os.path.join(d, 'seq.yuv'), [f0, f0, f1])
            reg.append(dict(name=name, set=key, dir=d, yuv=os.path.join(d, 'seq.yuv'), W=w, H=h, N=3, fps=24.0, truth='gt'))
        print(key, len(ids), 'pairs', flush=True)


def prep(a):
    os.makedirs(a.data, exist_ok=True)
    reg = []
    prep_sintel(a, reg)
    prep_kitti(a, reg)
    with open(os.path.join(a.data, 'sequences.json'), 'w') as f:
        json.dump(reg, f, indent=1)
    print('registry: %d sequences' % len(reg))
    return 0


# ---------------------------------------------------------------- scoring
def pair_stats(pred, gt, valid, noc, with_fl):
    """-> {cat: [n, sum_epe, n_fl]}."""
    gt = np.where(valid[..., None], gt, 0.0)
    epe = np.sqrt(((pred.astype(np.float64) - gt) ** 2).sum(-1))
    mag = np.sqrt((gt.astype(np.float64) ** 2).sum(-1))
    fl = (epe > 3.0) & (epe > 0.05 * mag)
    sel = {'all': valid, 'noc': noc, 's0_10': valid & (mag < 10), 's10_40': valid & (mag >= 10) & (mag < 40), 's40p': valid & (mag >= 40)}
    out = {}
    for c, m in sel.items():
        out[c] = [int(m.sum()), float(epe[m].sum()), int(fl[m].sum()) if with_fl else 0]
    return out


def score_seq_gt(s, pred_path, contenders, start=2):
    d = s['dir']
    kitti = s['set'].startswith('kitti')
    for c in contenders:
        if kitti and c == 'engine_camera':
            continue
        sd = os.path.join(d, 'scores', c)
        os.makedirs(sd, exist_ok=True)
        for t in range(start, s['N']):
            gt = score_flow.read_flo(os.path.join(d, 'gt', 'pair_%06d.flo' % t)).astype(np.float32)
            m = np.load(os.path.join(d, 'msk', 'pair_%06d.npz' % t))
            gt = np.where(gt > 1e9, 0.0, gt)
            pr = score_flow.read_flo(pred_path(s, c, t)).astype(np.float32)
            with open(os.path.join(sd, 'pair_%06d.json' % t), 'w') as f:
                json.dump(pair_stats(pr, gt, m['valid'], m['noc'], kitti), f)


# ---------------------------------------------------------------- diagnosis (camera_eval match --dump-blocks)
DIAG_METHODS = ['nvof_seed', 'nvof_seed@block16', 'engine', 'engine_seeded', 'engine_seeded_gated', 'engine_camera']
BLK_NAME = {'nvof_seed@block16': 'seed', 'engine': 'engine', 'engine_seeded': 'engine_seeded',
            'engine_seeded_gated': 'engine_seeded_gated', 'engine_camera': 'engine_camera'}
DIAG_CATS = ['all', 'valid', 'filled', 'noc', 'occ', 's0_10', 's10_40', 's40p']
MAG_BUCKETS = [(0, 10), (10, 40), (40, 1e9)]
PATH_NARROW, PATH_ESCALATED = 1, 2
HINT_NARROW = 1  # BlockHint::NarrowAroundPrediction (GlobalModelSearchHints.h); 255 = no plan block


def read_blk(path):
    """camera_eval --dump-blocks pair file -> dict (see camera_eval.cpp Diag::WriteBlocks)."""
    raw = open(path, 'rb').read()
    if raw[:4] != b'BLK1':
        raise ValueError('not a .blk: ' + path)
    bw, bh, nm = np.frombuffer(raw, np.int32, 3, 4)
    n = int(bw) * int(bh)
    o = 16
    out = {'bw': int(bw), 'bh': int(bh)}
    for k in ('label', 'hint', 'eligible'):
        out[k] = np.frombuffer(raw, np.uint8, n, o).reshape(bh, bw)
        o += n
    for k in ('ref', 'prev'):
        out[k + '_valid'] = int(np.frombuffer(raw, np.int32, 1, o)[0])
        out[k + '_h'] = np.frombuffer(raw, np.float64, 9, o + 4).reshape(3, 3)
        o += 4 + 72
    out['m'] = {}
    for _ in range(int(nm)):
        name = raw[o:o + 24].split(b'\0')[0].decode()
        o += 24
        vx = np.frombuffer(raw, np.float32, n, o).reshape(bh, bw); o += 4 * n
        vy = np.frombuffer(raw, np.float32, n, o).reshape(bh, bw); o += 4 * n
        sad = np.frombuffer(raw, np.float32, n, o).reshape(bh, bw); o += 4 * n
        pth = np.frombuffer(raw, np.uint8, n, o).reshape(bh, bw); o += n
        tr = np.frombuffer(raw, np.uint8, n, o).reshape(bh, bw); o += n
        out['m'][name] = dict(v=np.stack([vx, vy], -1), sad=sad, path=pth, trust=tr)
    return out


def expand_blocks(a, H, W, block=16):
    """Block array (bh, bw, ...) -> pixels (H, W, ...); the strip beyond the last whole block repeats the edge block
    (as camera_eval WriteFlo)."""
    bh, bw = a.shape[:2]
    iy = np.minimum(np.arange(H) // block, bh - 1)
    ix = np.minimum(np.arange(W) // block, bw - 1)
    return a[iy][:, ix]


def diag_stats(pred, trust, seed, gt, valid, noc, kitti):
    """-> {cat: [n, sum_epe, n_fl]} plus coverage counts. trust: (H,W) bool, None = no validity (dense method)."""
    gt = np.where(valid[..., None], gt, 0.0)
    epe = np.sqrt(((pred.astype(np.float64) - gt) ** 2).sum(-1))
    tr = np.ones(valid.shape, bool) if trust is None else trust
    filled = np.where(tr[..., None], pred, seed)
    epf = np.sqrt(((filled.astype(np.float64) - gt) ** 2).sum(-1))
    mag = np.sqrt((gt.astype(np.float64) ** 2).sum(-1))
    sel = {'all': (valid, epe), 'valid': (valid & tr, epe), 'filled': (valid, epf), 'noc': (noc, epe), 'occ': (valid & ~noc, epe),
           's0_10': (valid & (mag < 10), epe), 's10_40': (valid & (mag >= 10) & (mag < 40), epe), 's40p': (valid & (mag >= 40), epe)}
    out = {}
    for c, (m, e) in sel.items():
        fl = (e > 3.0) & (e > 0.05 * mag)
        out[c] = [int(m.sum()), float(e[m].sum()), int(fl[m].sum()) if kitti else 0]
    out['cov'] = [int(tr.sum()), int(tr.size)]
    # magnitude of the GT itself per bucket (plausibility: an EPE equal to it = no output)
    out['gtmag_s40p'] = [int((valid & (mag >= 40)).sum()), float(mag[valid & (mag >= 40)].sum())]
    return out


def homography_disp(h, W, H, block, bw, bh):
    """Camera displacement (source px) at block centres; h maps frame t-1 -> t, origin at the picture centre."""
    cy, cx = np.mgrid[0:bh, 0:bw].astype(np.float64)
    px = (cx + 0.5) * block - W / 2.0
    py = (cy + 0.5) * block - H / 2.0
    q = np.stack([px, py, np.ones_like(px)], -1) @ h.T
    return np.stack([q[..., 0] / q[..., 2] - px, q[..., 1] / q[..., 2] - py], -1)


def score_seq_diag(s, start=2, block=16):
    """Scores the --dump-blocks variants of one sequence into scores_diag/<method>/pair_%06d.json and the per-block
    object records into scores_diag/objects/pair_%06d.npz."""
    d, W, H = s['dir'], s['W'], s['H']
    kitti = s['set'].startswith('kitti')
    for t in range(start, s['N']):
        gt = score_flow.read_flo(os.path.join(d, 'gt', 'pair_%06d.flo' % t)).astype(np.float32)
        m = np.load(os.path.join(d, 'msk', 'pair_%06d.npz' % t))
        valid, noc = m['valid'], m['noc']
        gt = np.where(gt > 1e9, 0.0, gt)
        seed = score_flow.read_flo(os.path.join(d, 'nvof_flo', 'pair_%06d.flo' % t)).astype(np.float32)
        b = read_blk(os.path.join(d, 'diag', 'pair_%06d.blk' % t))
        for c in DIAG_METHODS:
            if kitti and c == 'engine_camera':
                continue
            if c == 'nvof_seed':
                pred, tr = seed, None
            else:
                bm = b['m'][BLK_NAME[c]]
                pred = expand_blocks(bm['v'], H, W, block)
                tr = expand_blocks(bm['trust'], H, W, block) > 0
            sd = os.path.join(d, 'scores_diag', c)
            os.makedirs(sd, exist_ok=True)
            with open(os.path.join(sd, 'pair_%06d.json' % t), 'w') as f:
                json.dump(diag_stats(pred, tr, seed, gt, valid, noc, kitti), f)
        if kitti:
            continue
        # (e) per-block records: GT block mean (valid pixels), block EPE of engine / engine_camera, labels, plan, path.
        bw, bh = b['bw'], b['bh']
        Hc, Wc = bh * block, bw * block
        v = valid[:Hc, :Wc].reshape(bh, block, bw, block)
        nv = v.sum((1, 3))
        g = gt[:Hc, :Wc].reshape(bh, block, bw, block, 2)
        gmean = (g * v[..., None]).sum((1, 3)) / np.maximum(nv, 1)[..., None]
        rec = dict(label=b['label'], hint=b['hint'], eligible=b['eligible'], nvalid=nv, gt=gmean.astype(np.float32),
                   prev_valid=b['prev_valid'], ref_valid=b['ref_valid'])
        rec['cam_ref'] = homography_disp(b['ref_h'], W, H, block, bw, bh).astype(np.float32)
        rec['cam_prev'] = homography_disp(b['prev_h'], W, H, block, bw, bh).astype(np.float32)
        for c in ('engine', 'engine_camera', 'nvof_seed@block16'):
            bm = b['m'][BLK_NAME[c]]
            pe = expand_blocks(bm['v'], H, W, block)[:Hc, :Wc].reshape(bh, block, bw, block, 2)
            e = np.sqrt(((pe - g) ** 2).sum(-1))
            rec['epe_' + c.replace('@', '_')] = ((e * v).sum((1, 3)) / np.maximum(nv, 1)).astype(np.float32)
            rec['path_' + c.replace('@', '_')] = bm['path']
        od = os.path.join(d, 'scores_diag', 'objects')
        os.makedirs(od, exist_ok=True)
        np.savez_compressed(os.path.join(od, 'pair_%06d.npz' % t), **rec)


def diag_report(a):
    reg = json.load(open(os.path.join(a.data, 'sequences.json')))
    sets = {}
    for s in reg:
        sets.setdefault(s['set'], []).append(s)
    os.makedirs(a.out, exist_ok=True)
    hdr = ['dataset', 'method', 'pairs', 'coverage %', 'EPE all', 'EPE valid-only', 'EPE seed-filled', 'noc', 'occ', 's0-10', 's10-40', 's40+', 'Fl-all %', '|gt| s40+']
    rows = []
    for g in sorted(sets):
        for c in DIAG_METHODS:
            acc = {k: [0, 0.0, 0] for k in DIAG_CATS}
            cov = [0, 0]
            mag = [0, 0.0]
            n = 0
            for s in sets[g]:
                for p in glob.glob(os.path.join(s['dir'], 'scores_diag', c, 'pair_*.json')):
                    st = json.load(open(p))
                    n += 1
                    for k in DIAG_CATS:
                        for i in range(3):
                            acc[k][i] += st[k][i]
                    cov[0] += st['cov'][0]; cov[1] += st['cov'][1]
                    mag[0] += st['gtmag_s40p'][0]; mag[1] += st['gtmag_s40p'][1]
            if not n:
                continue
            ep = lambda k: acc[k][1] / acc[k][0] if acc[k][0] else float('nan')
            rows.append([g, c, n, 100.0 * cov[0] / cov[1], ep('all'), ep('valid'), ep('filled'), ep('noc'), ep('occ'), ep('s0_10'),
                         ep('s10_40'), ep('s40p'), 100.0 * acc['all'][2] / acc['all'][0] if g.startswith('kitti') else float('nan'),
                         mag[1] / mag[0] if mag[0] else float('nan')])
    # (e) object / non-camera blocks, Sintel, engine vs engine_camera by |gt| bucket.
    orow = []
    for g in sorted(sets):
        if g.startswith('kitti'):
            continue
        recs = []
        for s in sets[g]:
            recs += [dict(np.load(p)) for p in sorted(glob.glob(os.path.join(s['dir'], 'scores_diag', 'objects', 'pair_*.npz')))]
        if not recs:
            continue
        cat = lambda k: np.concatenate([r[k].reshape(-1, *r[k].shape[2:]) for r in recs])
        nv = cat('nvalid')
        ok = nv >= 128  # at least half the block has valid GT
        gt = cat('gt')
        gm = np.hypot(gt[:, 0], gt[:, 1])
        lab = cat('label')
        prevv = np.concatenate([np.full(r['label'].size, int(r['prev_valid'])) for r in recs])
        camp = cat('cam_prev')
        indep = (prevv > 0) & (np.hypot(*(gt - camp).T) > 2.0)   # GT departs from the plan's camera model by > 2 px
        hint = cat('hint')
        pth = cat('path_engine_camera')
        e0, e1, es = cat('epe_engine'), cat('epe_engine_camera'), cat('epe_nvof_seed_block16')
        narrow_hint = HINT_NARROW
        for defname, sel in (('fitter label object', lab == 2), ('GT off camera model (>2 px)', indep), ('camera label', lab == 1)):
            for lo, hi in MAG_BUCKETS:
                m = ok & sel & (gm >= lo) & (gm < hi)
                k = int(m.sum())
                if not k:
                    continue
                pl = m & (hint == narrow_hint)
                acc_ = m & (pth == PATH_NARROW)
                orow.append([g, defname, '%g-%s' % (lo, 'inf' if hi > 1e8 else '%g' % hi), k, float(e0[m].mean()), float(e1[m].mean()), float(es[m].mean()),
                             int(pl.sum()), int(acc_.sum()), int((m & (pth == PATH_ESCALATED)).sum()), int((acc_ & (e1 > 3.0)).sum()),
                             float(e1[acc_].mean()) if acc_.any() else float('nan'), float(e0[acc_].mean()) if acc_.any() else float('nan')])
    fm = lambda v: 'n/a' if isinstance(v, float) and v != v else ('%.3f' % v if isinstance(v, float) else str(v))
    with open(os.path.join(a.out, 'summary.csv'), 'w', newline='') as f:
        w = csv.writer(f, lineterminator='\n')
        w.writerow(hdr)
        for r in rows:
            w.writerow([('%.4f' % v if isinstance(v, float) else v) for v in r])
    ohdr = ['dataset', 'block set', '|gt| px', 'blocks', 'EPE engine', 'EPE engine_camera', 'EPE seed@16', 'planned narrow',
            'narrow accepted', 'escalated', 'accepted & EPE>3', 'EPE cam on accepted', 'EPE engine on accepted']
    with open(os.path.join(a.out, 'objects.csv'), 'w', newline='') as f:
        w = csv.writer(f, lineterminator='\n')
        w.writerow(ohdr)
        for r in orow:
            w.writerow([('%.4f' % v if isinstance(v, float) else v) for v in r])
    md = ['## Diagnosis matrix', '', '| ' + ' | '.join(hdr) + ' |', '|' + '---|' * len(hdr)]
    md += ['| ' + ' | '.join(fm(v) for v in r) + ' |' for r in rows]
    md += ['', '## (e) Independent movers under the camera plan (Sintel; block-mean EPE, blocks with >= half valid GT)', '',
           '| ' + ' | '.join(ohdr) + ' |', '|' + '---|' * len(ohdr)]
    md += ['| ' + ' | '.join(fm(v) for v in r) + ' |' for r in orow]
    with open(os.path.join(a.out, 'tables.md'), 'w') as fh:
        fh.write('\n'.join(md) + '\n')
    print('\n'.join(md))
    return 0


# ---------------------------------------------------------------- report
def aggregate(seqs, c):
    acc = {k: [0, 0.0, 0] for k in CATS}
    npairs = 0
    for s in seqs:
        for p in glob.glob(os.path.join(s['dir'], 'scores', c, 'pair_*.json')):
            st = json.load(open(p))
            npairs += 1
            for k in CATS:
                for i in range(3):
                    acc[k][i] += st[k][i]
    return acc, npairs


def report(a):
    reg = json.load(open(os.path.join(a.data, 'sequences.json')))
    sets = {}
    for s in reg:
        sets.setdefault(s['set'], []).append(s)
    os.makedirs(a.out, exist_ok=True)
    rows = []
    for g in sorted(sets):
        for c in CONTENDERS:
            acc, n = aggregate(sets[g], c)
            if not n or not acc['all'][0]:
                continue
            r = [g, c, n]
            for k in CATS:
                r.append(acc[k][1] / acc[k][0] if acc[k][0] else float('nan'))
            r.append(100.0 * acc['all'][2] / acc['all'][0] if g.startswith('kitti') else float('nan'))
            rows.append(r)
    hdr = ['dataset', 'method', 'pairs'] + [CAT_LABEL[k] for k in CATS] + ['Fl-all %']
    with open(os.path.join(a.out, 'summary.csv'), 'w', newline='') as f:
        w = csv.writer(f, lineterminator='\n')
        w.writerow(hdr)
        for r in rows:
            w.writerow([('%.4f' % v if isinstance(v, float) else v) for v in r])
    fm = lambda v: 'n/a' if isinstance(v, float) and v != v else ('%.3f' % v if isinstance(v, float) else str(v))
    md = ['# Ground-truth motion matrix (internal, non-commercial evaluation only)', '',
          'EPE in px (lower is better), pixel-pooled over judged pairs. noc = non-occluded; s0-10 / s10-40 / s40+ = by GT magnitude (valid GT).',
          'Fl-all = % of valid pixels with EPE > 3 px and > 5 % of |gt| (KITTI). Methods: nvof_seed = NVOFA forward vectors (4 px cells); '
          'engine = CPU ReferenceMatcher, plan off; engine_camera = plan on (needs one earlier pair, so n/a on two-frame KITTI pairs); '
          'raft = torchvision raft_large (luma only). Sintel: first N frames per scene, cropped to a multiple of 8.', '',
          '| ' + ' | '.join(hdr) + ' |', '|' + '---|' * len(hdr)]
    for r in rows:
        md.append('| ' + ' | '.join(fm(v) for v in r) + ' |')
    with open(os.path.join(a.out, 'summary.md'), 'w') as fh:
        fh.write('\n'.join(md) + '\n')
    print('\n'.join(md))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('stage', choices=['prep', 'report', 'diag-report'])
    ap.add_argument('--data', required=True)
    ap.add_argument('--gt-root', default='D:/testclips/ground-truth')
    ap.add_argument('--sintel-frames', type=int, default=12)
    ap.add_argument('--kitti-pairs', type=int, default=0, help='0 = all training pairs')
    ap.add_argument('--only-set', nargs='*', help='sintel_clean sintel_final kitti2015 kitti2012')
    ap.add_argument('--out', help='report output dir')
    a = ap.parse_args(argv)
    return {'prep': prep, 'report': report, 'diag-report': diag_report}[a.stage](a)


if __name__ == '__main__':
    sys.exit(main())
