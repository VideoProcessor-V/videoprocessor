# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Launch the Step-0 harness for one stream (BelowNormal, single thread).

Run: python -I run_harness.py <stream_id> <run_id> <arms|@set> [--frames N] [--exe path] [--wait] [--role-source S]
                               [--runs dir] [--no-resume]
(S = aligned (default) | forensic_v2 | forensic_v2_nolock: the pass-1 role detector; harness bin23+)
Reads D:\\testclips\\td-step0\\streams\\<sid>\\labels.json (prep.py), writes <runs>\\<run_id>\\<sid>\\harness.cfg and starts
td_step0_harness.exe on it. Arm sets: @first (first results table), @tuning (adds the Pass-5 DPB / real-time arms).
Resume (brief HC, harness with checkpoint support): when <out>\\checkpoint.txt exists and run.txt does not, the harness gets
--resume and skips the frames already written (it starts fresh, logged, if harness.cfg, the arm list, the exe or the cached
inputs changed); --no-resume forces a fresh start. --runs overrides the runs root (tests).
"""
import json
import os
import subprocess
import sys

STREAMS = r"D:\testclips\td-step0\streams"
RUNS = r"D:\testclips\td-step0\runs"
EXE = r"D:\codex\reviews-scratch\r2-td\bin11\td_step0_harness.exe"
SETS = {
    "first": "Off,B1_default_k1,B2_default_k2+chroma+cdiag,B9_1x1_k2,B2_default_k2+true,OR_same,OR_true,OR_true_ungated,OR_true_nosplit,LS_true_cv",
    "tuning": "Off,B1_default_k1,B2_default_k2+chroma+cdiag,B9_1x1_k2,B17_dpb_k2,B18_rt_lm_k2,B2_default_k2+true,OR_same,OR_true,OR_true_ungated,OR_true_nosplit,LS_true_cv",
    "smoke": "Off,B2_default_k2,B2_default_k2+cdiag,OR_same,OR_true,OR_true_ungated,OR_true_nosplit,LS_true_cv",
}


def main():
    a = sys.argv[1:]
    exe, frames, wait, gpu = EXE, None, False, "nvidia"
    if "--gpu" in a:
        i = a.index("--gpu"); gpu = a[i + 1]; del a[i:i + 2]
    if "--exe" in a:
        i = a.index("--exe"); exe = a[i + 1]; del a[i:i + 2]
    if "--frames" in a:
        i = a.index("--frames"); frames = int(a[i + 1]); del a[i:i + 2]
    threads = 1
    if "--threads" in a:
        i = a.index("--threads"); threads = int(a[i + 1]); del a[i:i + 2]
    warm = 8
    if "--warmup" in a:
        i = a.index("--warmup"); warm = int(a[i + 1]); del a[i:i + 2]
    if "--wait" in a:
        a.remove("--wait"); wait = True
    role_source = None
    runs = RUNS
    if "--runs" in a:
        i = a.index("--runs"); runs = a[i + 1]; del a[i:i + 2]
    resume = True
    if "--no-resume" in a:
        a.remove("--no-resume"); resume = False
    if "--role-source" in a:
        i = a.index("--role-source"); role_source = a[i + 1]; del a[i:i + 2]
    sid, run_id, arms = a[0], a[1], a[2]
    if arms.startswith("@"):
        arms = SETS[arms[1:]]
    lab = json.load(open(os.path.join(STREAMS, sid, "labels.json")))
    out = os.path.join(runs, run_id, sid)
    os.makedirs(out, exist_ok=True)
    win = frames or lab["window_len"]
    start = lab["window_start"]
    av1 = lab["encoded"].lower().endswith(".mkv") and "svtav1" in os.path.basename(lab["encoded"]).lower()
    cfg = {
        "master": lab["master"], "encoded": lab["encoded"], "codec_av1": int(av1), "master_av1": 0,
        "width": lab["width"], "height": lab["height"], "fps": "%.6f" % lab["fps"],
        "decode_from": max(0, start - 24), "engine_from": max(0, start - warm),
        "window_start": start, "window_len": win,
        "frames_csv": os.path.join(STREAMS, sid, "frames.csv"), "arms": arms,
        "out": out, "gpu": gpu, "threads": threads,
    }
    if role_source:
        cfg["role_source"] = role_source
    with open(os.path.join(out, "harness.cfg"), "w") as f:
        for k, v in cfg.items():
            f.write("%s=%s\n" % (k, v))
    cmd = [exe, os.path.join(out, "harness.cfg")]
    if resume and os.path.exists(os.path.join(out, "checkpoint.txt")) and not os.path.exists(os.path.join(out, "run.txt")):
        cmd.append("--resume")
    log = open(os.path.join(out, "stdout.txt"), "a")
    p = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, creationflags=0x00004000)
    print("started pid %d%s -> %s" % (p.pid, " (--resume)" if "--resume" in cmd else "", out), flush=True)
    if wait:
        p.wait()
        print("exit", p.returncode)


if __name__ == "__main__":
    main()
