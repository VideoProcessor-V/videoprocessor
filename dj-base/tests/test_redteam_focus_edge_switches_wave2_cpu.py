r"""Independent Blind Cross-Model Red-Team Pure-CPU Test Suite for
`stations/focus_edge_switches.py` Wave-2 (Entry #35 single-measure rewiring
onto `stations/blur_width.py` + closing ALL 6 Auditor E P0/P1 findings).

STRICTLY BLIND: Designed purely from:
  - `focus_edge_switches_wave2_contract.md`
  - `blur_width_api_contract.md`
  - `2026-12-29_claude-answer-focus.md` (Entries #35 & #36)
NEVER inspected implementation bodies of `focus_edge_switches.py` or `blur_width.py`.

100% PURE CPU ONLY (ZERO GPU/CUDA execution):
  CUDA_VISIBLE_DEVICES=-1 D:\hfr\venv\Scripts\python.exe -I -B \
    D:\codex\reviews-scratch\dj-base\tests\test_redteam_focus_edge_switches_wave2_cpu.py -v
"""
from __future__ import annotations

import os

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["OMP_NUM_THREADS"] = "1"
os.environ["MKL_NUM_THREADS"] = "1"
os.environ["PYTHONDONTWRITEBYTECODE"] = "1"

import ast
import importlib.util
import math
import re
import sys
import unittest
from pathlib import Path
from typing import Any, List, Tuple

import numpy as np
import torch
import torch.nn.functional as Fn

# Hard pure-CPU guard (ZERO GPU/CUDA usage).
torch.cuda.is_available = lambda: False
torch.cuda.empty_cache = lambda: None
torch.set_grad_enabled(False)
DEVICE = torch.device("cpu")

DJ_BASE_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if DJ_BASE_ROOT not in sys.path:
    sys.path.insert(0, DJ_BASE_ROOT)

from stations.focus_edge_switches import (  # noqa: E402
    DEFAULT_SHUTTER_DUTY,
    FOCUS_MAP_CELL_PX,
    SHARP_PIXEL_MIN_CONNECTED,
    FocusMapData,
    export_front_optical_rim_width,
    run_edge_blur_order,
    run_focus_split,
    run_sharp_pixel,
    sigma_px_to_focus_score,
)


def _load_blur_width_module():
    """Load real `stations/blur_width.py` via importlib (zero mocking)."""
    bw_path = Path(DJ_BASE_ROOT) / "stations" / "blur_width.py"
    if not bw_path.is_file():
        raise FileNotFoundError(f"Missing stations/blur_width.py at {bw_path}")
    spec = importlib.util.spec_from_file_location("stations.blur_width", str(bw_path))
    if spec is None or spec.loader is None:
        raise RuntimeError(f"Cannot build import spec for {bw_path}")
    mod = importlib.util.module_from_spec(spec)
    sys.modules["stations.blur_width"] = mod
    spec.loader.exec_module(mod)
    return mod


BLUR_WIDTH_MOD = _load_blur_width_module()
compute_blur_width = BLUR_WIDTH_MOD.compute_blur_width


# ---------------------------------------------------------------------------
# Pure-CPU physics synthesis helpers (independent of production internals)
# ---------------------------------------------------------------------------


def _gaussian_kernel_1d(sigma: float, dtype: torch.dtype = torch.float32) -> torch.Tensor:
    if sigma <= 1e-6:
        return torch.tensor([1.0], dtype=dtype, device=DEVICE)
    radius = max(1, int(math.ceil(4.0 * sigma)))
    coords = torch.arange(-radius, radius + 1, dtype=torch.float64, device=DEVICE)
    k = torch.exp(-0.5 * (coords / sigma) ** 2)
    k = k / k.sum()
    return k.to(dtype=dtype)


def _gaussian_blur_2d(img: torch.Tensor, sigma: float) -> torch.Tensor:
    """Separable isotropic Gaussian blur with replicate padding."""
    if sigma <= 1e-6:
        return img.clone()
    k = _gaussian_kernel_1d(sigma, dtype=img.dtype)
    r = k.numel() // 2
    x = img.unsqueeze(0).unsqueeze(0)
    x = Fn.pad(x, (r, r, 0, 0), mode="replicate")
    x = Fn.conv2d(x, k.view(1, 1, 1, -1))
    x = Fn.pad(x, (0, 0, r, r), mode="replicate")
    x = Fn.conv2d(x, k.view(1, 1, -1, 1))
    return x.squeeze(0).squeeze(0)


def _box_motion_blur_1d_horizontal(img: torch.Tensor, length_px: float, taps: int = 65) -> torch.Tensor:
    """Centered uniform 1D horizontal box PSF of total blur length `length_px`."""
    if length_px <= 1e-6:
        return img.clone()
    h, w = img.shape
    yy, xx = torch.meshgrid(
        torch.arange(h, dtype=torch.float32, device=DEVICE),
        torch.arange(w, dtype=torch.float32, device=DEVICE),
        indexing="ij",
    )
    offsets = torch.linspace(-0.5 * length_px, 0.5 * length_px, taps, dtype=torch.float32, device=DEVICE)
    acc = torch.zeros_like(img)
    inp = img.unsqueeze(0).unsqueeze(0)
    denom_x = max(1.0, float(w - 1))
    denom_y = max(1.0, float(h - 1))
    gy = 2.0 * yy / denom_y - 1.0
    for dx in offsets:
        gx = 2.0 * (xx + dx) / denom_x - 1.0
        grid = torch.stack((gx, gy), dim=-1).unsqueeze(0)
        acc += Fn.grid_sample(inp, grid, mode="bilinear", padding_mode="border", align_corners=True).squeeze(0).squeeze(0)
    return acc / float(taps)


