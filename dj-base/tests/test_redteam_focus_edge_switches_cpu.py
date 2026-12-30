"""Independent adversarial Red-Team CPU test suite for stations/focus_edge_switches.py.

Covers Module 6 (Items 11, 11b, 11c; Entries #32 & #33; VP-V FocusMap.h v2):
  1. FocusMap.h v2 reference parity, non-multiple block geometry (108/16, 135/32),
     [0,1] vs [0,1023] scale behavior, high-DC/HDR precision, NaN/Inf guards, and
     load_focus_map binary/file/dict/tensor validation.
  2. probe_focus_motion_blur_leakage: sharp vs isotropic optical blur vs variance-matched
     directional motion blur, anisotropy, shutter-physics gate derivation, negative controls.
  3. Item 11 (run_focus_split & export_front_optical_rim_width): extra-vote-only contract,
     never emits front/behind order, low-confidence zero vote, motion_speed_gate_px=0.0
     boundary, motion_blur_leaks=True with motion_field=None diagnostic rule (Rule 4),
     mixed boundary cell rim-width extraction using real compute_vpv_focus_map_v2_ref,
     and NaN rejection/isolation inside FocusMapData.
  4. Item 11b (run_edge_blur_order): Marshall (1996) optical occlusion edge law across
     0, 45, 90, 135 deg (luminance-step & equal-mean textured edges, 2x2 factorial flip
     control, zero motion), all 4 mandatory abstention gates, parallel vs perpendicular
     race motion, quadrature slow-motion subtraction, and [0,1]/[0,255]/[0,1023] invariance.
  5. Item 11c (run_sharp_pixel): connected 1-2 px strands (>=5 px) vote for sharp side,
     1-4 px isolated clusters rejected, pure grain rejected (with sigma_grain=0 negative
     control), monotonic step edges rejected, abstention gates, scale invariance, AND
     Entry #33 mandatory race / motion-blur abstention guard (both API & image-level).
  6. Switch-card metadata (SWITCH_CARDS / get_switch_card).

Pure CPU only. Never uses CUDA/GPU.
"""

from __future__ import annotations

import os

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"

import inspect
import math
import struct
import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np
import torch
import torch.nn.functional as F

DJ_BASE_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if DJ_BASE_ROOT not in sys.path:
    sys.path.insert(0, DJ_BASE_ROOT)

from stations.focus_edge_switches import (  # noqa: E402
    BOX_PSF_STD_DIVISOR,
    DEFAULT_SHUTTER_DUTY,
    FOCUS_BLUR_SAT_SIGMA_PX,
    FOCUS_CHANGE_THRESHOLD,
    FOCUS_EDGE_HI,
    FOCUS_EDGE_LO,
    FOCUS_ENERGY_HI,
    FOCUS_ENERGY_LO,
    FOCUS_MAP_BYTES_PER_BLOCK,
    FOCUS_MAP_CELL_PX,
    FOCUS_MAP_PRODUCT_ID,
    FOCUS_MAP_UNIT_VERSION,
    FOCUS_MIN_CONFIDENCE,
    FOCUS_SHARP_SIGMA_PX,
    MAX_RIM_HALF_WIDTH_PX,
    RIM_ALPHA_97_Z,
    SHARP_PIXEL_MIN_CONNECTED,
    SOBEL_PEAK_NOISE_GAIN,
    SWITCH_CARDS,
    FocusMapData,
    FocusMapFlag,
    compute_vpv_focus_map_v2_ref,
    export_front_optical_rim_width,
    focus_score_to_sigma_px,
    get_switch_card,
    load_focus_map,
    probe_focus_motion_blur_leakage,
    run_edge_blur_order,
    run_focus_split,
    run_sharp_pixel,
    sigma_px_to_focus_score,
)

DEVICE = torch.device("cpu")


# ---------------------------------------------------------------------------
# Pure-CPU physics & geometry helpers (independent of production internals)
# ---------------------------------------------------------------------------


def _gaussian_kernel_1d(sigma: float, dtype: torch.dtype = torch.float32) -> torch.Tensor:
    if sigma <= 0.0:
        return torch.tensor([1.0], dtype=dtype, device=DEVICE)
    radius = max(1, int(math.ceil(4.0 * sigma)))
    coords = torch.arange(-radius, radius + 1, dtype=torch.float64, device=DEVICE)
    k = torch.exp(-0.5 * (coords / sigma) ** 2)
    k = k / k.sum()
    return k.to(dtype=dtype)


def _gaussian_blur_2d(img: torch.Tensor, sigma: float) -> torch.Tensor:
    """Separable isotropic Gaussian blur with replicate border padding."""
    if sigma <= 1e-6:
        return img.clone()
    k = _gaussian_kernel_1d(sigma, dtype=img.dtype)
    r = k.numel() // 2
    x = img.unsqueeze(0).unsqueeze(0)
    x = F.pad(x, (r, r, 0, 0), mode="replicate")
    x = F.conv2d(x, k.view(1, 1, 1, -1))
    x = F.pad(x, (0, 0, r, r), mode="replicate")
    x = F.conv2d(x, k.view(1, 1, -1, 1))
    return x.squeeze(0).squeeze(0)


def _box_motion_blur_2d(img: torch.Tensor, dx: float, dy: float, taps: int = 33) -> torch.Tensor:
    """Centered 1D linear box PSF along total blur displacement (dx, dy)."""
    length = math.hypot(dx, dy)
    if length <= 1e-6:
        return img.clone()
    h, w = img.shape
    taps = max(taps, int(math.ceil(length * 4.0)) | 1)
    yy, xx = torch.meshgrid(
        torch.arange(h, dtype=torch.float32, device=DEVICE),
        torch.arange(w, dtype=torch.float32, device=DEVICE),
        indexing="ij",
    )
    offsets = torch.linspace(-0.5, 0.5, taps, dtype=torch.float32, device=DEVICE)
    inp = img.to(torch.float32).unsqueeze(0).unsqueeze(0)
    acc = torch.zeros_like(inp)
    for t in offsets:
        gx = xx + t * dx
        gy = yy + t * dy
        nx = 2.0 * gx / max(w - 1, 1) - 1.0
        ny = 2.0 * gy / max(h - 1, 1) - 1.0
        grid = torch.stack([nx, ny], dim=-1).unsqueeze(0)
        acc = acc + F.grid_sample(inp, grid, mode="bilinear", padding_mode="border", align_corners=True)
    return (acc / float(taps)).squeeze(0).squeeze(0).to(img.dtype)


def _make_broadband_texture(
    h: int,
    w: int,
    seed: int,
    *,
    mean: float = 512.0,
    amp: float = 180.0,
    period_px: float = 4.0,
) -> torch.Tensor:
    """Deterministic isotropic high-frequency texture with exact mean."""
    g = torch.Generator(device=DEVICE)
    g.manual_seed(seed)
    yy, xx = torch.meshgrid(
        torch.arange(h, dtype=torch.float32, device=DEVICE),
        torch.arange(w, dtype=torch.float32, device=DEVICE),
        indexing="ij",
    )
    # Multi-orientation sinusoidal grating + crisp white micro-texture so
    # Sobel |G| energy is strong and nearly isotropic at every angle.
    pat = torch.zeros((h, w), dtype=torch.float32, device=DEVICE)
    for angle_deg in (0.0, 30.0, 60.0, 90.0, 120.0, 150.0):
        th = math.radians(angle_deg)
        phase = float(torch.rand(1, generator=g).item()) * 2.0 * math.pi
        freq = 2.0 * math.pi / period_px
        pat = pat + torch.sin(freq * (xx * math.cos(th) + yy * math.sin(th)) + phase)
    pat = pat / pat.std().clamp_min(1e-6)
    noise = torch.randn((h, w), generator=g, dtype=torch.float32, device=DEVICE)
    tex = 0.7 * pat + 0.3 * noise
    tex = tex - tex.mean()
    tex = tex / tex.std().clamp_min(1e-6)
    return mean + amp * 0.5 * tex


def _signed_distance_line(
    h: int,
    w: int,
    angle_deg: float,
    center: tuple[float, float] | None = None,
) -> tuple[torch.Tensor, tuple[float, float]]:
    """Signed distance to straight edge whose tangent runs along angle_deg.

    Returns (signed_dist, unit_normal_pointing_into_region_a).
    At angle_deg=0: vertical edge? Wait: define explicitly by normal angle:
      edge_angle_deg=0   -> vertical edge, normal = (+1, 0), A on left (d > 0 for x < cx)
      edge_angle_deg=45  -> diagonal edge, normal = (1/sqrt2, 1/sqrt2)
      edge_angle_deg=90  -> horizontal edge, normal = (0, +1)
      edge_angle_deg=135 -> anti-diagonal edge, normal = (-1/sqrt2, 1/sqrt2)
    """
    if center is None:
        cx, cy = (w - 1) * 0.5, (h - 1) * 0.5
    else:
        cx, cy = center
    th = math.radians(angle_deg)
    nx, ny = math.cos(th), math.sin(th)
    yy, xx = torch.meshgrid(
        torch.arange(h, dtype=torch.float32, device=DEVICE),
        torch.arange(w, dtype=torch.float32, device=DEVICE),
        indexing="ij",
    )
    sd = (xx - cx) * nx + (yy - cy) * ny
    return sd, (nx, ny)


def _normal_cdf(x: torch.Tensor) -> torch.Tensor:
    return 0.5 * (1.0 + torch.erf(x / math.sqrt(2.0)))


def _make_marshall_occlusion_edge(
    h: int,
    w: int,
    edge_angle_deg: float,
    *,
    a_in_front: bool,
    sigma_a: float,
    sigma_b: float,
    mean_a: float = 512.0,
    mean_b: float = 512.0,
    amp_a: float = 180.0,
    amp_b: float = 180.0,
    center: tuple[float, float] | None = None,
    seed_a: int = 101,
    seed_b: int = 202,
    motion_vec_px: tuple[float, float] | None = None,
    shutter_duty: float = DEFAULT_SHUTTER_DUTY,
) -> tuple[torch.Tensor, torch.Tensor, torch.Tensor, tuple[float, float]]:
    """Construct exact Marshall et al. (1996) Appendix A optical occlusion image.

    `region_a` is signed_distance >= 0; `region_b` is signed_distance < 0.
    """
    sd, normal = _signed_distance_line(h, w, edge_angle_deg, center=center)
    mask_a = sd >= 0.0
    mask_b = ~mask_a

    tex_a = _make_broadband_texture(h, w, seed=seed_a, mean=mean_a, amp=amp_a)
    tex_b = _make_broadband_texture(h, w, seed=seed_b, mean=mean_b, amp=amp_b)
    img_a = _gaussian_blur_2d(tex_a, sigma_a)
    img_b = _gaussian_blur_2d(tex_b, sigma_b)

    sigma_fg = sigma_a if a_in_front else sigma_b
    if sigma_fg <= 1e-6:
        # Sharp crisp foreground step (exact 0/1 alpha).
        alpha_fg = mask_a.to(torch.float32) if a_in_front else mask_b.to(torch.float32)
    else:
        dist_fg = sd if a_in_front else -sd
        alpha_fg = _normal_cdf(dist_fg / sigma_fg)

    if a_in_front:
        img = alpha_fg * img_a + (1.0 - alpha_fg) * img_b
    else:
        img = alpha_fg * img_b + (1.0 - alpha_fg) * img_a

    if motion_vec_px is not None:
        dx = motion_vec_px[0] * shutter_duty
        dy = motion_vec_px[1] * shutter_duty
        img = _box_motion_blur_2d(img, dx, dy)

    return img, mask_a, mask_b, normal


def _make_uniform_focus_map(
    h: int,
    w: int,
    cell_px: int,
    mask_a_full: torch.Tensor,
    *,
    in_focus_a: float,
    in_focus_b: float,
    conf_a: float = 0.95,
    conf_b: float = 0.95,
    valid_a: bool = True,
    valid_b: bool = True,
) -> FocusMapData:
    """Build cell-grid FocusMapData aligned with FocusMap.h (y//cell_px, x//cell_px)."""
    gh = (h + cell_px - 1) // cell_px
    gw = (w + cell_px - 1) // cell_px
    in_focus = torch.zeros((gh, gw), dtype=torch.float32, device=DEVICE)
    conf = torch.zeros((gh, gw), dtype=torch.float32, device=DEVICE)
    valid = torch.zeros((gh, gw), dtype=torch.bool, device=DEVICE)
    for by in range(gh):
        y0 = by * cell_px
        y1 = min(y0 + cell_px, h)
        for bx in range(gw):
            x0 = bx * cell_px
            x1 = min(x0 + cell_px, w)
            frac_a = float(mask_a_full[y0:y1, x0:x1].float().mean().item())
            if frac_a >= 0.5:
                in_focus[by, bx] = in_focus_a
                conf[by, bx] = conf_a
                valid[by, bx] = valid_a
            else:
                in_focus[by, bx] = in_focus_b
                conf[by, bx] = conf_b
                valid[by, bx] = valid_b
    sigma = focus_score_to_sigma_px(in_focus)
    return FocusMapData(in_focus=in_focus, confidence=conf, valid=valid, cell_px=cell_px, sigma_px=sigma)


def _pack_vpv_focus_block(defocus: float, delta: float, confidence: float, flags: int) -> bytes:
    """Exact mirror of FocusMap::Pack (FocusMap.h:129-145)."""
    def _u16(v: float) -> int:
        if not math.isfinite(v) or not (v > 0.0):
            return 0
        return int(round(min(v, 1.0) * 65535.0))

    def _i16(v: float) -> int:
        if not math.isfinite(v):
            return 0
        return int(round(min(max(v, -1.0), 1.0) * 32767.0))

    return struct.pack("<HhHH", _u16(defocus), _i16(delta), _u16(confidence), int(flags) & 0xFFFF)


def _independent_vpv_sobel_peak(block_y: torch.Tensor) -> tuple[float, float]:
    """Independent 3x3 Sobel sum2/sum4 matching FocusMap.h:67-69 (weights 1,2,1)."""
    kx = torch.tensor([[-1.0, 0.0, 1.0], [-2.0, 0.0, 2.0], [-1.0, 0.0, 1.0]], dtype=torch.float64)
    ky = torch.tensor([[-1.0, -2.0, -1.0], [0.0, 0.0, 0.0], [1.0, 2.0, 1.0]], dtype=torch.float64)
    x = block_y.to(torch.float64).unsqueeze(0).unsqueeze(0)
    xp = F.pad(x, (1, 1, 1, 1), mode="replicate")
    gx = F.conv2d(xp, kx.view(1, 1, 3, 3))
    gy = F.conv2d(xp, ky.view(1, 1, 3, 3))
    g2 = (gx * gx + gy * gy).squeeze()
    sum2 = float(g2.sum().item())
    sum4 = float((g2 * g2).sum().item())
    return sum2, sum4


def _draw_segment(
    canvas: torch.Tensor,
    x0: float,
    y0: float,
    x1: float,
    y1: float,
    value: float,
    thickness: int = 1,
) -> None:
    """Draw a crisp 1-2 px anti-free line segment onto canvas."""
    h, w = canvas.shape
    steps = max(2, int(math.ceil(math.hypot(x1 - x0, y1 - y0) * 2.0)))
    xs = torch.linspace(x0, x1, steps)
    ys = torch.linspace(y0, y1, steps)
    for xv, yv in zip(xs.tolist(), ys.tolist()):
        ix, iy = int(round(xv)), int(round(yv))
        for dy in range(thickness):
            for dx in range(thickness):
                px, py = ix + dx, iy + dy
                if 0 <= py < h and 0 <= px < w:
                    canvas[py, px] = value


