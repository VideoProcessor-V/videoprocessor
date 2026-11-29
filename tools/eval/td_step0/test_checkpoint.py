# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Step-0 harness checkpoint / resume acceptance test (brief HC, 11-29).

Run: python -I test_checkpoint.py --exe <td_step0_harness.exe> --root <scratch dir> [--sid S] [--frames 12] [--kill-after 6]
     [--threads 2] [--arms A,B,...] [--seed-run bs1]

1. A: the stream uninterrupted (run_harness.py --wait).
2. B: the same stream started, killed BY PID (the harness process run_harness.py started, never by name) after the
   checkpoint shows --kill-after window frames done AND the next frame has started writing (so truncation is exercised),
   then resumed through run_harness.py (which passes --resume). Every output file of A and B is compared byte for byte;
   run.txt with its wall-clock "secs=" fields blanked (timing is not an output).
3. C: hash mismatch: a short run killed after its first checkpoint, then re-run with a different arm list: the harness
   must log the refusal and start fresh.
Seeds each run folder with cuts.csv / blind_roles.csv / grain_regions.txt of <runs>\\<seed-run>\\<sid> (as the lanes do).
Exit 0 only when every file is byte-identical and the mismatch fallback was logged.
"""
import ctypes
import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SEED_RUNS = r"D:\testclips\td-step0\runs"
STREAMS = r"D:\testclips\td-step0\streams"
DEFAULT_ARMS = "Off+gt,P0_prod+gt,ORP_none+gt,OR_true,LS_true_cv,ORP_all+rsCarry,B2_default_k2+cdiag"
NOT_OUTPUTS = {"harness.cfg", "harness.log", "stdout.txt"}  # cfg differs by its out= path; logs carry timing

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.OpenProcess.restype = ctypes.c_void_p
k32.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
k32.TerminateProcess.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
k32.WaitForSingleObject.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
k32.WaitForSingleObject.restype = ctypes.c_uint32
k32.GetExitCodeProcess.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32)]
k32.CloseHandle.argtypes = [ctypes.c_void_p]


def opt(a, name, default):
    if name in a:
        i = a.index(name); v = a[i + 1]; del a[i:i + 2]; return v
    return default


def seed(root, run, sid, seed_run):
    d = os.path.join(root, run, sid)
    if os.path.exists(d):
        shutil.rmtree(d)
    os.makedirs(d)
    for f in ("cuts.csv", "blind_roles.csv", "blind_roles.src", "grain_regions.txt"):
        s = os.path.join(SEED_RUNS, seed_run, sid, f)
        if os.path.exists(s):
            shutil.copy(s, os.path.join(d, f))
    return d


def launch(args, wait):
    cmd = [sys.executable, "-I", os.path.join(HERE, "run_harness.py")] + args + (["--wait"] if wait else [])
    if wait:
        r = subprocess.run(cmd, capture_output=True, text=True)
        print("  " + r.stdout.strip().replace("\n", "\n  "), flush=True)
        return r
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True)
    line = p.stdout.readline()
    print("  " + line.strip(), flush=True)
    m = re.search(r"started pid (\d+)", line)
    p.wait()
    if not m:
        raise SystemExit("cannot read the harness pid from run_harness.py")
    return int(m.group(1))


def open_pid(pid):
    h = k32.OpenProcess(0x0001 | 0x00100000 | 0x1000, 0, pid)  # TERMINATE | SYNCHRONIZE | QUERY_LIMITED_INFORMATION
    if not h:
        raise SystemExit("cannot open pid %d" % pid)
    return h


def alive(h):
    return k32.WaitForSingleObject(h, 0) == 0x102  # WAIT_TIMEOUT


def kill(h, pid):
    k32.TerminateProcess(h, 9)
    k32.WaitForSingleObject(h, 60000)
    k32.CloseHandle(h)
    print("  killed pid %d" % pid, flush=True)


def read_ck(d):
    try:
        txt = open(os.path.join(d, "checkpoint.txt")).read()
    except OSError:
        return None
    if not txt.rstrip().endswith("end"):
        return None
    t = int(re.search(r"^t=(-?\d+)$", txt, re.M).group(1))
    sizes = {m.group(2): int(m.group(1)) for m in re.finditer(r"^file=(\d+)\t(.*)$", txt, re.M)}
    return t, sizes


def wait_for(h, pred, what, timeout):
    t0 = time.time()
    while time.time() - t0 < timeout:
        v = pred()
        if v:
            return v
        if not alive(h):
            raise SystemExit("harness exited before " + what)
        time.sleep(0.5)
    raise SystemExit("timeout waiting for " + what)


def files(d):
    out = []
    for base, _, fs in os.walk(d):
        for f in fs:
            rel = os.path.relpath(os.path.join(base, f), d)
            if rel not in NOT_OUTPUTS:
                out.append(rel)
    return sorted(out)


def norm_run_txt(b):
    return re.sub(rb" secs=[0-9.]+", b" secs=*", b)


def main():
    a = sys.argv[1:]
    exe = opt(a, "--exe", None)
    root = opt(a, "--root", None)
    sid = opt(a, "--sid", "mer_dark_x265_low")
    frames = int(opt(a, "--frames", "12"))
    kill_after = int(opt(a, "--kill-after", "6"))
    threads = opt(a, "--threads", "2")
    arms = opt(a, "--arms", DEFAULT_ARMS)
    seed_run = opt(a, "--seed-run", "bs1")
    if not exe or not root:
        raise SystemExit(__doc__)
    import json
    lab = json.load(open(os.path.join(STREAMS, sid, "labels.json")))
    ws = lab["window_start"]
    common = ["--frames", str(frames), "--threads", threads, "--exe", exe, "--runs", root]
    t0 = time.time()

    print("A: uninterrupted", flush=True)
    dA = seed(root, "hcA", sid, seed_run)
    launch([sid, "hcA", arms] + common, True)
    if not os.path.exists(os.path.join(dA, "run.txt")):
        raise SystemExit("A did not finish")
    if os.path.exists(os.path.join(dA, "checkpoint.txt")):
        raise SystemExit("A left checkpoint.txt behind")
    print("  A done in %.0f s" % (time.time() - t0), flush=True)

    print("B: killed after window frame %d, then resumed" % kill_after, flush=True)
    dB = seed(root, "hcB", sid, seed_run)
    pid = launch([sid, "hcB", arms] + common, False)
    h = open_pid(pid)
    target = ws + kill_after - 1
    ck = wait_for(h, lambda: (lambda c: c if c and c[0] >= target else None)(read_ck(dB)), "checkpoint t >= %d" % target, 7200)
    # the next frame has started writing: recv.cells.f32 (written at frame start) beyond its checkpoint size
    rv = os.path.join(dB, "recv.cells.f32")
    try:
        wait_for(h, lambda: os.path.getsize(rv) > read_ck(dB)[1]["recv.cells.f32"], "frame %d started" % (ck[0] + 1), 600)
    except SystemExit as e:
        print("  note: %s (killing anyway)" % e, flush=True)
    kill(h, pid)
    ck = read_ck(dB)
    longer = [r for r, s in ck[1].items() if os.path.getsize(os.path.join(dB, r)) > s]
    print("  checkpoint at kill: t=%d (window frame %d); files longer than recorded (truncation exercised): %s"
          % (ck[0], ck[0] - ws + 1, ", ".join(longer) or "none"), flush=True)
    if os.path.exists(os.path.join(dB, "run.txt")):
        raise SystemExit("B finished before the kill: lower --kill-after")
    r = launch([sid, "hcB", arms] + common, True)
    if "(--resume)" not in r.stdout:
        raise SystemExit("run_harness.py did not pass --resume")
    logB = open(os.path.join(dB, "harness.log")).read()
    if "checkpoint: RESUME after frame %d" % ck[0] not in logB:
        raise SystemExit("B's harness.log has no RESUME line")
    for ln in logB.splitlines():
        if ln.startswith("checkpoint:"):
            print("  log: " + ln, flush=True)

    print("compare A vs B (byte for byte):", flush=True)
    fa, fb = files(dA), files(dB)
    ok = True
    for rel in sorted(set(fa) | set(fb)):
        pa, pb = os.path.join(dA, rel), os.path.join(dB, rel)
        if rel not in fa or rel not in fb:
            print("  %-48s MISSING in %s" % (rel, "A" if rel not in fa else "B")); ok = False; continue
        ba, bb = open(pa, "rb").read(), open(pb, "rb").read()
        note = ""
        if rel == "run.txt":
            ba, bb = norm_run_txt(ba), norm_run_txt(bb); note = " (secs= blanked)"
        same = ba == bb
        ok = ok and same
        print("  %-48s %10d bytes  %s%s" % (rel, len(ba), "IDENTICAL" if same else "DIFFERENT", note), flush=True)

    print("C: hash mismatch -> fresh start", flush=True)
    dC = seed(root, "hcC", sid, seed_run)
    armsC = "Off,OR_true"
    pid = launch([sid, "hcC", armsC] + common, False)
    h = open_pid(pid)
    wait_for(h, lambda: read_ck(dC), "C's first checkpoint", 3600)
    kill(h, pid)
    pid = launch([sid, "hcC", "OR_true"] + common, False)  # another arm list: harness.cfg differs -> hash differs
    h = open_pid(pid)
    lc = os.path.join(dC, "harness.log")
    def decided():
        s = open(lc).read()
        return "RESUME after" in s or ("--resume refused" in s and "checkpoint: fresh run" in s.split("--resume refused")[-1])
    wait_for(h, decided, "C's resume decision", 600)
    kill(h, pid)
    logC = open(lc).read()
    refused = re.search(r"checkpoint: --resume refused \(hash mismatch[^\n]*", logC)
    print("  log: " + (refused.group(0) if refused else "NO refusal line"), flush=True)
    ok = ok and refused is not None

    print("RESULT: %s (%.0f s)" % ("PASS" if ok else "FAIL", time.time() - t0), flush=True)
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
