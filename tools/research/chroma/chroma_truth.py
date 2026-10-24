"""Chroma upsampling ground-truth study (research/chroma, 2026-10-24).

4:4:4 masters (synthetic + real 4K frames reduced to registered 1080p 4:4:4)
-> 4:2:2 (horizontal co-sited [1 2 1]/4, the HDMI/SDI siting) and 4:2:0
(4:2:2 + VP's AVERAGE vertical pair mean, i.e. "left" siting)
-> upsampled by libplacebo (ffmpeg vf_libplacebo on Vulkan, NVIDIA) with
plane_upscaler = bilinear / catmull_rom / lanczos / ewa_lanczos /
ewa_lanczossharp and the CfL user shader, exactly as VP sets plane_upscaler
-> compared against the 4:4:4 truth.

No frames are written into the repository; scratch goes to CHROMA_SCRATCH.
Usage: python -I chroma_truth.py quality | timing
"""
import os, sys, subprocess, json, time
import numpy as np

FF = r"D:\tools\ffmpeg-full\bin\ffmpeg.exe"
SCR = os.environ.get("CHROMA_SCRATCH", r"D:\codex\videoprocessor\chroma-scratch")
SHADER = os.environ.get("CHROMA_CFL", r"D:\codex\videoprocessor\chroma\shaders\CfL_Prediction.glsl")
CLIP = r"D:\testclips\meridian_src\Meridian_UHD4k5994_HDR_P3PQ.mp4"
W, H = 1920, 1080
os.makedirs(SCR, exist_ok=True)

# ---------------------------------------------------------------- colour
KR, KB = 0.2126, 0.0722
KG = 1 - KR - KB

def rgb_to_ycc(rgb):
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    y = KR * r + KG * g + KB * b
    cb = (b - y) / (2 * (1 - KB))
    cr = (r - y) / (2 * (1 - KR))
    return np.stack([64 + 876 * y, 512 + 896 * cb, 512 + 896 * cr], -1)  # 10-bit codes (float)

def ycc_to_rgb(ycc):
    y = (ycc[..., 0] - 64) / 876
    cb = (ycc[..., 1] - 512) / 896
    cr = (ycc[..., 2] - 512) / 896
    r = y + 2 * (1 - KR) * cr
    b = y + 2 * (1 - KB) * cb
    g = (y - KR * r - KB * b) / KG
    return np.stack([r, g, b], -1)

M709 = np.array([[0.4124, 0.3576, 0.1805], [0.2126, 0.7152, 0.0722], [0.0193, 0.1192, 0.9505]])
WP = np.array([0.95047, 1.0, 1.08883])

def lab(rgb):
    lin = np.clip(rgb, 0, 1) ** 2.4
    xyz = lin @ M709.T / WP
    f = np.where(xyz > (6 / 29) ** 3, np.cbrt(xyz), xyz / (3 * (6 / 29) ** 2) + 4 / 29)
    return np.stack([116 * f[..., 1] - 16, 500 * (f[..., 0] - f[..., 1]), 200 * (f[..., 1] - f[..., 2])], -1)