# ---------------------------------------------------------------------------
# 1. FocusMap.h v2 Parity, Non-Multiple Geometry, Scale, HDR, NaN & Loader
# ---------------------------------------------------------------------------


class TestFocusMapV2AndLoader(unittest.TestCase):
    def setUp(self) -> None:
        torch.manual_seed(42)

    def test_vpv_constants_and_score_sigma_roundtrip(self) -> None:
        """Exact constants from FocusMap.h v2 and bijection over [FOCUS_EDGE_LO, FOCUS_EDGE_HI]."""
        self.assertEqual(FOCUS_MAP_PRODUCT_ID, 32)
        self.assertEqual(FOCUS_MAP_UNIT_VERSION, 2)
        self.assertEqual(FOCUS_MAP_BYTES_PER_BLOCK, 8)
        self.assertEqual(FOCUS_MAP_CELL_PX, 16)
        self.assertAlmostEqual(SOBEL_PEAK_NOISE_GAIN, 48.0, places=6)
        self.assertAlmostEqual(FOCUS_EDGE_LO, 0.05, places=6)
        self.assertAlmostEqual(FOCUS_EDGE_HI, 0.6, places=6)
        self.assertAlmostEqual(FOCUS_ENERGY_LO, 2.0, places=6)
        self.assertAlmostEqual(FOCUS_ENERGY_HI, 30.0, places=6)
        self.assertAlmostEqual(FOCUS_SHARP_SIGMA_PX, 1.0, places=6)
        self.assertAlmostEqual(FOCUS_BLUR_SAT_SIGMA_PX, math.sqrt(12.0), places=6)

        sigmas = torch.linspace(FOCUS_SHARP_SIGMA_PX, FOCUS_BLUR_SAT_SIGMA_PX, 25, device=DEVICE)
        scores = sigma_px_to_focus_score(sigmas)
        recov = focus_score_to_sigma_px(scores)
        self.assertTrue(torch.allclose(recov, sigmas, atol=1e-4), f"max err={(recov - sigmas).abs().max().item()}")

        # Boundary clamps: very sharp -> 1.0 score -> 1.0 px; very blurred -> 0.0 score -> sqrt(12) px.
        self.assertAlmostEqual(float(sigma_px_to_focus_score(torch.tensor(0.0)).item()), 1.0, places=5)
        self.assertAlmostEqual(float(sigma_px_to_focus_score(torch.tensor(10.0)).item()), 0.0, places=5)
        self.assertAlmostEqual(float(focus_score_to_sigma_px(torch.tensor(1.0)).item()), FOCUS_SHARP_SIGMA_PX, places=5)
        self.assertAlmostEqual(float(focus_score_to_sigma_px(torch.tensor(0.0)).item()), FOCUS_BLUR_SAT_SIGMA_PX, places=5)

    def test_v2_edge_law_monotonic_blur_curve_10bit(self) -> None:
        """FocusMap.h:18 step-edge blur curve on 10-bit input: sharp -> mid -> defocused."""
        h, w = 96, 96
        yy, xx = torch.meshgrid(
            torch.arange(h, dtype=torch.float32, device=DEVICE),
            torch.arange(w, dtype=torch.float32, device=DEVICE),
            indexing="ij",
        )
        # Vertical crisp step edge at center of block column 3 (x = 55.5).
        base = torch.where(xx >= 56, torch.tensor(800.0), torch.tensor(200.0))
        scores = {}
        for sigma in (0.0, 1.0, 2.0, 3.0, 4.5):
            img = _gaussian_blur_2d(base, sigma)
            fm = compute_vpv_focus_map_v2_ref(img, sigma_grain=0.0, cell_px=16)
            self.assertEqual(tuple(fm.in_focus.shape), (6, 6))
            self.assertTrue(bool(fm.valid[3, 3].item()))
            self.assertGreater(float(fm.confidence[3, 3].item()), 0.8)
            scores[sigma] = float(fm.in_focus[3, 3].item())

        self.assertGreater(scores[0.0], 0.9, f"Expected crisp step sharp, got {scores}")
        self.assertGreater(scores[1.0], 0.75, f"Expected sigma=1.0 sharp, got {scores}")
        self.assertGreater(scores[1.0], scores[2.0] + 0.25, f"sigma=1 vs 2 not separated: {scores}")
        self.assertGreater(scores[2.0], scores[3.0], f"sigma=2 vs 3 not monotonic: {scores}")
        self.assertLess(scores[3.0], 0.25, f"Expected sigma=3.0 defocused, got {scores}")
        self.assertLess(scores[4.5], 0.05, f"Expected sigma=4.5 saturated blur, got {scores}")

        # White-noise grain floor negative control: per FocusMap.h:98-99, 48*N subtraction suppresses
        # pure white noise via confidence (and effective confidence-weighted sharpness), while ungated reads high!
        g = torch.Generator(device=DEVICE)
        g.manual_seed(77)
        sigma_g = 20.0
        noisy = 512.0 + sigma_g * torch.randn((h, w), generator=g)
        fm_gated = compute_vpv_focus_map_v2_ref(noisy, sigma_grain=sigma_g, cell_px=16)
        fm_ungated = compute_vpv_focus_map_v2_ref(noisy, sigma_grain=0.0, cell_px=16)
        self.assertLess(
            float((fm_gated.in_focus * fm_gated.confidence).mean().item()),
            0.25,
            "Pure white noise with known sigma_grain must be suppressed by 48*N floor",
        )
        self.assertLess(
            float(fm_gated.confidence.mean().item()),
            0.45,
            "Pure white noise confidence must be suppressed by 48*N floor",
        )
        # In-test negative control: without grain floor subtraction, noise reads falsely sharper/confident!
        self.assertGreater(
            float(fm_ungated.confidence.mean().item()),
            float(fm_gated.confidence.mean().item()) + 0.3,
            "Negative control failed: ungated noise should falsely inflate confidence",
        )

    def test_v2_non_multiple_geometry_exact_cell_mapping(self) -> None:
        """FocusMap.h:272,278 pixel (x,y) -> (x//block, y//block) on non-multiple 108/16 and 135/32."""
        # Case A: 4K 2160/32 analog -> H=135, W=135, cell_px=32 -> ceil=5 blocks (last covers 7 px: [128,135)).
        h, w, cell = 135, 135, 32
        yy, xx = torch.meshgrid(
            torch.arange(h, dtype=torch.float32, device=DEVICE),
            torch.arange(w, dtype=torch.float32, device=DEVICE),
            indexing="ij",
        )
        # Place sharp step STRICTLY inside block (by=3, bx=3) covering [96, 128).
        # At y=110, exact y//32=3, whereas buggy y*5/135=4.07 -> 4!
        img = torch.full((h, w), 500.0, dtype=torch.float32, device=DEVICE)
        in_blk3 = (xx >= 104) & (xx < 120) & (yy >= 104) & (yy < 120)
        img[in_blk3] = 900.0
        fm = compute_vpv_focus_map_v2_ref(img, sigma_grain=0.0, cell_px=cell)
        self.assertEqual(tuple(fm.in_focus.shape), (5, 5), "Must use ceil(135/32)=5 grid")
        self.assertGreater(float(fm.confidence[3, 3].item()), 0.8)
        self.assertGreater(float(fm.in_focus[3, 3].item()), 0.8)
        # Partial boundary row/col 4 MUST stay completely uncontaminated!
        self.assertEqual(float(fm.confidence[4, 3].item()), 0.0, "Vertical coordinate skew leaked into block (4,3)")
        self.assertEqual(float(fm.confidence[3, 4].item()), 0.0, "Horizontal coordinate skew leaked into block (3,4)")
        self.assertEqual(float(fm.confidence[4, 4].item()), 0.0, "Diagonal coordinate skew leaked into block (4,4)")

        # Case B: sharp patch strictly inside the partial 7-px bottom-right corner [129:134, 129:134]
        img_corner = torch.full((h, w), 500.0, dtype=torch.float32, device=DEVICE)
        img_corner[130:134, 130:134] = 900.0
        fm_corner = compute_vpv_focus_map_v2_ref(img_corner, sigma_grain=0.0, cell_px=cell)
        self.assertEqual(tuple(fm_corner.in_focus.shape), (5, 5))
        self.assertGreater(float(fm_corner.confidence[4, 4].item()), 0.5, "Partial bottom-right block was dropped!")
        self.assertEqual(float(fm_corner.confidence[3, 3].item()), 0.0)

        # Case C: H=108, W=108, cell_px=16 -> ceil(108/16)=7 blocks (last covers 12 px: [96,108)).
        h2, w2, cell2 = 108, 108, 16
        img2 = torch.full((h2, w2), 400.0, dtype=torch.float32, device=DEVICE)
        # Place edge strictly inside [82:94, 82:94] (block (5,5)). Note 93*7/108 = 6.028 -> buggy skew!
        img2[82:94, 82:94] = 850.0
        fm2 = compute_vpv_focus_map_v2_ref(img2, sigma_grain=0.0, cell_px=cell2)
        self.assertEqual(tuple(fm2.in_focus.shape), (7, 7), "Must use ceil(108/16)=7 grid")
        self.assertGreater(float(fm2.confidence[5, 5].item()), 0.8)
        self.assertEqual(float(fm2.confidence[6, 5].item()), 0.0, "Edge at y=93 skewed into partial row 6")
        self.assertEqual(float(fm2.confidence[5, 6].item()), 0.0, "Edge at x=93 skewed into partial col 6")
        self.assertEqual(float(fm2.confidence[6, 6].item()), 0.0)

    def test_v2_float01_vs_10bit_scale_behavior(self) -> None:
        """Float [0,1] and 10-bit [0,1023] inputs with matched sigma_grain must yield consistent scores."""
        h, w = 64, 64
        tex_01 = (_make_broadband_texture(h, w, seed=9, mean=0.5, amp=0.35)).clamp(0.0, 1.0)
        tex_1023 = tex_01 * 1023.0

        fm_1023 = compute_vpv_focus_map_v2_ref(tex_1023, sigma_grain=0.0, cell_px=16)
        fm_01 = compute_vpv_focus_map_v2_ref(tex_01, sigma_grain=0.0, cell_px=16)

        self.assertGreater(float(fm_1023.confidence.mean().item()), 0.9)
        self.assertGreater(
            float(fm_01.confidence.mean().item()),
            0.5,
            "Normalized float [0,1] input collapsed to low confidence (10-bit unit mismatch)",
        )
        self.assertTrue(
            torch.allclose(fm_01.in_focus, fm_1023.in_focus, atol=0.05),
            f"[0,1] vs [0,1023] mismatch: max diff={(fm_01.in_focus - fm_1023.in_focus).abs().max().item()}",
        )

    def test_v2_high_dc_hdr_offset_precision(self) -> None:
        """Large DC/HDR luminance offset must not suffer catastrophic float32 variance cancellation."""
        h, w = 64, 64
        base = _make_broadband_texture(h, w, seed=31, mean=500.0, amp=120.0)
        hdr = base + 50000.0  # Huge DC offset where E[x^2] - E[x]^2 loses massive precision in float32.
        fm_base = compute_vpv_focus_map_v2_ref(base, sigma_grain=0.0, cell_px=16)
        fm_hdr = compute_vpv_focus_map_v2_ref(hdr, sigma_grain=0.0, cell_px=16)

        self.assertTrue(torch.isfinite(fm_hdr.in_focus).all())
        self.assertTrue(torch.isfinite(fm_hdr.confidence).all())
        self.assertTrue(
            torch.allclose(fm_hdr.in_focus, fm_base.in_focus, atol=0.03),
            f"HDR DC shift drifted in_focus: max={(fm_hdr.in_focus - fm_base.in_focus).abs().max().item()}",
        )
        self.assertTrue(
            torch.allclose(fm_hdr.confidence, fm_base.confidence, atol=0.03),
            f"HDR DC shift drifted confidence: max={(fm_hdr.confidence - fm_base.confidence).abs().max().item()}",
        )

    def test_v2_exact_sobel_peak_parity(self) -> None:
        """Exact FocusMap.h:11-17 edge-law parity on a 10-bit step edge using independent Sobel sums."""
        h, w, cell = 64, 64, 16
        img = torch.full((h, w), 250.0, dtype=torch.float32, device=DEVICE)
        img[:, 24:] = 750.0  # Vertical step at x=24 inside col 1 ([16, 32))
        fm = compute_vpv_focus_map_v2_ref(img, sigma_grain=0.0, cell_px=cell)

        # Verify independent 3x3 Sobel peak = sum|G|^4 / sum|G|^2 is strictly finite & large in col 1.
        sum2, sum4 = _independent_vpv_sobel_peak(img[16:32, 16:32])
        self.assertGreater(sum2, 0.0)
        peak = sum4 / sum2
        self.assertGreater(peak, 48.0 * FOCUS_ENERGY_HI)
        self.assertGreater(float(fm.in_focus[1, 1].item()), 0.9)
        self.assertGreater(float(fm.confidence[1, 1].item()), 0.95)
        self.assertTrue(bool(fm.valid[1, 1].item()))
        # Flat blocks with zero edge energy must have zero confidence.
        self.assertEqual(float(fm.confidence[1, 0].item()), 0.0)
        self.assertEqual(float(fm.confidence[1, 3].item()), 0.0)

    def test_v2_coverage_independence(self) -> None:
        """FocusMap.h:12 peak = sum|G|^4/sum|G|^2 is independent of edge coverage inside block."""
        h, w = 64, 64
        img = torch.full((h, w), 250.0, dtype=torch.float32, device=DEVICE)
        # Cell (1,1): edge spans full 16 px height.
        img[16:32, 24:32] = 750.0
        # Cell (2,1): edge spans only 6 px height (37.5% coverage).
        img[36:42, 24:32] = 750.0
        fm = compute_vpv_focus_map_v2_ref(img, sigma_grain=0.0, cell_px=16)
        diff = abs(float(fm.in_focus[1, 1].item()) - float(fm.in_focus[2, 1].item()))
        self.assertLess(diff, 0.2, f"Expected coverage-independent focus score, diff={diff}")

    def test_v2_nan_inf_pixel_isolation(self) -> None:
        """NaN/Inf pixels must never propagate into clean cells or yield non-finite outputs."""
        h, w = 64, 64
        clean = _make_broadband_texture(h, w, seed=13, mean=512.0, amp=160.0)
        fm_clean = compute_vpv_focus_map_v2_ref(clean, sigma_grain=0.0, cell_px=16)

        for bad_val in (float("nan"), float("inf"), float("-inf")):
            poisoned = clean.clone()
            poisoned[20, 20] = bad_val  # Inside block (1, 1)
            fm_bad = compute_vpv_focus_map_v2_ref(poisoned, sigma_grain=0.0, cell_px=16)
            self.assertTrue(torch.isfinite(fm_bad.in_focus).all(), f"Non-finite in_focus for {bad_val}")
            self.assertTrue(torch.isfinite(fm_bad.confidence).all(), f"Non-finite confidence for {bad_val}")
            if fm_bad.sigma_px is not None:
                self.assertTrue(torch.isfinite(fm_bad.sigma_px).all(), f"Non-finite sigma_px for {bad_val}")
            # Poisoned cell must be marked invalid or zero-confidence (never silently trusted!).
            cell_trusted = bool(fm_bad.valid[1, 1].item()) and float(fm_bad.confidence[1, 1].item()) > 0.0
            self.assertFalse(cell_trusted, f"Poisoned cell (1,1) with {bad_val} stayed trusted")
            # Unrelated corner cell (3, 3) must remain exact.
            self.assertAlmostEqual(
                float(fm_bad.in_focus[3, 3].item()),
                float(fm_clean.in_focus[3, 3].item()),
                places=5,
            )

        # Invalid sigma_grain must fail loudly.
        for bad_sg in (-1.0, float("nan"), float("inf")):
            with self.assertRaises((ValueError, RuntimeError)):
                compute_vpv_focus_map_v2_ref(clean, sigma_grain=bad_sg, cell_px=16)

    def test_load_focus_map_vpv_binary_roundtrip_and_formats(self) -> None:
        """Exact byte-for-byte parity with FocusMap::Pack/Unpack across bytes, .bin, .npy, .npz, dict."""
        gh, gw = 5, 5  # non-multiple 135/32 grid analog
        raw = bytearray()
        expected_in_focus = torch.zeros((gh, gw), dtype=torch.float32)
        expected_conf = torch.zeros((gh, gw), dtype=torch.float32)
        expected_delta = torch.zeros((gh, gw), dtype=torch.float32)
        expected_flags = torch.zeros((gh, gw), dtype=torch.int32)
        expected_valid = torch.zeros((gh, gw), dtype=torch.bool)

        for r in range(gh):
            for c in range(gw):
                idx = r * gw + c
                d = idx / max(gh * gw - 1, 1)
                dl = (idx - 12) / 24.0
                cf = 0.2 + 0.8 * (c / (gw - 1))
                fl = int(FocusMapFlag.VALID) if (r + c) % 3 != 0 else int(FocusMapFlag.LOW_CONFIDENCE)
                if idx == 5:
                    fl |= int(FocusMapFlag.CHANGED | FocusMapFlag.SHARPER)
                raw.extend(_pack_vpv_focus_block(d, dl, cf, fl))
                expected_in_focus[r, c] = 1.0 - round(d * 65535.0) / 65535.0
                expected_conf[r, c] = round(cf * 65535.0) / 65535.0
                expected_delta[r, c] = round(dl * 32767.0) / 32767.0
                expected_flags[r, c] = fl
                expected_valid[r, c] = bool(fl & int(FocusMapFlag.VALID))

        fm_bytes = load_focus_map(bytes(raw), grid_hw=(gh, gw), cell_px=32)
        self.assertEqual(fm_bytes.cell_px, 32)
        self.assertTrue(torch.allclose(fm_bytes.in_focus, expected_in_focus, atol=1e-4))
        self.assertTrue(torch.allclose(fm_bytes.confidence, expected_conf, atol=1e-4))
        self.assertTrue(torch.equal(fm_bytes.valid, expected_valid))
        self.assertIsNotNone(fm_bytes.delta)
        self.assertTrue(torch.allclose(fm_bytes.delta, expected_delta, atol=1e-4))
        self.assertIsNotNone(fm_bytes.flags)
        self.assertTrue(torch.equal(fm_bytes.flags.to(torch.int32), expected_flags))

        # Verify is_defocus flag flips tensor/dict semantics cleanly.
        defocus_t = 1.0 - expected_in_focus
        fm_def = load_focus_map(
            {"defocus": defocus_t, "confidence": expected_conf, "valid": expected_valid},
            cell_px=16,
            is_defocus=True,
        )
        self.assertTrue(torch.allclose(fm_def.in_focus, expected_in_focus, atol=1e-5))

        with tempfile.TemporaryDirectory() as tmp:
            p_bin = Path(tmp) / "focus.bin"
            p_bin.write_bytes(raw)
            fm_bin = load_focus_map(p_bin, grid_hw=(gh, gw), cell_px=32)
            self.assertTrue(torch.allclose(fm_bin.in_focus, expected_in_focus, atol=1e-4))

            p_npy = Path(tmp) / "focus.npy"
            np.save(p_npy, np.stack([expected_in_focus.numpy(), expected_conf.numpy()], axis=-1))
            fm_npy = load_focus_map(p_npy, cell_px=16)
            self.assertTrue(torch.allclose(fm_npy.in_focus, expected_in_focus, atol=1e-5))

            p_npz = Path(tmp) / "focus.npz"
            np.savez(
                p_npz,
                in_focus=expected_in_focus.numpy(),
                confidence=expected_conf.numpy(),
                valid=expected_valid.numpy(),
            )
            fm_npz = load_focus_map(p_npz, cell_px=16)
            self.assertTrue(torch.allclose(fm_npz.in_focus, expected_in_focus, atol=1e-5))

    def test_load_focus_map_fails_loudly_on_corrupt_inputs(self) -> None:
        """Rule 4: corrupt, truncated, missing, mismatched, or non-finite payloads must fail loudly."""
        with self.assertRaises((ValueError, RuntimeError)):
            load_focus_map(b"", grid_hw=(2, 2))
        with self.assertRaises((ValueError, RuntimeError)):
            load_focus_map(b"\x00" * 13, grid_hw=(2, 2))
        with self.assertRaises((ValueError, RuntimeError)):
            load_focus_map(b"\x00" * 16, grid_hw=(2, 2))  # expects 32 B
        with self.assertRaises((ValueError, RuntimeError)):
            load_focus_map(b"\x00" * 32, grid_hw=None)  # missing shape
        with self.assertRaises((FileNotFoundError, OSError, ValueError)):
            load_focus_map(r"D:\nonexistent_focus_map_redteam_12345.bin", grid_hw=(2, 2))

        nan_t = torch.tensor([[0.5, float("nan")], [0.2, 0.8]], dtype=torch.float32)
        ok_c = torch.full((2, 2), 0.9, dtype=torch.float32)
        ok_v = torch.ones((2, 2), dtype=torch.bool)
        with self.assertRaises((ValueError, RuntimeError)):
            load_focus_map({"in_focus": nan_t, "confidence": ok_c, "valid": ok_v})

        inf_c = torch.tensor([[0.9, float("inf")], [0.9, 0.9]], dtype=torch.float32)
        with self.assertRaises((ValueError, RuntimeError)):
            load_focus_map({"in_focus": ok_c, "confidence": inf_c, "valid": ok_v})

        with self.assertRaises((ValueError, RuntimeError)):
            load_focus_map(FocusMapData(in_focus=nan_t, confidence=ok_c, valid=ok_v, cell_px=16))

        # Shape mismatch inside FocusMapData
        with self.assertRaises((ValueError, RuntimeError)):
            load_focus_map(
                FocusMapData(in_focus=ok_c, confidence=torch.ones((3, 2)), valid=ok_v, cell_px=16)
            )


