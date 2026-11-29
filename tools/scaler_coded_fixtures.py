#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Coded-footage fixtures for the hybrid upscaler tests (audit 2026-11-28 H6; refs/123 N3 M1 / N7.7).

For each 4K master (real clips, never committed), each source raster of the spec's real ratios and each codec
(x264 8-bit, x265 10-bit at streaming-like CRF), this writes ONE decoded luma frame (raw Y codes as gray16le) plus the matching
truth frame (the master's own 3840x2160 crop, gray16le) into the output folder, with a manifest
scaler-coded.json read by HybridUpscalerCodedFootage (VP_TEST_SCALER_CODED_DIR=<folder>).

Two 64x64 patches are written into the SOURCE before encoding: below black (10-bit code 32 / 8-bit code 8) at the
top-left corner and above white (10-bit 1000 / 8-bit 250) at the top-right, so BTB / WTW survival is checked on
coded pictures. Pixels stay outside the repository (the output folder is the caller's). A scaler-coded.txt copy of
the manifest (one whitespace-separated line per fixture) is what the C++ test reads.

Masters in use (C2, opus review 2026-11-29 M-3: two grainy masters, not one): sintel (clean CG), merdark (dark, clean),
boat (grainy) and dinner (D:/testclips/round3/masters/r3_dinner.mkv, Netflix Chimera DinnerScene 4096x2160 10-bit: the
heaviest flat-area grain of the true-4K candidates, about 8.9 10-bit codes vs boat 4.7, measured by
D:/codex/reviews-scratch/w6-fix/c2/grain_rank.py; dark low-key flats exercise the dark-flat grain band).

Usage: python -I tools/scaler_coded_fixtures.py --out <folder> --master <name>=<4K master> [--master ...]
       [--frame 4] [--ffmpeg ffmpeg]
"""
import argparse
import json
import os
import subprocess
import sys

# (tag, source raster, output raster): the spec's real ratios (refs/123 M2a; audit H6). 576 is the 4:3 / PAR case
# (720x576 coded, anamorphic 16:9 display): its output is the 4K raster's height with non-square source pixels.
CASES = [
    ("1080to2160", 1920, 1080, 3840, 2160),
    ("1080to1600", 1920, 1080, 2844, 1600),
    ("1080to1440", 1920, 1080, 2560, 1440),   # the FL35 16:9 fit (x1.333) the H5 bench used (opus review 2026-11-29 M-3)
    ("720to2160", 1280, 720, 3840, 2160),
    ("576to2160par", 720, 576, 3840, 2160),
    ("1440to2160", 2560, 1440, 3840, 2160),
]
CODECS = {
    "x264_8bit": (8, ["-c:v", "libx264", "-pix_fmt", "yuv420p", "-crf", "22", "-preset", "medium"]),
    "x265_10bit": (10, ["-c:v", "libx265", "-pix_fmt", "yuv420p10le", "-crf", "24", "-preset", "medium",
                        "-x265-params", "log-level=error"]),
}


def run(cmd):
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)


def luma_codes(ff, src, vf, bits, out):
    """The Y plane's RAW codes (no limited -> full range expansion, so below-black / above-white codes survive), written as
    gray16le with code x 65535 / (2^bits - 1): the test's [0, 1] value is the code over the code range."""
    fmt = "gray" if bits == 8 else "gray10le"
    raw = subprocess.run([ff, "-v", "error", "-i", src, "-vf", vf + ",extractplanes=y", "-vframes", "1", "-f", "rawvideo",
                          "-pix_fmt", fmt, "-"], check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout
    if bits == 8:
        codes = list(raw)
    else:
        codes = [raw[i] | (raw[i + 1] << 8) for i in range(0, len(raw), 2)]
    top = (1 << bits) - 1
    data = bytearray()
    for c in codes:
        v = (c * 65535 + top // 2) // top
        data += bytes((v & 255, v >> 8))
    with open(out, "wb") as f:
        f.write(data)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--master", action="append", default=[], help="name=path of a 4K master (repeatable)")
    ap.add_argument("--frame", type=int, default=4)
    ap.add_argument("--ffmpeg", default="ffmpeg")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    ff = a.ffmpeg
    entries = []
    # The 4K fill-crop of the M1 harness (r2/u5 6b1f19b81 scratch/m1_prep_coded.py FIT; reused, rule 24): aspect kept.
    crop = "scale=3840:2160:force_original_aspect_ratio=increase:flags=lanczos,crop=3840:2160"
    masters = [m.split("=", 1) for m in a.master if "=" in m]
    for name, master in masters:
        if not os.path.exists(master):
            print("missing master", master, file=sys.stderr)
            continue
        truth = os.path.join(a.out, f"{name}_truth_3840x2160.gray16")
        if not os.path.exists(truth):
            luma_codes(ff, master, f"{crop},format=yuv420p10le,select=eq(n\\,{a.frame})", 10, truth)
        for tag, sw, sh, ow, oh in CASES:
            for codec, (bits, enc) in CODECS.items():
                btb, wtw = (8, 250) if bits == 8 else (32, 1000)
                patch = (f"geq=lum='if(lt(X\\,64)*lt(Y\\,64)\\,{btb}\\,if(gt(X\\,W-65)*lt(Y\\,64)\\,{wtw}\\,lum(X\\,Y)))'"
                         f":cb='cb(X\\,Y)':cr='cr(X\\,Y)'")
                mkv = os.path.join(a.out, f"{name}_{tag}_{codec}.mkv")
                raw = os.path.join(a.out, f"{name}_{tag}_{codec}.gray16")
                if not os.path.exists(raw):
                    pix = "yuv420p" if bits == 8 else "yuv420p10le"
                    run([ff, "-y", "-v", "error", "-i", master, "-frames:v", str(a.frame + 6), "-vf",
                         f"{crop},scale={sw}:{sh}:flags=lanczos,format={pix},{patch}"] + enc + [mkv])
                    luma_codes(ff, mkv, f"select=eq(n\\,{a.frame})", bits, raw)
                entries.append({"name": name, "case": tag, "codec": codec, "bits": bits, "file": os.path.basename(raw),
                                "w": sw, "h": sh, "outW": ow, "outH": oh, "btb": btb, "wtw": wtw,
                                "truth": os.path.basename(truth) if (ow, oh) == (3840, 2160) else ""})
                print(name, tag, codec, "ok")
    with open(os.path.join(a.out, "scaler-coded.json"), "w", encoding="utf-8") as f:
        json.dump({"frame": a.frame, "entries": entries}, f, indent=1)
    # The same list as whitespace-separated lines for the C++ test (no JSON parser in the test DLL).
    with open(os.path.join(a.out, "scaler-coded.txt"), "w", encoding="utf-8", newline="\n") as f:
        for e in entries:
            f.write(" ".join(str(e[k]) if e[k] != "" else "-" for k in
                             ("name", "case", "codec", "bits", "file", "w", "h", "outW", "outH", "btb", "wtw", "truth")) + "\n")
    print(len(entries), "fixtures in", a.out)
    return 0 if entries else 1


if __name__ == "__main__":
    sys.exit(main())
