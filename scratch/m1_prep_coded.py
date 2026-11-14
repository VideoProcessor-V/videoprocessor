# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""M1 coded-input prep (refs/123 v2 M1; scratch tool, no product code).

Builds 1080p coded sources (x264 8-bit first, x265 10-bit) from the U5 masters (fill-crop to 3840x2160,
lanczos to 1920x1080), a clean (near-lossless) variant per master, and a manifest. Only the coded
mp4s are stored; pictures (>= 24 per master, stride 6) and 24-frame pans are extracted ON DEMAND
(extract_cmd) and the 4K truth is recomputed from the master with the same filter chain.
Truth chroma: the masters are 4:2:0, so the 4K master's own chroma (1920x1080) is the only truth
there is; it is NOT true 4:4:4 (stated limitation, see m1_metrics.chroma_*).
Usage: python -I m1_prep_coded.py plan|run [--work DIR] [--threads 4]
"""
import argparse, json, os, subprocess, sys, time

ESC = chr(92) + ","   # ffmpeg filter-argument comma escape
SEG = r"D:\codex\upscale-study\seg"
MASTERS = ("boat", "chimera", "foodmarket")
START, COUNT = 0, 48               # the whole s0 segment (48 frames at 60 fps; the masters hold no more)
PIC_STRIDE, PIC_COUNT, PAN_FRAMES, PAN_START, FPS = 2, 24, 24, 12, 60
# (codec, pix_fmt, kbps or None for crf-clean, label)
LADDER = [("x264", "yuv420p", 8000, "x264_8b_8000"), ("x264", "yuv420p", 4500, "x264_8b_4500"),
          ("x265", "yuv420p10le", 6000, "x265_10b_6000"), ("x265", "yuv420p10le", 3000, "x265_10b_3000"),
          ("x265", "yuv420p10le", None, "clean_10b")]
FIT = "scale=3840:2160:force_original_aspect_ratio=increase:flags=lanczos,crop=3840:2160"

def picture_frames():
    return [START + PIC_STRIDE * i for i in range(PIC_COUNT)]

def pan_frames():  # frames PAN_START.. of the segment
    return list(range(PAN_START, PAN_START + PAN_FRAMES))

def encode_cmd(ffmpeg, master, codec, pix, kbps, out, threads):
    vf = f"select=between(n{ESC}{START}{ESC}{START + COUNT - 1}),setpts=N/FRAME_RATE/TB,{FIT},scale=1920:1080:flags=lanczos,format={pix}"
    c = [ffmpeg, "-y", "-v", "error", "-threads", str(threads), "-i", master, "-vf", vf, "-an"]
    if codec == "x264":
        c += ["-c:v", "libx264", "-preset", "medium", "-b:v", f"{kbps}k", "-maxrate", f"{int(kbps*1.5)}k",
              "-bufsize", f"{kbps*2}k", "-g", "48", "-bf", "3"]
    else:
        px = "log-level=error:keyint=48:bframes=3" + ("" if kbps else ":crf=8")
        c += ["-c:v", "libx265", "-preset", "medium", "-x265-params", px]
        if kbps: c += ["-b:v", f"{kbps}k"]
    return c + [out]

def extract_cmd(ffmpeg, path, frames, out_raw, pix="yuv420p10le"):
    """Decoded 1080p pictures (consecutive list -> pan, else stills) as raw planar, on demand."""
    sel = "+".join(f"eq(n{ESC}{f - START})" for f in frames)
    return [ffmpeg, "-y", "-v", "error", "-i", path, "-vf", f"select={sel}", "-fps_mode", "passthrough",
            "-f", "rawvideo", "-pix_fmt", pix, out_raw]

def truth_cmd(ffmpeg, master, frames, out_raw, pix="yuv420p10le"):
    """4K truth for the same frames, straight from the master (4:2:0 chroma = the only chroma truth)."""
    sel = "+".join(f"eq(n{ESC}{f})" for f in frames)
    return [ffmpeg, "-y", "-v", "error", "-i", master, "-vf", f"select={sel},{FIT},format={pix}",
            "-fps_mode", "passthrough", "-f", "rawvideo", out_raw]

def jobs(work, ffmpeg, threads):
    out = []
    for m in MASTERS:
        for codec, pix, kbps, label in LADDER:
            p = os.path.join(work, "coded", f"{m}_{label}.mp4")
            out.append(dict(master=m, label=label, codec=codec, pix=pix, kbps=kbps, path=p,
                            cmd=encode_cmd(ffmpeg, os.path.join(SEG, f"{m}_s0.mkv"), codec, pix, kbps, p, threads)))
    return out

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("mode", choices=("plan", "run"))
    ap.add_argument("--work", default=r"D:\codex\scaling-sweep-m1")
    ap.add_argument("--ffmpeg", default="ffmpeg")
    ap.add_argument("--threads", type=int, default=4)
    a = ap.parse_args()
    os.makedirs(os.path.join(a.work, "coded"), exist_ok=True)
    js = jobs(a.work, a.ffmpeg, a.threads)
    man = dict(segment=dict(start=START, count=COUNT), pictures=picture_frames(), pan=pan_frames(),
               chroma_truth="master 4:2:0 chroma (1920x1080); not true 4:4:4",
               coded=[{k: j[k] for k in ("master", "label", "codec", "pix", "kbps", "path")} for j in js])
    if a.mode == "plan":
        print(json.dumps(man, indent=1)); return 0
    fails = 0
    for j in js:
        t = time.time()
        if os.path.exists(j["path"]) and os.path.getsize(j["path"]) > 0:
            print("skip", j["path"], flush=True); continue
        r = subprocess.run(j["cmd"], capture_output=True, text=True)
        ok = r.returncode == 0 and os.path.exists(j["path"])
        fails += not ok
        j_size = os.path.getsize(j["path"]) if ok else 0
        print(f"{'OK' if ok else 'FAIL'} {j['master']} {j['label']} rc={r.returncode} bytes={j_size} s={time.time()-t:.0f} {r.stderr[:200].strip()}", flush=True)
        for x in man["coded"]:
            if x["path"] == j["path"]: x["bytes"] = j_size; x["actual_kbps"] = round(j_size * 8 / (COUNT / float(FPS)) / 1000) if j_size else 0
    json.dump(man, open(os.path.join(a.work, "manifest.json"), "w"), indent=1)
    print("DONE fails=%d" % fails, flush=True)
    return 1 if fails else 0

if __name__ == "__main__":
    sys.exit(main())