def _make_stripe_plane(
    h: int,
    w: int,
    *,
    axis: str,
    low: float,
    high: float,
    half_period: int,
    phase: int = 0,
) -> torch.Tensor:
    """High-contrast isolated square stripes spaced `half_period` px apart."""
    yy, xx = torch.meshgrid(
        torch.arange(h, dtype=torch.long, device=DEVICE),
        torch.arange(w, dtype=torch.long, device=DEVICE),
        indexing="ij",
    )
    coord = yy if axis == "y" else xx
    hi = (((coord + phase) // half_period) % 2) == 1
    return torch.where(
        hi,
        torch.full((h, w), high, dtype=torch.float32, device=DEVICE),
        torch.full((h, w), low, dtype=torch.float32, device=DEVICE),
    )


def _make_checker_plane(
    h: int,
    w: int,
    *,
    mean_val: float,
    amp: float,
    tile_px: int,
    phase_y: int = 0,
    phase_x: int = 0,
) -> torch.Tensor:
    """Exact-mean 2D checkerboard with isolated edges spaced `tile_px` px apart."""
    yy, xx = torch.meshgrid(
        torch.arange(h, dtype=torch.long, device=DEVICE),
        torch.arange(w, dtype=torch.long, device=DEVICE),
        indexing="ij",
    )
    cy = ((yy + phase_y) // tile_px) % 2
    cx = ((xx + phase_x) // tile_px) % 2
    sign = torch.where((cy ^ cx) == 1, 1.0, -1.0)
    return mean_val + amp * sign


def _marshall_composite(
    tex_a: torch.Tensor,
    tex_b: torch.Tensor,
    mask_a: torch.Tensor,
    *,
    sigma_a: float,
    sigma_b: float,
    a_in_front: bool,
    sigma_grain: float = 0.0,
    seed: int = 1,
) -> torch.Tensor:
    """Physically exact Marshall et al. (1996) Appendix A occlusion image:
        I = (G_front * M_front) * T_front + (G_front * (1 - M_front)) * T_back + grain
    """
    ta_b = _gaussian_blur_2d(tex_a, sigma_a)
    tb_b = _gaussian_blur_2d(tex_b, sigma_b)
    if a_in_front:
        alpha = _gaussian_blur_2d(mask_a.float(), sigma_a).clamp(0.0, 1.0)
        clean = alpha * ta_b + (1.0 - alpha) * tb_b
    else:
        mask_b = (~mask_a).float()
        alpha = _gaussian_blur_2d(mask_b, sigma_b).clamp(0.0, 1.0)
        clean = alpha * tb_b + (1.0 - alpha) * ta_b
    if sigma_grain > 0.0:
        g = torch.Generator(device="cpu").manual_seed(seed)
        noise = torch.randn(clean.shape, generator=g, dtype=torch.float32, device=DEVICE) * float(sigma_grain)
        clean = clean + noise
    return clean.clamp(0.0, 1023.0)


def _make_boundary_mask(mask_a: torch.Tensor) -> torch.Tensor:
    """1-px boundary band straddling the transition between mask_a and ~mask_a."""
    m = mask_a.float().unsqueeze(0).unsqueeze(0)
    dil = Fn.max_pool2d(m, kernel_size=3, stride=1, padding=1).squeeze(0).squeeze(0) > 0.5
    ero = (-Fn.max_pool2d(-m, kernel_size=3, stride=1, padding=1)).squeeze(0).squeeze(0) > 0.5
    return dil & (~ero)


def _make_optical_focus_map(
    sigma_grid: torch.Tensor,
    *,
    cell_px: int = FOCUS_MAP_CELL_PX,
    confidence: float = 0.95,
    source_format: str = "test_optical",
) -> FocusMapData:
    """Construct a valid optical FocusMapData using only Wave-1-compatible fields."""
    ch, cw = sigma_grid.shape
    sig = sigma_grid.to(dtype=torch.float32, device=DEVICE)
    in_focus = sigma_px_to_focus_score(sig)
    conf = torch.full((ch, cw), confidence, dtype=torch.float32, device=DEVICE)
    valid = torch.ones((ch, cw), dtype=torch.bool, device=DEVICE)
    return FocusMapData(
        in_focus=in_focus,
        confidence=conf,
        valid=valid,
        cell_px=cell_px,
        sigma_px=sig,
        source_format=source_format,
    )


def _make_orientation_mask(h: int, w: int, deg: int) -> torch.Tensor:
    """Return bool `mask_a` for boundary orientations 0 (vert), 90 (horiz), 45, 135 deg."""
    yy, xx = torch.meshgrid(
        torch.arange(h, dtype=torch.long, device=DEVICE),
        torch.arange(w, dtype=torch.long, device=DEVICE),
        indexing="ij",
    )
    if deg == 0:
        return xx < (w // 2)
    if deg == 90:
        return yy < (h // 2)
    if deg == 45:
        return (xx - yy) < 0
    if deg == 135:
        return (xx + yy) < ((h + w) // 2)
    raise ValueError(f"Unsupported angle: {deg}")


def _scan_source_ast(src_text: str) -> dict:
    """Pure static AST scanner for [P0-2](d): imports, hardcoded sizes, clip names."""
    tree = ast.parse(src_text)
    forbidden_sizes = {1080, 1920, 2160, 3840, 1088, 270, 480, 960, 540, 135, 240}
    clip_re = re.compile(r"\b(O04|O05|O06|B18|O13|B21|B17)\b")
    place_re = re.compile(r"\bplace_\d+\b", re.IGNORECASE)

    # Collect docstring constant object ids so module/function headers are not misread as literals.
    doc_node_ids = set()
    for node in ast.walk(tree):
        if isinstance(node, (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef)):
            if (
                node.body
                and isinstance(node.body[0], ast.Expr)
                and isinstance(node.body[0].value, ast.Constant)
                and isinstance(node.body[0].value.value, str)
            ):
                doc_node_ids.add(id(node.body[0].value))

    imports_blur_width = False
    found_sizes: List[int] = []
    found_clips: List[str] = []
    found_places: List[str] = []

    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            for alias in node.names:
                if "blur_width" in alias.name:
                    imports_blur_width = True
        elif isinstance(node, ast.ImportFrom):
            if node.module and "blur_width" in node.module:
                imports_blur_width = True
        elif isinstance(node, ast.Constant):
            if type(node.value) is int and node.value in forbidden_sizes:
                found_sizes.append(node.value)
            elif isinstance(node.value, str) and id(node) not in doc_node_ids:
                if clip_re.search(node.value):
                    found_clips.append(node.value)
                if place_re.search(node.value):
                    found_places.append(node.value)

    return {
        "imports_blur_width": imports_blur_width,
        "forbidden_sizes": sorted(set(found_sizes)),
        "clip_names": sorted(set(found_clips)),
        "place_ids": sorted(set(found_places)),
    }


def _make_pan_vel_tensor(h: int, w: int, vx: float, vy: float) -> torch.Tensor:
    v = torch.zeros((2, h, w), dtype=torch.float32, device=DEVICE)
    v[0].fill_(float(vx))
    v[1].fill_(float(vy))
    return v


def _make_pan_vel_np(h: int, w: int, vx: float, vy: float) -> np.ndarray:
    v = np.zeros((2, h, w), dtype=np.float32)
    v[0].fill(float(vx))
    v[1].fill(float(vy))
    return v


def _synthesize_pair_scene(
    h: int,
    w: int,
    *,
    mask_a: torch.Tensor,
    sigma_a: float,
    sigma_b: float,
    a_in_front: bool,
    equal_mean: bool,
    half_period: int = 48,
    sigma_grain: float = 1.0,
    seed: int = 11,
) -> Tuple[torch.Tensor, np.ndarray, Any]:
    """Synthesize a physically clean optical blur scene + real `BlurWidthResult`."""
    if equal_mean:
        # Both sides have exact mean 512.0; opposite-polarity phase-centered checkerboards
        # keep |meanA - meanB| ~ 0, guarantee 100% alternating boundary contrast on all 4 angles
        # (0, 45, 90, 135), and place all inner edges at the maximum distance (half_period // 2)
        # from the vertical/horizontal occlusion seams x=96 and y=96.
        half_ph = half_period // 2
        tex_a = _make_checker_plane(
            h, w, mean_val=512.0, amp=260.0, tile_px=half_period,
            phase_y=half_ph, phase_x=half_ph,
        )
        tex_b = _make_checker_plane(
            h, w, mean_val=512.0, amp=-260.0, tile_px=half_period,
            phase_y=half_ph, phase_x=half_ph,
        )
    else:
        # Large luminance step across the seam (>= 180 counts everywhere, mean step 500)
        # AND isolated inner step edges of height 320 counts spaced `half_period` apart.
        tex_a = _make_stripe_plane(h, w, axis="y", low=100.0, high=420.0, half_period=half_period)
        tex_b = _make_stripe_plane(h, w, axis="y", low=600.0, high=920.0, half_period=half_period)

    img = _marshall_composite(
        tex_a, tex_b, mask_a,
        sigma_a=sigma_a, sigma_b=sigma_b,
        a_in_front=a_in_front,
        sigma_grain=sigma_grain,
        seed=seed,
    )
    labels_np = np.where(mask_a.numpy(), 1, 2).astype(np.int32)
    bw_res = compute_blur_width(
        img.numpy(),
        sigma_noise=float(sigma_grain),
        piece_labels=labels_np,
        bits=10,
        shutter_duty=DEFAULT_SHUTTER_DUTY,
    )
    return img, labels_np, bw_res


# ---------------------------------------------------------------------------
# Red-Team Test Cases (ALL 6 Auditor E P0/P1 findings)
# ---------------------------------------------------------------------------


class TestRedTeamFocusEdgeSwitchesWave2CPU(unittest.TestCase):
    """Independent blind adversarial Red-Team suite for Wave-2."""

    # ------------------------------------------------------------------
    # [P0-1] Long 128-px 1-px vertical & 45-deg diagonal hair strands
    # ------------------------------------------------------------------
    def test_p0_1_long_hair_strand_connected_components_128px_vertical_and_diagonal(self):
        sigma_grain = 2.0
        cell_px = FOCUS_MAP_CELL_PX

        cases = [
            ("vertical_128px", 192, 128),
            ("diagonal_45deg_128px", 192, 160),
        ]

        for name, h, w in cases:
            with self.subTest(case=name):
                yy, xx = torch.meshgrid(
                    torch.arange(h, dtype=torch.long, device=DEVICE),
                    torch.arange(w, dtype=torch.long, device=DEVICE),
                    indexing="ij",
                )
                strand_coords: List[Tuple[int, int]] = []
                if name == "vertical_128px":
                    mask_a = xx < 64
                    for i in range(128):
                        strand_coords.append((32 + i, 67))
                else:
                    # 45-deg diagonal boundary: x - y = -16; strand offset +3 px in x
                    # puts every pixel at perpendicular distance 3/sqrt(2) = 2.12 px into mask_b.
                    mask_a = (xx - yy) < -16
                    for i in range(128):
                        strand_coords.append((32 + i, 19 + i))

                mask_b = ~mask_a
                strand_mask = torch.zeros((h, w), dtype=torch.bool, device=DEVICE)
                for sy, sx in strand_coords:
                    strand_mask[sy, sx] = True
                self.assertEqual(int(strand_mask.sum().item()), 128)
                self.assertTrue(bool(mask_b[strand_mask].all().item()))

                # Build clean optical FocusMapData: Side A sharp (0.6 px), Side B blurred (4.5 px).
                ch = math.ceil(h / cell_px)
                cw = math.ceil(w / cell_px)
                sig_grid = torch.full((ch, cw), 4.5, dtype=torch.float32, device=DEVICE)
                for cy in range(ch):
                    py = min(h - 1, cy * cell_px + cell_px // 2)
                    for cx in range(cw):
                        px = min(w - 1, cx * cell_px + cell_px // 2)
                        if bool(mask_a[py, px].item()):
                            sig_grid[cy, cx] = 0.6
                fm = _make_optical_focus_map(sig_grid, cell_px=cell_px, confidence=0.95)

                # Base smooth blurred side B (260.0) + textured sharp side A + deterministic grain.
                g = torch.Generator(device="cpu").manual_seed(101 if name == "vertical_128px" else 202)
                grain = torch.randn((h, w), generator=g, dtype=torch.float32, device=DEVICE) * sigma_grain
                sharp_tex = _make_checker_plane(h, w, mean_val=260.0, amp=180.0, tile_px=4)
                base_bg = torch.full((h, w), 260.0, dtype=torch.float32, device=DEVICE)
                # Keep sharp texture strictly inside mask_a and away from boundary so strand is isolated.
                ero_r = 8 + 2  # strip_radius_px + 2 px margin away from boundary
                m_a_f = mask_a.float().unsqueeze(0).unsqueeze(0)
                mask_a_inner = (
                    -Fn.max_pool2d(-m_a_f, kernel_size=2 * ero_r + 1, stride=1, padding=ero_r)
                ).squeeze(0).squeeze(0) > 0.5
                img_base = torch.where(mask_a_inner, sharp_tex, base_bg)
                img_strand = img_base.clone()
                img_strand[strand_mask] = 640.0  # Crisp 1-px ridge: +380 counts over base (SNR >> grain)
                img_strand = (img_strand + grain).clamp(0.0, 1023.0)

                res = run_sharp_pixel(
                    img_strand,
                    mask_a,
                    fm,
                    sigma_grain=sigma_grain,
                    region_b_mask=mask_b,
                    strip_radius_px=8,
                    min_connected_px=SHARP_PIXEL_MIN_CONNECTED,
                )

                self.assertEqual(res.owner_vote.shape, (h, w))
                self.assertEqual(res.connected_size.shape, (h, w))
                self.assertEqual(int((res.owner_vote == -1).sum().item()), 0)

                # Check >= 80% recall and connected_size >= 100 in EVERY quarter [0..32), [32..64), [64..96), [96..128).
                for q_idx, (q_lo, q_hi) in enumerate(((0, 32), (32, 64), (64, 96), (96, 128))):
                    q_mask = torch.zeros((h, w), dtype=torch.bool, device=DEVICE)
                    for sy, sx in strand_coords[q_lo:q_hi]:
                        q_mask[sy, sx] = True
                    q_votes = res.owner_vote[q_mask]
                    q_cc = res.connected_size[q_mask]
                    recall = float((q_votes == 1).float().mean().item())
                    cc_frac = float((q_cc >= 100).float().mean().item())
                    self.assertGreaterEqual(
                        recall,
                        0.80,
                        f"{name} quarter {q_idx} [{q_lo}:{q_hi}) recall={recall:.3f} < 0.80 "
                        f"(possible truncation at k>=64!); abstains={res.abstain_reasons}",
                    )
                    self.assertGreaterEqual(
                        cc_frac,
                        0.80,
                        f"{name} quarter {q_idx} [{q_lo}:{q_hi}) connected_size>=100 frac={cc_frac:.3f} < 0.80 "
                        f"(max_cc={int(q_cc.max().item())}, min_cc={int(q_cc.min().item())})",
                    )
                self.assertGreaterEqual(
                    int(res.connected_size[strand_mask].max().item()),
                    100,
                    f"{name} max connected_size < 100 along continuous 128-px strand!",
                )

                # Mandatory In-Test Negative Control (Rule 3): matched-RMS pure grain, zero strands -> exact 0 votes.
                grain_only_noise = torch.randn((h, w), generator=g, dtype=torch.float32, device=DEVICE) * sigma_grain
                matched_rms = float(grain_only_noise[mask_b].std().item())
                self.assertAlmostEqual(matched_rms, sigma_grain, delta=0.25)
                img_grain_only = (img_base + grain_only_noise).clamp(0.0, 1023.0)
                res_grain = run_sharp_pixel(
                    img_grain_only,
                    mask_a,
                    fm,
                    sigma_grain=matched_rms,
                    region_b_mask=mask_b,
                    strip_radius_px=8,
                    min_connected_px=SHARP_PIXEL_MIN_CONNECTED,
                )
                self.assertEqual(
                    int((res_grain.owner_vote != 0).sum().item()),
                    0,
                    f"{name} matched-RMS pure-grain negative control emitted false votes!",
                )

    # ------------------------------------------------------------------
    # [P0-2] Single-measure BlurWidthResult rewiring across all 4 consumers
    # ------------------------------------------------------------------
    def test_p0_2_single_measure_blur_width_rewiring_all_4_consumers(self):
        # --- (a) Plain/dark unknown regions across all 4 consumers ---
        with self.subTest(sub="a_plain_dark_unknown"):
            h_d, w_d = 128, 128
            dark_np = np.full((h_d, w_d), 64.0, dtype=np.float32)
            labels_d = np.where(np.arange(w_d)[None, :] < (w_d // 2), 1, 2).astype(np.int32)
            labels_d = np.broadcast_to(labels_d, (h_d, w_d)).copy()
            bw_dark = compute_blur_width(dark_np, sigma_noise=1.5, piece_labels=labels_d, bits=10)

            # Confirm real BlurWidthResult genuinely reports unknown everywhere.
            self.assertFalse(bool(bw_dark.areas.valid.any()))
            self.assertTrue(bool(np.isnan(bw_dark.areas.width_px).all()))
            self.assertEqual(float(bw_dark.areas.confidence.max()), 0.0)
            self.assertFalse(bool(bw_dark.cells_16px.valid.any()))
            self.assertTrue(bool(np.isnan(bw_dark.cells_16px.width_px).all()))
            self.assertEqual(float(bw_dark.cells_16px.confidence.max()), 0.0)

            t_dark = torch.from_numpy(dark_np)
            t_lbl_d = torch.from_numpy(labels_d)
            t_ma_d = t_lbl_d == 1
            t_mb_d = t_lbl_d == 2
            t_bnd_d = _make_boundary_mask(t_ma_d)

            fs_d = run_focus_split(bw_dark, owner_labels=t_lbl_d)
            self.assertTrue(bool(torch.isfinite(fs_d.split_vote).all().item()))
            self.assertEqual(float(fs_d.split_vote.max().item()), 0.0)
            self.assertIsNone(fs_d.front_behind_opinion)
            self.assertEqual(fs_d.vote_role, "extra_vote_only")

            rim_d = export_front_optical_rim_width(bw_dark, front_mask=t_ma_d, boundary_mask=t_bnd_d)
            self.assertTrue(bool(torch.isfinite(rim_d).all().item()))
            self.assertEqual(float(rim_d.max().item()), 0.0)

            ebo_d = run_edge_blur_order(t_dark, t_ma_d, bw_dark, sigma_grain=1.5, region_b_mask=t_mb_d)
            self.assertTrue(bool(torch.isfinite(ebo_d.order_vote.float()).all().item()))
            self.assertEqual(int((ebo_d.order_vote != 0).sum().item()), 0)
            self.assertEqual(float(ebo_d.vote_share), 0.0)

            sp_d = run_sharp_pixel(t_dark, t_ma_d, bw_dark, sigma_grain=1.5, region_b_mask=t_mb_d)
            self.assertTrue(bool(torch.isfinite(sp_d.owner_vote.float()).all().item()))
            self.assertEqual(int((sp_d.owner_vote != 0).sum().item()), 0)

        # --- (b) Mid-vs-heavy defocus (3.6 vs 7.5, 2.5 vs 7.5, and 0.5 vs 1.0) in 2x2 Marshall matrix ---
        with self.subTest(sub="b_defocus_matrix_all_4_consumers"):
            h, w = 192, 256
            mask_a = _make_orientation_mask(h, w, 0)
            mask_b = ~mask_a
            bnd = _make_boundary_mask(mask_a)

            for sig_a, sig_b in ((2.5, 7.5), (3.6, 7.5)):
                rim_means = {}
                for a_in_front in (True, False):
                    img, labels_np, bw_res = _synthesize_pair_scene(
                        h, w,
                        mask_a=mask_a,
                        sigma_a=sig_a,
                        sigma_b=sig_b,
                        a_in_front=a_in_front,
                        equal_mean=False,
                        half_period=48,
                        sigma_grain=1.0,
                        seed=300 + int(sig_a * 10) + (1 if a_in_front else 0),
                    )
                    # Verify real BlurWidthResult actually measured both sides validly.
                    ps1 = bw_res.areas.piece_stats[1]
                    ps2 = bw_res.areas.piece_stats[2]
                    self.assertTrue(ps1.valid, f"Piece 1 invalid for ({sig_a}, {sig_b}, a_front={a_in_front})")
                    self.assertTrue(ps2.valid, f"Piece 2 invalid for ({sig_a}, {sig_b}, a_front={a_in_front})")
                    t_lbl = torch.from_numpy(labels_np)

                    # 1. Consumer 1: run_focus_split
                    fs = run_focus_split(bw_res, owner_labels=t_lbl)
                    self.assertIsNone(fs.front_behind_opinion)
                    self.assertEqual(fs.vote_role, "extra_vote_only")
                    self.assertTrue(bool(torch.isfinite(fs.split_vote).all().item()))
                    seam_split = float(fs.split_vote[:, 7:9].mean().item())
                    self.assertGreater(
                        seam_split,
                        0.5,
                        f"focus_split failed on real BlurWidthResult ({sig_a} vs {sig_b}): seam={seam_split:.3f}",
                    )

                    # Negative control for (3.6 vs 7.5): legacy kFocusMap v2 saturates BOTH to 0.0 -> split_vote == 0.0.
                    if sig_a == 3.6 and a_in_front:
                        v2_scores = torch.full((h // 16, w // 16), 0.0, dtype=torch.float32, device=DEVICE)
                        v2_scores[:, : w // 32] = sigma_px_to_focus_score(torch.tensor(3.6))
                        v2_scores[:, w // 32 :] = sigma_px_to_focus_score(torch.tensor(7.5))
                        self.assertEqual(float(v2_scores.max().item()), 0.0, "Expected v2 to saturate both 3.6 and 7.5 to 0.0!")
                        fm_v2 = FocusMapData(
                            in_focus=v2_scores,
                            confidence=torch.full_like(v2_scores, 0.95),
                            valid=torch.ones_like(v2_scores, dtype=torch.bool),
                            cell_px=16,
                            source_format="vpv_focus_v2",
                        )
                        fs_v2 = run_focus_split(fm_v2, owner_labels=t_lbl)
                        self.assertEqual(
                            float(fs_v2.split_vote.max().item()),
                            0.0,
                            "Legacy v2 negative control should emit 0.0 when both 3.6 and 7.5 saturate to 0.0!",
                        )

                    # 2. Consumer 3: run_edge_blur_order (full 2x2 Marshall matrix!)
                    ebo = run_edge_blur_order(img, mask_a, bw_res, sigma_grain=1.0, region_b_mask=mask_b)
                    voted = ebo.order_vote[ebo.order_vote != 0]
                    self.assertGreater(int(voted.numel()), 0, f"Zero votes ({sig_a} vs {sig_b}, a_front={a_in_front}): {ebo.abstain_reasons}")
                    expected = 1 if a_in_front else -1
                    acc = float((voted == expected).float().mean().item())
                    self.assertGreaterEqual(
                        acc,
                        0.85,
                        f"edge_blur_order acc={acc:.3f} < 0.85 on ({sig_a} vs {sig_b}, a_front={a_in_front})",
                    )
                    self.assertGreaterEqual(
                        float(ebo.vote_share),
                        0.50,
                        f"edge_blur_order low vote_share={ebo.vote_share:.3f} on ({sig_a} vs {sig_b}, a_front={a_in_front})",
                    )

                    # 3. Consumer 2: export_front_optical_rim_width (exceeds old 1.8808*3.464=6.51 px ceiling!)
                    front_mask = mask_a if a_in_front else mask_b
                    rim = export_front_optical_rim_width(bw_res, front_mask=front_mask, boundary_mask=bnd)
                    self.assertTrue(bool(torch.isfinite(rim).all().item()))
                    rim_means[a_in_front] = float(rim[bnd].mean().item())

                # 7.5 px in front (a_in_front=False) MUST export > 10.0 px (well above old 6.51 px v2 cap!)
                self.assertGreater(
                    rim_means[False],
                    10.0,
                    f"rim_width for 7.5 px front ({rim_means[False]:.2f}) did not break old 6.51 px v2 ceiling!",
                )
                self.assertLess(
                    rim_means[True],
                    rim_means[False] - 3.0,
                    f"Expected narrower front rim ({rim_means[True]:.2f}) vs 7.5 px front ({rim_means[False]:.2f})",
                )

            # focus_split on mild sharp-vs-slightly-soft (0.5 vs 1.0 px)
            img_m, lbl_m, bw_mild = _synthesize_pair_scene(
                h, w,
                mask_a=mask_a,
                sigma_a=0.5,
                sigma_b=1.0,
                a_in_front=True,
                equal_mean=False,
                half_period=48,
                sigma_grain=0.5,
                seed=399,
            )
            self.assertTrue(bw_mild.areas.piece_stats[1].valid and bw_mild.areas.piece_stats[2].valid)
            fs_mild = run_focus_split(bw_mild, owner_labels=torch.from_numpy(lbl_m))
            self.assertGreater(
                float(fs_mild.split_vote[:, 7:9].mean().item()),
                0.0,
                "focus_split failed to separate mild 0.5 vs 1.0 px real BlurWidthResult!",
            )

            # 4. Consumer 4: run_sharp_pixel with real BlurWidthResult (0.8 vs 5.0 px hair scene)
            tex_a_sp = _make_stripe_plane(h, w, axis="y", low=120.0, high=420.0, half_period=32)
            # Make side B mostly smooth near seam with clean inner step edge further right for blur_width.
            tex_b_sp = torch.full((h, w), 260.0, dtype=torch.float32, device=DEVICE)
            tex_b_sp[:, 168:] = _make_stripe_plane(h, w - 168, axis="y", low=600.0, high=920.0, half_period=48)
            img_sp = _marshall_composite(
                tex_a_sp, tex_b_sp, mask_a,
                sigma_a=0.8, sigma_b=5.0, a_in_front=True, sigma_grain=0.0,
            )
            # Draw crisp 1-px vertical hair strands at x=130, 132 extending inside strip over blurred side B.
            strand_sp = torch.zeros((h, w), dtype=torch.bool, device=DEVICE)
            strand_sp[32:160, 130] = True
            strand_sp[32:160, 132] = True
            img_sp[strand_sp] = 660.0
            g_sp = torch.Generator(device="cpu").manual_seed(410)
            img_sp = (img_sp + torch.randn((h, w), generator=g_sp) * 1.0).clamp(0.0, 1023.0)
            lbl_sp = np.where(mask_a.numpy(), 1, 2).astype(np.int32)
            bw_sp = compute_blur_width(img_sp.numpy(), sigma_noise=1.0, piece_labels=lbl_sp, bits=10)
            self.assertTrue(bw_sp.areas.piece_stats[1].valid and bw_sp.areas.piece_stats[2].valid)
            sp_res = run_sharp_pixel(
                img_sp, mask_a, bw_sp, sigma_grain=1.0, region_b_mask=mask_b, strip_radius_px=8
            )
            sp_hits = float((sp_res.owner_vote[strand_sp] == 1).float().mean().item())
            self.assertGreaterEqual(sp_hits, 0.70, f"run_sharp_pixel(BlurWidthResult) recall={sp_hits:.3f} < 0.70")
            self.assertEqual(int((sp_res.owner_vote == -1).sum().item()), 0)

        # --- (c) 24-px 1D pan (v=(24, 0), tau=0.5 -> L=12 px): NO double motion gate! ---
        with self.subTest(sub="c_24px_pan_no_double_motion_gate"):
            h_p, w_p = 192, 256
            v_np = _make_pan_vel_np(h_p, w_p, 24.0, 0.0)
            v_t = _make_pan_vel_tensor(h_p, w_p, 24.0, 0.0)

            # Horizontal along-pan boundary (y = 96): pan does NOT smear edges parallel to v=(24, 0).
            mask_a_h = _make_orientation_mask(h_p, w_p, 90)
            mask_b_h = ~mask_a_h
            labels_h = np.where(mask_a_h.numpy(), 1, 2).astype(np.int32)
            tex_a_h = _make_stripe_plane(h_p, w_p, axis="y", low=100.0, high=420.0, half_period=32, phase=16)
            tex_b_h = _make_stripe_plane(h_p, w_p, axis="y", low=600.0, high=920.0, half_period=32, phase=16)

            for a_in_front in (True, False):
                pan_img = _marshall_composite(
                    tex_a_h, tex_b_h, mask_a_h,
                    sigma_a=0.8, sigma_b=4.5, a_in_front=a_in_front, sigma_grain=0.0,
                )
                pan_img = _box_motion_blur_1d_horizontal(pan_img, length_px=12.0)
                g_p = torch.Generator(device="cpu").manual_seed(500 + (1 if a_in_front else 0))
                pan_img = (pan_img + torch.randn((h_p, w_p), generator=g_p) * 1.0).clamp(0.0, 1023.0)

                bw_pan = compute_blur_width(
                    pan_img.numpy(),
                    sigma_noise=1.0,
                    motion_xy=v_np,
                    piece_labels=labels_h,
                    bits=10,
                    shutter_duty=0.5,
                )
                self.assertTrue(bw_pan.areas.piece_stats[1].valid and bw_pan.areas.piece_stats[2].valid)

                fs_pan = run_focus_split(
                    bw_pan,
                    owner_labels=torch.from_numpy(labels_h),
                    motion_field=v_t,
                    shutter_duty=0.5,
                )
                self.assertGreater(
                    float(fs_pan.split_vote[5:7, :].mean().item()),
                    0.5,
                    "Double isotropic motion gating killed valid along-pan focus_split!",
                )

                ebo_pan = run_edge_blur_order(
                    pan_img, mask_a_h, bw_pan,
                    sigma_grain=1.0, region_b_mask=mask_b_h,
                    v_a=v_t, v_b=v_t, shutter_duty=0.5,
                )
                voted_p = ebo_pan.order_vote[ebo_pan.order_vote != 0]
                self.assertGreater(int(voted_p.numel()), 0, f"Along-pan edge_blur_order killed: {ebo_pan.abstain_reasons}")
                exp_p = 1 if a_in_front else -1
                acc_p = float((voted_p == exp_p).float().mean().item())
                self.assertGreaterEqual(acc_p, 0.85, f"Along-pan edge_blur_order acc={acc_p:.3f} < 0.85 (a_front={a_in_front})")

            # Motion-swamped vertical across-pan sharp edge (opt=0.8, L_perp=12 px -> MUST abstain 0 false votes!).
            mask_a_v = _make_orientation_mask(h_p, w_p, 0)
            mask_b_v = ~mask_a_v
            labels_v = np.where(mask_a_v.numpy(), 1, 2).astype(np.int32)
            tex_a_v = torch.full((h_p, w_p), 150.0, dtype=torch.float32, device=DEVICE)
            tex_b_v = torch.full((h_p, w_p), 850.0, dtype=torch.float32, device=DEVICE)
            swamp_img = _marshall_composite(
                tex_a_v, tex_b_v, mask_a_v,
                sigma_a=0.8, sigma_b=0.8, a_in_front=True, sigma_grain=0.0,
            )
            swamp_img = _box_motion_blur_1d_horizontal(swamp_img, length_px=12.0)
            g_sw = torch.Generator(device="cpu").manual_seed(555)
            swamp_img = (swamp_img + torch.randn((h_p, w_p), generator=g_sw) * 1.0).clamp(0.0, 1023.0)
            bw_swamp = compute_blur_width(
                swamp_img.numpy(),
                sigma_noise=1.0,
                motion_xy=v_np,
                piece_labels=labels_v,
                bits=10,
                shutter_duty=0.5,
            )
            self.assertTrue(
                bool(bw_swamp.edges.motion_swamped_mask.any()),
                "Expected real blur_width to flag across-pan sharp vertical edge as motion_swamped_mask=True!",
            )
            ebo_swamp = run_edge_blur_order(
                swamp_img, mask_a_v, bw_swamp,
                sigma_grain=1.0, region_b_mask=mask_b_v,
                v_a=v_t, v_b=v_t, shutter_duty=0.5,
            )
            self.assertEqual(
                int((ebo_swamp.order_vote != 0).sum().item()),
                0,
                f"Motion-swamped across-pan vertical edge emitted false votes! {ebo_swamp.abstain_reasons}",
            )

        # --- (d) Static AST / import hygiene check + in-test negative control ---
        with self.subTest(sub="d_static_ast_import_hygiene"):
            fes_path = Path(DJ_BASE_ROOT) / "stations" / "focus_edge_switches.py"
            report = _scan_source_ast(fes_path.read_text(encoding="utf-8"))
            self.assertTrue(
                report["imports_blur_width"],
                "stations/focus_edge_switches.py MUST import stations/blur_width!",
            )
            self.assertEqual(
                report["forbidden_sizes"],
                [],
                f"Hardcoded frame sizes found: {report['forbidden_sizes']}",
            )
            self.assertEqual(
                report["clip_names"],
                [],
                f"Hardcoded clip names found: {report['clip_names']}",
            )
            self.assertEqual(
                report["place_ids"],
                [],
                f"Hardcoded place IDs found: {report['place_ids']}",
            )

            # In-test negative control (Rule 3): prove scanner catches every forbidden violation!
            bad_missing_import = "x = 1\n"
            bad_size = "from stations.blur_width import BlurWidthResult\nW = 1920\nH = 1080\n"
            bad_clip = 'from stations.blur_width import BlurWidthResult\nCLIP = "O04"\n'
            bad_place = 'from stations.blur_width import BlurWidthResult\nP = "place_12"\n'
            self.assertFalse(_scan_source_ast(bad_missing_import)["imports_blur_width"])
            self.assertEqual(_scan_source_ast(bad_size)["forbidden_sizes"], [1080, 1920])
            self.assertEqual(_scan_source_ast(bad_clip)["clip_names"], ["O04"])
            self.assertEqual(_scan_source_ast(bad_place)["place_ids"], ["place_12"])

    # ------------------------------------------------------------------
    # [P0-3] Multi-scale [0.7, 8.0] px + Equal-Mean-Colour 4-angle factorial
    # ------------------------------------------------------------------
    def test_p0_3_edge_blur_order_equal_mean_and_multiscale_07_to_80_factorial(self):
        h, w = 192, 192
        angles = (0, 90, 45, 135)
        contrast_types = (False, True)  # False = luminance-step, True = equal-mean-colour textured
        blur_pairs = ((0.7, 3.5), (3.5, 7.5))

        sharp_front_accs: List[float] = []
        blur_front_accs: List[float] = []
        naive_sharp_front_accs: List[float] = []
        naive_blur_front_accs: List[float] = []

        for deg in angles:
            mask_a = _make_orientation_mask(h, w, deg)
            mask_b = ~mask_a
            for eq_mean in contrast_types:
                half_period = 48 if (not eq_mean) else 32
                for sig_a, sig_b in blur_pairs:
                    if eq_mean and sig_b >= 7.0:
                        half_period = 48  # Avoid Fourier attenuation wipeout at sigma=7.5 px.
                    for a_in_front in (True, False):
                        seed = 700 + deg + (1000 if eq_mean else 0) + int(sig_b * 10) + (1 if a_in_front else 0)
                        img, _, bw_res = _synthesize_pair_scene(
                            h, w,
                            mask_a=mask_a,
                            sigma_a=sig_a,
                            sigma_b=sig_b,
                            a_in_front=a_in_front,
                            equal_mean=eq_mean,
                            half_period=half_period,
                            sigma_grain=1.0,
                            seed=seed,
                        )
                        if eq_mean:
                            # Confirm genuine equal-mean contrast (zero global luma step).
                            diff_mean = abs(float(img[mask_a].mean().item()) - float(img[mask_b].mean().item()))
                            self.assertLess(diff_mean, 35.0, f"Equal-mean scene drifted: |meanA-meanB|={diff_mean:.2f}")

                        expected = 1 if a_in_front else -1
                        sharper_is_a = sig_a < sig_b
                        is_sharp_front = (a_in_front and sharper_is_a) or ((not a_in_front) and (not sharper_is_a))
                        naive_pred = 1 if sharper_is_a else -1
                        naive_ok = 1.0 if naive_pred == expected else 0.0
                        if is_sharp_front:
                            naive_sharp_front_accs.append(naive_ok)
                        else:
                            naive_blur_front_accs.append(naive_ok)

                        for mode_name, fm_arg in (("blur_width", bw_res), ("standalone_none", None)):
                            with self.subTest(
                                deg=deg,
                                eq_mean=eq_mean,
                                pair=(sig_a, sig_b),
                                a_in_front=a_in_front,
                                mode=mode_name,
                            ):
                                res = run_edge_blur_order(
                                    img, mask_a, fm_arg, sigma_grain=1.0, region_b_mask=mask_b
                                )
                                voted = res.order_vote[res.order_vote != 0]
                                self.assertGreater(
                                    int(voted.numel()),
                                    0,
                                    f"0 votes for deg={deg} eq={eq_mean} pair={(sig_a, sig_b)} "
                                    f"a_front={a_in_front} mode={mode_name}: {res.abstain_reasons}",
                                )
                                acc = float((voted == expected).float().mean().item())
                                self.assertGreaterEqual(
                                    acc,
                                    0.85,
                                    f"acc={acc:.3f} < 0.85 deg={deg} eq={eq_mean} pair={(sig_a, sig_b)} "
                                    f"a_front={a_in_front} mode={mode_name} abstains={res.abstain_reasons}",
                                )
                                self.assertGreaterEqual(
                                    float(res.vote_share),
                                    0.50,
                                    f"Low vote_share={res.vote_share:.3f} deg={deg} eq={eq_mean} "
                                    f"pair={(sig_a, sig_b)} a_front={a_in_front} mode={mode_name}",
                                )
                                if is_sharp_front:
                                    sharp_front_accs.append(acc)
                                else:
                                    blur_front_accs.append(acc)

        # Mandatory In-Test Negative Control (Rule 3): naive "always sharper in front" gets 0% on blur-front!
        self.assertEqual(float(np.mean(naive_blur_front_accs)), 0.0)
        self.assertEqual(float(np.mean(naive_sharp_front_accs)), 1.0)
        self.assertGreaterEqual(float(np.mean(sharp_front_accs)), 0.85)
        self.assertGreaterEqual(float(np.mean(blur_front_accs)), 0.85)

    # ------------------------------------------------------------------
    # [P1-4] Blurred foreground over sharp striped background guard
    # ------------------------------------------------------------------
    def test_p1_4_sharp_pixel_blurred_fg_over_sharp_striped_bg_guard(self):
        h, w = 160, 128
        cell_px = FOCUS_MAP_CELL_PX
        mask_a = _make_orientation_mask(h, w, 0)  # Left half: sharp background (x < 64)
        mask_b = ~mask_a                          # Right half: blurred foreground IN FRONT (x >= 64)
        bnd = _make_boundary_mask(mask_a)

        # Sharp striped background (Side A, sigma = 0.6 px): crisp 1-px vertical stripes every 4 px.
        xx = torch.arange(w, dtype=torch.long, device=DEVICE).unsqueeze(0).expand(h, w)
        sharp_stripes = torch.where(
            (xx % 4) == 0,
            torch.full((h, w), 820.0, dtype=torch.float32, device=DEVICE),
            torch.full((h, w), 180.0, dtype=torch.float32, device=DEVICE),
        )
        # Smooth blurred foreground (Side B, sigma = 4.0 px).
        blur_fg = torch.full((h, w), 480.0, dtype=torch.float32, device=DEVICE)

        # Physically exact Marshall compositing with BLURRED Side B IN FRONT (a_in_front=False):
        # G_4.0*(1-M_b) bleeds sharp Side A stripes right through the soft skirt into mask_b!
        img_bleed = _marshall_composite(
            sharp_stripes, blur_fg, mask_a,
            sigma_a=0.6, sigma_b=4.0, a_in_front=False, sigma_grain=2.0, seed=808,
        )

        sig_grid = torch.full((h // cell_px, w // cell_px), 4.0, dtype=torch.float32, device=DEVICE)
        sig_grid[:, : (w // 2) // cell_px] = 0.6
        fm = _make_optical_focus_map(sig_grid, cell_px=cell_px, confidence=0.95)

        order_b_front = torch.zeros((h, w), dtype=torch.int8, device=DEVICE)
        order_b_front[bnd] = -1  # Side B (blurred foreground) is IN FRONT.

        # Guarded call: MUST emit exact 0 false +1 votes inside Side B's occluding foreground mask.
        res_guarded = run_sharp_pixel(
            img_bleed,
            mask_a,
            fm,
            sigma_grain=2.0,
            region_b_mask=mask_b,
            strip_radius_px=8,
            min_connected_px=SHARP_PIXEL_MIN_CONNECTED,
            order_vote=order_b_front,
        )
        false_bg_in_b = int((res_guarded.owner_vote[mask_b] == 1).sum().item())
        self.assertEqual(
            false_bg_in_b,
            0,
            f"Guard failed! Sharp background leaked {false_bg_in_b} false +1 votes into blurred foreground mask_b!",
        )
        self.assertGreater(
            int(res_guarded.abstain_reasons.get("blurred_foreground_occludes", 0)),
            0,
            f"Expected abstain_reasons['blurred_foreground_occludes'] > 0, got: {res_guarded.abstain_reasons}",
        )

        # Mandatory Negative Control (Rule 3): same scene WITHOUT guard (order_vote=None) DOES bleed +1!
        res_unguarded = run_sharp_pixel(
            img_bleed,
            mask_a,
            fm,
            sigma_grain=2.0,
            region_b_mask=mask_b,
            strip_radius_px=8,
            min_connected_px=SHARP_PIXEL_MIN_CONNECTED,
            order_vote=None,
        )
        bleed_unguarded = int((res_unguarded.owner_vote[mask_b] == 1).sum().item())
        self.assertGreater(
            bleed_unguarded,
            0,
            "Negative control hazard vanished: unguarded run produced 0 bleed-through +1 votes inside mask_b!",
        )

        # Mandatory Swapped Control (Rule 3): sharp hair (Side A) IN FRONT (order_vote=+1) MUST vote +1 actively!
        strand_a = torch.zeros((h, w), dtype=torch.bool, device=DEVICE)
        strand_a[24:136, 66] = True
        strand_a[24:136, 69] = True
        img_sharp_front = torch.where(mask_a, sharp_stripes, torch.full((h, w), 260.0, dtype=torch.float32, device=DEVICE))
        img_sharp_front[strand_a] = 740.0
        g_sf = torch.Generator(device="cpu").manual_seed(809)
        img_sharp_front = (img_sharp_front + torch.randn((h, w), generator=g_sf) * 2.0).clamp(0.0, 1023.0)
        order_a_front = torch.zeros((h, w), dtype=torch.int8, device=DEVICE)
        order_a_front[bnd] = 1  # Side A (sharp) is IN FRONT.
        res_swapped = run_sharp_pixel(
            img_sharp_front,
            mask_a,
            fm,
            sigma_grain=2.0,
            region_b_mask=mask_b,
            strip_radius_px=8,
            min_connected_px=SHARP_PIXEL_MIN_CONNECTED,
            order_vote=order_a_front,
        )
        swapped_votes = int((res_swapped.owner_vote[mask_b] == 1).sum().item())
        self.assertGreater(
            swapped_votes,
            SHARP_PIXEL_MIN_CONNECTED,
            f"Swapped sharp-front control suppressed legitimate +1 hair votes ({swapped_votes})!",
        )

    # ------------------------------------------------------------------
    # [P1-5] Directional strand-normal motion gate & moving blurred BG
    # ------------------------------------------------------------------
    def test_p1_5_sharp_pixel_directional_strand_motion_and_moving_blurred_bg(self):
        h, w = 192, 160
        mask_a = _make_orientation_mask(h, w, 0)  # x < 80 sharp (0.7 px)
        mask_b = ~mask_a                          # x >= 80 blurred (4.5 px)
        labels_np = np.where(mask_a.numpy(), 1, 2).astype(np.int32)

        # Sharp side A with clean inner edges; side B smooth near seam + clean blurred inner edges far right.
        tex_a = _make_stripe_plane(h, w, axis="y", low=100.0, high=420.0, half_period=32)
        tex_b = torch.full((h, w), 260.0, dtype=torch.float32, device=DEVICE)
        tex_b[:, 100:] = _make_stripe_plane(h, w - 100, axis="y", low=600.0, high=920.0, half_period=32)
        img = _marshall_composite(tex_a, tex_b, mask_a, sigma_a=0.7, sigma_b=4.5, a_in_front=True, sigma_grain=0.0)

        # Crisp vertical 1-px hair strands (n_strand = (1, 0)) inside strip over blurred side B.
        strand_mask = torch.zeros((h, w), dtype=torch.bool, device=DEVICE)
        for sx in (82, 84, 86):
            strand_mask[32:160, sx] = True
        img[strand_mask] = 660.0
        g = torch.Generator(device="cpu").manual_seed(909)
        img = (img + torch.randn((h, w), generator=g) * 1.5).clamp(0.0, 1023.0)

        bw_res = compute_blur_width(
            img.numpy(),
            sigma_noise=1.5,
            piece_labels=labels_np,
            bits=10,
            shutter_duty=0.5,
        )
        self.assertTrue(bw_res.areas.piece_stats[1].valid and bw_res.areas.piece_stats[2].valid)

        v_zero = _make_pan_vel_tensor(h, w, 0.0, 0.0)
        v_16x = _make_pan_vel_tensor(h, w, 16.0, 0.0)
        v_6y = _make_pan_vel_tensor(h, w, 0.0, 6.0)

        # Static baseline.
        res_static = run_sharp_pixel(
            img, mask_a, bw_res, sigma_grain=1.5, region_b_mask=mask_b,
            v_a=v_zero, v_b=v_zero, shutter_duty=0.5, strip_radius_px=8,
        )
        n_static = int((res_static.owner_vote == 1).sum().item())
        self.assertGreaterEqual(n_static, 100, f"Static hair baseline too weak: {n_static}")

        # (a) Moving-blurred-BG immunity: v_a=(0,0), v_b=(16,0) MUST stay active!
        res_mbg = run_sharp_pixel(
            img, mask_a, bw_res, sigma_grain=1.5, region_b_mask=mask_b,
            v_a=v_zero, v_b=v_16x, shutter_duty=0.5, strip_radius_px=8,
        )
        voted_mbg = res_mbg.owner_vote[res_mbg.owner_vote != 0]
        n_mbg_pos = int((res_mbg.owner_vote == 1).sum().item())
        self.assertGreaterEqual(
            n_mbg_pos,
            int(math.ceil(0.80 * n_static)),
            f"Moving blurred BG killed sharp foreground hair! {n_mbg_pos} vs static {n_static}; "
            f"abstains={res_mbg.abstain_reasons}",
        )
        self.assertGreaterEqual(float((voted_mbg == 1).float().mean().item()), 0.95)

        # (b) Parallel-to-strand motion: v_a=(0,6) has v_a . n_strand == 0 -> MUST stay active!
        res_par = run_sharp_pixel(
            img, mask_a, bw_res, sigma_grain=1.5, region_b_mask=mask_b,
            v_a=v_6y, v_b=v_zero, shutter_duty=0.5, strip_radius_px=8,
        )
        n_par_pos = int((res_par.owner_vote == 1).sum().item())
        self.assertGreaterEqual(
            n_par_pos,
            int(math.ceil(0.80 * n_static)),
            f"Parallel-to-strand motion v_a=(0,6) killed vertical hair votes! {n_par_pos} vs static {n_static}; "
            f"abstains={res_par.abstain_reasons}",
        )

        # (c) Fast perpendicular race smear (negative control): v_a=(16,0) -> MUST abstain 100%!
        res_race = run_sharp_pixel(
            img, mask_a, bw_res, sigma_grain=1.5, region_b_mask=mask_b,
            v_a=v_16x, v_b=v_zero, shutter_duty=0.5, strip_radius_px=8,
        )
        self.assertEqual(
            int((res_race.owner_vote != 0).sum().item()),
            0,
            f"Fast perpendicular smear v_a=(16,0) MUST abstain 100%, got votes! {res_race.abstain_reasons}",
        )
        self.assertGreater(
            int(res_race.abstain_reasons.get("motion_blur_race", 0)),
            0,
            f"Expected abstain_reasons['motion_blur_race'] > 0, got: {res_race.abstain_reasons}",
        )

        # (d) Partial flow Rule 4 diagnostics (both directions!).
        res_p1 = run_sharp_pixel(
            img, mask_a, bw_res, sigma_grain=1.5, region_b_mask=mask_b,
            v_a=v_zero, v_b=None, shutter_duty=0.5, strip_radius_px=8,
        )
        d1 = res_p1.diagnostics
        self.assertIs(d1.get("partial_motion_fields"), True)
        self.assertIs(d1.get("v_a_provided"), True)
        self.assertIs(d1.get("v_b_provided"), False)
        self.assertIs(d1.get("sharp_side_motion_missing"), False)
        self.assertIsInstance(d1.get("motion_gate_status"), str)
        self.assertTrue(len(d1["motion_gate_status"]) > 0)

        res_p2 = run_sharp_pixel(
            img, mask_a, bw_res, sigma_grain=1.5, region_b_mask=mask_b,
            v_a=None, v_b=v_16x, shutter_duty=0.5, strip_radius_px=8,
        )
        d2 = res_p2.diagnostics
        self.assertIs(d2.get("partial_motion_fields"), True)
        self.assertIs(d2.get("v_a_provided"), False)
        self.assertIs(d2.get("v_b_provided"), True)
        self.assertIs(d2.get("sharp_side_motion_missing"), True)
        self.assertIsInstance(d2.get("motion_gate_status"), str)
        self.assertTrue(len(d2["motion_gate_status"]) > 0)

    # ------------------------------------------------------------------
    # [P1-7] Non-multiple owner_labels exact floor(x/cell_px) alignment
    # ------------------------------------------------------------------
    def test_p1_7_focus_split_non_multiple_owner_labels_exact_floor_alignment(self):
        cases = [
            # (name, H, W, cell_px, seam1_x, seam2_x, seam1_cols, seam2_cols)
            ("135x135_cell32_5x5", 135, 135, 32, 64, 128, (1, 2), (3, 4)),
            ("108x108_cell16_7x7", 108, 108, 16, 48, 96, (2, 3), (5, 6)),
        ]

        for name, h, w, cell_px, seam1_x, seam2_x, (c1_l, c1_r), (c2_l, c2_r) in cases:
            with self.subTest(case=name):
                ch = math.ceil(h / cell_px)
                cw = math.ceil(w / cell_px)

                # 3-owner layout: owner 1 [0..seam1_x), owner 2 [seam1_x..seam2_x), owner 3 [seam2_x..W) (partial block!)
                labels = torch.ones((h, w), dtype=torch.int64, device=DEVICE)
                labels[:, seam1_x:seam2_x] = 2
                labels[:, seam2_x:] = 3

                # Matching cell-grid optical sigma: owner 1 = 0.7 px, owner 2 = 4.5 px, owner 3 = 0.7 px.
                sig_grid = torch.zeros((ch, cw), dtype=torch.float32, device=DEVICE)
                for cx in range(cw):
                    x_start = cx * cell_px
                    owner_val = int(labels[0, x_start].item())
                    sig_grid[:, cx] = 4.5 if owner_val == 2 else 0.7
                fm = _make_optical_focus_map(sig_grid, cell_px=cell_px, confidence=0.95)

                # Mandatory In-Test Negative Control (Rule 3): show Fn.interpolate(..., mode="nearest")
                # shifts the partial-edge block boundary and COMPLETELY MISSES owner 3!
                interp_lbl = Fn.interpolate(
                    labels[None, None].float(), size=(ch, cw), mode="nearest"
                ).squeeze(0).squeeze(0).long()
                self.assertEqual(
                    int(interp_lbl[0, cw - 1].item()),
                    2,
                    f"{name}: expected naive Fn.interpolate nearest to mis-sample partial col {cw - 1} as owner 2!",
                )

                res = run_focus_split(fm, owner_labels=labels)
                self.assertIsNone(res.front_behind_opinion)
                self.assertEqual(res.vote_role, "extra_vote_only")
                self.assertEqual(tuple(res.split_vote.shape), (ch, cw))
                self.assertIsNotNone(res.dual_owner_ids)

                # Seam (1, 2) must align EXACTLY with (c1_l, c1_r).
                self.assertIn((1, 2), res.piece_split_votes)
                self.assertGreater(res.piece_split_votes[(1, 2)], 0.5)
                self.assertGreater(float(res.split_vote[:, c1_l].mean().item()), 0.5)
                self.assertGreater(float(res.split_vote[:, c1_r].mean().item()), 0.5)
                self.assertTrue(bool((res.dual_owner_ids[0, :, c1_l] == 1).all().item()))
                self.assertTrue(bool((res.dual_owner_ids[1, :, c1_l] == 2).all().item()))
                self.assertTrue(bool((res.dual_owner_ids[0, :, c1_r] == 2).all().item()))
                self.assertTrue(bool((res.dual_owner_ids[1, :, c1_r] == 1).all().item()))

                # Seam (2, 3) at the PARTIAL edge block MUST align EXACTLY with (c2_l, c2_r).
                self.assertIn(
                    (2, 3),
                    res.piece_split_votes,
                    f"{name}: missed partial-edge seam (2, 3)! piece_split_votes={res.piece_split_votes}",
                )
                self.assertGreater(res.piece_split_votes[(2, 3)], 0.5)
                self.assertGreater(float(res.split_vote[:, c2_l].mean().item()), 0.5)
                self.assertGreater(float(res.split_vote[:, c2_r].mean().item()), 0.5)
                self.assertTrue(bool((res.dual_owner_ids[0, :, c2_l] == 2).all().item()))
                self.assertTrue(bool((res.dual_owner_ids[1, :, c2_l] == 3).all().item()))
                self.assertTrue(bool((res.dual_owner_ids[0, :, c2_r] == 3).all().item()))
                self.assertTrue(bool((res.dual_owner_ids[1, :, c2_r] == 2).all().item()))

                # Interior non-seam column 0 must have exact 0.0 vote.
                self.assertEqual(float(res.split_vote[:, 0].max().item()), 0.0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