# ---------------------------------------------------------------------------
# 2. Motion-blur leakage probe
# ---------------------------------------------------------------------------


class TestMotionBlurLeakageProbe(unittest.TestCase):
    def setUp(self) -> None:
        torch.manual_seed(123)

    def test_vpv_probe_detects_leakage_and_derives_shutter_gate(self) -> None:
        """Variance-matched L=sqrt(12)*sigma_opt directional blur leaks into isotropic kFocusMap v2."""
        _fm_wrap = lambda y_t, sg: compute_vpv_focus_map_v2_ref(y_t, sigma_grain=sg, cell_px=16)
        for angle in (0.0, math.pi / 4.0, math.pi / 2.0):
            rep = probe_focus_motion_blur_leakage(
                focus_map_fn=_fm_wrap,
                test_sigma_opt_px=2.5,
                motion_angle_rad=angle,
                shutter_duty=0.5,
                cell_px=16,
                probe_cells=6,
                device=DEVICE,
            )
            self.assertAlmostEqual(rep.test_blur_len_px, math.sqrt(12.0) * 2.5, places=4)
            vx, vy = rep.test_motion_vec_px
            self.assertAlmostEqual(math.hypot(vx, vy) * 0.5, rep.test_blur_len_px, places=3)
            self.assertGreater(rep.in_focus_sharp, rep.in_focus_optical + 0.3)
            # gradient_anisotropy = |G_par|^2 / (|G_par|^2 + |G_perp|^2): ~0.5 for optical, << 0.5 for motion along v
            self.assertLess(
                rep.gradient_anisotropy_motion,
                rep.gradient_anisotropy_optical - 0.15,
                f"Directional motion blur must suppress parallel gradient share vs isotropic defocus (angle={angle})",
            )
            self.assertTrue(rep.motion_blur_leaks, "VP-V v2 Sobel edge law should flag motion-blur leakage")
            # Derived gate: v_gate = sqrt(3) / tau
            expected_gate = math.sqrt(3.0) / 0.5
            self.assertAlmostEqual(rep.recommended_motion_speed_gate_px, expected_gate, places=3)

        # Shutter-duty scaling check: halving tau doubles safe motion-speed gate.
        rep_short = probe_focus_motion_blur_leakage(
            focus_map_fn=_fm_wrap,
            test_sigma_opt_px=2.5,
            shutter_duty=0.25,
            cell_px=16,
            probe_cells=6,
            device=DEVICE,
        )
        self.assertAlmostEqual(rep_short.recommended_motion_speed_gate_px, math.sqrt(3.0) / 0.25, places=3)

    def test_probe_negative_control_clean_vs_leaking_injected_maps(self) -> None:
        """Negative control: ideal motion-invariant focus map returns motion_blur_leaks=False."""
        def _const_fm(score: float) -> FocusMapData:
            return FocusMapData(
                in_focus=torch.full((4, 4), score, dtype=torch.float32),
                confidence=torch.full((4, 4), 0.95, dtype=torch.float32),
                valid=torch.ones((4, 4), dtype=torch.bool),
                cell_px=16,
            )

        rep_clean = probe_focus_motion_blur_leakage(
            fm_sharp=_const_fm(0.95),
            fm_optical=_const_fm(0.20),
            fm_motion=_const_fm(0.93),
            device=DEVICE,
        )
        self.assertFalse(rep_clean.motion_blur_leaks)
        self.assertLess(rep_clean.leakage_ratio, 0.25)

        rep_leak = probe_focus_motion_blur_leakage(
            fm_sharp=_const_fm(0.95),
            fm_optical=_const_fm(0.20),
            fm_motion=_const_fm(0.25),
            device=DEVICE,
        )
        self.assertTrue(rep_leak.motion_blur_leaks)
        self.assertGreater(rep_leak.leakage_ratio, 0.75)

        # Invalid parameters fail loudly.
        with self.assertRaises((ValueError, RuntimeError)):
            probe_focus_motion_blur_leakage(shutter_duty=0.0, device=DEVICE)
        with self.assertRaises((ValueError, RuntimeError)):
            probe_focus_motion_blur_leakage(test_sigma_opt_px=-1.0, device=DEVICE)


# ---------------------------------------------------------------------------
# 3. Item 11: focus_split & export_front_optical_rim_width
# ---------------------------------------------------------------------------


