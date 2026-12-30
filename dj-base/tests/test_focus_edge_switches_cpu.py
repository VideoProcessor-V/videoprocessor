r"""test_focus_edge_switches_cpu.py: Pure-CPU unit & adversarial negative-control suite for
Items 11 (`focus_split`), 11b (`edge_blur_order`), 11c (`sharp_pixel`) and the motion-blur
leakage diagnostic (Entries #32 & #33).

ZERO CUDA / GPU execution allowed. Run with:
  CUDA_VISIBLE_DEVICES=-1 OMP_NUM_THREADS=1 MKL_NUM_THREADS=1 \
    D:\hfr\venv\Scripts\python.exe -B \
    D:\codex\reviews-scratch\dj-base\tests\test_focus_edge_switches_cpu.py -v
"""
from __future__ import annotations

import os

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["OMP_NUM_THREADS"] = "1"
os.environ["MKL_NUM_THREADS"] = "1"
os.environ["PYTHONDONTWRITEBYTECODE"] = "1"

import ast
import json
import math
import re
import struct
import sys
import tempfile
import unittest
from typing import List, Tuple

import numpy as np
import torch
import torch.nn.functional as Fn

# Hard pure-CPU guard (ZERO GPU execution!)
torch.cuda.is_available = lambda: False
torch.cuda.empty_cache = lambda: None
torch.set_grad_enabled(False)

DJ_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if DJ_ROOT not in sys.path:
    sys.path.insert(0, DJ_ROOT)

