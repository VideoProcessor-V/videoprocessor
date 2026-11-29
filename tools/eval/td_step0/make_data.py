# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TD v2 Step 0 data: starved-moment proxy masters + Netflix-like starved encodes (held-out set).

Run: python -I make_data.py [root]     (default root D:\\testclips\\td-step0)

- Masters: 1080p 10-bit 4:2:0 FFV1 proxies from the Netflix AV1 QP15 4K segments (same recipe as td-oracle2
  make_data2.py: crop 4096-wide sources to 3840x2160, lanczos to 1920x1080), chosen for starved moments:
  smoke (Meridian 1782-2163), storm/waves (Meridian 22412-22738), sparks (Sparks 6026-6502), dance crowd (El Fuente Tango).
- Encodes (single-threaded, BelowNormal, closed 2 s GOP like td-oracle2):
  x265_low  = 10-bit HEVC ABR (1.4 Mb/s at 24p, x1.8 at 60p; VBV maxrate 1.5x, buf 2x) + per-frame CSV (Bits/QP/Type)
  svtav1_low = 10-bit SVT-AV1 single-pass VBR at the same target (PyAV libsvtav1; ffmpeg essentials has no libsvtav1)
  x265_high = 10-bit HEVC capped CRF 19, maxrate 8 Mb/s at 24p (x1.8 at 60p): an Apple-TV-like good stream whose
              starved moments are its high-QP frames.