def de2000(l1, l2):
    L1, a1, b1 = l1[..., 0], l1[..., 1], l1[..., 2]
    L2, a2, b2 = l2[..., 0], l2[..., 1], l2[..., 2]
    C1, C2 = np.hypot(a1, b1), np.hypot(a2, b2)
    Cb = (C1 + C2) / 2
    G = 0.5 * (1 - np.sqrt(Cb ** 7 / (Cb ** 7 + 25 ** 7)))
    a1p, a2p = a1 * (1 + G), a2 * (1 + G)
    C1p, C2p = np.hypot(a1p, b1), np.hypot(a2p, b2)
    h1p = np.degrees(np.arctan2(b1, a1p)) % 360
    h2p = np.degrees(np.arctan2(b2, a2p)) % 360
    dLp = L2 - L1
    dCp = C2p - C1p
    dh = h2p - h1p
    dh = np.where(dh > 180, dh - 360, np.where(dh < -180, dh + 360, dh))
    dh = np.where(C1p * C2p == 0, 0, dh)
    dHp = 2 * np.sqrt(C1p * C2p) * np.sin(np.radians(dh / 2))
    Lbp = (L1 + L2) / 2
    Cbp = (C1p + C2p) / 2
    hs = h1p + h2p
    hbp = np.where(np.abs(h1p - h2p) > 180, np.where(hs < 360, (hs + 360) / 2, (hs - 360) / 2), hs / 2)
    hbp = np.where(C1p * C2p == 0, hs, hbp)
    T = 1 - 0.17 * np.cos(np.radians(hbp - 30)) + 0.24 * np.cos(np.radians(2 * hbp)) \
        + 0.32 * np.cos(np.radians(3 * hbp + 6)) - 0.20 * np.cos(np.radians(4 * hbp - 63))
    dth = 30 * np.exp(-(((hbp - 275) / 25) ** 2))
    Rc = 2 * np.sqrt(Cbp ** 7 / (Cbp ** 7 + 25 ** 7))
    Sl = 1 + 0.015 * (Lbp - 50) ** 2 / np.sqrt(20 + (Lbp - 50) ** 2)
    Sc = 1 + 0.045 * Cbp
    Sh = 1 + 0.015 * Cbp * T
    Rt = -np.sin(np.radians(2 * dth)) * Rc
    return np.sqrt((dLp / Sl) ** 2 + (dCp / Sc) ** 2 + (dHp / Sh) ** 2 + Rt * (dCp / Sc) * (dHp / Sh))