class TestFocusSplitItem11(unittest.TestCase):
    def setUp(self) -> None:
        torch.manual_seed(2026)

    def test_role_invariant_and_never_outputs_front_behind(self) -> None:
        """Entry #32 hard rule: extra_vote_only, front_behind_opinion is ALWAYS None."""
        in_f = torch.full((4, 8), 0.95, dtype=torch.float32)
        in_f[:, 4:] = 0.05
        conf = torch.full((4, 8), 0.95, dtype=torch.float32)
        valid = torch.ones((4, 8), dtype=torch.bool)
        fm = FocusMapData(in_focus=in_f, confidence=conf, valid=valid, cell_px=16)
        fm_flip = FocusMapData(in_focus=1.0 - in_f, confidence=conf, valid=valid, cell_px=16)

        for cur in (fm, fm_flip):
            out = run_focus_split(
                cur,
                motion_field=torch.zeros((2, 4, 8), dtype=torch.float32),
                motion_blur_leaks=True,
                device=DEVICE,
            )
            self.assertEqual(out.vote_role, "extra_vote_only")
            self.assertIsNone(out.front_behind_opinion)
            self.assertEqual(out.card_form, "cells")
            self.assertGreater(out.card_ms_est, 0.0)
            self.assertTrue(len(out.card_ms_basis) > 0)

    def test_equal_mean_colour_zero_motion_split_and_low_conf_zero(self) -> None:
        """Splits sharp vs blurred confident neighbours (equal mean, zero motion); low conf = 0."""
        h, w, cell = 64, 128, 16
        # High-contrast macro + fine structure so blurred side keeps confidence >= 0.5 while in_focus drops low!
        yy, xx = torch.meshgrid(
            torch.arange(h, dtype=torch.float32, device=DEVICE),
            torch.arange(w, dtype=torch.float32, device=DEVICE),
            indexing="ij",
        )
        macro = 260.0 * torch.sign(
            torch.sin(2.0 * math.pi * (xx + 8.0) / 32.0) * torch.sin(2.0 * math.pi * (yy + 8.0) / 32.0)
        )
        tex = (512.0 + macro + 0.5 * (_make_broadband_texture(h, w, seed=55, mean=0.0, amp=120.0))).clamp(64.0, 960.0)
        blurred = _gaussian_blur_2d(tex, 3.5)
        img = tex.clone()
        img[:, 64:] = blurred[:, 64:]  # Equal mean 512.0, zero motion!
        fm = compute_vpv_focus_map_v2_ref(img, sigma_grain=0.0, cell_px=cell)

        owners = torch.zeros((4, 8), dtype=torch.int64)
        owners[:, 4:] = 1
        out = run_focus_split(
            fm,
            owner_labels=owners,
            motion_field=torch.zeros((2, 4, 8), dtype=torch.float32),
            motion_blur_leaks=True,
            device=DEVICE,
        )
        # Boundary between col 3 and col 4 must fire cleanly.
        self.assertGreater(float(out.split_vote_h[:, 3].mean().item()), 0.25)
        self.assertTrue(bool(out.dual_owner_boundary[:, 3:5].any().item()))
        self.assertIn((0, 1), out.piece_split_votes)
        self.assertGreater(out.piece_split_votes[(0, 1)], 0.25)
        # Uniform interior columns must stay strictly 0.0.
        self.assertEqual(float(out.split_vote_h[:, 0].abs().max().item()), 0.0)
        self.assertEqual(float(out.split_vote_h[:, 6].abs().max().item()), 0.0)

        # Low-confidence plain side MUST produce exact 0.0 vote (with high-conf negative control above).
        conf_low = fm.confidence.clone()
        conf_low[:, 4:] = FOCUS_MIN_CONFIDENCE * 0.5  # 0.15 < 0.30
        fm_low = FocusMapData(in_focus=fm.in_focus, confidence=conf_low, valid=fm.valid, cell_px=cell)
        out_low = run_focus_split(
            fm_low,
            motion_field=torch.zeros((2, 4, 8), dtype=torch.float32),
            device=DEVICE,
        )
        self.assertEqual(float(out_low.split_vote.abs().max().item()), 0.0)
        self.assertEqual(float(out_low.split_vote_h.abs().max().item()), 0.0)
        self.assertEqual(float(out_low.split_vote_v.abs().max().item()), 0.0)

    def test_change_threshold_boundary(self) -> None:
        """Below FOCUS_CHANGE_THRESHOLD (0.25) -> 0 vote; above -> > 0 vote."""
        in_small = torch.full((4, 8), 0.60, dtype=torch.float32)
        in_small[:, 4:] = 0.40  # delta = 0.20 < 0.25
        in_big = torch.full((4, 8), 0.85, dtype=torch.float32)
        in_big[:, 4:] = 0.15  # delta = 0.70 > 0.25
        conf = torch.full((4, 8), 0.95, dtype=torch.float32)
        valid = torch.ones((4, 8), dtype=torch.bool)
        z = torch.zeros((2, 4, 8), dtype=torch.float32)

        out_small = run_focus_split(FocusMapData(in_small, conf, valid, 16), motion_field=z, device=DEVICE)
        out_big = run_focus_split(FocusMapData(in_big, conf, valid, 16), motion_field=z, device=DEVICE)
        self.assertEqual(float(out_small.split_vote.abs().max().item()), 0.0)
        self.assertGreater(float(out_big.split_vote.max().item()), 0.25)

    def test_motion_blur_gate_and_zero_gate_boundary(self) -> None:
        """Fast motion gates vote to 0; motion_speed_gate_px=0.0 MUST gate ANY non-zero motion."""
        in_f = torch.full((4, 8), 0.95, dtype=torch.float32)
        in_f[:, 4:] = 0.05
        fm = FocusMapData(in_f, torch.full((4, 8), 0.95), torch.ones((4, 8), dtype=torch.bool), 16)

        fast_v = torch.zeros((2, 4, 8), dtype=torch.float32)
        fast_v[0] = 10.0  # sigma_mot = 5.0 / sqrt(12) = 1.44 px >= 1.0 px

        out_fast = run_focus_split(fm, motion_field=fast_v, shutter_duty=0.5, motion_blur_leaks=True, device=DEVICE)
        self.assertEqual(float(out_fast.motion_gate.abs().max().item()), 0.0)
        self.assertEqual(float(out_fast.split_vote.abs().max().item()), 0.0)

        # Negative control 1: same fast motion with motion_blur_leaks=False DOES vote.
        out_noleak = run_focus_split(fm, motion_field=fast_v, shutter_duty=0.5, motion_blur_leaks=False, device=DEVICE)
        self.assertGreater(float(out_noleak.split_vote.max().item()), 0.25)

        # Negative control 2: zero motion with motion_blur_leaks=True DOES vote.
        out_static = run_focus_split(
            fm, motion_field=torch.zeros_like(fast_v), shutter_duty=0.5, motion_blur_leaks=True, device=DEVICE
        )
        self.assertGreater(float(out_static.split_vote.max().item()), 0.25)

        # CRITICAL boundary bug check: motion_speed_gate_px=0.0 is falsy in Python!
        # Any non-zero motion (even 0.25 px) MUST be strictly gated to 0.0, NEVER silently disabled!
        slow_v = torch.zeros((2, 4, 8), dtype=torch.float32)
        slow_v[0] = 0.25
        out_zero_gate = run_focus_split(
            fm,
            motion_field=slow_v,
            motion_blur_leaks=True,
            motion_speed_gate_px=0.0,
            device=DEVICE,
        )
        self.assertEqual(
            float(out_zero_gate.motion_gate.abs().max().item()),
            0.0,
            "motion_speed_gate_px=0.0 was silently treated as falsy/disabled!",
        )
        self.assertEqual(
            float(out_zero_gate.split_vote.abs().max().item()),
            0.0,
            "Non-zero motion leaked through motion_speed_gate_px=0.0!",
        )
        # Negative control for slow_v: default gate (~3.46 px) keeps 0.25 px open!
        out_default_gate = run_focus_split(
            fm,
            motion_field=slow_v,
            motion_blur_leaks=True,
            motion_speed_gate_px=None,
            device=DEVICE,
        )
        self.assertGreater(float(out_default_gate.split_vote.max().item()), 0.25)

    def test_motion_leaks_without_motion_field_emits_visible_diagnostic(self) -> None:
        """Rule 4: motion_blur_leaks=True with motion_field=None must NOT silently assume static."""
        in_f = torch.full((4, 8), 0.95, dtype=torch.float32)
        in_f[:, 4:] = 0.05
        fm = FocusMapData(in_f, torch.full((4, 8), 0.95), torch.ones((4, 8), dtype=torch.bool), 16)

        out = run_focus_split(fm, motion_field=None, motion_blur_leaks=True, device=DEVICE)
        diag_text = " ".join(f"{k}={v}" for k, v in out.diagnostics.items()).lower()
        has_visible_flag = (
            ("motion" in diag_text)
            and any(tok in diag_text for tok in ("none", "missing", "unavailable", "ungated", "static", "assume", "false", "no_motion"))
        )
        self.assertTrue(
            has_visible_flag,
            f"Silent assume-static fallback! diagnostics={out.diagnostics!r}",
        )

    def test_export_rim_width_mixed_boundary_cell_with_real_focus_map(self) -> None:
        """Blurred fg in front of sharp bg (boundary INSIDE 16-px cell) must export WIDE rim, not poisoned!"""
        h, w, cell = 96, 128, 16
        x_edge = 56  # Strictly inside cell column 3 ([48, 64))!
        yy, xx = torch.meshgrid(
            torch.arange(h, dtype=torch.float32, device=DEVICE),
            torch.arange(w, dtype=torch.float32, device=DEVICE),
            indexing="ij",
        )
        # Include 1D macro step-edge structure (exact FocusMap.h:18 calibration regime) so blurred fg (sigma=3.5)
        # keeps high confidence and wide optical blur sigma inside interior cells while sharp bg poisons mixed col 3!
        macro_a = 260.0 * torch.sign(torch.sin(2.0 * math.pi * (yy + 8.0) / 32.0))
        tex_a = (512.0 + macro_a + 0.15 * _make_broadband_texture(h, w, seed=7, mean=0.0, amp=120.0)).clamp(64.0, 960.0)
        tex_b = _make_broadband_texture(h, w, seed=19, mean=512.0, amp=200.0)
        front_mask = xx < x_edge
        boundary_mask = (xx >= x_edge - 1) & (xx <= x_edge)

        # Case A: BLURRED foreground shoulder (sigma=3.5) over SHARP background.
        blurred_fg = _gaussian_blur_2d(tex_a, 3.5)
        alpha_soft = _normal_cdf((x_edge - xx) / 3.5)
        scene_blur_fg = alpha_soft * blurred_fg + (1.0 - alpha_soft) * tex_b
        fm_blur_fg = compute_vpv_focus_map_v2_ref(scene_blur_fg, sigma_grain=0.0, cell_px=cell)

        # Verify interior front cells genuinely measure blurred optical focus with high confidence,
        # AND the mixed boundary cell (col 3) actually IS poisoned by the sharp background!
        self.assertGreater(float(fm_blur_fg.confidence[1:-1, 1:3].mean().item()), 0.5)
        mixed_sigma = float(focus_score_to_sigma_px(fm_blur_fg.in_focus[:, 3]).mean().item())
        self.assertLess(
            mixed_sigma,
            2.2,
            f"Test premise failed: mixed cell col 3 should be pulled sharp by background, got {mixed_sigma}",
        )

        rim_blur_fg = export_front_optical_rim_width(
            fm_blur_fg,
            front_mask=front_mask,
            boundary_mask=boundary_mask,
            out_hw=(h, w),
        )
        # Case B: SHARP foreground cheek over BLURRED background (sigma=3.5).
        blurred_bg = _gaussian_blur_2d(tex_b, 3.5)
        scene_sharp_fg = torch.where(front_mask, tex_a, blurred_bg)
        fm_sharp_fg = compute_vpv_focus_map_v2_ref(scene_sharp_fg, sigma_grain=0.0, cell_px=cell)
        rim_sharp_fg = export_front_optical_rim_width(
            fm_sharp_fg,
            front_mask=front_mask,
            boundary_mask=boundary_mask,
            out_hw=(h, w),
        )

        w_blur = float(rim_blur_fg[boundary_mask].median().item())
        w_sharp = float(rim_sharp_fg[boundary_mask].median().item())
        self.assertGreater(
            w_blur,
            4.0,
            f"Blurred foreground rim was poisoned by sharp background inside mixed cell! got {w_blur:.3f} px",
        )
        self.assertLess(
            w_sharp,
            2.5,
            f"Sharp foreground rim unexpectedly wide! got {w_sharp:.3f} px",
        )
        self.assertGreater(w_blur, 2.0 * w_sharp)
        self.assertLessEqual(float(rim_blur_fg.max().item()), MAX_RIM_HALF_WIDTH_PX + 1e-4)

        # In-test negative control: without front_mask, naive boundary cell reading produces a narrower rim!
        rim_naive = export_front_optical_rim_width(
            fm_blur_fg,
            front_mask=None,
            boundary_mask=boundary_mask,
            out_hw=(h, w),
        )
        w_naive = float(rim_naive[boundary_mask].median().item())
        self.assertLess(
            w_naive,
            w_blur - 0.5,
            f"Negative control failed: unmasked mixed cell ({w_naive:.3f}) should be narrower than interior front ({w_blur:.3f})",
        )

    def test_export_rim_width_rejects_or_isolates_nan_and_handles_non_multiple_hw(self) -> None:
        """NaN inside FocusMapData must be rejected or never diffuse into rim width; non-multiple out_hw safe."""
        in_f = torch.full((7, 7), 0.1, dtype=torch.float32)  # blurred -> wide rim
        in_f[2, 2] = float("nan")
        fm_nan = FocusMapData(
            in_focus=in_f,
            confidence=torch.full((7, 7), 0.95, dtype=torch.float32),
            valid=torch.ones((7, 7), dtype=torch.bool),
            cell_px=16,
        )
        h, w = 108, 108  # Non-multiple of 16
        yy, xx = torch.meshgrid(torch.arange(h), torch.arange(w), indexing="ij")
        front_mask = xx < 56
        boundary_mask = xx == 56

        # Pinned M-24 fail-closed contract: corrupt FocusMapData (valid=True, in_focus=NaN) MUST raise ValueError.
        with self.assertRaises(ValueError):
            export_front_optical_rim_width(
                fm_nan, front_mask=front_mask, boundary_mask=boundary_mask, out_hw=(h, w)
            )

        # Companion M-24 contract: properly marked unknown cell (valid=False, confidence=0.0, sigma_px=NaN)
        # MUST NOT raise and MUST return strictly finite rim widths (> 3.5 px on blurred front) on non-multiple out_hw.
        sig_unk = torch.full((7, 7), 3.0, dtype=torch.float32)  # blurred -> wide rim (~5.64 px > 3.5 px)
        sig_unk[2, 2] = float("nan")
        val_unk = torch.ones((7, 7), dtype=torch.bool)
        val_unk[2, 2] = False
        conf_unk = torch.full((7, 7), 0.95, dtype=torch.float32)
        conf_unk[2, 2] = 0.0
        inf_unk = torch.full((7, 7), 0.1, dtype=torch.float32)
        inf_unk[2, 2] = 0.0
        fm_unk = FocusMapData(
            in_focus=inf_unk,
            confidence=conf_unk,
            valid=val_unk,
            cell_px=16,
            sigma_px=sig_unk,
        )
        rim = export_front_optical_rim_width(
            fm_unk, front_mask=front_mask, boundary_mask=boundary_mask, out_hw=(h, w)
        )
        self.assertEqual(tuple(rim.shape), (h, w))
        self.assertTrue(torch.isfinite(rim).all(), "NaN diffused into exported optical rim width!")
        self.assertGreater(
            float(rim[boundary_mask].median().item()),
            3.5,
            "Unknown cell poisoned front interior rim width to narrow/zero!",
        )
        rim_unmasked = export_front_optical_rim_width(fm_unk, front_mask=None, boundary_mask=None, out_hw=(h, w))
        self.assertTrue(torch.isfinite(rim_unmasked).all())
        self.assertEqual(float(rim_unmasked[2 * 16 : 3 * 16, 2 * 16 : 3 * 16].max().item()), 0.0)


# ---------------------------------------------------------------------------
# 4. Item 11b: edge_blur_order
# ---------------------------------------------------------------------------