- Never writes into the repo. Disk guard: stops below 25 GiB free on the root drive.
Licences are recorded per master (CC BY-NC-ND material is INTERNAL ONLY).
"""
import ctypes
import json
import os
import shutil
import subprocess
import sys
import time

ROOT = sys.argv[1] if len(sys.argv) > 1 else r"D:\testclips\td-step0"
FF = r"D:\tools\ffmpeg\bin\ffmpeg.exe"
N10 = r"D:\testclips\sourceid\native10\netflix_aom_rd"
OR2 = r"D:\testclips\td-oracle2"
BELOW = 0x00004000
GUARD_GIB = 25.0

NC_ND = "CC BY-NC-ND 4.0 Netflix (INTERNAL ONLY; AV1 QP15 proxy master)"
NEW_MASTERS = [
    # id, source, vf, frames, fps, licence, why
    ("mer_smoke", N10 + r"\meridian\meridian_aom_sdr_1782-2163__3840_2160__qp15__vmaf97.64__psnr42.42__kbps272952.91__fps59.94.mp4",
     "scale=1920:1080:flags=lanczos", 300, 59.94, NC_ND, "cigarette smoke, venetian-blind light, face, dark interior"),
    ("mer_storm", N10 + r"\meridian\meridian_aom_sdr_22412-22738__3840_2160__qp15__vmaf98.65__psnr43.04__kbps311983.25__fps59.94.mp4",
     "scale=1920:1080:flags=lanczos", 300, 59.94, NC_ND, "dark storm sky, lightning, breaking waves and spray"),
    ("spk_sparks", N10 + r"\sparks\sparks_aom_sdr_6026-6502__4096_2160__qp15__vmaf100.00__psnr44.08__kbps287824.22__fps59.94.mp4",
     "crop=3840:2160,scale=1920:1080:flags=lanczos", 300, 59.94, NC_ND, "grinding sparks (confetti-like) on a dark floor"),
    ("elf_tango", N10 + r"\elfuente\Tango_4096x2160_60fps__4096_2160__qp15__vmaf99.91__psnr42.23__kbps178500.17__fps60.mp4",
     "crop=3840:2160,scale=1920:1080:flags=lanczos", 300, 60.0, "CC BY 4.0 Netflix Open Content (AV1 QP15 proxy master)",
     "dancing crowd, faces, heavy motion"),
]
# Existing td-oracle2 masters that get a new Netflix-like AV1 encode (held-out: sol40, noct300, elf_food; tuning: mer_dark).
EXISTING_FOR_AV1 = ["mer_dark", "noct300", "elf_food", "sol40"]
EXISTING_FOR_HIGH = ["mer_dark"]


def free_gib(path):
    return shutil.disk_usage(os.path.splitdrive(os.path.abspath(path))[0] + "\\").free / (1024.0 ** 3)


def run(cmd, log):
    with open(log, "ab") as lf:
        lf.write((" ".join(cmd) + "\n").encode())
        p = subprocess.run(cmd, stdout=lf, stderr=lf, creationflags=BELOW)
    if p.returncode != 0:
        raise SystemExit("failed: " + " ".join(cmd))


def rate_kbps(fps, base):
    return int(round(base * (1.8 if fps > 40 else 1.0)))


def gop(fps):
    return int(round(2 * fps))


def x265_cmd(master, out, csv, fps, kbps=None, crf=None, maxrate=None):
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


def encode_svt(master, out, fps, kbps):
    """SVT-AV1 10-bit single-pass VBR via PyAV, lp=1, closed GOP (irefresh-type=2), keyint = 2 s."""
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
        fr.pict_type = av.video.frame.PictureType.NONE   # FFV1 frames are all intra: never force keyframes
        fr.pts = None
        for p in o.encode(fr):
            dst.mux(p)
    for p in o.encode():
        dst.mux(p)
    dst.close()
    src.close()


def main():
    try:
        ctypes.windll.kernel32.SetPriorityClass(ctypes.windll.kernel32.GetCurrentProcess(), BELOW)
    except Exception:
        pass
    for sub in ("masters", "enc", "logs"):
        os.makedirs(os.path.join(ROOT, sub), exist_ok=True)
    log = os.path.join(ROOT, "logs", "make_data.log")
    reg_p = os.path.join(ROOT, "masters", "masters.json")
    reg = json.load(open(reg_p)) if os.path.exists(reg_p) else {}

    def save():
        with open(reg_p, "w") as f:
            json.dump(reg, f, indent=1)

    def guard():
        if free_gib(ROOT) < GUARD_GIB:
            open(log, "a").write("STOP: free space below %.0f GiB\n" % GUARD_GIB)
            raise SystemExit("disk guard")

    jobs = []
    for mid, src, vf, nf, fps, lic, why in NEW_MASTERS:
        out = os.path.join(ROOT, "masters", mid + ".mkv")
        jobs.append(("master", mid, dict(src=src, vf=vf, nf=nf, fps=fps, lic=lic, why=why, out=out)))
        for enc in ("x265_low", "svtav1_low", "x265_high"):
            jobs.append((enc, mid, dict(master=out, fps=fps)))
    or2 = json.load(open(os.path.join(OR2, "masters", "masters.json")))
    for mid in EXISTING_FOR_AV1:
        jobs.append(("svtav1_low", mid, dict(master=or2[mid]["master"], fps=float(or2[mid]["fps"]), existing=True)))
    for mid in EXISTING_FOR_HIGH:
        jobs.append(("x265_high", mid, dict(master=or2[mid]["master"], fps=float(or2[mid]["fps"]), existing=True)))

    for kind, mid, a in jobs:
        guard()
        t0 = time.time()
        ent = reg.setdefault(mid, {"encodes": {}})
        if kind == "master":
            if not os.path.exists(a["out"] + ".ok"):
                run([FF, "-hide_banner", "-loglevel", "error", "-threads", "1", "-c:v", "libaom-av1", "-i", a["src"],
                     "-frames:v", str(a["nf"]), "-vf", a["vf"] + ",format=yuv420p10le", "-c:v", "ffv1", "-level", "3",
                     "-threads", "1", "-an", "-y", a["out"]], log)
                open(a["out"] + ".ok", "w").close()
            ent.update(master=a["out"], source=a["src"], frames=a["nf"], fps=a["fps"], licence=a["lic"],
                       kind="proxy (AV1 QP15, 4K->1080p)", content=a["why"], gop=gop(a["fps"]))
        else:
            fps = a["fps"]
            ext = "mkv" if kind.startswith("svt") else "mp4"
            eo = os.path.join(ROOT, "enc", f"{mid}__{kind}.{ext}")
            csv = os.path.join(ROOT, "enc", f"{mid}__{kind}.csv") if kind.startswith("x265") else ""
            if a.get("existing"):
                ent.setdefault("master", a["master"])
                ent.setdefault("fps", fps)
                ent.setdefault("existing_master", True)
            if not os.path.exists(eo + ".ok"):
                if kind == "x265_low":
                    run(x265_cmd(a["master"], eo, csv, fps, kbps=rate_kbps(fps, 1400)), log)
                elif kind == "x265_high":
                    run(x265_cmd(a["master"], eo, csv, fps, crf=19, maxrate=rate_kbps(fps, 8000)), log)
                else:
                    encode_svt(a["master"], eo, fps, rate_kbps(fps, 1400))
                open(eo + ".ok", "w").close()
            ent["encodes"][kind] = {"file": eo, "csv": csv,
                                    "target": ("crf19 cap %dk" % rate_kbps(fps, 8000)) if kind == "x265_high"
                                    else "%dk" % rate_kbps(fps, 1400)}
        ent.setdefault("secs", {})[kind] = round(time.time() - t0, 1)
        save()
        print(mid, kind, "done", round(time.time() - t0, 1), "s", flush=True)


if __name__ == "__main__":
    main()
