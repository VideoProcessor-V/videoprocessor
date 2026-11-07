# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""S-17c banding fixture with GROUND TRUTH: static gradients at known slopes, 10-bit, x265 at real streaming rates.

Frame layout (W x H, 30p): top 55 % = SKY, bottom 45 % = DARK RAMP, each split into three equal panels with different
slopes (codes per px at the 1920 raster; 4K halves the per-px slope so the code range per panel is unchanged):
  (20 px bright separator stripes at the panel borders)
  dark (horizontal ramp, 64+)      slopes 0.02 / 0.05 / 0.10
  sky  (vertical ramp + 0.25 x slope horizontal, 420+)   slopes 0.05 / 0.15 / 0.40
The float master (grain-free, dither-free) is the clean truth; the coded input is: truth + correlated temporally-white grain
(sigma 0 / 0.5 / 1 codes) + triangular +-1 LSB dither, rounded to 10-bit, a slow fade (gain 1 -> 0.92 over frames 36..66),
x265 at 1.5 / 2.5 / 4.5 Mb/s (1080p) and 8 Mb/s (4K), keyint 30 (I at 0, 30, 60, 90: three I-step events).

  python -I tools/eval/td2/ramp_fixture.py --out D:/codex/td2-study --grain 0.5 --rung r25 [--frames 96] [--keep-master] [--variant curved]
