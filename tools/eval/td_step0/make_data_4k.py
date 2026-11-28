# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TD v2 Step 0 4K data (primary target, owner 11-28): FFV1 4K 10-bit masters + per-tier encodes.

Run: python -I make_data_4k.py [workers]      (default 3 workers, each job single-threaded, BelowNormal)
Root: D:\\testclips\\td-step0-4k (masters\\, enc\\, logs\\, masters.json). Never writes into the repo. Stops below 25 GiB free.

Masters (true 4K where available; AV1 QP15 4K proxies for smoke / dark / sparks), 300 frames (Sol Levante: its 240):
  crowd_run, park_joy (SVT 2160p50 y4m, 8-bit -> 10-bit codes), jockey, yacht (UVG 2160p120 10-bit raw -> every 2nd
  frame = 60p), sol_hdr (Sol Levante HDR10 PQ ProRes 4444 12-bit, 24p), noct_hdr (Nocturne HDR PQ ProRes 422 10-bit
  film grain, 60p), mer_smoke4k / mer_dark4k (Meridian AV1 QP15 3840x2160), spk_sparks4k (Sparks AV1 QP15, crop 3840).
Tiers (all 10-bit, closed 2 s GOP):
  starved  x265_low   = HEVC ABR 8 Mb/s at 24p (x1.8 at 50/60p), VBV maxrate 1.5x buf 2x, per-frame CSV
           svtav1_low = SVT-AV1 VBR 6 Mb/s at 24p (x1.8 at 50/60p) via PyAV libsvtav1
  atv      x265_atv   = HEVC capped CRF 19, maxrate 25 Mb/s at 24p, 40 Mb/s at 50/60p (Apple-TV-like), CSV