from settings import VALID_CARD_FORMS
from stations.focus_edge_switches import (
    BOX_PSF_STD_DIVISOR,
    FOCUS_CHANGE_THRESHOLD,
    FOCUS_MAP_BYTES_PER_BLOCK,
    FOCUS_MIN_CONFIDENCE,
    RIM_ALPHA_97_Z,
    SWITCH_CARDS,
    FocusMapData,
    FocusMapFlag,
    _gaussian_blur_2d,
    _motion_blur_2d,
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


def _make_rich_2d_texture(
    H: int,
    W: int,
    *,
    mean_val: float,
    amp: float,
    seed: int = 1,
) -> torch.Tensor:
    """Deterministic multi-frequency 2D texture (zero-mean oscillatory + band-rich detail around mean_val)."""
    g = torch.Generator(device="cpu").manual_seed(seed)
    yy, xx = torch.meshgrid(
        torch.arange(H, dtype=torch.float32),
        torch.arange(W, dtype=torch.float32),
        indexing="ij",
    )
    # Realistic multi-scale 1/f-like 2D surface: coarse structure + mid waves + crisp micro-texture
    waves = (
        0.35 * torch.sin(xx * 0.24 + 0.4) * torch.cos(yy * 0.22 - 0.3)
        + 0.30 * torch.sin(xx * 0.95 + 0.3) * torch.cos(yy * 0.85 - 0.2)
        + 0.20 * torch.cos((xx + yy) * 0.72 + 0.7)
        + 0.15 * torch.sin((xx - yy) * 1.15 - 0.5)
    )
    # Add deterministic crisp pixel texture
    micro = torch.randn((H, W), generator=g)
    micro = micro - micro.mean()
    micro = micro / micro.std().clamp(min=1e-6)
    tex = 0.65 * waves + 0.35 * micro
    tex = (tex - tex.mean()) / tex.std().clamp(min=1e-6)
    return (mean_val + amp * tex).clamp(64.0, 940.0)


def _synthesize_marshall_occlusion_image(
    H: int,
    W: int,
    mask_a: torch.Tensor,
    *,
    mean_a: float,
    mean_b: float,
    amp_a: float,
    amp_b: float,
    sigma_a: float,
    sigma_b: float,
    a_in_front: bool,
    sigma_grain: float = 0.0,
    seed: int = 10,
    front_motion_vx: float = 0.0,
    front_motion_vy: float = 0.0,
    shutter_duty: float = 0.5,
) -> torch.Tensor:
    """Physically exact Marshall et al. (1996) Appendix A occlusion-edge blur image:
        I = (PSF_front * M_front) * T_front + (PSF_front * (1 - M_front)) * T_back + grain
    where T_front is blurred by sigma_front, T_back is blurred by sigma_back, and the occluding
    alpha ramp inherits strictly the FRONT surface's optical PSF (plus optional front motion PSF).
    """
    tex_a_raw = _make_rich_2d_texture(H, W, mean_val=mean_a, amp=amp_a, seed=seed)
    tex_b_raw = _make_rich_2d_texture(H, W, mean_val=mean_b, amp=amp_b, seed=seed + 101)
    tex_a = _gaussian_blur_2d(tex_a_raw, sigma_a) if sigma_a > 0.0 else tex_a_raw
    tex_b = _gaussian_blur_2d(tex_b_raw, sigma_b) if sigma_b > 0.0 else tex_b_raw

    m_front = mask_a.float() if a_in_front else (~mask_a).float()
    sig_front = sigma_a if a_in_front else sigma_b
    alpha_front = _gaussian_blur_2d(m_front, sig_front) if sig_front > 0.0 else m_front

    if abs(front_motion_vx) > 0.0 or abs(front_motion_vy) > 0.0:
        alpha_front = _motion_blur_2d(alpha_front, front_motion_vx, front_motion_vy, shutter_duty=shutter_duty)
        if a_in_front:
            tex_a = _motion_blur_2d(tex_a, front_motion_vx, front_motion_vy, shutter_duty=shutter_duty)
        else:
            tex_b = _motion_blur_2d(tex_b, front_motion_vx, front_motion_vy, shutter_duty=shutter_duty)

    t_front = tex_a if a_in_front else tex_b
    t_back = tex_b if a_in_front else tex_a
    img = alpha_front * t_front + (1.0 - alpha_front) * t_back
    if sigma_grain > 0.0:
        g = torch.Generator(device="cpu").manual_seed(seed + 777)
        img = img + torch.randn((H, W), generator=g) * float(sigma_grain)
    return img


def _make_side_focus_map(
    H: int,
    W: int,
    mask_a: torch.Tensor,
    *,
    in_focus_a: float,
    in_focus_b: float,
    conf_a: float = 0.95,
    conf_b: float = 0.95,
    sigma_a: float | None = None,
    sigma_b: float | None = None,
    cell_px: int = 16,
) -> FocusMapData:
    ch = (H + cell_px - 1) // cell_px
    cw = (W + cell_px - 1) // cell_px
    a_frac = Fn.interpolate(mask_a[None, None].float(), size=(ch, cw), mode="area")[0, 0]
    is_a = a_frac >= 0.5
    in_f = torch.where(is_a, torch.full((ch, cw), in_focus_a), torch.full((ch, cw), in_focus_b))
    conf = torch.where(is_a, torch.full((ch, cw), conf_a), torch.full((ch, cw), conf_b))
    valid = conf > 0.0
    sig_t = None
    if sigma_a is not None and sigma_b is not None:
        sig_t = torch.where(is_a, torch.full((ch, cw), float(sigma_a)), torch.full((ch, cw), float(sigma_b)))
    return FocusMapData(
        in_focus=in_f,
        confidence=conf,
        valid=valid,
        cell_px=cell_px,
        sigma_px=sig_t,
        source_format="synthetic_test",
    )


class TestCardMetadataAndFocusMapLoader(unittest.TestCase):
    def test_entry23_switch_cards_honest_and_valid(self):
        self.assertEqual(set(SWITCH_CARDS.keys()), {"focus_split", "edge_blur_order", "sharp_pixel"})
        self.assertEqual(get_switch_card("focus_split").card_form, "cells")
        self.assertEqual(get_switch_card("edge_blur_order").card_form, "outline tiles")
        self.assertEqual(get_switch_card("sharp_pixel").card_form, "outline tiles")
        for name, card in SWITCH_CARDS.items():
            self.assertEqual(card.station, 3)
            self.assertIn(card.card_form, VALID_CARD_FORMS, f"{name} invalid card_form")
            self.assertTrue(math.isfinite(card.card_ms_est) and card.card_ms_est > 0.0)
            self.assertTrue(card.card_ms_basis.strip())
            self.assertGreaterEqual(len(card.literature_sources), 1)
            self.assertTrue(card.primary_text_status.strip())
        with self.assertRaises(KeyError):
            get_switch_card("nonexistent_switch")

    def test_focus_map_loader_packed_bin_npy_npz_and_fail_loudly(self):
        ch, cw = 4, 6
        # Pack exact VP-V FocusMap::Block (<HhHH) bytes
        raw_buf = bytearray()
        for r in range(ch):
            for c in range(cw):
                defocus_f = 0.1 if c < 3 else 0.85
                delta_f = -0.2 if c < 3 else 0.3
                conf_f = 0.9 if r < 3 else 0.05
                flags = int(FocusMapFlag.VALID) if r < 3 else 0
                raw_buf.extend(
                    struct.pack(
                        "<HhHH",
                        round(defocus_f * 65535.0),
                        round(delta_f * 32767.0),
                        round(conf_f * 65535.0),
                        flags,
                    )
                )
        self.assertEqual(len(raw_buf), ch * cw * FOCUS_MAP_BYTES_PER_BLOCK)

        with tempfile.TemporaryDirectory() as tmpdir:
            bin_path = os.path.join(tmpdir, "fm.bin")
            meta_path = os.path.join(tmpdir, "fm_meta.json")
            with open(bin_path, "wb") as fh:
                fh.write(raw_buf)
            with open(meta_path, "w", encoding="utf-8") as fh:
                json.dump({"grid_hw": [ch, cw], "cell_px": 16}, fh)

            fm_bin = load_focus_map(bin_path)
            self.assertEqual(fm_bin.in_focus.shape, (ch, cw))
            self.assertAlmostEqual(float(fm_bin.in_focus[0, 0].item()), 0.9, places=3)
            self.assertAlmostEqual(float(fm_bin.in_focus[0, 4].item()), 0.15, places=3)
            self.assertAlmostEqual(float(fm_bin.confidence[0, 0].item()), 0.9, places=3)
            self.assertTrue(bool(fm_bin.valid[0, 0].item()))
            self.assertFalse(bool(fm_bin.valid[3, 0].item()))
            self.assertAlmostEqual(float(fm_bin.delta[0, 0].item()), -0.2, places=3)

            # .npy (CH, CW, 2) round-trip
            npy_path = os.path.join(tmpdir, "fm.npy")
            arr_hwc = np.stack([fm_bin.in_focus.numpy(), fm_bin.confidence.numpy()], axis=-1)
            np.save(npy_path, arr_hwc)
            fm_npy = load_focus_map(npy_path)
            self.assertTrue(torch.allclose(fm_npy.in_focus, fm_bin.in_focus, atol=1e-5))

            # .npz round-trip
            npz_path = os.path.join(tmpdir, "fm.npz")
            np.savez(npz_path, defocus=1.0 - fm_bin.in_focus.numpy(), confidence=fm_bin.confidence.numpy(), cell_px=16)
            fm_npz = load_focus_map(npz_path)
            self.assertTrue(torch.allclose(fm_npz.in_focus, fm_bin.in_focus, atol=1e-5))

            # Fail loudly on missing file, truncated packed bytes, and NaN tensors (no silent fallback!)
            with self.assertRaises(FileNotFoundError):
                load_focus_map(os.path.join(tmpdir, "does_not_exist.npy"))
            with self.assertRaises(ValueError):
                load_focus_map(bytes(raw_buf[:-3]), grid_hw=(ch, cw))
            bad_t = torch.stack([fm_bin.in_focus, fm_bin.confidence], dim=-1)
            bad_t[0, 0, 0] = float("nan")
            with self.assertRaises(ValueError):
                load_focus_map(bad_t)

    def test_focus_sigma_roundtrip_physics(self):
        sig = torch.tensor([1.0, 1.5, 2.0, 3.0], dtype=torch.float32)
        in_f = sigma_px_to_focus_score(sig)
        sig_rt = focus_score_to_sigma_px(in_f)
        self.assertTrue(torch.allclose(sig_rt, sig, atol=1e-4))

    def test_load_focus_map_rejects_empty_grid_mismatched_shapes_and_nonfinite_optional_fields(self):
        """MUST-FIX #2: load_focus_map rejects empty/negative grid_hw, mismatched optional field shapes,
        non-finite delta/sigma_px, and negative sigma_px across both FocusMapData and Mapping paths."""
        # Empty or negative grid_hw on raw packed bytes must raise ValueError
        with self.assertRaises(ValueError):
            load_focus_map(b"", grid_hw=(0, 0))
        with self.assertRaises(ValueError):
            load_focus_map(b"", grid_hw=(-2, 4))

        base_f = torch.full((4, 6), 0.8, dtype=torch.float32)
        base_c = torch.full((4, 6), 0.9, dtype=torch.float32)
        base_v = torch.ones((4, 6), dtype=torch.bool)

        # Non-finite or negative sigma_px / non-finite delta rejected on FocusMapData & Mapping
        for bad_val in (float("nan"), float("inf"), float("-inf"), -0.25):
            bad_sig = torch.full((4, 6), 1.5, dtype=torch.float32)
            bad_sig[1, 2] = bad_val
            fm_bad = FocusMapData(in_focus=base_f, confidence=base_c, valid=base_v, sigma_px=bad_sig)
            with self.assertRaises(ValueError):
                load_focus_map(fm_bad)
            with self.assertRaises(ValueError):
                load_focus_map({"in_focus": base_f, "confidence": base_c, "sigma_px": bad_sig})

        for bad_val in (float("nan"), float("inf"), float("-inf")):
            bad_delta = torch.zeros((4, 6), dtype=torch.float32)
            bad_delta[0, 1] = bad_val
            fm_bad_d = FocusMapData(in_focus=base_f, confidence=base_c, valid=base_v, delta=bad_delta)
            with self.assertRaises(ValueError):
                load_focus_map(fm_bad_d)
            with self.assertRaises(ValueError):
                load_focus_map({"in_focus": base_f, "confidence": base_c, "delta": bad_delta})

        # Mismatched shapes on valid, delta, flags, sigma_px rejected on both paths
        wrong_bool = torch.ones((3, 6), dtype=torch.bool)
        wrong_f32 = torch.ones((4, 5), dtype=torch.float32)
        wrong_i32 = torch.ones((3, 5), dtype=torch.int32)
        for bad_kw in (
            {"valid": wrong_bool},
            {"delta": wrong_f32},
            {"flags": wrong_i32},
            {"sigma_px": wrong_f32},
        ):
            fm_mis = FocusMapData(
                in_focus=base_f,
                confidence=base_c,
                valid=bad_kw.get("valid", base_v),
                delta=bad_kw.get("delta"),
                flags=bad_kw.get("flags"),
                sigma_px=bad_kw.get("sigma_px"),
            )
            with self.assertRaises(ValueError):
                load_focus_map(fm_mis)
            map_in = {"in_focus": base_f, "confidence": base_c, **bad_kw}
            with self.assertRaises(ValueError):
                load_focus_map(map_in)

    def test_load_focus_map_and_focus_split_preserve_non_cpu_device_when_device_is_none(self):
        """MUST-FIX #3: when device=None, load_focus_map & run_focus_split infer device from
        tensor-backed inputs instead of silently moving them to CPU (verified pure-CPU via 'meta')."""
        meta_dev = torch.device("meta")
        mf = torch.empty((4, 6), dtype=torch.float32, device=meta_dev)
        mc = torch.empty((4, 6), dtype=torch.float32, device=meta_dev)
        mv = torch.empty((4, 6), dtype=torch.bool, device=meta_dev)

        # 1. FocusMapData on non-CPU device stays on that device when device=None
        fm_meta = FocusMapData(in_focus=mf, confidence=mc, valid=mv)
        loaded_fm = load_focus_map(fm_meta, device=None)
        self.assertEqual(loaded_fm.in_focus.device.type, "meta")
        self.assertEqual(loaded_fm.confidence.device.type, "meta")
        self.assertEqual(loaded_fm.valid.device.type, "meta")

        # 2. Mapping with non-CPU tensors stays on that device when device=None
        loaded_map = load_focus_map({"in_focus": mf, "confidence": mc, "valid": mv}, device=None)
        self.assertEqual(loaded_map.in_focus.device.type, "meta")

        # 3. 3D Tensor on non-CPU device stays on that device when device=None
        t_meta = torch.empty((4, 6, 2), dtype=torch.float32, device=meta_dev)
        loaded_t = load_focus_map(t_meta, device=None)
        self.assertEqual(loaded_t.in_focus.device.type, "meta")

        # 4. run_focus_split with numpy focus_map + non-CPU auxiliary tensor passes inferred device
        from unittest import mock

        np_fm = np.stack([np.full((4, 6), 0.8, dtype=np.float32), np.full((4, 6), 0.9, dtype=np.float32)], axis=-1)
        for kw_name, meta_aux in (
            ("owner_labels", torch.empty((4, 6), dtype=torch.int64, device=meta_dev)),
            ("motion_field", torch.empty((2, 4, 6), dtype=torch.float32, device=meta_dev)),
            ("front_mask", torch.empty((4, 6), dtype=torch.bool, device=meta_dev)),
            ("boundary_mask", torch.empty((4, 6), dtype=torch.bool, device=meta_dev)),
        ):
            captured: List[object] = []

            class _StopAfterLoad(Exception):
                pass

            def _spy_load(src, *, device=None, **kwargs):
                captured.append(device)
                raise _StopAfterLoad()

            with mock.patch("stations.focus_edge_switches.load_focus_map", side_effect=_spy_load):
                with self.assertRaises(_StopAfterLoad):
                    run_focus_split(np_fm, **{kw_name: meta_aux})
            self.assertEqual(len(captured), 1)
            self.assertIsNotNone(captured[0], f"run_focus_split did not infer device from {kw_name}")
            self.assertEqual(torch.device(captured[0]).type, "meta")


class TestMotionBlurLeakageDiagnostic(unittest.TestCase):
    def test_probe_detects_motion_blur_leakage_in_vpv_v2_and_clears_motion_immune_control(self):
        """Entry #32 #3: VP-V kFocusMap v2 (isotropic Sobel) leaks directional motion blur into
        defocus; probe detects this objectively and computes the shutter-physics speed gate.
        Negative control: a directional motion-blur-immune map is reported as motion_blur_leaks=False!"""
        rep_vpv = probe_focus_motion_blur_leakage(
            test_sigma_opt_px=2.5,
            motion_angle_rad=0.0,
            shutter_duty=0.5,
            cell_px=16,
            probe_cells=8,
        )
        # Sharp baseline is sharp, optical Gaussian blur drops in_focus cleanly
        self.assertGreater(rep_vpv.in_focus_sharp, 0.70)
        self.assertLess(rep_vpv.in_focus_optical, 0.30)
        # Directional motion blur ALSO drops isotropic kFocusMap in_focus -> leakage detected!
        self.assertTrue(rep_vpv.motion_blur_leaks, f"Expected VP-V v2 kFocusMap to leak motion blur: {rep_vpv.summary}")
        self.assertGreater(rep_vpv.leakage_ratio, 0.25)
        self.assertTrue(math.isfinite(rep_vpv.recommended_motion_speed_gate_px))
        # Exact shutter derivation: v_gate = 0.5 * sqrt(12) / 0.5 = sqrt(12) = 2*sqrt(3) ~= 3.464 px
        self.assertAlmostEqual(rep_vpv.recommended_motion_speed_gate_px, math.sqrt(12.0), places=4)
        # Physical anisotropy diagnostic distinguishes isotropic optical (~0.5) from directional motion (<<0.5)
        self.assertGreater(rep_vpv.gradient_anisotropy_optical, 0.40)
        self.assertLess(rep_vpv.gradient_anisotropy_optical, 0.60)
        self.assertLess(rep_vpv.gradient_anisotropy_motion, 0.25)

        # Honesty / Negative Control: a hypothetical motion-blur-immune focus map that measures sharpness
        # strictly perpendicular to motion direction (marking blocks without vertical gradient energy as
        # low-confidence so horizontal motion blur along x never leaks!) MUST report motion_blur_leaks == False!
        def _motion_immune_focus_fn(Y_full: torch.Tensor, sigma_grain: float) -> FocusMapData:
            # Evaluate sharpness using ONLY vertical derivative (gy, perpendicular to motion_angle=0)
            gy = Y_full[2:, :] - Y_full[:-2, :]
            gy = Fn.pad(gy[None, None], (0, 0, 1, 1), mode="replicate")[0, 0]
            b = 16
            H, W = Y_full.shape
            ch, cw = H // b, W // b
            g2 = (gy * gy).view(ch, b, cw, b)
            g4 = g2 * g2
            g2_sum = g2.sum(dim=(1, 3))
            peak = torch.where(g2_sum > 1e-6, g4.sum(dim=(1, 3)) / g2_sum.clamp(min=1e-6), torch.zeros_like(g2_sum))
            y_sub = Y_full.view(ch, b, cw, b)
            var_y = y_sub.var(dim=(1, 3), unbiased=False).clamp(min=1.0)
            # Crisp step edge gives peak / (4 * var_y) ~ 1.0; optical sigma=2.5 drops it strongly;
            # horizontal motion leaves vertical-gradient blocks untouched and marks perpendicular blocks conf=0!
            ratio = peak / (4.0 * var_y)
            in_f = ((ratio - 0.15) / (0.85 - 0.15)).clamp(0.0, 1.0)
            # Confident strictly where perpendicular-to-motion energy exists
            gy_mean_e = g2_sum / float(b * b)
            conf = ((gy_mean_e - 2.0) / 28.0).clamp(0.0, 1.0)
            valid = conf >= FOCUS_MIN_CONFIDENCE
            return FocusMapData(in_focus=in_f, confidence=conf, valid=valid, cell_px=b)

        rep_immune = probe_focus_motion_blur_leakage(
            focus_map_fn=_motion_immune_focus_fn,
            test_sigma_opt_px=2.5,
            motion_angle_rad=0.0,
            shutter_duty=0.5,
            cell_px=16,
            probe_cells=8,
        )
        self.assertFalse(rep_immune.motion_blur_leaks, f"Motion-immune map wrongly flagged: {rep_immune.summary}")
        self.assertLess(rep_immune.leakage_ratio, 0.15)
        self.assertTrue(math.isinf(rep_immune.recommended_motion_speed_gate_px))


class TestItem11FocusSplit(unittest.TestCase):
    def test_equal_colour_sharp_vs_blurred_splits_and_offers_dual_owner_without_depth_opinion(self):
        """Item 11: equal-mean-colour sharp-vs-blurred adjacent regions -> split_vote > 0,
        dual_owner_boundary=True, both owners offered, NO front/behind opinion."""
        H, W = 128, 160
        yy, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        mask_a = xx < (W // 2)
        # Equal mean colour (500 vs 500!), static scene: broadband checkerboard step-edge texture
        # (period 32 px: crisp step edges on left, optically blurred sigma=3.5 px on right)
        pat_sharp = 320.0 + 360.0 * ((((xx + 8) // 16) + ((yy + 8) // 16)) % 2).float()
        pat_blur = _gaussian_blur_2d(pat_sharp, 3.5)
        img = torch.where(mask_a, pat_sharp, pat_blur)
        # Verify strictly equal mean luminance on both sides (within 1 code!)
        self.assertLess(abs(float(img[mask_a].mean().item()) - float(img[~mask_a].mean().item())), 1.0)
        fm = compute_vpv_focus_map_v2_ref(img, sigma_grain=0.0, cell_px=16)
        labels = torch.where(mask_a, torch.ones((H, W), dtype=torch.int64), torch.full((H, W), 2, dtype=torch.int64))
        v_zero = torch.zeros((2, H, W), dtype=torch.float32)

        res = run_focus_split(
            fm,
            owner_labels=labels,
            motion_field=v_zero,
            motion_blur_leaks=True,
        )
        self.assertEqual(res.card_form, "cells")
        self.assertIsNone(res.front_behind_opinion)
        self.assertEqual(res.vote_role, "extra_vote_only")
        # Boundary cells between columns 4 and 5 (W=160 -> cw=10, split between col 4 and 5) fire cleanly
        self.assertGreater(float(res.split_vote[:, 4:6].mean().item()), 0.5)
        self.assertTrue(bool(res.dual_owner_boundary[:, 4].all().item()))
        self.assertTrue(bool(res.dual_owner_boundary[:, 5].all().item()))
        # Interior cells away from boundary have zero split vote
        self.assertEqual(float(res.split_vote[:, 0:2].max().item()), 0.0)
        self.assertEqual(float(res.split_vote[:, 8:10].max().item()), 0.0)
        # Piece pair (1, 2) blocked from joining & both owners offered on boundary cells
        self.assertIn((1, 2), res.piece_split_votes)
        self.assertGreater(res.piece_split_votes[(1, 2)], 0.5)
        self.assertIsNotNone(res.dual_owner_ids)
        self.assertTrue(bool((res.dual_owner_ids[0, :, 4] == 1).all().item()))
        self.assertTrue(bool((res.dual_owner_ids[1, :, 4] == 2).all().item()))
        self.assertTrue(bool((res.dual_owner_ids[0, :, 5] == 2).all().item()))
        self.assertTrue(bool((res.dual_owner_ids[1, :, 5] == 1).all().item()))

    def test_plain_low_confidence_regions_receive_strictly_zero_vote(self):
        """Hard rule (Entry #32 #2): plain / low-confidence areas MUST produce strictly 0.0 vote."""
        ch, cw = 8, 10
        # Huge artificial sharpness difference, but low confidence (< 0.3) on one or both sides
        in_f = torch.zeros((ch, cw), dtype=torch.float32)
        in_f[:, :5] = 0.98
        in_f[:, 5:] = 0.02
        conf_both_low = torch.full((ch, cw), 0.15, dtype=torch.float32)
        fm_low = FocusMapData(in_focus=in_f, confidence=conf_both_low, valid=torch.ones((ch, cw), dtype=torch.bool))
        res_both = run_focus_split(fm_low)
        self.assertEqual(float(res_both.split_vote.max().item()), 0.0)
        self.assertFalse(bool(res_both.dual_owner_boundary.any().item()))

        # One side confident (0.95), adjacent side plain (0.20 < 0.30) -> STILL strictly 0.0 vote!
        conf_one_plain = torch.full((ch, cw), 0.95, dtype=torch.float32)
        conf_one_plain[:, 5:] = 0.20
        fm_one = FocusMapData(in_focus=in_f, confidence=conf_one_plain, valid=torch.ones((ch, cw), dtype=torch.bool))
        res_one = run_focus_split(fm_one)
        self.assertEqual(float(res_one.split_vote.max().item()), 0.0)
        self.assertFalse(bool(res_one.dual_owner_boundary.any().item()))

        # Real flat image through VP-V v2 reference -> confidence ~0 -> 0.0 vote
        flat_img = torch.full((128, 160), 420.0, dtype=torch.float32)
        fm_flat = compute_vpv_focus_map_v2_ref(flat_img, sigma_grain=0.0, cell_px=16)
        res_flat = run_focus_split(fm_flat)
        self.assertEqual(float(res_flat.split_vote.max().item()), 0.0)

    def test_motion_blur_gate_blocks_leaked_vote_with_ungated_negative_control(self):
        """Fast motion smears an optically sharp surface in VP-V kFocusMap; protected focus_split
        auto-gates vote to 0.0 while un-gated baseline fires false split vote on exact same input!"""
        H, W = 128, 160
        _, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        mask_static = xx < (W // 2)
        # Vertical slats / wall pattern (period 32 px): sharp static on left, smeared by fast horizontal pan on right!
        wall_pat = 320.0 + 360.0 * (torch.sin(2.0 * math.pi * (xx.float() + 8.0) / 32.0) >= 0.0).float()
        fast_vx = 18.0
        smeared_right = _motion_blur_2d(wall_pat, fast_vx, 0.0, shutter_duty=0.5)
        img = torch.where(mask_static, wall_pat, smeared_right)

        fm = compute_vpv_focus_map_v2_ref(img, sigma_grain=0.0, cell_px=16)
        v_field = torch.zeros((2, H, W), dtype=torch.float32)
        v_field[0] = torch.where(mask_static, torch.zeros((H, W)), torch.full((H, W), fast_vx))

        # Mandatory in-test NEGATIVE CONTROL: un-gated focus_split (ignoring motion leakage) misfires!
        res_ungated = run_focus_split(fm, motion_field=None, motion_blur_leaks=True)
        self.assertGreater(
            float(res_ungated.split_vote[:, 4:6].mean().item()),
            0.30,
            "Negative control failed: fast motion blur did not create false split vote in un-gated kFocusMap!",
        )

        # Protected focus_split with motion field & leakage gate -> strictly 0.0 vote on fast boundary!
        res_gated = run_focus_split(fm, motion_field=v_field, motion_unit="full_px", shutter_duty=0.5, motion_blur_leaks=True)
        self.assertEqual(
            float(res_gated.split_vote[:, 4:6].max().item()),
            0.0,
            "Protected focus_split leaked a motion-blur split vote across fast-moving boundary!",
        )
        self.assertFalse(bool(res_gated.dual_owner_boundary[:, 4:6].any().item()))

    def test_optical_blur_rim_width_wide_for_blurred_foreground_narrow_for_sharp_foreground(self):
        """Entry #32 #4: rim_ramp optical width reflects strictly the FRONT object's optical blur."""
        H, W = 96, 128
        _, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        fg_mask = xx < (W // 2)
        boundary = (xx == (W // 2) - 1) | (xx == (W // 2))

        # Case A: Blurred foreground shoulder (sigma=4.0 px) over sharp background (sigma=0.7 px)
        fm_blur_fg = _make_side_focus_map(
            H, W, fg_mask, in_focus_a=0.05, in_focus_b=0.95, sigma_a=4.0, sigma_b=0.7, cell_px=16
        )
        res_blur_fg = run_focus_split(fm_blur_fg, front_mask=fg_mask, boundary_mask=boundary, out_hw=(H, W))
        rim_wide = float(res_blur_fg.optical_blur_rim_width[boundary].mean().item())

        # Case B: Sharp foreground cheek (sigma=0.7 px) over blurred background room (sigma=4.0 px)
        fm_sharp_fg = _make_side_focus_map(
            H, W, fg_mask, in_focus_a=0.95, in_focus_b=0.05, sigma_a=0.7, sigma_b=4.0, cell_px=16
        )
        res_sharp_fg = run_focus_split(fm_sharp_fg, front_mask=fg_mask, boundary_mask=boundary, out_hw=(H, W))
        rim_narrow = float(res_sharp_fg.optical_blur_rim_width[boundary].mean().item())

        self.assertAlmostEqual(rim_wide, RIM_ALPHA_97_Z * 4.0, places=2)
        self.assertAlmostEqual(rim_narrow, RIM_ALPHA_97_Z * 0.7, places=2)
        self.assertGreater(rim_wide, 4.0 * rim_narrow)
        # Non-boundary pixels stay 0 when boundary_mask is provided
        self.assertEqual(float(res_blur_fg.optical_blur_rim_width[~boundary].max().item()), 0.0)

    def test_plain_or_invalid_boundary_cell_receives_strictly_zero_vote_even_with_confident_interiors(self):
        """MUST-FIX #4 (Entry #32 #2): 1-cell-deeper interior stepping in run_focus_split MUST NOT
        produce split_vote > 0 or dual_owner_boundary=True on plain (conf < 0.3) or invalid boundary cells."""
        ch, cw = 8, 10
        # Vertical cross-owner seam between col 4 (owner 1, sharp) and col 5 (owner 2, blurred)
        in_f = torch.full((ch, cw), 0.95, dtype=torch.float32)
        in_f[:, 5:] = 0.05
        labels_v = torch.ones((ch, cw), dtype=torch.int64)
        labels_v[:, 5:] = 2

        # Case 1: right boundary col 5 is plain (conf=0.10 < 0.30), while interior cols 0..4 and 6..9 are 0.95!
        conf_plain_col = torch.full((ch, cw), 0.95, dtype=torch.float32)
        conf_plain_col[:, 5] = 0.10
        fm_plain_col = FocusMapData(in_focus=in_f, confidence=conf_plain_col, valid=torch.ones((ch, cw), dtype=torch.bool))
        res_plain_col = run_focus_split(fm_plain_col, owner_labels=labels_v)
        self.assertEqual(float(res_plain_col.split_vote[:, 5].max().item()), 0.0)
        self.assertEqual(float(res_plain_col.split_vote[:, 4].max().item()), 0.0)
        self.assertFalse(bool(res_plain_col.dual_owner_boundary[:, 4:6].any().item()))

        # Case 2: left boundary col 4 is invalid (valid=False) even with high confidence
        valid_inv_col = torch.ones((ch, cw), dtype=torch.bool)
        valid_inv_col[:, 4] = False
        fm_inv_col = FocusMapData(in_focus=in_f, confidence=torch.full((ch, cw), 0.95), valid=valid_inv_col)
        res_inv_col = run_focus_split(fm_inv_col, owner_labels=labels_v)
        self.assertEqual(float(res_inv_col.split_vote[:, 4:6].max().item()), 0.0)
        self.assertFalse(bool(res_inv_col.dual_owner_boundary[:, 4:6].any().item()))

        # Case 3: horizontal cross-owner seam between row 3 (owner 1) and row 4 (owner 2), row 4 plain
        in_f_h = torch.full((ch, cw), 0.95, dtype=torch.float32)
        in_f_h[4:, :] = 0.05
        labels_h = torch.ones((ch, cw), dtype=torch.int64)
        labels_h[4:, :] = 2
        conf_plain_row = torch.full((ch, cw), 0.95, dtype=torch.float32)
        conf_plain_row[4, :] = 0.12
        fm_plain_row = FocusMapData(in_focus=in_f_h, confidence=conf_plain_row, valid=torch.ones((ch, cw), dtype=torch.bool))
        res_plain_row = run_focus_split(fm_plain_row, owner_labels=labels_h)
        self.assertEqual(float(res_plain_row.split_vote[3:5, :].max().item()), 0.0)
        self.assertFalse(bool(res_plain_row.dual_owner_boundary[3:5, :].any().item()))

    def test_nan_and_inf_in_motion_field_never_poison_focus_split_and_gate_to_zero(self):
        """MUST-FIX #2: NaN/Inf in motion_field must gate affected cells strictly to 0.0, keep
        plain cells strictly 0.0 (never 0.0 * NaN == NaN), and never poison healthy cells."""
        ch, cw = 8, 10
        in_f = torch.full((ch, cw), 0.95, dtype=torch.float32)
        in_f[:, 5:] = 0.05
        conf = torch.full((ch, cw), 0.95, dtype=torch.float32)
        conf[6:, :] = 0.10  # Bottom 2 rows are plain (low confidence)
        labels = torch.ones((ch, cw), dtype=torch.int64)
        labels[:, 5:] = 2
        fm = FocusMapData(in_focus=in_f, confidence=conf, valid=torch.ones((ch, cw), dtype=torch.bool))

        v_bad = torch.zeros((2, ch, cw), dtype=torch.float32)
        v_bad[0, 1, 5] = float("nan")      # NaN on confident boundary cell
        v_bad[1, 2, 4] = float("inf")      # +Inf on confident boundary cell
        v_bad[0, 3, 5] = float("-inf")     # -Inf on confident boundary cell
        v_bad[0, 6, 5] = float("nan")      # NaN on plain low-confidence cell!
        v_bad[1, 7, 4] = float("inf")      # +Inf on plain low-confidence cell!

        res = run_focus_split(fm, owner_labels=labels, motion_field=v_bad, motion_blur_leaks=True)
        # Zero NaN/Inf anywhere in any output tensor!
        self.assertTrue(bool(torch.isfinite(res.split_vote).all().item()))
        self.assertTrue(bool(torch.isfinite(res.split_vote_h).all().item()))
        self.assertTrue(bool(torch.isfinite(res.split_vote_v).all().item()))
        self.assertTrue(bool(torch.isfinite(res.motion_gate).all().item()))
        self.assertTrue(bool(torch.isfinite(res.optical_blur_rim_width).all().item()))
        # Affected cells strictly gated to 0.0
        for r_bad, c_bad in ((1, 5), (2, 4), (3, 5), (6, 5), (7, 4)):
            self.assertEqual(float(res.motion_gate[r_bad, c_bad].item()), 0.0)
        self.assertEqual(float(res.split_vote_h[1, 4].item()), 0.0)
        self.assertEqual(float(res.split_vote_h[2, 4].item()), 0.0)
        self.assertEqual(float(res.split_vote_h[3, 4].item()), 0.0)
        # Plain rows strictly 0.0 everywhere (no 0.0 * NaN contamination!)
        self.assertEqual(float(res.split_vote[6:, :].max().item()), 0.0)
        # Healthy confident boundary rows (0, 4, 5) still fire cleanly!
        for r_ok in (0, 4, 5):
            self.assertGreater(float(res.split_vote_h[r_ok, 4].item()), 0.5)

    def test_export_front_optical_rim_width_with_sigma_px_none_and_input_validation(self):
        """Real kFocusMap path (sigma_px=None) exports wide rim for blurred fg and narrow rim for sharp fg,
        and invalid mask/label/flow ranks raise ValueError."""
        H, W = 96, 128
        _, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        fg_mask = xx < (W // 2)
        boundary = (xx == (W // 2) - 1) | (xx == (W // 2))

        fm_blur = _make_side_focus_map(H, W, fg_mask, in_focus_a=0.05, in_focus_b=0.98, sigma_a=None, sigma_b=None)
        fm_sharp = _make_side_focus_map(H, W, fg_mask, in_focus_a=0.98, in_focus_b=0.05, sigma_a=None, sigma_b=None)
        self.assertIsNone(fm_blur.sigma_px)
        self.assertIsNone(fm_sharp.sigma_px)

        rim_blur = export_front_optical_rim_width(fm_blur, front_mask=fg_mask, boundary_mask=boundary, out_hw=(H, W))
        rim_sharp = export_front_optical_rim_width(fm_sharp, front_mask=fg_mask, boundary_mask=boundary, out_hw=(H, W))
        exp_wide = float((RIM_ALPHA_97_Z * focus_score_to_sigma_px(torch.tensor(0.05))).item())
        exp_narrow = float((RIM_ALPHA_97_Z * focus_score_to_sigma_px(torch.tensor(0.98))).item())
        self.assertAlmostEqual(float(rim_blur[boundary].mean().item()), exp_wide, places=2)
        self.assertAlmostEqual(float(rim_sharp[boundary].mean().item()), exp_narrow, places=2)
        self.assertGreater(float(rim_blur[boundary].mean().item()), 2.5 * float(rim_sharp[boundary].mean().item()))

        # Invalid ndim on owner_labels / front_mask / boundary_mask / motion_field must raise ValueError
        with self.assertRaises(ValueError):
            run_focus_split(fm_blur, owner_labels=torch.ones((1, H, W), dtype=torch.int64))
        with self.assertRaises(ValueError):
            run_focus_split(fm_blur, front_mask=torch.ones((H,), dtype=torch.bool))
        with self.assertRaises(ValueError):
            run_focus_split(fm_blur, boundary_mask=torch.ones((1, H, W), dtype=torch.bool))
        with self.assertRaises(ValueError):
            run_focus_split(fm_blur, motion_field=torch.zeros((H, W), dtype=torch.float32))


class TestItem11bEdgeBlurOrder(unittest.TestCase):
    def test_sharp_fg_over_blurred_bg_distinct_and_equal_colour_all_methods(self):
        """Entry #33 ground-truth matrix (Row 1): sharp A over blurred B -> votes +1 (A in front),
        including equal-mean-colour textured pair, across Zhuo-Sim, Elder-Zucker, and fused modes."""
        H, W = 128, 160
        _, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        mask_a = xx < (W // 2)
        fm = _make_side_focus_map(H, W, mask_a, in_focus_a=0.96, in_focus_b=0.05, sigma_a=0.6, sigma_b=4.0)

        # 1a. Distinct luminance step (bright sharp A over dark blurred B)
        img_distinct = _synthesize_marshall_occlusion_image(
            H, W, mask_a, mean_a=720.0, mean_b=320.0, amp_a=40.0, amp_b=40.0,
            sigma_a=0.6, sigma_b=4.0, a_in_front=True, sigma_grain=2.5, seed=11,
        )
        for meth in ("zhuo_sim", "elder_zucker", "both"):
            res = run_edge_blur_order(img_distinct, mask_a, fm, sigma_grain=2.5, method=meth)
            self.assertEqual(res.card_form, "outline tiles")
            self.assertGreater(res.vote_share, 0.85, f"Low vote_share for {meth}: {res.abstain_reasons}")
            voted = res.order_vote[res.order_vote != 0]
            self.assertTrue(bool((voted == 1).all().item()), f"{meth} did not vote +1 (A in front)")
            self.assertLess(res.diagnostics["mean_sigma_edge_voted"], 1.5)
            # Sparse outline tiles only: strictly fewer than 30% of tiles are active!
            self.assertLess(res.diagnostics["active_tile_frac"], 0.30)

        # 1b. Equal-mean-colour textured pair (mean_a == mean_b == 500.0!)
        img_eq = _synthesize_marshall_occlusion_image(
            H, W, mask_a, mean_a=500.0, mean_b=500.0, amp_a=100.0, amp_b=100.0,
            sigma_a=0.5, sigma_b=4.0, a_in_front=True, sigma_grain=2.5, seed=21,
        )
        res_eq = run_edge_blur_order(img_eq, mask_a, fm, sigma_grain=2.5, method="both")
        self.assertGreater(res_eq.vote_share, 0.75, f"Equal-colour sharp-front failed: {res_eq.abstain_reasons}")
        voted_eq = res_eq.order_vote[res_eq.order_vote != 0]
        self.assertTrue(bool((voted_eq == 1).all().item()), "Equal-colour sharp-front did not vote A (+1) in front!")
        self.assertGreater(res_eq.diagnostics["n_texture_envelope_px"], 0)

    def test_blurred_fg_over_sharp_bg_votes_blurred_in_front_and_beats_naive_sharp_front_control(self):
        """Entry #33 ground-truth matrix (Row 2): blurred A in front of sharp B (soft optical edge)
        MUST vote blurred side A (+1) in front — proving it does NOT naively assume 'sharp = front'!"""
        H, W = 128, 160
        _, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        mask_a = xx < (W // 2)
        fm = _make_side_focus_map(H, W, mask_a, in_focus_a=0.05, in_focus_b=0.96, sigma_a=4.0, sigma_b=0.6)

        # 2a. Distinct luminance step (blurred foreground A over sharp textured background B)
        img_blur_front = _synthesize_marshall_occlusion_image(
            H, W, mask_a, mean_a=300.0, mean_b=700.0, amp_a=40.0, amp_b=50.0,
            sigma_a=4.0, sigma_b=0.6, a_in_front=True, sigma_grain=2.5, seed=31,
        )
        # Mandatory in-test NEGATIVE CONTROL: naive "sharp = front" heuristic picks B (-1) -> 100% WRONG!
        naive_vote = 1 if float(fm.in_focus[:, 0].mean()) > float(fm.in_focus[:, -1].mean()) else -1
        self.assertEqual(naive_vote, -1, "Negative control setup: B is the sharper side")

        for meth in ("zhuo_sim", "elder_zucker", "both"):
            res = run_edge_blur_order(img_blur_front, mask_a, fm, sigma_grain=2.5, method=meth)
            self.assertGreater(res.vote_share, 0.85, f"Low vote_share for {meth}: {res.abstain_reasons}")
            voted = res.order_vote[res.order_vote != 0]
            self.assertTrue(bool((voted == 1).all().item()), f"{meth} wrongly assumed sharp=front!")
            self.assertGreater(res.diagnostics["mean_sigma_edge_voted"], 2.8)

        # 2b. Equal-mean-colour blurred foreground A over sharp textured background B (Marshall vignetting!)
        img_blur_eq = _synthesize_marshall_occlusion_image(
            H, W, mask_a, mean_a=500.0, mean_b=500.0, amp_a=90.0, amp_b=100.0,
            sigma_a=4.0, sigma_b=0.5, a_in_front=True, sigma_grain=2.5, seed=35,
        )
        res_eq = run_edge_blur_order(img_blur_eq, mask_a, fm, sigma_grain=2.5, method="both")
        self.assertGreater(res_eq.vote_share, 0.70, f"Equal-colour blurred-front failed: {res_eq.abstain_reasons}")
        voted_eq = res_eq.order_vote[res_eq.order_vote != 0]
        self.assertTrue(bool((voted_eq == 1).all().item()), "Equal-colour blurred-front wrongly voted sharp side!")

        # 2c. Curved (circular) foreground blurred disk over sharp background (orientation-agnostic check!)
        yy, xx = torch.meshgrid(torch.arange(H, dtype=torch.float32), torch.arange(W, dtype=torch.float32), indexing="ij")
        disk_a = ((xx - W * 0.5) ** 2 + (yy - H * 0.5) ** 2) <= (38.0 ** 2)
        fm_disk = _make_side_focus_map(H, W, disk_a, in_focus_a=0.05, in_focus_b=0.96, sigma_a=3.8, sigma_b=0.6)
        img_disk = _synthesize_marshall_occlusion_image(
            H, W, disk_a, mean_a=280.0, mean_b=720.0, amp_a=25.0, amp_b=40.0,
            sigma_a=3.8, sigma_b=0.6, a_in_front=True, sigma_grain=2.0, seed=39,
        )
        res_disk = run_edge_blur_order(img_disk, disk_a, fm_disk, sigma_grain=2.0, method="both")
        self.assertGreater(res_disk.vote_share, 0.75)
        voted_disk = res_disk.order_vote[res_disk.order_vote != 0]
        self.assertGreater(float((voted_disk == 1).float().mean().item()), 0.95)

    def test_gate1_both_sides_equally_sharp_or_equally_blurred_100pct_abstain(self):
        """Gate 1: both sides equally sharp (or equally blurred) -> strictly 100% abstain."""
        H, W = 128, 160
        _, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        mask_a = xx < (W // 2)
        img = _synthesize_marshall_occlusion_image(
            H, W, mask_a, mean_a=720.0, mean_b=280.0, amp_a=40.0, amp_b=40.0,
            sigma_a=0.6, sigma_b=0.6, a_in_front=True, sigma_grain=2.0, seed=51,
        )
        fm_eq = _make_side_focus_map(H, W, mask_a, in_focus_a=0.92, in_focus_b=0.90, sigma_a=0.6, sigma_b=0.65)
        res = run_edge_blur_order(img, mask_a, fm_eq, sigma_grain=2.0)
        self.assertEqual(res.vote_share, 0.0)
        self.assertEqual(int((res.order_vote != 0).sum().item()), 0)
        self.assertEqual(res.abstain_reasons["equal_sharpness"], res.diagnostics["n_boundary_px"])

    def test_gate4_fast_motion_blur_across_edge_abstains_100pct_with_ungated_misfire_negative_control(self):
        """Gate 4 (race guard): fast motion blur across edge wider than optical gap -> 100% abstain!
        Mandatory negative control: un-gated estimator on the EXACT SAME motion-blurred image MISFIRES
        by voting the blurred background in front (because motion blur widened the crisp front edge!).
        Also verifies slow motion within gate still votes correctly after quadrature subtraction."""
        H, W = 128, 160
        _, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        mask_a = xx < (W // 2)
        fm = _make_side_focus_map(H, W, mask_a, in_focus_a=0.96, in_focus_b=0.05, sigma_a=0.6, sigma_b=3.8)

        # Fast horizontal motion across vertical outline: v_A = (24, 0) full-res px/frame, tau = 0.5 -> L = 12 px
        # (sigma_mot = 12 / sqrt(12) = 3.46 px, making the crisp foreground edge look as wide as sigma_B = 3.8!)
        fast_vx = 24.0
        img_fast = _synthesize_marshall_occlusion_image(
            H, W, mask_a, mean_a=740.0, mean_b=260.0, amp_a=30.0, amp_b=30.0,
            sigma_a=0.6, sigma_b=3.8, a_in_front=True, sigma_grain=2.0, seed=61,
            front_motion_vx=fast_vx, front_motion_vy=0.0, shutter_duty=0.5,
        )
        v_a_fast = torch.zeros((2, H, W), dtype=torch.float32)
        v_a_fast[0] = fast_vx
        v_b_zero = torch.zeros((2, H, W), dtype=torch.float32)

        # Mandatory in-test NEGATIVE CONTROL: un-gated estimator on exact same input MISFIRES (-1 instead of +1)!
        res_ungated = run_edge_blur_order(
            img_fast, mask_a, fm, sigma_grain=2.0,
            v_a=v_a_fast, v_b=v_b_zero, shutter_duty=0.5, apply_motion_gate=False,
        )
        self.assertGreater(res_ungated.vote_share, 0.80, "Negative control failed to vote on motion-blurred edge")
        voted_bad = res_ungated.order_vote[res_ungated.order_vote != 0]
        self.assertTrue(
            bool((voted_bad == -1).all().item()),
            "Negative control failed: un-gated estimator did not misfire (-1) under fast motion blur!",
        )

        # Protected Gate 4 on exact same input -> STRICTLY 100% ABSTAIN!
        res_gated = run_edge_blur_order(
            img_fast, mask_a, fm, sigma_grain=2.0,
            v_a=v_a_fast, v_b=v_b_zero, shutter_duty=0.5, apply_motion_gate=True,
        )
        self.assertEqual(res_gated.vote_share, 0.0)
        self.assertEqual(int((res_gated.order_vote != 0).sum().item()), 0)
        self.assertEqual(res_gated.abstain_reasons["motion_blur_across_edge"], res_gated.diagnostics["n_boundary_px"])

        # Slow motion within gate (v_A = 2.0 px/frame -> L = 1.0 px < delta_sigma = 3.2 px) STILL votes +1!
        slow_vx = 2.0
        img_slow = _synthesize_marshall_occlusion_image(
            H, W, mask_a, mean_a=740.0, mean_b=260.0, amp_a=30.0, amp_b=30.0,
            sigma_a=0.6, sigma_b=3.8, a_in_front=True, sigma_grain=2.0, seed=62,
            front_motion_vx=slow_vx, front_motion_vy=0.0, shutter_duty=0.5,
        )
        v_a_slow = torch.zeros((2, H, W), dtype=torch.float32)
        v_a_slow[0] = slow_vx
        res_slow = run_edge_blur_order(
            img_slow, mask_a, fm, sigma_grain=2.0,
            v_a=v_a_slow, v_b=v_b_zero, shutter_duty=0.5, apply_motion_gate=True,
        )
        self.assertGreater(res_slow.vote_share, 0.85)
        self.assertTrue(bool((res_slow.order_vote[res_slow.order_vote != 0] == 1).all().item()))

    def test_gate2_low_contrast_and_gate3_plain_side_100pct_abstain(self):
        """Gate 2 (low-contrast noisy edge) and Gate 3 (plain unmeasurable side) -> 100% abstain."""
        H, W = 128, 160
        _, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        mask_a = xx < (W // 2)

        # Gate 3: plain side B (confidence 0.1 < 0.3) -> 100% abstain even on high-contrast edge
        img_hi = _synthesize_marshall_occlusion_image(
            H, W, mask_a, mean_a=720.0, mean_b=280.0, amp_a=40.0, amp_b=0.0,
            sigma_a=0.6, sigma_b=4.0, a_in_front=True, sigma_grain=2.0, seed=71,
        )
        fm_plain = _make_side_focus_map(
            H, W, mask_a, in_focus_a=0.95, in_focus_b=0.05, conf_a=0.95, conf_b=0.10, sigma_a=0.6, sigma_b=4.0
        )
        res_plain = run_edge_blur_order(img_hi, mask_a, fm_plain, sigma_grain=2.0)
        self.assertEqual(res_plain.vote_share, 0.0)
        self.assertEqual(res_plain.abstain_reasons["plain_side"], res_plain.diagnostics["n_boundary_px"])

        # Gate 2: low-contrast noisy edge (step = 4 codes vs sigma_grain = 12 codes) -> 100% abstain
        img_noisy = _synthesize_marshall_occlusion_image(
            H, W, mask_a, mean_a=502.0, mean_b=498.0, amp_a=0.0, amp_b=0.0,
            sigma_a=0.6, sigma_b=4.0, a_in_front=True, sigma_grain=12.0, seed=72,
        )
        fm_conf = _make_side_focus_map(
            H, W, mask_a, in_focus_a=0.95, in_focus_b=0.05, conf_a=0.95, conf_b=0.95, sigma_a=0.6, sigma_b=4.0
        )
        res_low = run_edge_blur_order(img_noisy, mask_a, fm_conf, sigma_grain=12.0)
        self.assertEqual(res_low.vote_share, 0.0)
        self.assertEqual(res_low.abstain_reasons["low_contrast"], res_low.diagnostics["n_boundary_px"])

    def test_b_in_front_votes_minus_one_using_in_focus_only_without_sigma_px(self):
        """Verify symmetric `-1` (B in front) voting for BOTH sharp-B-front and blurred-B-front
        using strictly `in_focus` from `kFocusMap` (sigma_px=None), plus non-16-divisible size."""
        H, W = 90, 118  # Deliberately not multiples of 16!
        _, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        mask_a = xx < (W // 2)

        # Case 1: Sharp B in front of blurred A (a_in_front=False, sigma_px=None!) -> votes -1!
        fm_sharp_b = _make_side_focus_map(H, W, mask_a, in_focus_a=0.05, in_focus_b=0.98, sigma_a=None, sigma_b=None)
        self.assertIsNone(fm_sharp_b.sigma_px)
        img_sb = _synthesize_marshall_occlusion_image(
            H, W, mask_a, mean_a=300.0, mean_b=720.0, amp_a=35.0, amp_b=35.0,
            sigma_a=3.8, sigma_b=0.5, a_in_front=False, sigma_grain=2.0, seed=141,
        )
        res_sb = run_edge_blur_order(img_sb, mask_a, fm_sharp_b, sigma_grain=2.0, method="both")
        self.assertGreater(res_sb.vote_share, 0.80)
        self.assertTrue(bool((res_sb.order_vote[res_sb.order_vote != 0] == -1).all().item()))

        # Case 2: Blurred B in front of sharp A (a_in_front=False, sigma_px=None!) -> STILL votes -1!
        fm_blur_b = _make_side_focus_map(H, W, mask_a, in_focus_a=0.98, in_focus_b=0.05, sigma_a=None, sigma_b=None)
        self.assertIsNone(fm_blur_b.sigma_px)
        img_bb = _synthesize_marshall_occlusion_image(
            H, W, mask_a, mean_a=720.0, mean_b=300.0, amp_a=35.0, amp_b=35.0,
            sigma_a=0.5, sigma_b=3.8, a_in_front=False, sigma_grain=2.0, seed=142,
        )
        res_bb = run_edge_blur_order(img_bb, mask_a, fm_blur_b, sigma_grain=2.0, method="both")
        self.assertGreater(res_bb.vote_share, 0.80)
        self.assertTrue(bool((res_bb.order_vote[res_bb.order_vote != 0] == -1).all().item()))

        # Also verify focus_split and sharp_pixel run cleanly on the same odd (90, 118) geometry
        res_fs = run_focus_split(fm_sharp_b, front_mask=~mask_a, out_hw=(H, W))
        self.assertEqual(res_fs.optical_blur_rim_width.shape, (H, W))
        res_sp = run_sharp_pixel(img_sb, mask_a, fm_sharp_b, sigma_grain=2.0)
        self.assertEqual(res_sp.owner_vote.shape, (H, W))

    def test_scale_invariance_across_unit_8bit_10bit_and_zero_grain(self):
        """MUST-FIX #1: edge_blur_order is strictly scale-invariant across [0, 1], [0, 255], and [0, 1023]
        (both with scaled sigma_grain > 0 and with sigma_grain == 0.0), while explicit quantization_step > 0
        or integer dtype still enforces the uniform quantization noise floor."""
        H, W = 128, 160
        _, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        mask_a = xx < (W // 2)

        for case_name, sig_a, sig_b, inf_a, inf_b, seed in (
            ("sharp_fg", 0.6, 4.0, 0.96, 0.05, 411),
            ("blur_fg", 4.0, 0.6, 0.05, 0.96, 412),
        ):
            fm = _make_side_focus_map(H, W, mask_a, in_focus_a=inf_a, in_focus_b=inf_b, sigma_a=sig_a, sigma_b=sig_b)
            img_10b = _synthesize_marshall_occlusion_image(
                H, W, mask_a, mean_a=720.0, mean_b=300.0, amp_a=35.0, amp_b=35.0,
                sigma_a=sig_a, sigma_b=sig_b, a_in_front=True, sigma_grain=2.5, seed=seed,
            )
            votes_by_scale = {}
            for scale_name, factor in (("unit", 1.0 / 1023.0), ("u8", 255.0 / 1023.0), ("u10", 1.0)):
                res = run_edge_blur_order(img_10b * factor, mask_a, fm, sigma_grain=2.5 * factor, method="both")
                self.assertGreater(
                    res.vote_share,
                    0.85,
                    f"{case_name}/{scale_name} killed by hardcoded noise floor: {res.abstain_reasons}",
                )
                voted = res.order_vote[res.order_vote != 0]
                self.assertTrue(bool((voted == 1).all().item()), f"{case_name}/{scale_name} wrong sign")
                votes_by_scale[scale_name] = res.order_vote
            self.assertTrue(torch.equal(votes_by_scale["unit"], votes_by_scale["u10"]))
            self.assertTrue(torch.equal(votes_by_scale["u8"], votes_by_scale["u10"]))

            # Also verify sigma_grain = 0.0 on noiseless image across [0, 1], [0, 255], [0, 1023]
            img_clean = _synthesize_marshall_occlusion_image(
                H, W, mask_a, mean_a=720.0, mean_b=300.0, amp_a=35.0, amp_b=35.0,
                sigma_a=sig_a, sigma_b=sig_b, a_in_front=True, sigma_grain=0.0, seed=seed + 50,
            )
            clean_votes = {}
            for scale_name, factor in (("unit", 1.0 / 1023.0), ("u8", 255.0 / 1023.0), ("u10", 1.0)):
                res0 = run_edge_blur_order(img_clean * factor, mask_a, fm, sigma_grain=0.0, method="both")
                self.assertGreater(res0.vote_share, 0.85, f"{case_name}/{scale_name} sigma_grain=0 failed")
                self.assertTrue(bool((res0.order_vote[res0.order_vote != 0] == 1).all().item()))
                clean_votes[scale_name] = res0.order_vote
            self.assertTrue(torch.equal(clean_votes["unit"], clean_votes["u10"]))
            self.assertTrue(torch.equal(clean_votes["u8"], clean_votes["u10"]))

        # Explicit quantization_step=1.0 (and integer dtype) rejects sub-LSB step (< 4/sqrt(12) ~= 1.15)
        fm_q = _make_side_focus_map(H, W, mask_a, in_focus_a=0.96, in_focus_b=0.05, sigma_a=0.6, sigma_b=4.0)
        sub_lsb = torch.where(mask_a, torch.full((H, W), 500.5), torch.full((H, W), 500.0))
        res_q = run_edge_blur_order(sub_lsb, mask_a, fm_q, sigma_grain=0.0, quantization_step=1.0)
        self.assertEqual(res_q.vote_share, 0.0)
        self.assertEqual(res_q.abstain_reasons["low_contrast"], res_q.diagnostics["n_boundary_px"])
        int_step1 = torch.where(mask_a, torch.full((H, W), 501, dtype=torch.int16), torch.full((H, W), 500, dtype=torch.int16))
        res_int = run_edge_blur_order(int_step1, mask_a, fm_q, sigma_grain=0.0)
        self.assertEqual(res_int.vote_share, 0.0)

    def test_nan_inf_inputs_and_parameter_validation_in_edge_blur_order(self):
        """MUST-FIX #2 + Hardening #6: localized NaN/Inf in Y_full or flow abstains cleanly without
        poisoning healthy tiles; invalid sigma_grain / profile_half_len / flow ndim raise ValueError."""
        H, W = 128, 160
        _, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        mask_a = xx < (W // 2)
        fm = _make_side_focus_map(H, W, mask_a, in_focus_a=0.96, in_focus_b=0.05, sigma_a=0.6, sigma_b=4.0)
        img = _synthesize_marshall_occlusion_image(
            H, W, mask_a, mean_a=720.0, mean_b=300.0, amp_a=35.0, amp_b=35.0,
            sigma_a=0.6, sigma_b=4.0, a_in_front=True, sigma_grain=2.0, seed=421,
        )

        # Localized NaN and +Inf in Y_full (top boundary tile + far interior): zero NaN in outputs, healthy tiles still vote!
        img_nan = img.clone()
        img_nan[8, W // 2] = float("nan")
        img_nan[24, W // 2 + 1] = float("inf")
        img_nan[10, 10] = float("-inf")
        res_nan = run_edge_blur_order(img_nan, mask_a, fm, sigma_grain=2.0)
        self.assertTrue(bool(torch.isfinite(res_nan.order_confidence).all().item()))
        self.assertGreater(res_nan.vote_share, 0.50)
        self.assertTrue(bool((res_nan.order_vote[res_nan.order_vote != 0] == 1).all().item()))
        self.assertEqual(int(res_nan.order_vote[8, W // 2 - 1].item()), 0)

        # Non-finite flow v_a on top rows triggers motion_blur_across_edge abstention without NaN!
        v_a_bad = torch.zeros((2, H, W), dtype=torch.float32)
        v_a_bad[0, :32, :] = float("nan")
        v_a_bad[1, 32:48, :] = float("inf")
        res_vbad = run_edge_blur_order(img, mask_a, fm, sigma_grain=2.0, v_a=v_a_bad)
        self.assertTrue(bool(torch.isfinite(res_vbad.order_confidence).all().item()))
        self.assertEqual(int((res_vbad.order_vote[:48, :] != 0).sum().item()), 0)
        self.assertGreater(res_vbad.abstain_reasons["motion_blur_across_edge"], 0)
        self.assertGreater(int((res_vbad.order_vote[64:, :] == 1).sum().item()), 30)

        # Non-finite / negative sigma_grain, profile_half_len < 2, and invalid v_a/v_b ndim raise ValueError
        for bad_sg in (float("nan"), float("inf"), float("-inf"), -1.0, torch.tensor(float("nan"))):
            with self.assertRaises(ValueError):
                run_edge_blur_order(img, mask_a, fm, sigma_grain=bad_sg)
        with self.assertRaises(ValueError):
            run_edge_blur_order(img, mask_a, fm, sigma_grain=2.0, profile_half_len=1)
        with self.assertRaises(ValueError):
            run_edge_blur_order(img, mask_a, fm, sigma_grain=2.0, v_a=torch.zeros((H, W)))
        with self.assertRaises(ValueError):
            run_edge_blur_order(img, mask_a, fm, sigma_grain=2.0, v_b=torch.zeros((1, H, W)))

    def test_zero_boundary_masks_return_clean_zero_vote_share(self):
        """All-True, all-False, and disjoint A/B masks have zero boundary and return cleanly."""
        H, W = 64, 80
        img = torch.full((H, W), 500.0, dtype=torch.float32)
        fm = FocusMapData(
            in_focus=torch.full((4, 5), 0.9, dtype=torch.float32),
            confidence=torch.full((4, 5), 0.9, dtype=torch.float32),
            valid=torch.ones((4, 5), dtype=torch.bool),
        )
        all_t = torch.ones((H, W), dtype=torch.bool)
        all_f = torch.zeros((H, W), dtype=torch.bool)
        _, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        disj_a = xx < 20
        disj_b = xx >= 60

        for ma, mb in ((all_t, None), (all_f, None), (disj_a, disj_b)):
            res = run_edge_blur_order(img, ma, fm, sigma_grain=2.0, region_b_mask=mb)
            self.assertEqual(res.vote_share, 0.0)
            self.assertEqual(res.diagnostics["n_boundary_px"], 0)
            self.assertEqual(int((res.order_vote != 0).sum().item()), 0)
            self.assertFalse(bool(res.active_tiles.any().item()))


class TestItem11cSharpPixel(unittest.TestCase):
    def _build_hair_over_blurred_bg_scene(
        self,
        *,
        H: int = 128,
        W: int = 160,
        sigma_grain: float = 3.0,
        add_hair: bool = True,
        a_is_sharp: bool = True,
        seed: int = 81,
    ) -> Tuple[torch.Tensor, torch.Tensor, FocusMapData, torch.Tensor]:
        """Build a sharp foreground next to a blurred background with 1-px & 2-px dark hair strands
        crossing from the sharp foreground out across the outline strip over the blurred background."""
        yy, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        x_bnd = W // 2
        mask_a = xx < x_bnd

        # Smooth blurred background (mean 680, gently varying) & sharp foreground (mean 440)
        bg_smooth = 680.0 + 18.0 * torch.sin(yy.float() * 0.04) + 12.0 * torch.cos(xx.float() * 0.03)
        fg_base = 440.0 + 25.0 * torch.sin(yy.float() * 0.35) * torch.cos(xx.float() * 0.35)
        if a_is_sharp:
            img = torch.where(mask_a, fg_base, bg_smooth)
            fm = _make_side_focus_map(H, W, mask_a, in_focus_a=0.95, in_focus_b=0.08, sigma_a=0.7, sigma_b=4.0)
        else:
            img = torch.where(mask_a, bg_smooth, fg_base)
            fm = _make_side_focus_map(H, W, mask_a, in_focus_a=0.08, in_focus_b=0.95, sigma_a=4.0, sigma_b=0.7)

        hair_mask = torch.zeros((H, W), dtype=torch.bool)
        if add_hair:
            # Fine 1-px & 2-px dark hair strands extending 7 px into the blurred side inside the 8-px strip
            if a_is_sharp:
                xs_strand = (xx >= x_bnd) & (xx <= x_bnd + 6)
            else:
                xs_strand = (xx >= x_bnd - 7) & (xx <= x_bnd - 1)
            # Strand 1: 1-px horizontal dark hair
            hair_mask |= xs_strand & (yy == 32)
            # Strand 2: 2-px horizontal dark hair
            hair_mask |= xs_strand & ((yy == 58) | (yy == 59))
            # Strand 3: 1-px diagonal hair strand (~35 deg)
            for step in range(8):
                hx = (x_bnd + step) if a_is_sharp else (x_bnd - 1 - step)
                hy = 88 + (step // 2)
                if 0 <= hy < H and 0 <= hx < W:
                    hair_mask[hy, hx] = True
            img = torch.where(hair_mask, img - 140.0, img)

        if sigma_grain > 0.0:
            g = torch.Generator(device="cpu").manual_seed(seed)
            img = img + torch.randn((H, W), generator=g) * float(sigma_grain)
        return img, mask_a, fm, hair_mask

    def test_fine_hair_strands_assigned_to_sharp_side_for_both_orientations(self):
        """Item 11c: 1-px & 2-px dark hair strands crossing into blurred side are assigned to the sharp side."""
        for a_is_sharp, expected_vote in ((True, 1), (False, -1)):
            img, mask_a, fm, hair_mask = self._build_hair_over_blurred_bg_scene(
                sigma_grain=3.0, add_hair=True, a_is_sharp=a_is_sharp, seed=91 if a_is_sharp else 92
            )
            res = run_sharp_pixel(img, mask_a, fm, sigma_grain=3.0, strip_radius_px=8, min_connected_px=5)
            self.assertEqual(res.card_form, "outline tiles")

            # High recall on the hair pixels inside the blurred side of the outline strip
            hair_in_strip = hair_mask & res.outline_strip_mask
            n_hair = int(hair_in_strip.sum().item())
            self.assertGreaterEqual(n_hair, 20)
            hair_hits = int((res.owner_vote[hair_in_strip] == expected_vote).sum().item())
            self.assertGreaterEqual(
                hair_hits / float(n_hair),
                0.70,
                f"a_is_sharp={a_is_sharp}: low hair recall {hair_hits}/{n_hair}",
            )
            # Zero wrong-sign votes anywhere
            self.assertEqual(int((res.owner_vote == -expected_vote).sum().item()), 0)
            # Clean smooth blurred background away from hair (outside 2-px dilation of hair) has 0 false votes!
            hair_dil = Fn.max_pool2d(hair_mask[None, None].float(), 5, 1, 2)[0, 0] > 0.5
            clean_blur_side = ((~mask_a) if a_is_sharp else mask_a) & res.outline_strip_mask & (~hair_dil)
            self.assertEqual(
                int((res.owner_vote[clean_blur_side] != 0).sum().item()),
                0,
                "Smooth blurred side (including monotonic step edge) produced false sharp_pixel votes!",
            )

    def test_mandatory_grain_and_isolated_pixel_negative_controls(self):
        """Mandatory negative control (Entry #33): pure film grain of matching RMS (`sigma_grain`) AND
        isolated single-pixel spikes over the same outline produce ZERO false sharp_pixel votes,
        while a naive single-pixel high-pass detector fires heavily on the exact same inputs!"""
        # First measure exact strip RMS of the hair-over-blurred-bg scene on the blurred half of the strip
        img_hair, mask_a, fm, hair_mask = self._build_hair_over_blurred_bg_scene(
            sigma_grain=3.0, add_hair=True, a_is_sharp=True, seed=101
        )
        img_clean, _, _, _ = self._build_hair_over_blurred_bg_scene(
            sigma_grain=0.0, add_hair=False, a_is_sharp=True, seed=101
        )
        x_bnd = img_hair.shape[1] // 2
        _, xx = torch.meshgrid(torch.arange(img_hair.shape[0]), torch.arange(img_hair.shape[1]), indexing="ij")
        blur_strip = (xx >= x_bnd) & (xx < x_bnd + 8)
        hair_residual = (img_hair - img_clean)[blur_strip]
        matching_rms = float(torch.sqrt((hair_residual ** 2).mean()).item())
        self.assertGreater(matching_rms, 10.0, "Matching hair RMS should be substantial film grain")

        # Test across 5 independent random grain realizations at matching RMS `sigma_grain`
        for seed_g in (201, 202, 203, 204, 205):
            g = torch.Generator(device="cpu").manual_seed(seed_g)
            img_grain = img_clean + torch.randn(img_clean.shape, generator=g) * matching_rms

            # Mandatory in-test NEGATIVE CONTROL: naive single-pixel high-pass detector without
            # connected-structure / strand gating fires MASSIVE false votes on exact same grainy strip!
            hp_naive = (img_grain - _gaussian_blur_2d(img_grain, 2.0)).abs()
            naive_false = int((hp_naive[blur_strip] > 2.0 * matching_rms).sum().item())
            self.assertGreater(
                naive_false,
                20,
                f"Negative control vacuous on seed {seed_g}: naive detector had only {naive_false} false hits!",
            )

            # Protected sharp_pixel MUST produce ZERO false votes on the pure film grain!
            res_grain = run_sharp_pixel(img_grain, mask_a, fm, sigma_grain=matching_rms, strip_radius_px=8, min_connected_px=5)
            false_votes = int((res_grain.owner_vote[blur_strip] != 0).sum().item())
            self.assertEqual(
                false_votes,
                0,
                f"Protected sharp_pixel produced {false_votes} false votes on pure matching-RMS film grain (seed={seed_g})!",
            )

        # Isolated single-pixel impulse spikes (20x grain amplitude) MUST ALSO produce ZERO false votes!
        img_spikes = img_clean.clone()
        spike_coords = [(20, x_bnd + 3), (45, x_bnd + 4), (70, x_bnd + 2), (95, x_bnd + 5)]
        for sy, sx in spike_coords:
            img_spikes[sy, sx] -= 160.0
        # Naive single-pixel detector fires on all 4 spikes
        hp_sp = (img_spikes - _gaussian_blur_2d(img_spikes, 2.0)).abs()
        self.assertGreaterEqual(sum(1 for sy, sx in spike_coords if float(hp_sp[sy, sx].item()) > 40.0), 4)
        # Protected sharp_pixel rejects every isolated single pixel (0 votes!)
        res_sp = run_sharp_pixel(img_spikes, mask_a, fm, sigma_grain=3.0, strip_radius_px=8, min_connected_px=5)
        self.assertEqual(int((res_sp.owner_vote[blur_strip] != 0).sum().item()), 0)

    def test_sharp_pixel_detects_bright_strands_and_abstains_when_both_sides_similar_sharpness(self):
        # Bright 1-px & 2-px silver hair / thread strands over dark blurred background -> assigned to sharp side!
        H, W = 128, 160
        yy, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        x_bnd = W // 2
        mask_a = xx < x_bnd
        bg_dark = 240.0 + 12.0 * torch.sin(yy.float() * 0.04)
        fg_bright = 620.0 + 20.0 * torch.sin(yy.float() * 0.35) * torch.cos(xx.float() * 0.35)
        img_b = torch.where(mask_a, fg_bright, bg_dark)
        bright_strand = ((xx >= x_bnd) & (xx <= x_bnd + 6)) & ((yy == 40) | (yy == 76) | (yy == 77))
        img_b = torch.where(bright_strand, img_b + 150.0, img_b)
        g = torch.Generator(device="cpu").manual_seed(305)
        img_b = img_b + torch.randn((H, W), generator=g) * 3.0
        fm_b = _make_side_focus_map(H, W, mask_a, in_focus_a=0.95, in_focus_b=0.06, sigma_a=0.7, sigma_b=4.0)
        res_b = run_sharp_pixel(img_b, mask_a, fm_b, sigma_grain=3.0, strip_radius_px=8, min_connected_px=5)
        in_st = bright_strand & res_b.outline_strip_mask
        self.assertGreaterEqual(int((res_b.owner_vote[in_st] == 1).sum().item()) / float(int(in_st.sum().item())), 0.70)
        self.assertEqual(int((res_b.owner_vote == -1).sum().item()), 0)

        # Equal sharpness on both sides -> strictly 100% abstain even with hair strands present
        img, mask_a, _, _ = self._build_hair_over_blurred_bg_scene(sigma_grain=3.0, add_hair=True, a_is_sharp=True, seed=301)
        fm_eq = _make_side_focus_map(
            img.shape[0], img.shape[1], mask_a, in_focus_a=0.92, in_focus_b=0.88, sigma_a=0.7, sigma_b=0.75
        )
        res = run_sharp_pixel(img, mask_a, fm_eq, sigma_grain=3.0)
        self.assertEqual(res.vote_share, 0.0)
        self.assertEqual(int((res.owner_vote != 0).sum().item()), 0)
        self.assertGreater(res.abstain_reasons["equal_sharpness"], 0)

    def test_scale_invariance_across_unit_8bit_10bit_and_zero_grain(self):
        """MUST-FIX #1: sharp_pixel is strictly scale-invariant across [0, 1], [0, 255], and [0, 1023]
        for both scaled sigma_grain > 0 and noiseless sigma_grain == 0.0."""
        img_10b, mask_a, fm, hair_mask = self._build_hair_over_blurred_bg_scene(
            sigma_grain=3.0, add_hair=True, a_is_sharp=True, seed=501
        )
        votes_by_scale = {}
        for scale_name, factor in (("unit", 1.0 / 1023.0), ("u8", 255.0 / 1023.0), ("u10", 1.0)):
            res = run_sharp_pixel(
                img_10b * factor, mask_a, fm, sigma_grain=3.0 * factor, strip_radius_px=8, min_connected_px=5
            )
            hair_in = hair_mask & res.outline_strip_mask
            hits = int((res.owner_vote[hair_in] == 1).sum().item())
            self.assertGreaterEqual(
                hits / float(int(hair_in.sum().item())),
                0.70,
                f"sharp_pixel {scale_name} killed by hardcoded noise floor ({hits}/{int(hair_in.sum().item())})",
            )
            self.assertEqual(int((res.owner_vote == -1).sum().item()), 0)
            votes_by_scale[scale_name] = res.owner_vote
        self.assertTrue(torch.equal(votes_by_scale["unit"], votes_by_scale["u10"]))
        self.assertTrue(torch.equal(votes_by_scale["u8"], votes_by_scale["u10"]))

        # Noiseless flat-bg + hair scene with sigma_grain == 0.0 across [0, 1], [0, 255], [0, 1023]
        H, W = 128, 160
        yy, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        x_bnd = W // 2
        ma0 = xx < x_bnd
        img0 = torch.where(ma0, torch.full((H, W), 440.0), torch.full((H, W), 680.0))
        hair0 = ((xx >= x_bnd) & (xx <= x_bnd + 6)) & ((yy == 40) | (yy == 76) | (yy == 77))
        img0 = torch.where(hair0, img0 - 140.0, img0)
        fm0 = _make_side_focus_map(H, W, ma0, in_focus_a=0.95, in_focus_b=0.06, sigma_a=0.7, sigma_b=4.0)
        hair0_dil = Fn.max_pool2d(hair0[None, None].float(), 5, 1, 2)[0, 0] > 0.5
        clean_votes = {}
        for scale_name, factor in (("unit", 1.0 / 1023.0), ("u8", 255.0 / 1023.0), ("u10", 1.0)):
            res0 = run_sharp_pixel(img0 * factor, ma0, fm0, sigma_grain=0.0, strip_radius_px=8, min_connected_px=5)
            h_in = hair0 & res0.outline_strip_mask
            hits0 = int((res0.owner_vote[h_in] == 1).sum().item())
            self.assertGreaterEqual(hits0 / float(int(h_in.sum().item())), 0.70)
            # Zero false positives anywhere away from the hair strands (including flat regions & step edge!)
            self.assertEqual(int((res0.owner_vote[(~hair0_dil)] != 0).sum().item()), 0)
            clean_votes[scale_name] = res0.owner_vote
        self.assertTrue(torch.equal(clean_votes["unit"], clean_votes["u10"]))
        self.assertTrue(torch.equal(clean_votes["u8"], clean_votes["u10"]))

        # Explicit quantization_step=1.0 rejects sub-LSB 0.3-code strand cleanly
        tiny_strand = torch.where(hair0, torch.full((H, W), 679.7), torch.full((H, W), 680.0))
        res_q = run_sharp_pixel(tiny_strand, ma0, fm0, sigma_grain=0.0, quantization_step=1.0)
        self.assertEqual(int((res_q.owner_vote != 0).sum().item()), 0)

    def test_diagonal_45deg_vertical_90deg_strands_and_sharp_side_step_edge_zero_false_positives(self):
        """45-degree diagonal and 90-degree vertical strands are detected cleanly, while a clean
        monotonic step edge with no hair produces ZERO false positives on BOTH sharp and blurred sides."""
        H, W = 128, 160
        yy, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        y_bnd = H // 2
        mask_a = yy < y_bnd  # Top half = sharp foreground, bottom half = blurred background
        fm = _make_side_focus_map(H, W, mask_a, in_focus_a=0.95, in_focus_b=0.06, sigma_a=0.7, sigma_b=4.0)

        # Pure monotonic step edge (NO strands) -> zero false positives on BOTH sharp A side and blurred B side!
        base_step = torch.where(mask_a, torch.full((H, W), 440.0), torch.full((H, W), 680.0))
        step_img = _gaussian_blur_2d(base_step, 0.6)
        g_step = torch.Generator(device="cpu").manual_seed(511)
        step_img = step_img + torch.randn((H, W), generator=g_step) * 3.0
        res_step = run_sharp_pixel(step_img, mask_a, fm, sigma_grain=3.0, strip_radius_px=8, min_connected_px=5)
        self.assertEqual(
            int((res_step.owner_vote != 0).sum().item()),
            0,
            "Monotonic step edge produced false sharp_pixel votes on sharp or blurred side!",
        )

        # Add a 90-deg vertical strand and a 45-deg diagonal strand extending from sharp top into blurred bottom
        strand_v = (xx == 48) & (yy >= y_bnd) & (yy <= y_bnd + 6)
        strand_45 = torch.zeros((H, W), dtype=torch.bool)
        for s in range(7):
            strand_45[y_bnd + s, 104 + s] = True
            strand_45[y_bnd + s, 105 + s] = True  # crisp 45-deg 1..2 px diagonal strand
        img_strands = base_step.clone()
        img_strands = torch.where(strand_v | strand_45, img_strands - 150.0, img_strands)
        g_st = torch.Generator(device="cpu").manual_seed(512)
        img_strands = img_strands + torch.randn((H, W), generator=g_st) * 3.0

        res_st = run_sharp_pixel(img_strands, mask_a, fm, sigma_grain=3.0, strip_radius_px=8, min_connected_px=5)
        v_in = strand_v & res_st.outline_strip_mask
        d_in = strand_45 & res_st.outline_strip_mask
        v_hits = int((res_st.owner_vote[v_in] == 1).sum().item())
        d_hits = int((res_st.owner_vote[d_in] == 1).sum().item())
        self.assertGreaterEqual(v_hits / float(int(v_in.sum().item())), 0.70, f"90-deg vertical strand recall low: {v_hits}/{int(v_in.sum().item())}")
        self.assertGreaterEqual(d_hits / float(int(d_in.sum().item())), 0.70, f"45-deg diagonal strand recall low: {d_hits}/{int(d_in.sum().item())}")
        self.assertEqual(int((res_st.owner_vote == -1).sum().item()), 0)
        # Sharp side away from strands remains strictly 0 false positives!
        strands_dil = Fn.max_pool2d((strand_v | strand_45)[None, None].float(), 5, 1, 2)[0, 0] > 0.5
        self.assertEqual(int((res_st.owner_vote[mask_a & (~strands_dil)] != 0).sum().item()), 0)

    def test_nan_inf_inputs_and_zero_boundary_masks_in_sharp_pixel(self):
        """MUST-FIX #2 + Hardening #5: localized NaN/Inf in Y_full leaves zero NaN/Inf in any
        output tensor (including structure_response); invalid sigma_grain raises ValueError;
        zero-boundary masks return cleanly."""
        img, mask_a, fm, hair_mask = self._build_hair_over_blurred_bg_scene(
            sigma_grain=3.0, add_hair=True, a_is_sharp=True, seed=521
        )
        x_bnd = img.shape[1] // 2
        img_nan = img.clone()
        img_nan[32, x_bnd + 3] = float("nan")   # On Strand 1
        img_nan[12, x_bnd + 2] = float("inf")   # Inside strip away from Strand 2/3
        img_nan[10, 10] = float("-inf")         # Outside strip

        res_nan = run_sharp_pixel(img_nan, mask_a, fm, sigma_grain=3.0, strip_radius_px=8, min_connected_px=5)
        self.assertTrue(bool(torch.isfinite(res_nan.vote_confidence).all().item()))
        self.assertTrue(bool(torch.isfinite(res_nan.structure_response).all().item()))
        self.assertEqual(int(res_nan.owner_vote[32, x_bnd + 3].item()), 0)
        self.assertEqual(float(res_nan.structure_response[32, x_bnd + 3].item()), 0.0)
        # Healthy Strand 2 (yy=58..59) away from the NaN is still cleanly detected!
        strand2_hits = int((res_nan.owner_vote[58:60, x_bnd : x_bnd + 7] == 1).sum().item())
        self.assertGreaterEqual(strand2_hits, 8)

        # Non-finite or negative sigma_grain raises ValueError
        for bad_sg in (float("nan"), float("inf"), -2.0):
            with self.assertRaises(ValueError):
                run_sharp_pixel(img, mask_a, fm, sigma_grain=bad_sg)

        # Zero-boundary masks (all-True, all-False, disjoint A/B) return cleanly
        H, W = img.shape
        all_t = torch.ones((H, W), dtype=torch.bool)
        all_f = torch.zeros((H, W), dtype=torch.bool)
        _, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")
        for ma, mb in ((all_t, None), (all_f, None), (xx < 20, xx >= 140)):
            res_z = run_sharp_pixel(img, ma, fm, sigma_grain=3.0, region_b_mask=mb)
            self.assertEqual(res_z.vote_share, 0.0)
            self.assertEqual(int((res_z.owner_vote != 0).sum().item()), 0)
            self.assertFalse(bool(res_z.active_tiles.any().item()))


class TestZeroClipNamesSizesAndCacheHygiene(unittest.TestCase):
    def _scan_source(self, src: str, filename: str) -> List[str]:
        try:
            from ast_lint_helper import scan_algorithm_source
        except ImportError:
            import importlib.util

            _hp = os.path.join(os.path.dirname(os.path.abspath(__file__)), "ast_lint_helper.py")
            _sp = importlib.util.spec_from_file_location("ast_lint_helper", _hp)
            assert _sp is not None and _sp.loader is not None
            _mod = importlib.util.module_from_spec(_sp)
            _sp.loader.exec_module(_mod)
            scan_algorithm_source = _mod.scan_algorithm_source

        return scan_algorithm_source(src, filename)

    def test_ast_lint_zero_clip_names_places_or_hardcoded_sizes_with_negative_control(self):
        # Negative control: linter catches all 4 violation classes
        bad = 'CLIP = "ReadySetGo"\nPLACE = "B21"\nMOD = "opt6_pieces"\nH = 2160\n'
        self.assertGreaterEqual(len(self._scan_source(bad, "<bad>")), 4)

        target = os.path.join(DJ_ROOT, "stations", "focus_edge_switches.py")
        with open(target, "r", encoding="utf-8") as fh:
            viols = self._scan_source(fh.read(), "stations/focus_edge_switches.py")
        self.assertEqual(viols, [], f"AST lint violations in focus_edge_switches.py:\n" + "\n".join(viols))

    def test_zero_stray_cache_files_for_owned_modules(self):
        for rel_pyc in (
            os.path.join("stations", "__pycache__"),
            os.path.join("tests", "__pycache__"),
        ):
            pdir = os.path.join(DJ_ROOT, rel_pyc)
            if not os.path.isdir(pdir):
                continue
            stray = [
                fn for fn in os.listdir(pdir)
                if "focus_edge_switches" in fn.lower()
            ]
            self.assertEqual(stray, [], f"Stray bytecode cache files found in {pdir}: {stray}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