The 'curved' variant (case id rc<grain>_<rung>) keeps the layout, panel names, fade and encode, but every panel is a CURVED
gradient (curvature in codes per normalised panel coordinate, so 4K keeps the code range): dark0 quadratic ramp, dark1 radial
vignette, dark2 hump; sky0 quadratic sky, sky1 radial glow, sky2 two-axis quadratic.
Writes <out>/s17c/enc/<id>.mp4, <out>/s17c/data/<id>_coded.yuv and updates <out>/data/data_s17c.json (case carries clean+panels; pass it to run_kit --data).
"""
import argparse
import json
import os
import subprocess
import sys

import numpy as np

import cv2

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import make_corpus as mc  # noqa: E402

FPS = 30.0
KEY = 30
SKY0, DARK0 = 420.0, 70.0
DARK_SLOPES = (0.02, 0.05, 0.10)
SKY_SLOPES = (0.05, 0.15, 0.40)
FADE = (36, 66, 0.92)
RUNGS = {"r15": ("1080p", 1500), "r25": ("1080p", 2500), "r45": ("1080p", 4500), "r8k": ("2160p", 8000)}


def dims(rung):
    return (3840, 2160) if RUNGS[rung][0] == "2160p" else (1920, 1080)


def panels(W, H):
    """name -> (y0, y1, x0, x1), inset 5 % from the panel borders so the masks stay inside each ramp."""
    sky_h = int(H * 0.55)
    out = {}
    pw = W // 3
    for k in range(3):
        ins = int(64 * W / 1920.0) + int(0.03 * pw)     # >= one CTU + metric support clear of stripes and edges
        x0, x1 = k * pw + ins, (k + 1) * pw - ins
        vi = int(64 * H / 1080.0)
        out["sky%d" % k] = (vi, sky_h - vi, x0, x1)
        out["dark%d" % k] = (sky_h + vi, H - 8, x0, x1)
    return out


def curved_field(W, H):
    """curved variant of base_field: same layout, stripes and ranges, curved gradients (see module docstring)."""
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    sky_h = int(H * 0.55)
    pw = W // 3
    pan = np.minimum(xx // pw, 2).astype(np.int32)
    u = (xx - pan * pw) / float(pw)                       # 0..1 across the panel
    vs = yy / float(sky_h)                                # 0..1 down the sky
    vd = (yy - sky_h) / float(H - sky_h)                  # 0..1 down the dark band
    rho_s = np.hypot((u - 0.5) / 0.5, (sky_h - yy) / float(sky_h))      # glow centre at the bottom middle of the sky
    rho_d = np.hypot((u - 0.5) / 0.5, (vd - 0.5) / 0.5)                 # vignette centre of the dark panel
    sky = np.select([pan == 0, pan == 1], [SKY0 + 60.0 * (0.3 * vs + 0.7 * vs ** 2), SKY0 + 40.0 * rho_s ** 2],
                    SKY0 + 45.0 * (vs ** 2 + 0.5 * u ** 2))
    dark = np.select([pan == 0, pan == 1], [DARK0 + 40.0 * u ** 2, DARK0 + 24.0 * (1.0 - 0.5 * rho_d ** 2)],
                     DARK0 + 20.0 * (1.0 - (2.0 * u - 1.0) ** 2))
    f = np.where(yy < sky_h, sky, dark)
    half = 10.0 / (1920.0 / W)
    for b in (pw, 2 * pw):
        f = np.where(np.abs(xx - b) < half, f + 120.0, f)
    return f.astype(np.float32)


def base_field(W, H, variant="ramp"):
    if variant == "curved":
        return curved_field(W, H)
    sc = 1920.0 / W
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    sky_h = int(H * 0.55)
    pw = W // 3
    pan = np.minimum(xx // pw, 2).astype(np.int32)
    ds = np.array(DARK_SLOPES, np.float32)[pan] * sc
    ss = np.array(SKY_SLOPES, np.float32)[pan] * sc
    xl = xx - pan * pw
    sky = SKY0 + ss * yy + 0.25 * ss * xl
    dark = DARK0 + ds * xl
    f = np.where(yy < sky_h, sky, dark)
    # vertical separator stripes (20 px at 1920) between the panels: a real edge, so panels with different slopes are
    # distinct regions (a kink between abutting ramps would otherwise be one 'region' with two slopes)
    half = 10.0 / sc
    for b in (pw, 2 * pw):
        f = np.where(np.abs(xx - b) < half, f + 120.0, f)
    return f.astype(np.float32)


def fade_gain(t):
    if t < FADE[0]:
        return 1.0
    return 1.0 - (1.0 - FADE[2]) * min(1.0, (t - FADE[0]) / (FADE[1] - FADE[0]))


def clean_frame(t, base):
    return 64.0 + (base - 64.0) * fade_gain(t)


def master_frame(t, rng, base, grain):
    H, W = base.shape
    v = clean_frame(t, base)
    n = cv2.GaussianBlur(rng.normal(0, 1, (H, W)).astype(np.float32), (0, 0), 0.7)
    n *= grain / max(float(n.std()), 1e-6)
    dith = rng.random((H, W)).astype(np.float32) - rng.random((H, W)).astype(np.float32)
    return np.clip(np.round(v + n + dith), 0, 1023).astype(np.uint16)


def write_master(path, W, H, n, grain, variant="ramp"):
    base = base_field(W, H, variant)
    rng = np.random.default_rng(42)
    chroma = np.full((H // 2, W // 2), 512, np.uint16).tobytes()
    with open(path, "wb") as f:
        for t in range(n):
            f.write(master_frame(t, rng, base, grain).tobytes()); f.write(chroma); f.write(chroma)


def encode(cid, master, W, H, n, kbps, out):
    ed = os.path.join(out, "s17c", "enc")
    dd = os.path.join(out, "s17c", "data")
    os.makedirs(ed, exist_ok=True); os.makedirs(dd, exist_ok=True)
    mp4 = os.path.join(ed, cid + ".mp4")
    csvp = cid + ".csv"
    if not os.path.isfile(mp4):
        xp = ("keyint=%d:min-keyint=%d:scenecut=0:open-gop=0:bframes=4:b-adapt=2:b-pyramid=1:aq-mode=2:"
              "bitrate=%d:vbv-maxrate=%d:vbv-bufsize=%d:csv=%s:csv-log-level=1:log-level=error:pools=4"
              % (KEY, KEY, kbps, int(kbps * 1.5), int(kbps * 2), csvp))
        mc.run([mc.FFMPEG, "-hide_banner", "-y", "-f", "rawvideo", "-pix_fmt", "yuv420p10le", "-s", "%dx%d" % (W, H),
                "-framerate", "%.6f" % FPS, "-i", master, "-frames:v", str(n), "-c:v", "libx265", "-preset", "medium",
                "-pix_fmt", "yuv420p10le", "-x265-params", xp, "-an", cid + ".mp4"], cwd=ed)
    dec = os.path.join(dd, cid + "_coded.yuv")
    if not (os.path.isfile(dec) and os.path.getsize(dec) == W * H * 3 * n):
        mc.run([mc.FFMPEG, "-hide_banner", "-y", "-i", mp4, "-pix_fmt", "yuv420p10le", "-fps_mode", "passthrough",
                "-f", "rawvideo", dec])
    return mp4, os.path.join(ed, csvp), dec


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="D:/codex/td2-study")
    ap.add_argument("--grain", type=float, required=True)
    ap.add_argument("--rung", required=True, choices=sorted(RUNGS))
    ap.add_argument("--frames", type=int, default=96)
    ap.add_argument("--keep-master", action="store_true")
    ap.add_argument("--variant", default="ramp", choices=("ramp", "curved"))
    a = ap.parse_args(argv)
    W, H = dims(a.rung)
    n = a.frames
    pre = "rg" if a.variant == "ramp" else "rc"
    cid = "%s%02d_%s" % (pre, int(round(a.grain * 10)), a.rung)
    mdir = os.path.join(a.out, "s17c", "src")
    os.makedirs(mdir, exist_ok=True)
    master = os.path.join(mdir, "%s%02d_%dp_master.yuv" % (pre, int(round(a.grain * 10)), H))
    if not (os.path.isfile(master) and os.path.getsize(master) == W * H * 3 * n):
        write_master(master, W, H, n, a.grain, a.variant)
    kbps = RUNGS[a.rung][1]
    mp4, csvp, dec = encode(cid, master, W, H, n, kbps, a.out)
    fpt, ct, refb, qp, bits = mc.truth(mp4, csvp, n)
    print(cid, "types agree", sum(1 for x, y in zip(fpt, ct) if x == y), "/", n, "I at", [i for i, t in enumerate(ct) if t == "I"], flush=True)
    case = dict(id=cid, clip="%s%02d" % (pre, int(round(a.grain * 10))), tier=a.rung,
                content="S-17c ramp fixture (known slopes)" if a.variant == "ramp" else "S-17d curved-gradient fixture", w=W, h=H,
                fps=FPS, frames=n, types=ct, ref_types=refb, ffprobe_types=fpt, qp=qp, bits=bits, kbps=kbps, keyint=KEY,
                master=master.replace("\\", "/"), coded=dec.replace("\\", "/"), master_kind="synth", start_s=None,
                grain_sigma=a.grain, fade=list(FADE),
                clean=dict(kind="ramp", variant=a.variant, dark=list(DARK_SLOPES), sky=list(SKY_SLOPES), fade=list(FADE),
                           panels={k: list(v) for k, v in panels(W, H).items()}))
    p = os.path.join(a.out, "data", "data_s17c.json")      # own file: the shared data.json belongs to the running study
    old = {x["id"]: x for x in json.load(open(p))["cases"]} if os.path.isfile(p) else {}
    old[cid] = case
    json.dump(dict(cases=list(old.values())), open(p + ".tmp", "w"), indent=1)
    os.replace(p + ".tmp", p)
    return 0


if __name__ == "__main__":
    sys.exit(main())