# ---------------------------------------------------------------- masters
def synthetic():
    from PIL import Image, ImageDraw, ImageFont
    rng = np.random.default_rng(7)
    rgb = np.zeros((H, W, 3))
    hw, hh = W // 2, H // 2
    # A: saturated edges (blocks at odd and even columns, a disc, diagonals)
    cols = [(1, 0, 0), (0, 0, 1), (0, 1, 0), (1, 1, 0), (1, 0, 1), (0, 1, 1), (0.5, 0.5, 0.5), (0, 0, 0)]
    A = np.full((hh, hw, 3), 0.45)
    for i in range(14):
        x0 = 20 + i * 67 + (i % 2)
        A[20:250, x0:x0 + 33] = cols[i % 8]
        A[270:300, x0:x0 + 33] = cols[(i + 3) % 8]
    yy, xx = np.mgrid[0:hh, 0:hw]
    big = 4
    Y4, X4 = np.mgrid[0:hh * big, 0:hw * big] / big
    disc = ((X4 - 300) ** 2 + (Y4 - 420) ** 2 < 100 ** 2).reshape(hh, big, hw, big).mean((1, 3))
    A = A * (1 - disc[..., None]) + disc[..., None] * np.array([0.9, 0.05, 0.1])
    diag = (((X4 + Y4 * 0.7) // 9) % 2).reshape(hh, big, hw, big).mean((1, 3))
    m = (xx > 480) & (yy > 320)
    A[m] = (diag[..., None] * np.array([0.1, 0.2, 1.0]) + (1 - diag[..., None]) * np.array([1.0, 0.8, 0.0]))[m]
    rgb[:hh, :hw] = A
    # B: fine coloured text, rendered at 4x and box-reduced (anti-aliased)
    tb = Image.new("RGB", (hw * 4, hh * 4), (0, 0, 0))
    d = ImageDraw.Draw(tb)
    try:
        font = ImageFont.truetype("arial.ttf", 52)
    except OSError:
        font = ImageFont.load_default()
    pairs = [((255, 40, 40), (0, 0, 0)), ((40, 80, 255), (0, 0, 0)), ((255, 255, 0), (0, 0, 200)),
             ((255, 0, 255), (0, 128, 0)), ((0, 255, 255), (160, 0, 0)), ((255, 255, 255), (200, 0, 0))]
    row = 0
    for fg, bg in pairs:
        d.rectangle([0, row, hw * 4, row + 360], fill=bg)
        for k in range(5):
            d.text((20, row + 10 + k * 68), "The quick brown fox jumps over 0123456789 subtitles AEIOU wmWM", fill=fg, font=font)
        row += 360
    tb = np.asarray(tb, dtype=np.float64).reshape(hh, 4, hw, 4, 3).mean((1, 3)) / 255
    rgb[:hh, hw:] = tb
    # C: saturated gradients (hue sweep x saturation)
    u = np.linspace(0, 1, hw)[None, :]
    v = np.linspace(0, 1, hh)[:, None]
    hue = u * 6
    k = lambda n: (n + hue) % 6
    f = lambda n: 1 - np.clip(np.minimum(k(n), 4 - k(n)), 0, 1)
    sat = 0.2 + 0.8 * v
    C = np.stack([f(5), f(3), f(1)], -1)
    C = 0.85 * (1 - sat[..., None] + sat[..., None] * C)
    rgb[hh:, :hw] = C
    # D: skin-like texture with fine detail and grain
    base = np.array([0.86, 0.62, 0.52])
    n1 = rng.standard_normal((hh // 16 + 2, hw // 16 + 2))
    n1 = np.kron(n1, np.ones((16, 16)))[:hh, :hw]
    from scipy.ndimage import gaussian_filter
    n1 = gaussian_filter(n1, 8)
    pores = gaussian_filter(rng.standard_normal((hh, hw)), 1.2)
    blot = gaussian_filter((rng.random((hh, hw)) > 0.9985).astype(float), 6) * 60
    grain = rng.standard_normal((hh, hw, 3)) * 0.012
    D = base * (1 + 0.15 * n1[..., None] + 0.05 * pores[..., None])
    D[..., 0] += 0.25 * blot
    D[..., 1] -= 0.15 * blot
    D += grain
    rgb[hh:, hw:] = np.clip(D, 0, 1)
    return {"synthetic": rgb_to_ycc(rgb)}

def real_frames(times=(95.0, 240.0, 410.0)):
    out = {}
    for t in times:
        raw = os.path.join(SCR, f"meridian_{int(t)}.yuv")
        if not os.path.exists(raw):
            subprocess.run([FF, "-v", "error", "-y", "-ss", str(t), "-i", CLIP, "-frames:v", "1",
                            "-f", "rawvideo", "-pix_fmt", "yuv420p", raw], check=True)
        a = np.fromfile(raw, np.uint8).astype(np.float64) * 4  # 8-bit -> 10-bit codes
        Y = a[:3840 * 2160].reshape(2160, 3840)
        Cb = a[3840 * 2160:3840 * 2160 + 1920 * 1080].reshape(1080, 1920)
        Cr = a[3840 * 2160 + 1920 * 1080:].reshape(1080, 1920)
        # "left" 4:2:0: chroma (i, j) sits on luma column 2i, between rows 2j, 2j+1.
        # Luma reduced on exactly that grid ([1 2 1]/4 at even columns, row-pair mean)
        Yp = np.pad(Y, ((0, 0), (1, 1)), mode="edge")
        Yh = 0.25 * Yp[:, 0:-2:2] + 0.5 * Yp[:, 1:-1:2] + 0.25 * Yp[:, 2::2]
        Yr = 0.5 * (Yh[0::2] + Yh[1::2])
        out[f"meridian_{int(t)}"] = np.stack([Yr, Cb, Cr], -1)
    return out

# ---------------------------------------------------------------- subsampling
def to422(ycc):  # co-sited: chroma i at luma column 2i, [1 2 1]/4
    c = ycc[..., 1:]
    p = np.pad(c, ((0, 0), (1, 1), (0, 0)), mode="edge")
    return 0.25 * p[:, 0:-2:2] + 0.5 * p[:, 1:-1:2] + 0.25 * p[:, 2::2]

def to420(c422, mode="average"):
    if mode == "average":   # VP default (CV210toP010 AVERAGE): centred vertically -> "left"
        return 0.5 * (c422[0::2] + c422[1::2])
    return c422[0::2].copy()  # LEGACY: even line only -> really "topleft"

def write_planar(path, y, c):
    q = lambda a: np.clip(np.rint(a), 0, 1023).astype("<u2")
    with open(path, "wb") as f:
        f.write(q(y).tobytes())
        f.write(q(c[..., 0]).tobytes())
        f.write(q(c[..., 1]).tobytes())

def read444(path):
    a = np.fromfile(path, "<u2").astype(np.float64) / 64.0  # 16-bit limited -> 10-bit codes
    return a.reshape(3, H, W).transpose(1, 2, 0)

METHODS = {
    "bilinear": "plane_upscaler=bilinear",
    "catmull_rom (VP auto)": "plane_upscaler=catmull_rom",
    "lanczos": "plane_upscaler=lanczos",
    "ewa_lanczos": "plane_upscaler=ewa_lanczos",
    "ewa_lanczossharp": "plane_upscaler=ewa_lanczossharp",
    "CfL (shader as shipped)": "cfl",
    "CfL (offset -0.5, left)": "cfl_left",
}

def cfl_variant(offset):
    src = open(SHADER, encoding="utf-8").read()
    if offset:
        src = src.replace("//!PARAM chroma_offset_x\n//!TYPE float\n0.0", f"//!PARAM chroma_offset_x\n//!TYPE float\n{offset}")
    p = os.path.join(SCR, f"cfl_{'left' if offset else 'ship'}.glsl")
    open(p, "w", encoding="utf-8", newline="\n").write(src)
    return p

def vf_for(method, loc, extra_chain=""):
    lp = "libplacebo=format=yuv444p16le:dithering=none"
    m = METHODS[method]
    if m.startswith("cfl"):
        sp = cfl_variant(-0.5 if m == "cfl_left" else 0).replace("\\", "/").replace(":", "\\\\:")
        lp += f":custom_shader_path={sp}:extra_opts='plane_upscaler=catmull_rom'"
    else:
        lp += f":extra_opts='{m}'"
    return f"setparams=chroma_location={loc},hwupload,{lp},hwdownload,format=yuv444p16le"

def upsample(inp, pixfmt, method, loc, outp):
    cmd = [FF, "-v", "error", "-y", "-init_hw_device", "vulkan=vk:1", "-filter_hw_device", "vk",
           "-f", "rawvideo", "-pix_fmt", pixfmt, "-s", f"{W}x{H}", "-color_range", "tv",
           "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709", "-i", inp,
           "-vf", vf_for(method, loc), "-f", "rawvideo", outp]
    subprocess.run(cmd, check=True)

def edge_mask(t):
    from scipy.ndimage import sobel, binary_dilation
    g = 0
    for ch in range(3):
        g = g + np.hypot(sobel(t[..., ch], 0), sobel(t[..., ch], 1))
    return binary_dilation(g > 400, iterations=3)

def psnr(err, mask):
    mse = np.mean(err[mask] ** 2)
    return 10 * np.log10(1023 ** 2 / max(mse, 1e-12))

def strip_metrics(t, r):
    """Region A rows 100-240: vertical edges of saturated blocks on grey.
    fringe = px per edge with dE2000 > 2; ring = chroma overshoot beyond the
    local step range (10-bit codes)."""
    rows = slice(100, 240)
    tl, rl = lab(ycc_to_rgb(t[rows, :W // 2])), lab(ycc_to_rgb(r[rows, :W // 2]))
    de = de2000(tl, rl)
    nedges = 28  # 14 blocks x 2 edges
    fringe = (de > 2.0).sum(1).mean() / nedges
    ring = 0.0
    for ch in (1, 2):
        tr, rr = t[rows, :W // 2, ch], r[rows, :W // 2, ch]
        from scipy.ndimage import maximum_filter1d, minimum_filter1d
        hi = maximum_filter1d(tr, 9, axis=1)
        lo = minimum_filter1d(tr, 9, axis=1)
        ring = max(ring, float(np.percentile(np.maximum(rr - hi, lo - rr), 99.5)))
    return fringe, ring

def quality():
    masters = synthetic()
    masters.update(real_frames())
    results = []
    for name, t in masters.items():
        mask = edge_mask(t)
        c422 = to422(t)
        cases = [("4:2:2", "yuv422p10le", c422, "left"),
                 ("4:2:0", "yuv420p10le", to420(c422, "average"), "left")]
        if name == "synthetic":
            cases += [("4:2:0 LEGACY tagged left", "yuv420p10le", to420(c422, "legacy"), "left"),
                      ("4:2:0 LEGACY tagged topleft", "yuv420p10le", to420(c422, "legacy"), "topleft"),
                      ("4:2:2 tagged center (wrong)", "yuv422p10le", c422, "center")]
        for label, pf, c, loc in cases:
            inp = os.path.join(SCR, f"{name}_{pf}_{label[:5].replace(':','')}.yuv")
            write_planar(inp, t[..., 0], c)
            for method in METHODS:
                if label not in ("4:2:2", "4:2:0") and method not in ("catmull_rom (VP auto)",):
                    continue
                outp = os.path.join(SCR, "out.yuv")
                upsample(inp, pf, method, loc, outp)
                r = read444(outp)
                err = (r - t)[..., 1:]
                rec = {"master": name, "fmt": label, "method": method,
                       "psnr_c_all": psnr(err, np.ones(err.shape[:2], bool)),
                       "psnr_c_edge": psnr(err, mask),
                       "luma_max_dev": float(np.abs(r[..., 0] - np.rint(t[..., 0])).max())}
                if name == "synthetic":
                    de = de2000(lab(ycc_to_rgb(t)), lab(ycc_to_rgb(r)))
                    rec["de_edge_mean"] = float(de[mask].mean())
                    rec["de_edge_p99"] = float(np.percentile(de[mask], 99))
                    q = {"edges": (slice(0, H // 2), slice(0, W // 2)), "text": (slice(0, H // 2), slice(W // 2, W)),
                         "grad": (slice(H // 2, H), slice(0, W // 2)), "skin": (slice(H // 2, H), slice(W // 2, W))}
                    for k, (ys, xs) in q.items():
                        rec["de_" + k] = float(de[ys, xs][mask[ys, xs]].mean()) if mask[ys, xs].any() else float(de[ys, xs].mean())
                        rec["psnr_" + k] = psnr(err[ys, xs], np.ones(err[ys, xs].shape[:2], bool))
                    rec["fringe_px"], rec["ring_codes"] = strip_metrics(t, r)
                results.append(rec)
                print(json.dumps(rec), flush=True)
    json.dump(results, open(os.path.join(SCR, "quality.json"), "w"), indent=1)

def timing():
    """GPU cost: one upload, the frame looped on the GPU through up(X)/down(none);
    per-frame time = (600-frame run - 100-frame run)/500; cost = t(X) - t(none)."""
    res = {}
    log = open(os.path.join(SCR, "timing.txt"), "w")
    opts = {"none": "extra_opts='plane_upscaler=none'"}
    for k, m in METHODS.items():
        if m == "cfl":
            continue
        opts[k] = ("custom_shader_path=" + os.path.basename(cfl_variant(-0.5))) if m == "cfl_left" else f"extra_opts='{m}'"
    for (w, h) in ((1920, 1080), (3840, 2160)):
        for fmt in ("yuv422p10le", "yuv420p10le"):
            def run(o, n):
                # one upload, the frame looped on the GPU: only the render passes are timed
                up = f"libplacebo=format=yuv444p16le:dithering=none:{o}"
                dn = f"libplacebo=format={fmt}:dithering=none:extra_opts='plane_downscaler=none'"
                cmd = [FF, "-v", "error", "-init_hw_device", "vulkan=vk:1", "-filter_hw_device", "vk", "-f", "lavfi",
                       "-i", f"testsrc2=s={w}x{h}:r=60:d=0.016,format={fmt},setparams=chroma_location=left",
                       "-vf", f"hwupload,loop=loop={n}:size=1,{up},{dn}", "-f", "null", "-"]
                t0 = time.perf_counter(); subprocess.run(cmd, check=True, cwd=SCR, timeout=300)
                return time.perf_counter() - t0
            per = {}
            for k, o in opts.items():
                per[k] = min((run(o, 599) - run(o, 99)) / 500 for _ in range(3))
            for k in opts:
                if k == "none":
                    continue
                cost = (per[k] - per["none"]) * 1000
                res[f"{w}x{h} {fmt} {k}"] = cost
                print(f"{w}x{h} {fmt} {k}: {cost:.3f} ms (frame {per[k]*1000:.2f})", file=log, flush=True)
                print(f"{w}x{h} {fmt} {k}: {cost:.3f} ms", flush=True)
    json.dump(res, open(os.path.join(SCR, "timing.json"), "w"), indent=1)

if __name__ == "__main__":
    {"quality": quality, "timing": timing}[sys.argv[1]]()
