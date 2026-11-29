# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TD v2 Step 0 prep: labels from the master and the encoder log, steady-state window, true peaks, cell classes.

Run: python -I prep.py <stream_id|prio1|prio2|all> [--frames N] [--out D:\\testclips\\td-step0\\streams]

Per stream it writes <out>\\<sid>\\labels.json, classes.u8 (window frames x cellsH x cellsW bitmask), frames.csv.
Everything is computed from the MASTER (classes, PSNR, true peaks) or the encoder log / bitstream (type, QP, bits),
never from TD itself. Single-threaded, BelowNormal. No pixels are written anywhere.

Window rule (design note s3): start = first keyframe at or after 1.0 s of stream time; length = --frames (default 120).
True peaks = keyframes + local maxima of received PSNR over +-2 frames (MFQE PQF ground truth, as td-oracle2).
True refs of a non-peak frame = nearest true peak within 8 back (kContractBackRefs) / 6 ahead (kContractAheadCeiling).
Cell classes (16x16 luma cells, from the master, thresholds frozen in the design note s4):
  bit0 dark      cell mean Y < 64 + 0.15 * 876 (lowest 15% of the nominal 10-bit range)
  bit1 flat      M+H band energy of the master (Y - G2.5 Y) below the window's 25th percentile
  bit2 texture   M+H energy above the 75th percentile and not edge
  bit3 edge      structure-tensor coherence > 0.5 and gradient energy above the 75th percentile
  bit4 face      OpenCV Haar frontal/profile detection on the master, dilated one cell
  bit5 moving    camera-relative master flow speed > 0.5 px/frame (DIS on half-res master, camera = median)
  bit6 chroma_edge  master Cb/Cr gradient in the window's top decile (W4)
  bit7 smooth_bright  flat and not dark and mean Y > mid-grey (W1-like: skies / banding-prone gradients)