class TestEdgeBlurOrderItem11b(unittest.TestCase):
    def setUp(self) -> None:
        torch.manual_seed(31415)

    def test_optical_occlusion_law_all_orientations_and_2x2_flip_control(self) -> None:
        """Marshall (1996): edge adopts FRONT blur across 0, 45, 90, 135 deg, luminance & equal-mean."""
        h, w, cell = 96, 96, 16
        for angle_deg in (0.0, 45.0, 90.0, 135.0):
            for eq_mean in (False, True):
                mean_a, mean_b = (512.0, 512.0) if eq_mean else (720.0, 300.0)
                for a_in_front, a_is_sharp in (
                    (True, True),   # A sharp in front of B blurred -> +1
                    (False, True),  # A sharp behind B blurred -> -1
                    (True, False),  # A blurred in front of B sharp -> +1
                    (False, False), # A blurred behind B sharp -> -1
                ):
                    sigma_a = 0.0 if a_is_sharp else 3.5
                    sigma_b = 3.5 if a_is_sharp else 0.0
                    img, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
                        h, w, angle_deg,
                        a_in_front=a_in_front,
                        sigma_a=sigma_a,
                        sigma_b=sigma_b,
                        mean_a=mean_a,
                        mean_b=mean_b,
                        amp_a=180.0,
                        amp_b=180.0,
                        seed_a=41,
                        seed_b=73,
                    )
                    fm = _make_uniform_focus_map(
                        h, w, cell, mask_a,
                        in_focus_a=0.95 if a_is_sharp else 0.05,
                        in_focus_b=0.05 if a_is_sharp else 0.95,
                    )
                    out = run_edge_blur_order(
                        img, mask_a, fm, sigma_grain=1.0,
                        region_b_mask=mask_b,
                        v_a=None, v_b=None,
                        method="both",
                    )
                    expected = 1 if a_in_front else -1
                    ctx = f"angle={angle_deg}, eq_mean={eq_mean}, a_front={a_in_front}, a_sharp={a_is_sharp}"
                    self.assertGreater(out.vote_share, 0.2, f"Expected active vote for {ctx}; abstains={out.abstain_reasons}")
                    nz = out.order_vote[out.order_vote != 0]
                    correct_frac = float((nz == expected).float().mean().item())
                    self.assertGreaterEqual(
                        correct_frac, 0.85,
                        f"Wrong front/behind order for {ctx}: expected={expected}, got frac={correct_frac:.2f}",
                    )
                    # Verify non-boundary interior pixels never emit a vote (sparse outline tiles only).
                    self.assertEqual(int(out.order_vote[~out.boundary_mask].abs().sum().item()), 0)

    def test_gate1_equal_sharpness_abstains(self) -> None:
        """Gate 1: both sides equally sharp OR equally blurred -> abstain 100%."""
        h, w, cell = 96, 96, 16
        for sigma, score in ((0.0, 0.95), (3.5, 0.05)):
            img, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
                h, w, 0.0, a_in_front=True, sigma_a=sigma, sigma_b=sigma,
                mean_a=720.0, mean_b=300.0,
            )
            fm = _make_uniform_focus_map(h, w, cell, mask_a, in_focus_a=score, in_focus_b=score)
            out = run_edge_blur_order(img, mask_a, fm, sigma_grain=1.0, region_b_mask=mask_b)
            self.assertEqual(out.vote_share, 0.0, f"Must abstain when both sigma={sigma}")
            self.assertEqual(int(out.order_vote.abs().sum().item()), 0)
            self.assertGreater(out.abstain_reasons.get("equal_sharpness", 0), 0)

    def test_gate2_low_contrast_abstains_with_negative_control(self) -> None:
        """Gate 2: edge contrast near sigma_grain noise floor abstains; high-contrast control votes."""
        h, w, cell = 96, 96, 16
        sigma_g = 15.0
        # Low-contrast step: total step = 1.5 * sigma_g on nearly flat texture.
        img_low, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=500.0 + 0.75 * sigma_g, mean_b=500.0 - 0.75 * sigma_g,
            amp_a=2.0, amp_b=2.0,
        )
        fm = _make_uniform_focus_map(h, w, cell, mask_a, in_focus_a=0.95, in_focus_b=0.05)
        out_low = run_edge_blur_order(img_low, mask_a, fm, sigma_grain=sigma_g, region_b_mask=mask_b)
        self.assertEqual(out_low.vote_share, 0.0, f"Low-contrast edge must abstain: {out_low.abstain_reasons}")
        self.assertGreater(out_low.abstain_reasons.get("low_contrast", 0), 0)

        # Negative control: exact same sigma_grain, sharp-vs-blurred fm, and edge geometry, high contrast!
        img_hi, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=750.0, mean_b=250.0, amp_a=150.0, amp_b=150.0,
        )
        out_hi = run_edge_blur_order(img_hi, mask_a, fm, sigma_grain=sigma_g, region_b_mask=mask_b)
        self.assertGreater(out_hi.vote_share, 0.25)

    def test_gate3_plain_side_low_confidence_abstains(self) -> None:
        """Gate 3: either side plain / low kFocusMap confidence abstains; high-conf control votes."""
        h, w, cell = 96, 96, 16
        img, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0,
        )
        for ca, cb in ((0.10, 0.95), (0.95, 0.10)):
            fm_plain = _make_uniform_focus_map(
                h, w, cell, mask_a, in_focus_a=0.95, in_focus_b=0.05, conf_a=ca, conf_b=cb
            )
            out_plain = run_edge_blur_order(img, mask_a, fm_plain, sigma_grain=1.0, region_b_mask=mask_b)
            self.assertEqual(out_plain.vote_share, 0.0, f"Plain side (conf={ca},{cb}) must abstain")
            self.assertGreater(out_plain.abstain_reasons.get("plain_side", 0), 0)

        # Negative control: both sides confident -> votes!
        fm_ok = _make_uniform_focus_map(
            h, w, cell, mask_a, in_focus_a=0.95, in_focus_b=0.05, conf_a=0.95, conf_b=0.95
        )
        out_ok = run_edge_blur_order(img, mask_a, fm_ok, sigma_grain=1.0, region_b_mask=mask_b)
        self.assertGreater(out_ok.vote_share, 0.25)

    def test_gate4_motion_blur_perp_abstains_parallel_votes_slow_quadrature(self) -> None:
        """Gate 4: fast perp race motion abstains 100%; parallel motion votes; slow perp subtracted."""
        h, w, cell = 96, 96, 16
        # Vertical edge (normal=(1,0)), A sharp in front, B blurred.
        img_race, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0,
            motion_vec_px=(16.0, 0.0), shutter_duty=0.5,
        )
        fm = _make_uniform_focus_map(h, w, cell, mask_a, in_focus_a=0.95, in_focus_b=0.05)

        def _cflow(vx: float, vy: float) -> torch.Tensor:
            f = torch.zeros((2, h, w), dtype=torch.float32, device=DEVICE)
            f[0] = vx
            f[1] = vy
            return f

        # Fast perpendicular motion on A OR on B must abstain 100%!
        for va, vb in (
            (_cflow(16.0, 0.0), _cflow(0.0, 0.0)),
            (_cflow(0.0, 0.0), _cflow(16.0, 0.0)),
        ):
            out_race = run_edge_blur_order(
                img_race, mask_a, fm, sigma_grain=1.0,
                region_b_mask=mask_b, v_a=va, v_b=vb, shutter_duty=0.5, apply_motion_gate=True,
            )
            self.assertEqual(out_race.vote_share, 0.0, f"Fast race motion must abstain: {out_race.abstain_reasons}")
            self.assertEqual(int(out_race.order_vote.abs().sum().item()), 0)
            self.assertGreater(out_race.abstain_reasons.get("motion_blur_across_edge", 0), 0)

        # Negative control: disabling apply_motion_gate on the exact same race frame DOES vote (and gets fooled!).
        out_ungated = run_edge_blur_order(
            img_race, mask_a, fm, sigma_grain=1.0,
            region_b_mask=mask_b,
            v_a=_cflow(16.0, 0.0), v_b=_cflow(0.0, 0.0),
            shutter_duty=0.5, apply_motion_gate=False,
        )
        self.assertGreater(out_ungated.vote_share, 0.2, "Negative control: ungated race frame should produce votes")

        # Fast PARALLEL motion (v . n == 0) must STILL vote accurately!
        img_par, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0,
            motion_vec_px=(0.0, 16.0), shutter_duty=0.5,
        )
        out_par = run_edge_blur_order(
            img_par, mask_a, fm, sigma_grain=1.0,
            region_b_mask=mask_b,
            v_a=_cflow(0.0, 16.0), v_b=_cflow(0.0, 0.0),
            shutter_duty=0.5, apply_motion_gate=True,
        )
        self.assertGreater(out_par.vote_share, 0.2, f"Parallel motion (v.n=0) must still vote: {out_par.abstain_reasons}")
        nz_par = out_par.order_vote[out_par.order_vote != 0]
        self.assertGreaterEqual(float((nz_par == 1).float().mean().item()), 0.85)

        # 45-deg diagonal edge: perp=(16,16)/sqrt(2) abstains, parallel=(16,-16)/sqrt(2) votes!
        s = 16.0 / math.sqrt(2.0)
        img_d_perp, ma_d, mb_d, _ = _make_marshall_occlusion_edge(
            h, w, 45.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0,
            motion_vec_px=(s, s), shutter_duty=0.5,
        )
        fm_d = _make_uniform_focus_map(h, w, cell, ma_d, in_focus_a=0.95, in_focus_b=0.05)
        out_dp = run_edge_blur_order(
            img_d_perp, ma_d, fm_d, sigma_grain=1.0, region_b_mask=mb_d,
            v_a=_cflow(s, s), v_b=_cflow(0.0, 0.0), shutter_duty=0.5,
        )
        self.assertEqual(out_dp.vote_share, 0.0)
        img_d_par, ma_d, mb_d, _ = _make_marshall_occlusion_edge(
            h, w, 45.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0,
            motion_vec_px=(s, -s), shutter_duty=0.5,
        )
        out_dpar = run_edge_blur_order(
            img_d_par, ma_d, fm_d, sigma_grain=1.0, region_b_mask=mb_d,
            v_a=_cflow(s, -s), v_b=_cflow(0.0, 0.0), shutter_duty=0.5,
        )
        self.assertGreater(out_dpar.vote_share, 0.2)

        # Slow perpendicular motion: subtracted in quadrature, still votes accurately for sharp front!
        img_slow, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0,
            motion_vec_px=(3.0, 0.0), shutter_duty=0.5,  # L=1.5 px, sigma_mot=0.43 px < gap
        )
        out_slow = run_edge_blur_order(
            img_slow, mask_a, fm, sigma_grain=1.0, region_b_mask=mask_b,
            v_a=_cflow(3.0, 0.0), v_b=_cflow(3.0, 0.0),
            shutter_duty=0.5, apply_motion_gate=True,
        )
        self.assertGreater(out_slow.vote_share, 0.2, f"Slow perp motion should vote: {out_slow.abstain_reasons}")
        nz_slow = out_slow.order_vote[out_slow.order_vote != 0]
        self.assertGreaterEqual(float((nz_slow == 1).float().mean().item()), 0.85)

    def test_scale_invariance_01_255_1023_and_nan_guard(self) -> None:
        """Exact scale invariance across [0,1], [0,255], [0,1023] float inputs + NaN safety."""
        h, w, cell = 96, 96, 16
        img_1023, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=700.0, mean_b=300.0,
        )
        img_01 = img_1023 / 1023.0
        img_255 = img_01 * 255.0
        fm = _make_uniform_focus_map(h, w, cell, mask_a, in_focus_a=0.95, in_focus_b=0.05)

        o1 = run_edge_blur_order(img_01, mask_a, fm, sigma_grain=1.0 / 1023.0, region_b_mask=mask_b)
        o255 = run_edge_blur_order(img_255, mask_a, fm, sigma_grain=255.0 / 1023.0, region_b_mask=mask_b)
        o1023 = run_edge_blur_order(img_1023, mask_a, fm, sigma_grain=1.0, region_b_mask=mask_b)

        self.assertGreater(o1.vote_share, 0.2)
        self.assertTrue(torch.equal(o1.order_vote, o1023.order_vote))
        self.assertTrue(torch.equal(o255.order_vote, o1023.order_vote))
        self.assertTrue(torch.allclose(o1.sigma_edge, o1023.sigma_edge, atol=1e-3, equal_nan=True))
        self.assertTrue(torch.allclose(o255.sigma_edge, o1023.sigma_edge, atol=1e-3, equal_nan=True))

        # Non-multiple geometry check (H=108, W=108, edge near right side x=88 -> col 5).
        hm, wm = 108, 108
        im_m, ma_m, mb_m, _ = _make_marshall_occlusion_edge(
            hm, wm, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0, center=(88.0, 54.0),
        )
        fm_m = _make_uniform_focus_map(hm, wm, cell, ma_m, in_focus_a=0.95, in_focus_b=0.05)
        om = run_edge_blur_order(im_m, ma_m, fm_m, sigma_grain=1.0, region_b_mask=mb_m)
        self.assertEqual(tuple(om.order_vote.shape), (hm, wm))
        self.assertGreater(om.vote_share, 0.15)

        # Verify all three estimator modes populate finite edge blur estimates and vote accurately.
        for meth in ("zhuo_sim", "elder_zucker", "both"):
            o_m = run_edge_blur_order(
                img_1023, mask_a, fm, sigma_grain=1.0, region_b_mask=mask_b, method=meth
            )
            self.assertGreater(o_m.vote_share, 0.2, f"method={meth} failed to vote")
            nz_m = o_m.order_vote[o_m.order_vote != 0]
            self.assertGreaterEqual(float((nz_m == 1).float().mean().item()), 0.85, f"method={meth} wrong sign")
            if meth in ("zhuo_sim", "both"):
                self.assertTrue(torch.isfinite(o_m.sigma_edge_zs[o_m.order_vote != 0]).all())
            if meth in ("elder_zucker", "both"):
                self.assertTrue(torch.isfinite(o_m.sigma_edge_ez[o_m.order_vote != 0]).all())

        # Pinned M-24 NaN/±Inf isolation contract: localized non-finite pixel in Y_full MUST NOT raise
        # and MUST unconditionally return strictly finite votes, confidence, and voted sigma_edge while clean tiles vote.
        for bad_val in (float("nan"), float("inf"), float("-inf")):
            img_bad = img_1023.clone()
            img_bad[48, 48] = bad_val
            o_bad = run_edge_blur_order(img_bad, mask_a, fm, sigma_grain=1.0, region_b_mask=mask_b)
            self.assertTrue(torch.isfinite(o_bad.order_confidence).all(), f"Non-finite order_confidence for {bad_val}")
            self.assertTrue(torch.isfinite(o_bad.order_vote.float()).all(), f"Non-finite order_vote for {bad_val}")
            voted_bad = o_bad.order_vote != 0
            self.assertTrue(bool(voted_bad.any()), f"Localized {bad_val} pixel suppressed all clean tiles from voting!")
            self.assertTrue(
                torch.isfinite(o_bad.sigma_edge[voted_bad]).all(),
                f"Non-finite sigma_edge on voted pixels for {bad_val}",
            )
            self.assertGreaterEqual(
                float((o_bad.order_vote[voted_bad] == 1).float().mean().item()),
                0.85,
                f"Localized {bad_val} pixel corrupted clean-tile vote sign!",
            )


# ---------------------------------------------------------------------------
# 5. Item 11c: sharp_pixel
# ---------------------------------------------------------------------------