"""
import json
import multiprocessing as mp
import os
import shutil
import subprocess
import sys
import time

ROOT = r"D:\testclips\td-step0-4k"
FF = r"D:\tools\ffmpeg\bin\ffmpeg.exe"
N10 = r"D:\testclips\sourceid\native10\netflix_aom_rd"
EV = r"D:\testclips\eval-2026-10-31"
BELOW = 0x00004000
GUARD_GIB = 25.0
NC_ND = "CC BY-NC-ND 4.0 Netflix (INTERNAL ONLY; AV1 QP15 proxy master)"
UVG = "UVG dataset (Ultra Video Group, Tampere Univ.), CC BY-NC 3.0 - internal only"
SVT = "SVT open test sequences (EBU/SVT, research use) - internal only"
NFLX = "CC BY 4.0 Netflix Open Content"

MASTERS = [
    # id, input args, vf, frames, fps, licence, kind, content
    ("crowd_run", ["-i", r"D:\hfr\crowd_run_2160p50.y4m"], "format=yuv420p10le", 300, 50.0, SVT, "true 4K (8-bit source)", "running crowd, heavy motion"),
    ("park_joy", ["-i", r"D:\hfr\park_joy_2160p50.y4m"], "format=yuv420p10le", 300, 50.0, SVT, "true 4K (8-bit source)", "people running past trees and water, pan"),
    ("jockey", ["-f", "rawvideo", "-pix_fmt", "yuv420p10le", "-s", "3840x2160", "-r", "120", "-i", r"D:\hfr\Jockey_3840x2160_120fps_420_10bit_YUV.yuv"],
     "select=not(mod(n\\,2)),setpts=N/(60*TB),format=yuv420p10le", 300, 60.0, UVG, "true 4K 10-bit (120p -> 60p)", "horse race, fast tracking pan"),
    ("yacht", ["-f", "rawvideo", "-pix_fmt", "yuv420p10le", "-s", "3840x2160", "-r", "120", "-i", r"D:\hfr\YachtRide_3840x2160_120fps_420_10bit_YUV.yuv"],
     "select=not(mod(n\\,2)),setpts=N/(60*TB),format=yuv420p10le", 300, 60.0, UVG, "true 4K 10-bit (120p -> 60p)", "yacht, water, sky"),
    ("sol_hdr", ["-i", EV + r"\hdr\sol_levante_hdr10_24p_t150\sol_levante_hdr10_24p_t150.mov"], "format=yuv420p10le", 240, 24.0, NFLX,
     "true 4K HDR10 PQ (ProRes 4444 12-bit)", "anime action, HDR"),
    ("noct_hdr", ["-i", EV + r"\hdr_film_grain\nocturne_filmgrain_hdr_60p_t120\nocturne_filmgrain_hdr_60p_t120.mov"], "format=yuv420p10le", 300, 60.0, NFLX,
     "true 4K HDR10 PQ (ProRes 422 10-bit)", "film grain, music performance, HDR"),
    ("mer_smoke4k", ["-c:v", "libaom-av1", "-i", N10 + r"\meridian\meridian_aom_sdr_1782-2163__3840_2160__qp15__vmaf97.64__psnr42.42__kbps272952.91__fps59.94.mp4"],
     "format=yuv420p10le", 300, 59.94, NC_ND, "proxy 4K (AV1 QP15)", "cigarette smoke, face, dark interior"),
    ("mer_dark4k", ["-c:v", "libaom-av1", "-i", N10 + r"\meridian\meridian_aom_sdr_20988-21412__3840_2160__qp15__vmaf96.78__psnr43.47__kbps95597.52__fps59.94.mp4"],
     "format=yuv420p10le", 300, 59.94, NC_ND, "proxy 4K (AV1 QP15)", "dark scene"),
    ("spk_sparks4k", ["-c:v", "libaom-av1", "-i", N10 + r"\sparks\sparks_aom_sdr_6026-6502__4096_2160__qp15__vmaf100.00__psnr44.08__kbps287824.22__fps59.94.mp4"],
     "crop=3840:2160,format=yuv420p10le", 300, 59.94, NC_ND, "proxy 4K (AV1 QP15)", "grinding sparks, dark"),
]
TIERS = ("x265_low", "svtav1_low", "x265_atv")


def free_gib():
    return shutil.disk_usage("D:\\").free / (1024.0 ** 3)


def gop(fps):
    return int(round(2 * fps))


def k(fps):
    return 1.8 if fps > 40 else 1.0


def run(cmd, log):
    with open(log, "ab") as lf:
        lf.write((" ".join(cmd) + "\n").encode())
        p = subprocess.run(cmd, stdout=lf, stderr=lf, creationflags=BELOW)
    if p.returncode != 0:
        raise RuntimeError("failed: " + " ".join(cmd))


def x265(master, out, csv, fps, kbps=None, crf=None, maxrate=None):
    g = gop(fps)
    csv_esc = csv.replace("\\", "/").replace(":", "\\:")
    xp = (f"keyint={g}:min-keyint={g}:scenecut=0:bframes=4:b-pyramid=1:open-gop=0:pools=1:frame-threads=1:wpp=0"
          f":csv={csv_esc}:csv-log-level=1")
    cmd = [FF, "-hide_banner", "-loglevel", "error", "-i", master, "-c:v", "libx265", "-preset", "medium",
           "-pix_fmt", "yuv420p10le", "-x265-params", xp]
    if crf is not None:
        cmd += ["-crf", str(crf), "-maxrate", f"{maxrate}k", "-bufsize", f"{2 * maxrate}k"]
    else:
        cmd += ["-b:v", f"{kbps}k", "-maxrate", f"{int(kbps * 1.5)}k", "-bufsize", f"{kbps * 2}k"]
    return cmd + ["-an", "-y", out]


def svt(master, out, fps, kbps):
    import av
    from fractions import Fraction
    src = av.open(master)
    s = src.streams.video[0]
    s.thread_type = "NONE"
    dst = av.open(out, "w")
    rate = Fraction(60000, 1001) if abs(fps - 59.94) < 0.01 else Fraction(int(round(fps)), 1)
    o = dst.add_stream("libsvtav1", rate=rate)
    o.width, o.height, o.pix_fmt = s.codec_context.width, s.codec_context.height, "yuv420p10le"
    o.bit_rate = kbps * 1000
    o.options = {"preset": "8", "svtav1-params": "keyint=%d:irefresh-type=2:lp=1:rc=1:tbr=%d" % (gop(fps), kbps)}
    for fr in src.decode(s):
        fr = fr.reformat(format="yuv420p10le")
        fr.pict_type = av.video.frame.PictureType.NONE
        fr.pts = None
        for p in o.encode(fr):
            dst.mux(p)
    for p in o.encode():
        dst.mux(p)
    dst.close()
    src.close()


def job(args):
    kind, m = args
    try:
        import ctypes
        ctypes.windll.kernel32.SetPriorityClass(ctypes.windll.kernel32.GetCurrentProcess(), BELOW)
    except Exception:
        pass
    mid, inargs, vf, nf, fps = m[0], m[1], m[2], m[3], m[4]
    log = os.path.join(ROOT, "logs", f"{mid}__{kind}.log")
    master = os.path.join(ROOT, "masters", mid + ".mkv")
    t0 = time.time()
    if free_gib() < GUARD_GIB:
        return (mid, kind, "SKIP disk guard", 0.0)
    if kind == "master":
        if not os.path.exists(master + ".ok"):
            run([FF, "-hide_banner", "-loglevel", "error", "-threads", "1"] + inargs + ["-frames:v", str(nf), "-vf", vf,
                 "-c:v", "ffv1", "-level", "3", "-threads", "1", "-an", "-y", master], log)
            open(master + ".ok", "w").close()
        return (mid, kind, "ok", time.time() - t0)
    while not os.path.exists(master + ".ok"):
        time.sleep(20)
    ext = "mkv" if kind.startswith("svt") else "mp4"
    eo = os.path.join(ROOT, "enc", f"{mid}__{kind}.{ext}")
    csv = os.path.join(ROOT, "enc", f"{mid}__{kind}.csv")
    if not os.path.exists(eo + ".ok"):
        if kind == "x265_low":
            run(x265(master, eo, csv, fps, kbps=int(round(8000 * k(fps)))), log)
        elif kind == "x265_atv":
            run(x265(master, eo, csv, fps, crf=19, maxrate=(25000 if fps < 40 else 40000)), log)
        else:
            svt(master, eo, fps, int(round(6000 * k(fps))))
        open(eo + ".ok", "w").close()
    return (mid, kind, "ok", time.time() - t0)


def main():
    workers = int(sys.argv[1]) if len(sys.argv) > 1 else 3
    for sub in ("masters", "enc", "logs"):
        os.makedirs(os.path.join(ROOT, sub), exist_ok=True)
    reg = {}
    for m in MASTERS:
        mid, inargs, vf, nf, fps, lic, kind, content = m
        reg[mid] = dict(master=os.path.join(ROOT, "masters", mid + ".mkv"), frames=nf, fps=fps, licence=lic, kind=kind,
                        content=content, gop=gop(fps), source=" ".join(inargs),
                        encodes={t: os.path.join(ROOT, "enc", f"{mid}__{t}." + ("mkv" if t.startswith("svt") else "mp4")) for t in TIERS},
                        tiers={"x265_low": "starved HEVC ABR %d kb/s" % int(round(8000 * k(fps))),
                               "svtav1_low": "starved AV1 VBR %d kb/s" % int(round(6000 * k(fps))),
                               "x265_atv": "Apple-TV-like HEVC CRF19 cap %d kb/s" % (25000 if fps < 40 else 40000)})
    with open(os.path.join(ROOT, "masters", "masters.json"), "w") as f:
        json.dump(reg, f, indent=1)
    jobs = [("master", m) for m in MASTERS] + [(t, m) for m in MASTERS for t in TIERS]
    with mp.Pool(workers) as pool:
        for mid, kind, st, secs in pool.imap_unordered(job, jobs):
            print("%s %s %s %.0f s" % (mid, kind, st, secs), flush=True)


if __name__ == "__main__":
    main()