"""
import ctypes
import hashlib
import json
import math
import os
import sys

for _k in ("OMP_NUM_THREADS", "OPENBLAS_NUM_THREADS", "MKL_NUM_THREADS", "NUMEXPR_NUM_THREADS"):
    os.environ[_k] = "1"
import numpy as np
import cv2
import av

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from streams import STREAMS  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), "td-cli"))
import td_flow  # noqa: E402  (tools/td-cli/td_flow.py: the repo's DIS optical-flow stand-in)

cv2.setNumThreads(1)
try:
    ctypes.windll.kernel32.SetPriorityClass(ctypes.windll.kernel32.GetCurrentProcess(), 0x00004000)
except Exception:
    pass

CELL = 16
BACK_REACH = 8      # kContractBackRefs (TdV2Config.h:33)
AHEAD_REACH = 6     # kContractAheadCeiling (TdV2Config.h:35)
# Master-only cell classes are identical for every encode of a master with the same window (all tiers of one master
# share the GOP length, so the first keyframe at/after 1 s is the same frame): computed once and reused from here.
CLASS_CACHE = r"D:\testclips\td-step0\cls-cache"
CLASS_CACHE_VERSION = 1  # bump when cell_feats / classify / thresholds change
DARK_MAX = 64.0 + 0.15 * 876.0
MID_GREY = 64.0 + 0.5 * 876.0
BITS = dict(dark=1, flat=2, texture=4, edge=8, face=16, moving=32, chroma_edge=64, smooth_bright=128)


# ---------------------------------------------------------------- decoding
def planes10(fr):
    fmt = fr.format.name
    out = []
    for p in fr.planes[:3]:
        if fmt in ("yuv420p10le", "yuv420p10"):
            a = np.frombuffer(p, dtype=np.uint16).reshape(p.height, p.line_size // 2)[:, :p.width].astype(np.float32)
        elif fmt in ("yuv420p", "yuvj420p"):
            a = np.frombuffer(p, dtype=np.uint8).reshape(p.height, p.line_size)[:, :p.width].astype(np.float32) * 4.0
        else:
            raise ValueError("pixel format " + fmt)
        out.append(a)
    return out


class Dec:
    """Sequential display-order decoder with per-frame packet bits (pts-matched), pict type and key flag."""

    def __init__(self, path):
        self.c = av.open(path)
        self.s = self.c.streams.video[0]
        self.s.thread_type = "NONE"
        self.s.codec_context.thread_count = 1
        self.fps = float(self.s.average_rate) if self.s.average_rate else float(self.s.guessed_rate)
        self.bits = {}
        self.q = []
        self.it = self.c.demux(self.s)
        self.done = False

    def next(self):
        while not self.q and not self.done:
            try:
                pkt = next(self.it)
            except StopIteration:
                self.done = True
                break
            if pkt.pts is not None and pkt.size:
                self.bits[pkt.pts] = self.bits.get(pkt.pts, 0) + 8 * pkt.size
            for fr in pkt.decode():
                self.q.append(fr)
        if not self.q:
            return None
        fr = self.q.pop(0)
        Y, U, V = planes10(fr)
        pt = str(fr.pict_type).split(".")[-1]
        pt = {"1": "I", "2": "P", "3": "B"}.get(pt, pt)[:1]
        return dict(Y=Y, U=U, V=V, key=bool(fr.key_frame), pict=pt, pts=fr.pts)

    def close(self):
        self.c.close()


def parse_x265_csv(path):
    """Encode-order x265 CSV -> display order, handling the POC reset at every IDR (closed GOP)."""
    rows = []
    with open(path) as f:
        hdr = None
        for line in f:
            c = [x.strip() for x in line.split(",")]
            if hdr is None:
                hdr = c
                continue
            if len(c) < 6 or "SLICE" not in c[2]:
                continue
            skip = merge = 0.0
            for i, h in enumerate(hdr):
                if i < len(c) and h.startswith("Skip"):
                    skip += float(c[i].rstrip("%") or 0)
                if i < len(c) and h.startswith("Merge"):
                    merge += float(c[i].rstrip("%") or 0)
            rows.append((int(c[1]), c[2][0], int(c[3]), float(c[4]), int(c[5]), skip, merge))
    rows.sort()
    base, prevmax, out = 0, -1, {}
    for eo, t, poc, qp, bits, skip, merge in rows:
        if t == "I" and poc == 0 and eo > 0:
            base = prevmax + 1
        d = base + poc
        out[d] = dict(type=t, qp=qp, bits=bits, skip=skip, merge=merge)
        prevmax = max(prevmax, d)
    return [out[k] for k in sorted(out)]


# ---------------------------------------------------------------- cell reductions
def cell_sum(x, cell=CELL):
    H, W = x.shape
    r = np.add.reduceat(x, np.arange(0, H, cell), axis=0)
    return np.add.reduceat(r, np.arange(0, W, cell), axis=1)


def cell_mean(x, cell=CELL):
    H, W = x.shape
    cnt = cell_sum(np.ones((H, W), np.float64), cell)
    return cell_sum(x.astype(np.float64), cell) / cnt


def gauss(x, s):
    k = int(2 * round(3 * s) + 1)
    return cv2.GaussianBlur(x, (k, k), s, borderType=cv2.BORDER_REFLECT)


def flow_back(Ycur, Yprev):
    """Backward master flow for the 'moving' class: the repo's DIS stand-in (tools/td-cli/td_flow.py dense_flow,
    MEDIUM preset) on half-resolution 8-bit luma, returned at full resolution (inventory DUP-3: no private copy)."""
    H, W = Ycur.shape
    to8 = lambda Y: np.clip(Y * 0.25, 0, 255).astype(np.uint8)
    a = cv2.resize(to8(Ycur), (W // 2, H // 2), interpolation=cv2.INTER_AREA)
    b = cv2.resize(to8(Yprev), (W // 2, H // 2), interpolation=cv2.INTER_AREA)
    f = td_flow.dense_flow(a, b).astype(np.float32)  # DIS returns float32; the float64 copy converts back exactly
    return cv2.resize(f, (W, H), interpolation=cv2.INTER_LINEAR) * 2.0


_FACE = None


FACE_AVAILABLE = hasattr(cv2, "CascadeClassifier") and hasattr(cv2, "data")


def faces_cells(Y, cw, ch):
    """Face cells from OpenCV Haar cascades. The installed OpenCV 5.0 headless build has no Haar cascades and no face
    model is on this machine (YuNet needs a model download, not approved here), so the class is reported NOT MEASURED."""
    global _FACE
    if not FACE_AVAILABLE:
        return np.zeros((ch, cw), bool)
    if _FACE is None:
        d = cv2.data.haarcascades
        _FACE = [cv2.CascadeClassifier(d + "haarcascade_frontalface_default.xml"),
                 cv2.CascadeClassifier(d + "haarcascade_profileface.xml")]
    H, W = Y.shape
    s = 0.5
    g = cv2.resize(np.clip(Y * 0.25, 0, 255).astype(np.uint8), (int(W * s), int(H * s)), interpolation=cv2.INTER_AREA)
    g = cv2.equalizeHist(g)
    m = np.zeros((ch, cw), bool)
    for cas in _FACE:
        for flip in (False, True):
            img = cv2.flip(g, 1) if flip else g
            det = cas.detectMultiScale(img, scaleFactor=1.1, minNeighbors=5, minSize=(24, 24))
            for (x, y, w, h) in (det if len(det) else []):
                if flip:
                    x = img.shape[1] - x - w
                x0, y0, x1, y1 = x / s, y / s, (x + w) / s, (y + h) / s
                m[max(0, int(y0 // CELL)):min(ch, int(math.ceil(y1 / CELL))), max(0, int(x0 // CELL)):min(cw, int(math.ceil(x1 / CELL)))] = True
    if m.any():
        m = cv2.dilate(m.astype(np.uint8), np.ones((3, 3), np.uint8)) > 0
    return m


def cell_feats(M, Mprev):
    """Per-cell master features for one frame."""
    Y = M["Y"].astype(np.float32)
    H, W = Y.shape
    cw, ch = (W + CELL - 1) // CELL, (H + CELL - 1) // CELL
    mean = cell_mean(Y)
    emh = cell_mean((Y - gauss(Y, 2.5)) ** 2)
    ys = gauss(Y, 1.0)
    gx = cv2.Sobel(ys, cv2.CV_32F, 1, 0, ksize=3) / 8.0
    gy = cv2.Sobel(ys, cv2.CV_32F, 0, 1, ksize=3) / 8.0
    j11, j22, j12 = cell_mean(gx * gx), cell_mean(gy * gy), cell_mean(gx * gy)
    tr = j11 + j22
    disc = np.sqrt(np.maximum(0.0, (j11 - j22) ** 2 + 4 * j12 * j12))
    coh = disc / np.maximum(tr, 1e-9)
    if Mprev is not None:
        f = flow_back(Y, Mprev["Y"].astype(np.float32))
        cam = np.median(f.reshape(-1, 2), axis=0)
        spd = cell_mean(np.hypot(f[..., 0] - cam[0], f[..., 1] - cam[1]))
    else:
        spd = np.zeros((ch, cw))
    U, V = M["U"].astype(np.float32), M["V"].astype(np.float32)
    cg = (np.abs(np.diff(U, axis=1, append=U[:, -1:])) + np.abs(np.diff(U, axis=0, append=U[-1:, :])) +
          np.abs(np.diff(V, axis=1, append=V[:, -1:])) + np.abs(np.diff(V, axis=0, append=V[-1:, :])))
    cgc = cell_mean(cg, CELL // 2)[:ch, :cw]
    face = faces_cells(Y, cw, ch)
    return dict(mean=mean, emh=emh, coh=coh, gE=tr, spd=spd, cg=cgc, face=face)


def classify(feats):
    emh = np.stack([f["emh"] for f in feats])
    gE = np.stack([f["gE"] for f in feats])
    cg = np.stack([f["cg"] for f in feats])
    p25, p75 = np.percentile(emh, 25), np.percentile(emh, 75)
    g75 = np.percentile(gE, 75)
    c90 = np.percentile(cg, 90)
    out = []
    for f in feats:
        b = np.zeros(f["mean"].shape, np.uint8)
        dark = f["mean"] < DARK_MAX
        flat = f["emh"] < p25
        edge = (f["coh"] > 0.5) & (f["gE"] > g75)
        tex = (f["emh"] > p75) & ~edge
        b |= np.where(dark, BITS["dark"], 0).astype(np.uint8)
        b |= np.where(flat, BITS["flat"], 0).astype(np.uint8)
        b |= np.where(tex, BITS["texture"], 0).astype(np.uint8)
        b |= np.where(edge, BITS["edge"], 0).astype(np.uint8)
        b |= np.where(f["face"], BITS["face"], 0).astype(np.uint8)
        b |= np.where(f["spd"] > 0.5, BITS["moving"], 0).astype(np.uint8)
        b |= np.where(f["cg"] > c90, BITS["chroma_edge"], 0).astype(np.uint8)
        b |= np.where(flat & ~dark & (f["mean"] > MID_GREY), BITS["smooth_bright"], 0).astype(np.uint8)
        out.append(b)
    return np.stack(out), dict(emh_p25=float(p25), emh_p75=float(p75), grad_p75=float(g75), chroma_grad_p90=float(c90))


def psnr(a, b, peak=1023.0):
    mse = float(np.mean((a.astype(np.float64) - b.astype(np.float64)) ** 2))
    return 10 * math.log10(peak * peak / max(mse, 1e-9))


# ---------------------------------------------------------------- main
def prep_stream(sid, nwin, outroot):
    st = STREAMS[sid]
    od = os.path.join(outroot, sid)
    os.makedirs(od, exist_ok=True)
    # pass A: per-frame received PSNR vs master, types, keys, bits
    dm, dr = Dec(st["master"]), Dec(st["encoded"])
    fps = dr.fps
    fr_info = []
    W = H = None
    stop_at = None  # frames needed: window + look-ahead reach + true-peak neighbours (+-2), from the decoder key flags
    while stop_at is None or len(fr_info) < stop_at:
        m, r = dm.next(), dr.next()
        if m is None or r is None:
            break
        if W is None:
            H, W = r["Y"].shape
        fr_info.append(dict(psnr=psnr(r["Y"], m["Y"]), key=r["key"], pict=r["pict"], pts=r["pts"]))
        k = len(fr_info) - 1
        if stop_at is None and r["key"] and k >= int(round(fps)):
            stop_at = k + nwin + AHEAD_REACH + 6
    nfr = len(fr_info)
    for i, fi in enumerate(fr_info):
        fi["bits"] = dr.bits.get(fi["pts"], None)
    dm.close()
    dr.close()
    csv = parse_x265_csv(st["csv"]) if st.get("csv") and os.path.exists(st["csv"]) else None
    if csv is not None:
        for i, fi in enumerate(fr_info):
            if i < len(csv):
                fi.update(type=csv[i]["type"], qp=csv[i]["qp"], bits=csv[i]["bits"], skip=csv[i]["skip"], merge=csv[i]["merge"])
                if (csv[i]["type"] == "I") != fi["key"]:
                    fi["csv_key_mismatch"] = True
    for fi in fr_info:
        fi.setdefault("type", "I" if fi["key"] else fi["pict"])
        fi.setdefault("qp", None)
    keys = [i for i, fi in enumerate(fr_info) if fi["key"] or fi["type"] == "I"]
    start = next((k for k in keys if k >= int(round(fps))), None)
    if start is None or start + nwin > nfr:
        start = max(0, nfr - nwin)
        note = "no keyframe at/after 1 s leaves %d frames; window = last %d frames" % (nwin, nwin)
    else:
        note = "first keyframe at/after 1.0 s"
    end = start + nwin
    # true peaks over the whole decoded range (local max over +-2, or keyframe)
    ps = [fi["psnr"] for fi in fr_info]
    true_peak = []
    for k in range(nfr):
        nb = [ps[j] for j in range(max(0, k - 2), min(nfr, k + 3)) if j != k]
        true_peak.append(bool(fr_info[k]["key"] or fr_info[k]["type"] == "I" or (nb and ps[k] >= max(nb))))
    for k in range(nfr):
        fi = fr_info[k]
        fi["true_peak"] = true_peak[k]
        fi["true_prev"] = next((j for j in range(k - 1, max(-1, k - BACK_REACH - 1), -1) if true_peak[j]), -1) if not true_peak[k] else -1
        fi["true_next"] = next((j for j in range(k + 1, min(nfr, k + AHEAD_REACH + 1)) if true_peak[j]), -1) if not true_peak[k] else -1
    win = fr_info[start:end]
    qps = [fi["qp"] for fi in win if fi["qp"] is not None]
    qmed = float(np.median(qps)) if qps else None
    # starved = worse than typical FOR ITS OWN FRAME TYPE (QP >= that type's window median + 3), or received PSNR in
    # the window's worst decile; the regular B/b valley structure alone is not "starved"
    qmed_t = {}
    for t in set(fi["type"] for fi in win):
        q = [fi["qp"] for fi in win if fi["type"] == t and fi["qp"] is not None]
        if q:
            qmed_t[t] = float(np.median(q))
    p10 = float(np.percentile([fi["psnr"] for fi in win], 10))
    # streaming-generator streams: a frame in a shot the allocator gave <= 0.85 x the rung target is starved too
    shot_kbps = [None] * nfr
    for sh in st.get("shots", []):
        for k in range(sh["start"], min(nfr, sh["start"] + sh["frames"])):
            shot_kbps[k] = sh["kbps"]
    for k, fi in enumerate(fr_info):
        qm = qmed_t.get(fi["type"])
        starved_shot = shot_kbps[k] is not None and shot_kbps[k] <= 0.85 * st.get("target_kbps", 0)
        fi["shot_kbps"] = shot_kbps[k]
        fi["starved"] = bool((qm is not None and fi["qp"] is not None and fi["qp"] >= qm + 3) or fi["psnr"] <= p10
                             or starved_shot)
    # pass B: classes from the master for window frames (cached per master + window)
    ck = os.path.join(CLASS_CACHE, "%s_%s__s%d_n%d_c%d_v%d" % (
        os.path.splitext(os.path.basename(st["master"]))[0], hashlib.sha1(st["master"].lower().encode()).hexdigest()[:8],
        start, nwin, CELL, CLASS_CACHE_VERSION))
    if os.path.exists(ck + ".json") and os.path.exists(ck + ".u8"):
        meta = json.load(open(ck + ".json"))
        assert meta["master"] == st["master"] and meta["start"] == start and meta["nwin"] == nwin
        cls = np.fromfile(ck + ".u8", np.uint8).reshape(nwin, meta["cells_h"], meta["cells_w"])
        thr = meta["thr"]
        print("%s: classes from cache %s" % (sid, ck), flush=True)
    else:
        dm = Dec(st["master"])
        feats, prev, i = [], None, 0
        while i < end:
            m = dm.next()
            if m is None:
                break
            if i >= start:
                feats.append(cell_feats(m, prev))
            prev = m
            i += 1
        dm.close()
        cls, thr = classify(feats)
        os.makedirs(CLASS_CACHE, exist_ok=True)
        cls.tofile(ck + ".u8.tmp")
        os.replace(ck + ".u8.tmp", ck + ".u8")
        with open(ck + ".json", "w") as f:
            json.dump(dict(master=st["master"], start=start, nwin=nwin, cells_h=int(cls.shape[1]), cells_w=int(cls.shape[2]),
                           thr=thr), f)
    cls.tofile(os.path.join(od, "classes.u8"))
    ch, cw = cls.shape[1], cls.shape[2]
    area = {k: float(np.mean((cls & v) > 0)) for k, v in BITS.items()}
    lab = dict(id=sid, set=st["set"], prio=st["prio"], codec=st["codec"], content=st["content"], master=st["master"],
               encoded=st["encoded"], csv=st.get("csv", ""), width=W, height=H, fps=fps, frames_decoded=nfr,
               window_start=start, window_len=nwin, window_rule=note, cell=CELL, cells_w=cw, cells_h=ch,
               class_bits=BITS, class_thresholds=thr, class_area_share=area,
               face_measured=FACE_AVAILABLE, qp_median_window=qmed,
               psnr_p10_window=p10, frames=fr_info[:min(nfr, end + AHEAD_REACH + 2)])
    for fi in lab["frames"]:
        fi.pop("pts", None)
    with open(os.path.join(od, "labels.json"), "w") as f:
        json.dump(lab, f, indent=0)
    with open(os.path.join(od, "frames.csv"), "w") as f:
        f.write("idx,in_window,type,key,qp,bits,psnr,true_peak,true_prev,true_next,starved\n")
        for k, fi in enumerate(lab["frames"]):
            f.write("%d,%d,%s,%d,%s,%s,%.3f,%d,%d,%d,%d\n" % (k, int(start <= k < end), fi["type"], int(fi["key"]),
                    "" if fi["qp"] is None else "%.2f" % fi["qp"], "" if fi.get("bits") is None else fi["bits"],
                    fi["psnr"], int(fi["true_peak"]), fi["true_prev"], fi["true_next"], int(fi["starved"])))
    tp = sum(1 for fi in win if fi["true_peak"])
    print("%s: %dx%d %.3f fps, %d frames, window %d-%d (%s), true peaks in window %d/%d, qp median %s, area %s" % (
        sid, W, H, fps, nfr, start, end - 1, note, tp, nwin, qmed,
        {k: round(v, 3) for k, v in area.items()}), flush=True)


def main():
    args = sys.argv[1:]
    nwin = 120
    outroot = r"D:\testclips\td-step0\streams"
    if "--frames" in args:
        i = args.index("--frames"); nwin = int(args[i + 1]); del args[i:i + 2]
    if "--out" in args:
        i = args.index("--out"); outroot = args[i + 1]; del args[i:i + 2]
    sel = args[0] if args else "prio1"
    if sel == "all":
        ids = list(STREAMS)
    elif sel.startswith("prio"):
        ids = [k for k, v in STREAMS.items() if v["prio"] <= int(sel[4:])]
    else:
        ids = sel.split(",")
    for sid in ids:
        prep_stream(sid, nwin, outroot)


if __name__ == "__main__":
    main()
