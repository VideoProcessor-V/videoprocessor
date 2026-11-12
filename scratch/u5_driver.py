# U5-MEASURE scratch driver (not product code). Wraps tools/scaling_sweep/sweep.py without editing it:
# corpus = D:\codex\upscale-study\seg\*_s0.mkv (4096x2160 -> fill-cropped to 3840x2160), 1080p -> 2160p arms.
# Usage: python u5_driver.py <plan|prepare|render|score|report> --work D:\codex\scaling-sweep-u5 [--sweeps 2|4] ...
#   env U5_ARM6=<arm id> selects the arm-6 motion pair on the sequence geometries (sweep 4).
import os, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "tools", "scaling_sweep"))
import sweep as sw

SEG = r"D:\codex\upscale-study\seg"
sw.MASTERS[:] = [(m, os.path.join(SEG, f"{m}_s0.mkv")) for m in ("boat", "chimera", "foodmarket")]
sw.S["shader_sections"] += ("[shader.standard.artcnn]\nshader_type: custom\nlabel: ArtCNN upscaler\nstage: pre_resize\norder: 16\n"
                            "glsl_file: ArtCNN_C4F16.glsl\n")
_hooks = sw.hooks_for
def hooks_for(shaders):
    h = set(_hooks(shaders))
    if any(s.endswith("artcnn") for s in shaders):
        h.add("ArtCNN_C4F16.glsl")
    return sorted(h)
sw.hooks_for = hooks_for

def wait_quiet(a):
    """Quality renders are not timing: wait only while another lane holds GPU-QUIET (never kills anything)."""
    import time
    while not a.dry_run and os.path.exists(r"D:\codex\GPU-QUIET"):
        print("waiting: GPU-QUIET held by another lane", flush=True)
        time.sleep(60)
sw.wait_quiet = wait_quiet

SRC, OUT = (1920, 1080), (3840, 2160)

def geometries(a):
    n = [m[0] for m in sw.MASTERS]
    g = []
    def add(gid, sweep, kind, masters):
        g.append(dict(id=gid, sweep=sweep, form="up", kind=kind, src=SRC, out=OUT, window=OUT, fill=True,
                      pics=sw.make_pics(a, gid, masters, kind)))
    add("s2_up_1920x1080_3840x2160", 2, "still", n)
    for m in n:
        add(f"s4_up_{m}", 4, "seq", [m])
    return [x for x in g if x["sweep"] in a.sweeps]
sw.geometries = geometries

def arm(adaptive, upscaler, shaders, w="1.0", sr="on"):
    u, sh = sw.up_stage(w, sr=sr, adaptive=adaptive, upscaler=upscaler, shaders=False)
    return u, shaders

ARMS = {
    "ctrl_ewa": arm("off", "ewa_lanczossharp", []),
    "aa_ewa": arm("off", "ewa_lanczossharp", []),                       # A/A repeat of arm 1
    "cnn_artcnn": arm("on", None, ["standard.artcnn"]),                 # arm 2
    "cnn_fsrcnnx": sw.up_stage("1.0"),                                  # arm 3 (settings json: fsrcnnx + ssim_superres)
    "c_l4s": arm("off", "ewa_lanczos4sharpest", []),                    # arm 4
    "c_ewalanczos": arm("off", "ewa_lanczos", []),
    "c_lanczos": arm("off", "lanczos", []),
    "c_catmull": arm("off", "catmull_rom", []),
    "h5a": arm("on", "ewa_lanczos4sharpest", [], sr="off"),             # arm 5
    "h5b": arm("on", "lanczos", [], sr="off"),
    "h5c": arm("on", "ewa_lanczos4sharpest", ["standard.ssim_superres"], sr="off"),
}
SKIP = set(filter(None, os.environ.get("U5_SKIP", "").split(",")))

def geom_variants(a, g):
    if g["sweep"] == 2:
        return [sw._V(k, 2, [v], "ctrl_ewa") for k, v in ARMS.items() if k not in SKIP]
    name = os.environ.get("U5_ARM6", "h5a")
    s, sh = ARMS[name]
    off = sw._V(f"m_{name}_off", 4, [(dict(s, adaptive_motion="off"), sh)], f"m_{name}_off")
    on = sw._V(f"m_{name}_on", 4, [(dict(s, adaptive_motion="on"), sh)], f"m_{name}_off")
    return [off, on]
sw.geom_variants = geom_variants

COST_ARMS = ["ctrl_ewa", "cnn_artcnn", "cnn_fsrcnnx", "c_l4s", "h5a", "aa_ewa"]

def costjobs(work, out, reps, seconds, rates, arms):
    """cost/<arm>_<rate>_r<k>/{render.cfg,job.txt}: a continuous paced 1080p stream (no capture, no motion)."""
    import math
    raw = os.path.join(work, "src", "s4_up_boat", "boat_f012.y16")
    DLL = r"D:\codex\videoprocessor\r2-u5\x64\Release"
    for rate in rates:
        n_entries = math.ceil(seconds * rate / 24)
        for k in range(1, reps + 1):
            for name in arms:
                settings, shaders = ARMS[name]
                d = os.path.join(out, f"{name}_{rate}_r{k}")
                os.makedirs(d, exist_ok=True)
                open(os.path.join(d, "render.cfg"), "w", newline="\n").write(sw.cfg_text(settings))
                J = os.path.join
                L = ["dll " + J(DLL, "vprenderer", "VideoProcessorVPRenderer.dll"), "config " + J(d, "render.cfg"), "shots " + J(d, "shots"),
                     "result " + J(d, "result.txt"), "log " + J(out, f"{name}_{rate}_r{k}.log"), f"source 1920 1080 {rate} 1", "window 3840 2160"]
                if shaders:
                    L.append("shaders " + " ".join(shaders))
                L.append(f"require_adapter {sw.S['adapter']}")
                L += [f"require_hook {h}" for h in hooks_for(shaders)]
                L += ["nocapture", "capture per_frame", "settle 0"]
                L += [f"picture_seq c{i:04d} {raw} 24" for i in range(n_entries)]
                open(os.path.join(d, "job.txt"), "w", newline="\n").write("\n".join(L) + "\n")
    print("wrote cost jobs under", out)

if __name__ == "__main__" and sys.argv[1:2] == ["costjobs"]:
    import argparse
    ap = argparse.ArgumentParser(); ap.add_argument("cmd"); ap.add_argument("--work", required=True); ap.add_argument("--out", required=True)
    ap.add_argument("--reps", type=int, default=3); ap.add_argument("--seconds", type=float, default=80)
    ap.add_argument("--rates", default="24,60"); ap.add_argument("--arms", default=",".join(COST_ARMS))
    a = ap.parse_args()
    costjobs(a.work, a.out, a.reps, a.seconds, [int(x) for x in a.rates.split(",")], a.arms.split(","))
    sys.exit(0)

if __name__ == "__main__":
    DLL = r"D:\codex\videoprocessor\r2-u5\x64\Release"
    extra = ["--render-tool", DLL + r"\VpScaleRender\VpScaleRender.exe", "--renderer-dll", DLL + r"\vprenderer\VideoProcessorVPRenderer.dll",
             "--ffmpeg", r"D:\tools\ffmpeg\bin\ffmpeg.exe", "--score-python", r"D:\hfr\venv\Scripts\python.exe", "--lpips",
             "--seq-start", "boat=12,chimera=12,foodmarket=12", "--stills", "12,35", "--hold", os.environ.get("U5_HOLD", "1.0")]
    sys.exit(sw.main(sys.argv[1:] + extra))