class TestSharpPixelItem11c(unittest.TestCase):
    def setUp(self) -> None:
        torch.manual_seed(9001)

    def _make_strand_scene(
        self,
        *,
        h: int = 80,
        w: int = 96,
        cell: int = 16,
        a_sharp: bool = True,
        strand_brightness: float = 260.0,
        motion_dx: float = 0.0,
    ) -> tuple[torch.Tensor, torch.Tensor, torch.Tensor, FocusMapData]:
        """Flat blurred background + sharp side with a 1-px bright fine strand crossing the strip."""
        yy, xx = torch.meshgrid(
            torch.arange(h, dtype=torch.float32, device=DEVICE),
            torch.arange(w, dtype=torch.float32, device=DEVICE),
            indexing="ij",
        )
        x_edge = 48
        mask_a = xx < x_edge
        mask_b = ~mask_a
        img = torch.full((h, w), 320.0, dtype=torch.float32, device=DEVICE)

        # Long crisp horizontal + diagonal 1-px hair strands inside outline strip [40..56].
        _draw_segment(img, 42, 24, 54, 24, 320.0 + strand_brightness, thickness=1)
        _draw_segment(img, 43, 46, 54, 57, 320.0 - strand_brightness, thickness=1)  # dark lash!
        if motion_dx != 0.0:
            img = _box_motion_blur_2d(img, motion_dx, 0.0)

        fm = _make_uniform_focus_map(
            h, w, cell, mask_a,
            in_focus_a=0.95 if a_sharp else 0.05,
            in_focus_b=0.05 if a_sharp else 0.95,
        )
        return img, mask_a, mask_b, fm

    def test_connected_strands_vote_for_sharp_side_and_flip_cleanly(self) -> None:
        """Connected 1-2 px bright & dark strands (>=5 px) inside strip vote strictly for SHARP side."""
        for a_sharp in (True, False):
            img, mask_a, mask_b, fm = self._make_strand_scene(a_sharp=a_sharp)
            out = run_sharp_pixel(
                img, mask_a, fm, sigma_grain=2.0,
                region_b_mask=mask_b, strip_radius_px=8, min_connected_px=SHARP_PIXEL_MIN_CONNECTED,
            )
            self.assertGreater(out.vote_share, 0.0, f"Expected strand votes (a_sharp={a_sharp})")
            nz = out.owner_vote[out.owner_vote != 0]
            expected_owner = 1 if a_sharp else -1
            self.assertGreaterEqual(
                float((nz == expected_owner).float().mean().item()),
                0.95,
                f"Strands must vote for SHARP side ({expected_owner}), got {nz.unique(return_counts=True)}",
            )
            # Every voted pixel must sit inside the outline strip and meet >= min_connected_px.
            self.assertEqual(int(out.owner_vote[~out.outline_strip_mask].abs().sum().item()), 0)
            self.assertGreaterEqual(int(out.connected_size[out.owner_vote != 0].min().item()), SHARP_PIXEL_MIN_CONNECTED)

    def test_isolated_1_to_4_px_clusters_rejected_with_negative_control(self) -> None:
        """1, 2, 3, and 4 px isolated clusters MUST be rejected; min_connected_px=1 negative control fires."""
        h, w, cell = 80, 96, 16
        yy, xx = torch.meshgrid(
            torch.arange(h, dtype=torch.float32, device=DEVICE),
            torch.arange(w, dtype=torch.float32, device=DEVICE),
            indexing="ij",
        )
        mask_a = xx < 48
        mask_b = ~mask_a
        img = torch.full((h, w), 320.0, dtype=torch.float32, device=DEVICE)
        # 1-px dot
        img[14, 51] = 650.0
        # 2-px pair
        img[26, 51:53] = 650.0
        # 3-px L-cluster
        img[38, 51:53] = 650.0
        img[39, 51] = 650.0
        # 4-px short dash
        img[52, 50:54] = 650.0

        fm = _make_uniform_focus_map(h, w, cell, mask_a, in_focus_a=0.95, in_focus_b=0.05)

        out_gated = run_sharp_pixel(img, mask_a, fm, sigma_grain=2.0, region_b_mask=mask_b, min_connected_px=5)
        self.assertEqual(
            int(out_gated.owner_vote.abs().sum().item()),
            0,
            "Isolated 1-4 px clusters must be rejected when min_connected_px=5!",
        )

        # In-test negative control 1: setting min_connected_px=1 proves clusters genuinely trigger ridge detection!
        out_ungated = run_sharp_pixel(img, mask_a, fm, sigma_grain=2.0, region_b_mask=mask_b, min_connected_px=1)
        self.assertGreater(
            int(out_ungated.owner_vote.abs().sum().item()),
            0,
            "Negative control failed: clusters were invisible even with min_connected_px=1",
        )

        # In-test negative control 2: adding a 10-px connected strand alongside the 1-4 px clusters votes ONLY on the strand!
        _draw_segment(img, 44, 68, 54, 68, 650.0, thickness=1)
        out_mixed = run_sharp_pixel(img, mask_a, fm, sigma_grain=2.0, region_b_mask=mask_b, min_connected_px=5)
        self.assertEqual(int(out_mixed.owner_vote[:60, :].abs().sum().item()), 0, "1-4 px clusters leaked!")
        self.assertGreater(int(out_mixed.owner_vote[62:74, :].abs().sum().item()), 0, "10-px strand missed!")

    def test_pure_film_grain_rejected_with_sigma_grain_zero_negative_control(self) -> None:
        """Pure Gaussian grain MUST be rejected with real sigma_grain; sigma_grain=0 leaks false votes."""
        h, w, cell = 80, 96, 16
        g = torch.Generator(device=DEVICE)
        g.manual_seed(808)
        sigma_g = 12.0
        img = 512.0 + sigma_g * torch.randn((h, w), generator=g)
        xx = torch.arange(w).view(1, w).expand(h, w)
        mask_a = xx < 48
        mask_b = ~mask_a
        fm = _make_uniform_focus_map(h, w, cell, mask_a, in_focus_a=0.95, in_focus_b=0.05)

        out_gated = run_sharp_pixel(img, mask_a, fm, sigma_grain=sigma_g, region_b_mask=mask_b)
        self.assertEqual(
            int(out_gated.owner_vote.abs().sum().item()),
            0,
            "Pure Gaussian film grain must NOT produce sharp_pixel hair votes!",
        )

        # In-test negative control: disabling grain floor (sigma_grain=0) leaks false votes on the exact same noise!
        out_ungated = run_sharp_pixel(img, mask_a, fm, sigma_grain=0.0, region_b_mask=mask_b)
        self.assertGreater(
            int(out_ungated.owner_vote.abs().sum().item()),
            0,
            "Negative control failed: grain hazard did not trigger when sigma_grain=0",
        )

    def test_monotonic_step_edge_not_voted_as_strand(self) -> None:
        """Two-sided ridge prominence must yield zero votes on a clean monotonic step edge."""
        h, w, cell = 80, 96, 16
        xx = torch.arange(w, dtype=torch.float32).view(1, w).expand(h, w)
        mask_a = xx < 48
        mask_b = ~mask_a
        img = torch.where(mask_a, torch.tensor(750.0), torch.tensor(250.0))
        fm = _make_uniform_focus_map(h, w, cell, mask_a, in_focus_a=0.95, in_focus_b=0.05)
        out = run_sharp_pixel(img, mask_a, fm, sigma_grain=1.0, region_b_mask=mask_b)
        self.assertEqual(
            int(out.owner_vote.abs().sum().item()),
            0,
            "Clean monotonic step edge was falsely voted as a fine hair strand!",
        )

    def test_abstention_equal_sharpness_and_plain_side(self) -> None:
        """Abstains when both sides equally sharp, both equally blurred, or either side low confidence."""
        img, mask_a, mask_b, _ = self._make_strand_scene(a_sharp=True)
        for fa, fb, ca, cb in (
            (0.95, 0.95, 0.95, 0.95),  # equally sharp
            (0.05, 0.05, 0.95, 0.95),  # equally blurred
            (0.95, 0.05, 0.10, 0.95),  # side A plain
            (0.95, 0.05, 0.95, 0.10),  # side B plain
        ):
            fm = _make_uniform_focus_map(
                80, 96, 16, mask_a, in_focus_a=fa, in_focus_b=fb, conf_a=ca, conf_b=cb
            )
            out = run_sharp_pixel(img, mask_a, fm, sigma_grain=2.0, region_b_mask=mask_b)
            self.assertEqual(out.vote_share, 0.0, f"Must abstain for ({fa},{fb},{ca},{cb})")
            self.assertEqual(int(out.owner_vote.abs().sum().item()), 0)

    def test_scale_invariance_01_255_1023(self) -> None:
        """Exact scale invariance across [0,1], [0,255], [0,1023] float inputs."""
        img_1023, mask_a, mask_b, fm = self._make_strand_scene(a_sharp=True)
        img_01 = img_1023 / 1023.0
        img_255 = img_01 * 255.0

        o1 = run_sharp_pixel(img_01, mask_a, fm, sigma_grain=2.0 / 1023.0, region_b_mask=mask_b)
        o255 = run_sharp_pixel(img_255, mask_a, fm, sigma_grain=2.0 * 255.0 / 1023.0, region_b_mask=mask_b)
        o1023 = run_sharp_pixel(img_1023, mask_a, fm, sigma_grain=2.0, region_b_mask=mask_b)

        self.assertGreater(o1.vote_share, 0.0)
        self.assertTrue(torch.equal(o1.owner_vote, o1023.owner_vote))
        self.assertTrue(torch.equal(o255.owner_vote, o1023.owner_vote))
        self.assertTrue(torch.equal(o1.connected_size, o1023.connected_size))

        # Non-multiple geometry check for sharp_pixel (H=108, W=108, cell=16; strand near right edge col 5).
        hm, wm = 108, 108
        xx_m = torch.arange(wm, dtype=torch.float32).view(1, wm).expand(hm, wm)
        ma_m = xx_m < 92
        mb_m = ~ma_m
        img_m = torch.full((hm, wm), 320.0, dtype=torch.float32, device=DEVICE)
        _draw_segment(img_m, 86, 54, 98, 54, 680.0, thickness=1)
        fm_m = _make_uniform_focus_map(hm, wm, 16, ma_m, in_focus_a=0.95, in_focus_b=0.05)
        om = run_sharp_pixel(img_m, ma_m, fm_m, sigma_grain=2.0, region_b_mask=mb_m)
        self.assertEqual(tuple(om.owner_vote.shape), (hm, wm))
        self.assertGreater(int(om.owner_vote.abs().sum().item()), 0)
        self.assertGreaterEqual(float((om.owner_vote[om.owner_vote != 0] == 1).float().mean().item()), 0.95)

    def test_entry33_race_motion_blur_abstention_api_and_image_guard(self) -> None:
        """Entry #33 & Literature Sec. 8: sharp_pixel MUST support & enforce race / motion-blur abstention."""
        # Angle A: API contract must expose motion-blur / race abstention inputs (just like edge_blur_order).
        params = set(inspect.signature(run_sharp_pixel).parameters.keys())
        motion_params = params & {
            "v_a",
            "v_b",
            "motion_field",
            "motion_speed",
            "shutter_duty",
            "apply_motion_gate",
            "motion_blur_leaks",
            "motion_speed_gate_px",
            "race_guard",
        }
        self.assertTrue(
            bool(motion_params),
            f"Entry #33 requires race/motion-blur abstention on sharp_pixel, "
            f"but signature exposes NO motion/race parameters: {sorted(params)}",
        )

        # Angle B: runtime behavioral + negative-control checks on a crisp static vertical hair strand.
        h, w, cell = 80, 96, 16
        yy, xx = torch.meshgrid(
            torch.arange(h, dtype=torch.float32, device=DEVICE),
            torch.arange(w, dtype=torch.float32, device=DEVICE),
            indexing="ij",
        )
        mask_a = xx < 48
        mask_b = ~mask_a
        fm = _make_uniform_focus_map(h, w, cell, mask_a, in_focus_a=0.95, in_focus_b=0.05)

        img_hair = torch.full((h, w), 320.0, dtype=torch.float32, device=DEVICE)
        _draw_segment(img_hair, 51, 20, 51, 56, 680.0, thickness=1)

        def _cflow(vx: float, vy: float) -> torch.Tensor:
            f = torch.zeros((2, h, w), dtype=torch.float32, device=DEVICE)
            f[0] = vx
            f[1] = vy
            return f

        def _motion_abstain_count(reasons: dict) -> int:
            return sum(
                v
                for k, v in reasons.items()
                if any(tok in k.lower() for tok in ("motion", "race", "speed", "blur"))
            )

        # Static baseline: crisp vertical hair strand votes accurately for sharp side A.
        out_static = run_sharp_pixel(img_hair, mask_a, fm, sigma_grain=2.0, region_b_mask=mask_b)
        self.assertGreater(
            int(out_static.owner_vote.abs().sum().item()),
            SHARP_PIXEL_MIN_CONNECTED,
            "Baseline failed: crisp static vertical hair strand did not vote",
        )
        nz_static = out_static.owner_vote[out_static.owner_vote != 0]
        self.assertGreaterEqual(
            float((nz_static == 1).float().mean().item()),
            0.95,
            "Baseline failed: static hair strand must vote >= 95% for sharp side A",
        )

        # Fast race motion on A OR on B (12 full px, shutter_duty=0.5) MUST abstain 100%.
        for label, va, vb in (
            ("v_a=(12,0)", _cflow(12.0, 0.0), _cflow(0.0, 0.0)),
            ("v_b=(12,0)", _cflow(0.0, 0.0), _cflow(12.0, 0.0)),
        ):
            out_fast = run_sharp_pixel(
                img_hair,
                mask_a,
                fm,
                sigma_grain=2.0,
                region_b_mask=mask_b,
                v_a=va,
                v_b=vb,
                shutter_duty=0.5,
                apply_motion_gate=True,
            )
            self.assertEqual(
                int(out_fast.owner_vote.abs().sum().item()),
                0,
                f"Fast race motion ({label}) must abstain 100%; reasons={out_fast.abstain_reasons}",
            )
            self.assertEqual(out_fast.vote_share, 0.0)
            self.assertGreater(
                _motion_abstain_count(out_fast.abstain_reasons),
                0,
                f"Expected motion/race abstain reason > 0 for {label}; got {out_fast.abstain_reasons}",
            )

        # Mandatory same-input negative control: exact same crisp hair + v_a=(12,0) with gate OFF votes.
        out_ungated = run_sharp_pixel(
            img_hair,
            mask_a,
            fm,
            sigma_grain=2.0,
            region_b_mask=mask_b,
            v_a=_cflow(12.0, 0.0),
            v_b=_cflow(0.0, 0.0),
            shutter_duty=0.5,
            apply_motion_gate=False,
        )
        self.assertGreater(
            int(out_ungated.owner_vote.abs().sum().item()),
            SHARP_PIXEL_MIN_CONNECTED,
            "Negative control failed: apply_motion_gate=False should allow voting on same input",
        )

        # Slow motion pass control: v_a=(1,0) -> sigma_mot = 0.5/sqrt(12) = 0.144 px << 0.5 px still votes.
        out_slow = run_sharp_pixel(
            img_hair,
            mask_a,
            fm,
            sigma_grain=2.0,
            region_b_mask=mask_b,
            v_a=_cflow(1.0, 0.0),
            v_b=_cflow(0.0, 0.0),
            shutter_duty=0.5,
            apply_motion_gate=True,
        )
        self.assertGreater(
            int(out_slow.owner_vote.abs().sum().item()),
            SHARP_PIXEL_MIN_CONNECTED,
            f"Slow motion control (1 px) should still vote; reasons={out_slow.abstain_reasons}",
        )
        nz_slow = out_slow.owner_vote[out_slow.owner_vote != 0]
        self.assertGreaterEqual(
            float((nz_slow == 1).float().mean().item()),
            0.95,
            "Slow motion control (1 px) must still vote >= 95% for sharp side A",
        )

        # Falsy boundary motion_speed_gate_px=0.0: nonzero (0.25, 0) abstains; zero (0, 0) still votes.
        out_gate0_moving = run_sharp_pixel(
            img_hair,
            mask_a,
            fm,
            sigma_grain=2.0,
            region_b_mask=mask_b,
            v_a=_cflow(0.25, 0.0),
            v_b=_cflow(0.0, 0.0),
            shutter_duty=0.5,
            apply_motion_gate=True,
            motion_speed_gate_px=0.0,
        )
        self.assertEqual(
            int(out_gate0_moving.owner_vote.abs().sum().item()),
            0,
            f"motion_speed_gate_px=0.0 must abstain on v_a=(0.25,0); reasons={out_gate0_moving.abstain_reasons}",
        )
        self.assertEqual(out_gate0_moving.vote_share, 0.0)

        out_gate0_still = run_sharp_pixel(
            img_hair,
            mask_a,
            fm,
            sigma_grain=2.0,
            region_b_mask=mask_b,
            v_a=_cflow(0.0, 0.0),
            v_b=_cflow(0.0, 0.0),
            shutter_duty=0.5,
            apply_motion_gate=True,
            motion_speed_gate_px=0.0,
        )
        self.assertGreater(
            int(out_gate0_still.owner_vote.abs().sum().item()),
            SHARP_PIXEL_MIN_CONNECTED,
            "motion_speed_gate_px=0.0 must still vote when flow is exactly (0, 0)",
        )

        # motion_unit="half_px" scaling: (6.0, 0.0) half-px == 12.0 full-px -> MUST abstain 100%.
        out_half_px = run_sharp_pixel(
            img_hair,
            mask_a,
            fm,
            sigma_grain=2.0,
            region_b_mask=mask_b,
            v_a=_cflow(6.0, 0.0),
            v_b=_cflow(0.0, 0.0),
            shutter_duty=0.5,
            apply_motion_gate=True,
            motion_unit="half_px",
        )
        self.assertEqual(
            int(out_half_px.owner_vote.abs().sum().item()),
            0,
            f"motion_unit='half_px' v_a=(6,0) (=12 full-px) must abstain 100%; reasons={out_half_px.abstain_reasons}",
        )
        self.assertEqual(out_half_px.vote_share, 0.0)
        self.assertGreater(
            _motion_abstain_count(out_half_px.abstain_reasons),
            0,
            f"Expected motion/race abstain reason > 0 for half_px scaling; got {out_half_px.abstain_reasons}",
        )

        # Non-finite flow safety: NaN / Inf on half the strip -> finite outputs & affected half abstains.
        for bad_val in (float("nan"), float("inf")):
            v_a_nf = _cflow(0.0, 0.0)
            v_a_nf[:, : h // 2, :] = bad_val
            out_nf = run_sharp_pixel(
                img_hair,
                mask_a,
                fm,
                sigma_grain=2.0,
                region_b_mask=mask_b,
                v_a=v_a_nf,
                v_b=_cflow(0.0, 0.0),
                shutter_duty=0.5,
                apply_motion_gate=True,
            )
            self.assertTrue(
                torch.isfinite(out_nf.owner_vote.float()).all(),
                f"Non-finite value leaked into owner_vote for flow={bad_val}",
            )
            self.assertTrue(
                torch.isfinite(out_nf.vote_confidence).all(),
                f"Non-finite value leaked into vote_confidence for flow={bad_val}",
            )
            self.assertEqual(
                int(out_nf.owner_vote[: h // 2, :].abs().sum().item()),
                0,
                f"Pixels with non-finite flow ({bad_val}) must abstain cleanly",
            )

    def test_entry33_motion_blurred_hair_strands_must_abstain(self) -> None:
        """Section 8: motion-blurred fine hair in a race (v=12 px, tau=0.5 -> L=6 px) must NOT vote."""
        # Static negative control: crisp 1-px vertical strand (perpendicular to horizontal race velocity).
        h, w, cell = 80, 96, 16
        yy, xx = torch.meshgrid(
            torch.arange(h, dtype=torch.float32, device=DEVICE),
            torch.arange(w, dtype=torch.float32, device=DEVICE),
            indexing="ij",
        )
        mask_a = xx < 48
        mask_b = ~mask_a
        fm = _make_uniform_focus_map(h, w, cell, mask_a, in_focus_a=0.95, in_focus_b=0.05)

        img_static = torch.full((h, w), 320.0, dtype=torch.float32, device=DEVICE)
        _draw_segment(img_static, 51, 20, 51, 56, 680.0, thickness=1)  # crisp vertical hair strand
        out_static = run_sharp_pixel(img_static, mask_a, fm, sigma_grain=2.0, region_b_mask=mask_b)
        self.assertGreater(
            int(out_static.owner_vote.abs().sum().item()),
            SHARP_PIXEL_MIN_CONNECTED,
            "Negative control failed: crisp static vertical hair strand was not detected",
        )

        # Race scenario: same vertical hair smeared horizontally by v=12 px, shutter_duty=0.5 (L=6 px)!
        img_race = _box_motion_blur_2d(img_static, dx=6.0, dy=0.0)
        out_race = run_sharp_pixel(img_race, mask_a, fm, sigma_grain=2.0, region_b_mask=mask_b)
        self.assertEqual(
            int(out_race.owner_vote.abs().sum().item()),
            0,
            "Motion-blurred race hair (L=6 px box blur) produced false sharp_pixel votes!",
        )


# ---------------------------------------------------------------------------
# 6. Switch card metadata
# ---------------------------------------------------------------------------


class TestSwitchCards(unittest.TestCase):
    def test_switch_cards_metadata_and_unknown_lookup(self) -> None:
        """Entry #23 card metadata for focus_split, edge_blur_order, sharp_pixel."""
        expected_forms = {
            "focus_split": "cells",
            "edge_blur_order": "outline tiles",
            "sharp_pixel": "outline tiles",
        }
        for name, form in expected_forms.items():
            self.assertIn(name, SWITCH_CARDS)
            card = get_switch_card(name)
            self.assertEqual(card.name, name)
            self.assertEqual(card.station, 3)
            self.assertEqual(card.card_form, form)
            self.assertGreater(card.card_ms_est, 0.0)
            self.assertTrue(card.card_ms_basis.strip())
            self.assertTrue(len(card.literature_sources) >= 1)
            self.assertTrue(card.primary_text_status.strip())

        with self.assertRaises(KeyError):
            get_switch_card("nonexistent_switch_redteam")


# ---------------------------------------------------------------------------
# 7. Entry #34: Standalone edge_blur_order (focus_map=None)
# ---------------------------------------------------------------------------


class TestEdgeBlurOrderStandaloneEntry34(unittest.TestCase):
    """Adversarial Red-Team tests for Entry #34 standalone edge_blur_order (focus_map=None).

    Entry #34 specifies that when the focus map is too poor, edge_blur_order (11b)
    goes ahead alone without a focus map by measuring both sides beside the outline,
    visibly reporting standalone/map-free execution (Rule 4), and keeping all four
    mandatory Entry #33 abstention gates intact.
    """

    def setUp(self) -> None:
        torch.manual_seed(34034)

    def _assert_standalone_diagnostic(self, diagnostics: dict) -> None:
        """Rule 4: standalone focus_map=None must NOT be a silent fallback."""
        self.assertIsInstance(diagnostics, dict)
        self.assertTrue(
            bool(diagnostics),
            "Rule 4 violation: standalone focus_map=None emitted empty diagnostics",
        )
        diag_text = " ".join(f"{k}={v}" for k, v in diagnostics.items()).lower()
        has_context = any(
            tok in diag_text for tok in ("focus", "map", "standalone", "mode", "side", "source")
        )
        has_standalone_signal = any(
            tok in diag_text
            for tok in (
                "standalone",
                "map_free",
                "map-free",
                "no_map",
                "no_focus_map",
                "without_map",
                "focus_map=none",
                "focus_map_present=false",
                "used_focus_map=false",
                "has_focus_map=false",
                "local_side",
                "beside_outline",
                "self_measured",
                "from_image",
                "image_only",
                "direct",
            )
        )
        self.assertTrue(
            has_context and has_standalone_signal,
            f"Rule 4 violation: standalone focus_map=None lacks visible standalone/map-free "
            f"diagnostic; diagnostics={diagnostics!r}",
        )

    def test_standalone_optical_occlusion_law_all_orientations_and_2x2_flip_control(self) -> None:
        """Standalone focus_map=None: 0/45/90/135 deg, luminance & equal-mean, 2x2 flip control."""
        h, w = 96, 96
        for angle_deg in (0.0, 45.0, 90.0, 135.0):
            for eq_mean in (False, True):
                mean_a, mean_b = (512.0, 512.0) if eq_mean else (720.0, 300.0)
                for a_in_front, a_is_sharp in (
                    (True, True),    # A sharp in front of B blurred -> +1
                    (False, True),   # A sharp behind B blurred -> -1
                    (True, False),   # A blurred in front of B sharp -> +1
                    (False, False),  # A blurred behind B sharp -> -1
                ):
                    sigma_a = 0.0 if a_is_sharp else 3.5
                    sigma_b = 3.5 if a_is_sharp else 0.0
                    img, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
                        h, w, angle_deg,
                        a_in_front=a_in_front,
                        sigma_a=sigma_a,
                        sigma_b=sigma_b,
                        mean_a=mean_a,
                        mean_b=mean_b,
                        amp_a=180.0,
                        amp_b=180.0,
                        seed_a=41,
                        seed_b=73,
                    )
                    out = run_edge_blur_order(
                        img, mask_a, None, sigma_grain=1.0,
                        region_b_mask=mask_b,
                        v_a=None, v_b=None,
                        method="both",
                    )
                    expected = 1 if a_in_front else -1
                    ctx = f"angle={angle_deg}, eq_mean={eq_mean}, a_front={a_in_front}, a_sharp={a_is_sharp}"
                    self._assert_standalone_diagnostic(out.diagnostics)
                    self.assertTrue(torch.isfinite(out.order_confidence).all(), f"Non-finite confidence for {ctx}")
                    self.assertTrue(torch.isfinite(out.order_vote.float()).all(), f"Non-finite vote for {ctx}")
                    self.assertGreater(
                        out.vote_share, 0.2,
                        f"Expected active standalone vote for {ctx}; abstains={out.abstain_reasons}",
                    )
                    nz = out.order_vote[out.order_vote != 0]
                    correct_frac = float((nz == expected).float().mean().item())
                    self.assertGreaterEqual(
                        correct_frac, 0.85,
                        f"Wrong standalone front/behind order for {ctx}: expected={expected}, got frac={correct_frac:.2f}",
                    )
                    self.assertTrue(
                        torch.isfinite(out.sigma_edge[out.order_vote != 0]).all(),
                        f"Non-finite sigma_edge on voted pixels for {ctx}",
                    )
                    # Sparse outline tiles only: zero votes outside boundary_mask.
                    self.assertEqual(int(out.order_vote[~out.boundary_mask].abs().sum().item()), 0)

        # In-test negative control: same geometry/seeds/luminance with identical sharpness on both sides abstains.
        for eq_sigma in (0.0, 3.5):
            img_eq, ma_eq, mb_eq, _ = _make_marshall_occlusion_edge(
                h, w, 0.0, a_in_front=True, sigma_a=eq_sigma, sigma_b=eq_sigma,
                mean_a=720.0, mean_b=300.0, amp_a=180.0, amp_b=180.0, seed_a=41, seed_b=73,
            )
            out_eq = run_edge_blur_order(
                img_eq, ma_eq, None, sigma_grain=1.0, region_b_mask=mb_eq, method="both",
            )
            self.assertEqual(
                out_eq.vote_share, 0.0,
                f"Negative control failed: matched sharpness (sigma={eq_sigma}) should abstain standalone",
            )

    def test_standalone_all_three_estimator_methods(self) -> None:
        """Standalone focus_map=None works cleanly across zhuo_sim, elder_zucker, and both."""
        h, w = 96, 96
        for a_in_front in (True, False):
            img, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
                h, w, 0.0, a_in_front=a_in_front, sigma_a=0.0, sigma_b=3.5,
                mean_a=720.0, mean_b=300.0, amp_a=180.0, amp_b=180.0, seed_a=41, seed_b=73,
            )
            expected = 1 if a_in_front else -1
            for meth in ("zhuo_sim", "elder_zucker", "both"):
                out = run_edge_blur_order(
                    img, mask_a, None, sigma_grain=1.0, region_b_mask=mask_b, method=meth,
                )
                self._assert_standalone_diagnostic(out.diagnostics)
                self.assertGreater(
                    out.vote_share, 0.2,
                    f"Standalone method={meth}, a_front={a_in_front} failed to vote: {out.abstain_reasons}",
                )
                nz = out.order_vote[out.order_vote != 0]
                self.assertGreaterEqual(
                    float((nz == expected).float().mean().item()), 0.85,
                    f"Standalone method={meth}, a_front={a_in_front} wrong sign",
                )
                if meth in ("zhuo_sim", "both"):
                    self.assertTrue(torch.isfinite(out.sigma_edge_zs[out.order_vote != 0]).all())
                if meth in ("elder_zucker", "both"):
                    self.assertTrue(torch.isfinite(out.sigma_edge_ez[out.order_vote != 0]).all())

    def test_standalone_gate1_equal_sharpness_abstains(self) -> None:
        """Standalone Gate 1: both sides equally sharp OR equally blurred -> abstain 100%."""
        h, w = 96, 96
        for eq_mean in (False, True):
            mean_a, mean_b = (512.0, 512.0) if eq_mean else (720.0, 300.0)
            for sigma in (0.0, 3.5):
                img, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
                    h, w, 0.0, a_in_front=True, sigma_a=sigma, sigma_b=sigma,
                    mean_a=mean_a, mean_b=mean_b, amp_a=180.0, amp_b=180.0,
                )
                out = run_edge_blur_order(img, mask_a, None, sigma_grain=1.0, region_b_mask=mask_b)
                self._assert_standalone_diagnostic(out.diagnostics)
                self.assertEqual(
                    out.vote_share, 0.0,
                    f"Standalone must abstain when both sigma={sigma}, eq_mean={eq_mean}; {out.abstain_reasons}",
                )
                self.assertEqual(int(out.order_vote.abs().sum().item()), 0)
                self.assertGreater(
                    out.abstain_reasons.get("equal_sharpness", 0), 0,
                    f"Expected equal_sharpness abstain reason for sigma={sigma}, eq_mean={eq_mean}: {out.abstain_reasons}",
                )

        # In-test negative control: same geometry/luminance with distinct sharpness votes actively.
        img_diff, ma_d, mb_d, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0, amp_a=180.0, amp_b=180.0,
        )
        out_diff = run_edge_blur_order(img_diff, ma_d, None, sigma_grain=1.0, region_b_mask=mb_d)
        self.assertGreater(out_diff.vote_share, 0.25)

    def test_standalone_gate2_low_contrast_abstains_with_negative_control(self) -> None:
        """Standalone Gate 2: step near sigma_grain noise floor abstains; high-contrast control votes."""
        h, w = 96, 96
        sigma_g = 15.0
        img_low, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=500.0 + 0.75 * sigma_g, mean_b=500.0 - 0.75 * sigma_g,
            amp_a=2.0, amp_b=2.0,
        )
        out_low = run_edge_blur_order(img_low, mask_a, None, sigma_grain=sigma_g, region_b_mask=mask_b)
        self._assert_standalone_diagnostic(out_low.diagnostics)
        self.assertEqual(
            out_low.vote_share, 0.0,
            f"Standalone low-contrast edge must abstain: {out_low.abstain_reasons}",
        )
        self.assertEqual(int(out_low.order_vote.abs().sum().item()), 0)
        self.assertGreater(out_low.abstain_reasons.get("low_contrast", 0), 0)

        # Negative control: exact same sigma_grain, focus_map=None, and geometry with high contrast!
        img_hi, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=750.0, mean_b=250.0, amp_a=150.0, amp_b=150.0,
        )
        out_hi = run_edge_blur_order(img_hi, mask_a, None, sigma_grain=sigma_g, region_b_mask=mask_b)
        self.assertGreater(out_hi.vote_share, 0.25)
        nz_hi = out_hi.order_vote[out_hi.order_vote != 0]
        self.assertGreaterEqual(float((nz_hi == 1).float().mean().item()), 0.85)

    def test_standalone_gate3_plain_side_abstains_with_negative_control(self) -> None:
        """Standalone Gate 3: flat/plain side A or B (amp=0) abstains; both-textured control votes."""
        h, w = 96, 96
        for amp_a, amp_b in ((0.0, 180.0), (180.0, 0.0)):
            for a_in_front in (True, False):
                img_plain, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
                    h, w, 0.0, a_in_front=a_in_front, sigma_a=0.0, sigma_b=3.5,
                    mean_a=720.0, mean_b=300.0, amp_a=amp_a, amp_b=amp_b,
                )
                out_plain = run_edge_blur_order(
                    img_plain, mask_a, None, sigma_grain=1.0, region_b_mask=mask_b,
                )
                ctx = f"amp_a={amp_a}, amp_b={amp_b}, a_front={a_in_front}"
                self._assert_standalone_diagnostic(out_plain.diagnostics)
                self.assertEqual(
                    out_plain.vote_share, 0.0,
                    f"Standalone plain side ({ctx}) must abstain: {out_plain.abstain_reasons}",
                )
                self.assertEqual(int(out_plain.order_vote.abs().sum().item()), 0)
                self.assertGreater(
                    out_plain.abstain_reasons.get("plain_side", 0), 0,
                    f"Expected plain_side abstain reason ({ctx}): {out_plain.abstain_reasons}",
                )

        # Negative control: both sides textured with exact same geometry, step, and sigmas -> votes!
        for a_in_front in (True, False):
            img_ok, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
                h, w, 0.0, a_in_front=a_in_front, sigma_a=0.0, sigma_b=3.5,
                mean_a=720.0, mean_b=300.0, amp_a=180.0, amp_b=180.0,
            )
            out_ok = run_edge_blur_order(img_ok, mask_a, None, sigma_grain=1.0, region_b_mask=mask_b)
            self.assertGreater(out_ok.vote_share, 0.25)
            nz_ok = out_ok.order_vote[out_ok.order_vote != 0]
            expected = 1 if a_in_front else -1
            self.assertGreaterEqual(float((nz_ok == expected).float().mean().item()), 0.85)

    def test_standalone_gate3_grain_only_plain_side_abstains(self) -> None:
        """Standalone Gate 3: flat side carrying only film grain must abstain, not read as sharp."""
        h, w = 96, 96
        sigma_g = 10.0
        g = torch.Generator(device=DEVICE)
        g.manual_seed(3411)
        grain = sigma_g * torch.randn((h, w), generator=g, dtype=torch.float32, device=DEVICE)

        # High luminance step (420 = 42 * sigma_grain) so low_contrast does NOT mask a broken plain_side gate.
        img_base, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0, amp_a=0.0, amp_b=180.0,
        )
        out_grain_plain = run_edge_blur_order(
            img_base + grain, mask_a, None, sigma_grain=sigma_g, region_b_mask=mask_b,
        )
        self._assert_standalone_diagnostic(out_grain_plain.diagnostics)
        self.assertEqual(
            out_grain_plain.vote_share, 0.0,
            f"Grain-only flat side must abstain standalone: {out_grain_plain.abstain_reasons}",
        )
        self.assertGreater(out_grain_plain.abstain_reasons.get("plain_side", 0), 0)

        # In-test negative control: adding real broadband texture to side A with identical grain votes cleanly!
        img_tex, ma_t, mb_t, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0, amp_a=180.0, amp_b=180.0,
        )
        out_tex = run_edge_blur_order(
            img_tex + grain, ma_t, None, sigma_grain=sigma_g, region_b_mask=mb_t,
        )
        self.assertGreater(out_tex.vote_share, 0.25)

    def test_standalone_gate3_zero_grain_and_narrow_flat_side_abstains(self) -> None:
        """Standalone Gate 3: sigma_grain=0 flat side and narrow 10-px flat side both abstain."""
        h, w = 96, 96

        # Case 1: focus_map=None, sigma_grain=0.0, blurred Side A (sigma=3.5) in front of flat Side B (amp_b=0.0).
        img_z, ma_z, mb_z, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=3.5, sigma_b=0.0,
            mean_a=720.0, mean_b=300.0, amp_a=180.0, amp_b=0.0,
        )
        out_z = run_edge_blur_order(
            img_z, ma_z, None, sigma_grain=0.0, region_b_mask=mb_z,
        )
        self._assert_standalone_diagnostic(out_z.diagnostics)
        self.assertEqual(
            out_z.vote_share, 0.0,
            f"sigma_grain=0 with flat Side B behind blurred Side A must abstain: {out_z.abstain_reasons}",
        )
        self.assertEqual(int(out_z.order_vote.abs().sum().item()), 0)
        self.assertGreater(
            out_z.abstain_reasons.get("plain_side", 0), 0,
            f"Expected plain_side abstain reason for sigma_grain=0 flat Side B: {out_z.abstain_reasons}",
        )

        # Case 2: Narrow flat Side B (width 10 px, x >= w - 10) next to blurred Side A (sigma=3.5), sigma_grain=1.0.
        # Build with edge at x = w - 10 and swap masks so mask_a = x < w - 10 (blurred front), mask_b = x >= w - 10 (10-px flat).
        img_nar, orig_a_flat_narrow, orig_b_blur_front, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=False, sigma_a=0.0, sigma_b=3.5,
            mean_a=300.0, mean_b=720.0, amp_a=0.0, amp_b=180.0,
            center=(float(w - 10), float(h) * 0.5),
        )
        self.assertEqual(int(orig_a_flat_narrow[0, :].sum().item()), 10)
        out_nar = run_edge_blur_order(
            img_nar, orig_b_blur_front, None, sigma_grain=1.0, region_b_mask=orig_a_flat_narrow,
        )
        self._assert_standalone_diagnostic(out_nar.diagnostics)
        self.assertEqual(
            out_nar.vote_share, 0.0,
            f"Narrow 10-px flat Side B behind blurred Side A must abstain: {out_nar.abstain_reasons}",
        )
        self.assertEqual(int(out_nar.order_vote.abs().sum().item()), 0)
        self.assertGreater(
            out_nar.abstain_reasons.get("plain_side", 0), 0,
            f"Expected plain_side abstain reason for narrow flat Side B: {out_nar.abstain_reasons}",
        )

        # Same-input negative control: broadband texture on Side B (amp_b=180.0) with sigma_grain=0.0 votes accurately.
        img_ok, ma_ok, mb_ok, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=3.5, sigma_b=0.0,
            mean_a=720.0, mean_b=300.0, amp_a=180.0, amp_b=180.0,
        )
        out_ok = run_edge_blur_order(
            img_ok, ma_ok, None, sigma_grain=0.0, region_b_mask=mb_ok,
        )
        self._assert_standalone_diagnostic(out_ok.diagnostics)
        self.assertGreater(
            out_ok.vote_share, 0.2,
            f"Textured control with sigma_grain=0.0 should vote standalone: {out_ok.abstain_reasons}",
        )
        nz_ok = out_ok.order_vote[out_ok.order_vote != 0]
        self.assertGreaterEqual(
            float((nz_ok == 1).float().mean().item()),
            0.85,
            "Textured control with sigma_grain=0.0 must vote >= 85% for Side A in front",
        )

    def test_standalone_gate4_motion_blur_perp_abstains_parallel_votes_slow_quadrature(self) -> None:
        """Standalone Gate 4: fast perp race abstains 100%; parallel votes; slow perp subtracted."""
        h, w = 96, 96
        img_race, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0,
            motion_vec_px=(16.0, 0.0), shutter_duty=0.5,
        )

        def _cflow(vx: float, vy: float) -> torch.Tensor:
            f = torch.zeros((2, h, w), dtype=torch.float32, device=DEVICE)
            f[0] = vx
            f[1] = vy
            return f

        # Fast perpendicular motion on A OR on B must abstain 100% standalone!
        for va, vb in (
            (_cflow(16.0, 0.0), _cflow(0.0, 0.0)),
            (_cflow(0.0, 0.0), _cflow(16.0, 0.0)),
        ):
            out_race = run_edge_blur_order(
                img_race, mask_a, None, sigma_grain=1.0,
                region_b_mask=mask_b, v_a=va, v_b=vb, shutter_duty=0.5, apply_motion_gate=True,
            )
            self._assert_standalone_diagnostic(out_race.diagnostics)
            self.assertEqual(
                out_race.vote_share, 0.0,
                f"Standalone fast race motion must abstain: {out_race.abstain_reasons}",
            )
            self.assertEqual(int(out_race.order_vote.abs().sum().item()), 0)
            self.assertGreater(out_race.abstain_reasons.get("motion_blur_across_edge", 0), 0)

        # Negative control: apply_motion_gate=False on the exact same race frame DOES vote.
        out_ungated = run_edge_blur_order(
            img_race, mask_a, None, sigma_grain=1.0,
            region_b_mask=mask_b,
            v_a=_cflow(16.0, 0.0), v_b=_cflow(0.0, 0.0),
            shutter_duty=0.5, apply_motion_gate=False,
        )
        self.assertGreater(
            out_ungated.vote_share, 0.2,
            "Negative control failed: ungated standalone race frame should emit votes",
        )

        # Fast PARALLEL motion (0, 16) with v . n == 0 still votes accurately standalone!
        img_par, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0,
            motion_vec_px=(0.0, 16.0), shutter_duty=0.5,
        )
        out_par = run_edge_blur_order(
            img_par, mask_a, None, sigma_grain=1.0,
            region_b_mask=mask_b,
            v_a=_cflow(0.0, 16.0), v_b=_cflow(0.0, 0.0),
            shutter_duty=0.5, apply_motion_gate=True,
        )
        self.assertGreater(
            out_par.vote_share, 0.2,
            f"Standalone parallel motion (v.n=0) must vote: {out_par.abstain_reasons}",
        )
        nz_par = out_par.order_vote[out_par.order_vote != 0]
        self.assertGreaterEqual(float((nz_par == 1).float().mean().item()), 0.85)

        # 45-deg diagonal edge: perp=(16,16)/sqrt(2) abstains, parallel=(16,-16)/sqrt(2) votes!
        s = 16.0 / math.sqrt(2.0)
        img_d_perp, ma_d, mb_d, _ = _make_marshall_occlusion_edge(
            h, w, 45.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0,
            motion_vec_px=(s, s), shutter_duty=0.5,
        )
        out_dp = run_edge_blur_order(
            img_d_perp, ma_d, None, sigma_grain=1.0, region_b_mask=mb_d,
            v_a=_cflow(s, s), v_b=_cflow(0.0, 0.0), shutter_duty=0.5, apply_motion_gate=True,
        )
        self.assertEqual(out_dp.vote_share, 0.0)
        self.assertGreater(out_dp.abstain_reasons.get("motion_blur_across_edge", 0), 0)

        img_d_par, ma_d, mb_d, _ = _make_marshall_occlusion_edge(
            h, w, 45.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0,
            motion_vec_px=(s, -s), shutter_duty=0.5,
        )
        out_dpar = run_edge_blur_order(
            img_d_par, ma_d, None, sigma_grain=1.0, region_b_mask=mb_d,
            v_a=_cflow(s, -s), v_b=_cflow(0.0, 0.0), shutter_duty=0.5, apply_motion_gate=True,
        )
        self.assertGreater(out_dpar.vote_share, 0.2)
        nz_dpar = out_dpar.order_vote[out_dpar.order_vote != 0]
        self.assertGreaterEqual(float((nz_dpar == 1).float().mean().item()), 0.85)

        # Slow perpendicular motion (3, 0): subtracted in quadrature, still votes accurately standalone!
        img_slow, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0,
            motion_vec_px=(3.0, 0.0), shutter_duty=0.5,
        )
        out_slow = run_edge_blur_order(
            img_slow, mask_a, None, sigma_grain=1.0, region_b_mask=mask_b,
            v_a=_cflow(3.0, 0.0), v_b=_cflow(3.0, 0.0),
            shutter_duty=0.5, apply_motion_gate=True,
        )
        self.assertGreater(
            out_slow.vote_share, 0.2,
            f"Standalone slow perp motion should vote: {out_slow.abstain_reasons}",
        )
        nz_slow = out_slow.order_vote[out_slow.order_vote != 0]
        self.assertGreaterEqual(float((nz_slow == 1).float().mean().item()), 0.85)

    def test_standalone_scale_invariance_01_255_1023_and_non_multiple_geometry(self) -> None:
        """Standalone focus_map=None: exact order_vote invariance across [0,1], [0,255], [0,1023]."""
        h, w = 96, 96
        for eq_mean in (False, True):
            mean_a, mean_b = (512.0, 512.0) if eq_mean else (700.0, 300.0)
            img_1023, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
                h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
                mean_a=mean_a, mean_b=mean_b, amp_a=180.0, amp_b=180.0,
            )
            img_01 = img_1023 / 1023.0
            img_255 = img_01 * 255.0

            o1 = run_edge_blur_order(img_01, mask_a, None, sigma_grain=1.0 / 1023.0, region_b_mask=mask_b)
            o255 = run_edge_blur_order(img_255, mask_a, None, sigma_grain=255.0 / 1023.0, region_b_mask=mask_b)
            o1023 = run_edge_blur_order(img_1023, mask_a, None, sigma_grain=1.0, region_b_mask=mask_b)

            self._assert_standalone_diagnostic(o1023.diagnostics)
            self.assertGreater(o1.vote_share, 0.2, f"eq_mean={eq_mean} failed to vote at [0,1]")
            self.assertTrue(
                torch.equal(o1.order_vote, o1023.order_vote),
                f"Standalone [0,1] vs [0,1023] order_vote mismatch (eq_mean={eq_mean})",
            )
            self.assertTrue(
                torch.equal(o255.order_vote, o1023.order_vote),
                f"Standalone [0,255] vs [0,1023] order_vote mismatch (eq_mean={eq_mean})",
            )
            self.assertTrue(
                torch.allclose(o1.sigma_edge, o1023.sigma_edge, atol=1e-3, equal_nan=True),
                f"Standalone [0,1] vs [0,1023] sigma_edge drift (eq_mean={eq_mean})",
            )
            self.assertTrue(
                torch.allclose(o255.sigma_edge, o1023.sigma_edge, atol=1e-3, equal_nan=True),
                f"Standalone [0,255] vs [0,1023] sigma_edge drift (eq_mean={eq_mean})",
            )

        # Non-multiple geometry check (H=108, W=108, edge near right side x=88).
        hm, wm = 108, 108
        im_m, ma_m, mb_m, _ = _make_marshall_occlusion_edge(
            hm, wm, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0, center=(88.0, 54.0),
        )
        om = run_edge_blur_order(im_m, ma_m, None, sigma_grain=1.0, region_b_mask=mb_m)
        self.assertEqual(tuple(om.order_vote.shape), (hm, wm))
        self.assertGreater(om.vote_share, 0.15)
        nz_m = om.order_vote[om.order_vote != 0]
        self.assertGreaterEqual(float((nz_m == 1).float().mean().item()), 0.85)

    def test_standalone_localized_nan_inf_resilience(self) -> None:
        """Localized NaN/Inf patch far from healthy tiles must not leak NaN or suppress healthy votes."""
        h, w = 128, 96
        img_clean, mask_a, mask_b, _ = _make_marshall_occlusion_edge(
            h, w, 0.0, a_in_front=True, sigma_a=0.0, sigma_b=3.5,
            mean_a=720.0, mean_b=300.0, amp_a=180.0, amp_b=180.0,
        )
        out_clean = run_edge_blur_order(img_clean, mask_a, None, sigma_grain=1.0, region_b_mask=mask_b)
        self._assert_standalone_diagnostic(out_clean.diagnostics)
        clean_healthy_votes = int((out_clean.order_vote[:64, :] != 0).sum().item())
        self.assertGreater(clean_healthy_votes, 0, "Test premise failed: clean upper tiles must vote")

        # Test both off-edge corner patch [104:120, 72:88] and distant bottom-edge patch [108:116, 44:52].
        for patch_label, sl in (
            ("off_edge_corner", (slice(104, 120), slice(72, 88))),
            ("distant_edge_tile", (slice(108, 116), slice(44, 52))),
        ):
            for bad_val in (float("nan"), float("inf"), float("-inf")):
                img_bad = img_clean.clone()
                img_bad[sl[0], sl[1]] = bad_val
                # Pinned M-24 contract: localized NaN/±Inf in standalone Y_full MUST NOT raise
                # and MUST isolate non-finite stencils locally while unaffected clean tiles continue voting.
                out_bad = run_edge_blur_order(
                    img_bad, mask_a, None, sigma_grain=1.0, region_b_mask=mask_b,
                )
                ctx = f"patch={patch_label}, val={bad_val}"
                self._assert_standalone_diagnostic(out_bad.diagnostics)
                self.assertTrue(
                    torch.isfinite(out_bad.order_confidence).all(),
                    f"NaN/Inf leaked into order_confidence ({ctx})",
                )
                self.assertTrue(
                    torch.isfinite(out_bad.order_vote.float()).all(),
                    f"NaN/Inf leaked into order_vote ({ctx})",
                )
                self.assertTrue(
                    torch.isfinite(out_bad.sigma_edge[out_bad.order_vote != 0]).all(),
                    f"NaN/Inf leaked into sigma_edge on voted pixels ({ctx})",
                )
                healthy_slice = out_bad.order_vote[:64, :]
                healthy_nz = healthy_slice[healthy_slice != 0]
                self.assertGreaterEqual(
                    int(healthy_nz.numel()),
                    int(math.floor(0.8 * clean_healthy_votes)),
                    f"Healthy upper tiles were suppressed ({ctx}): "
                    f"{healthy_nz.numel()} vs clean {clean_healthy_votes}",
                )
                self.assertGreaterEqual(
                    float((healthy_nz == 1).float().mean().item()),
                    0.85,
                    f"Healthy upper tile order corrupted ({ctx})",
                )


if __name__ == "__main__":
    unittest.main()
