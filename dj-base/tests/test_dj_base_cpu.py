"""test_dj_base_cpu.py: Comprehensive pure-CPU verification suite for dj-base (ZERO GPU usage).

Verifies:
  1. Settings registry integrity (one-rule-one-station, state='out' enforcement & removal, presets F/L12/BEST, BEST==L12).
  2. External manifest integrity (6 races, 14 film places, 5 made figures; quick=8 representative cases).
  3. Automated AST + regex lint proving ZERO clip names, place IDs, hardcoded sizes, or opt6_pieces imports in stations/ops.
  4. Every station's I/O contract (Stations 1..7) on synthetic CPU tensors, including Clock, Station 3 6b/6f/6n hooks,
     opt5 rim limits, opt2 black bar, opt1 0.0-ULP read-only checks, and preset F.
  5. Stage cache invalidation (changing station k strictly reuses cached stations 1..k-1 across memory AND disk).
  6. Exact 0.0-ULP bit-for-bit parity of dj-base preset L12 against frozen_L12 math on CPU synthetic tensors
     for both s=0.4 (forward) and s=0.8 (mirrored), plus exact 4K coordinate-constant identity checks.
  7. Unified metrics, area better/worse, shown-order flicker, and <=1800 px sheet generation.
"""
from __future__ import annotations

import os

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["ME_DEV"] = "cpu"
os.environ["CAM"] = "0"

import ast
import re
import sys
import tempfile
import types
import unittest
from typing import Dict, List, Tuple

import numpy as np
import torch
import torch.nn.functional as Fn

# Hard CPU-only guard (ZERO GPU execution allowed!)
torch.cuda.is_available = lambda: False
torch.cuda.empty_cache = lambda: None
torch.set_grad_enabled(False)

DJ_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if DJ_ROOT not in sys.path:
    sys.path.insert(0, DJ_ROOT)

from cache import StageCache
from contracts import (
    BackgroundOutput,
    DrawingOutput,
    FRAME_FETCH_THING_BG,
    FinalOutput,
    FrameCutState,
    FrameFetchResult,
    FrameFetchVisibility,
    MotionInOutput,
    ThingMotionOutput,
    ThingsOrderOutput,
    TimeOutput,
)
from datasets import SyntheticSource, load_manifest, resolve_test_cases
import ext_modules
from metrics import (
    SHEET_MAX_W,
    build_worst_places_sheet,
    compare_area_vs_reference,
    compute_shown_order_flicker,
    score_picture,
    write_unified_report,
    yuv_to_bgr8,
)
import ops
import run as dj_run
from settings import SettingsRegistry, load_registry, parse_set_args
from stations.frame_fetch import fetch_frame_place
from stations.pipeline import DejudderPipeline
from stations.station1_time import Clock, effective_tolerance_frames, run_station1_time
from stations.station2_motion_in import run_station2_motion_in
from stations.station3_things_order import STATION3_HOOKS, register_station3_hook, run_station3_things_order
from stations.station4_thing_motion import run_station4_thing_motion
from stations.station5_background import run_station5_background
from stations.station6_drawing import run_station6_drawing
from stations.station7_limits_checks import run_station7_limits_checks


def make_synthetic_moving_scene(
    H_half: int = 32,
    W_half: int = 48,
    bg_vx: float = 2.0,
    fg_vx: float = 6.0,
    add_bars: bool = False,
    n_frames: int = 4,
) -> Tuple[SyntheticSource, List[Tuple[torch.Tensor, torch.Tensor]]]:
    """Generate a synthetic scene on CPU with textured moving background and moving foreground block."""
    H4, W4 = 2 * H_half, 2 * W_half
    HC, WC = H_half // 4, W_half // 4
    yy, xx = torch.meshgrid(
        torch.arange(H4, dtype=torch.float32),
        torch.arange(W4, dtype=torch.float32),
        indexing="ij",
    )

    # Richly textured background and distinct foreground pattern
    def _bg_at(x: torch.Tensor, y: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
        y_val = 260.0 + 70.0 * torch.sin(x * 0.23) + 55.0 * torch.cos(y * 0.19) + 30.0 * torch.sin((x + y) * 0.31)
        u_val = 460.0 + 35.0 * torch.cos(x * 0.17)
        v_val = 540.0 + 35.0 * torch.sin(y * 0.21)
        return y_val.clamp(80.0, 920.0), torch.stack([u_val, v_val], dim=0)

    def _fg_at(x: torch.Tensor, y: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
        y_val = 740.0 + 80.0 * torch.cos(x * 0.41) * torch.sin(y * 0.37) + 40.0 * torch.sin((x - y) * 0.29)
        u_val = 620.0 + 25.0 * torch.sin(x * 0.25)
        v_val = 410.0 + 25.0 * torch.cos(y * 0.25)
        return y_val.clamp(80.0, 920.0), torch.stack([u_val, v_val], dim=0)

    cx0, cy0 = W4 * 0.35, H4 * 0.5
    rx, ry = W4 * 0.16, H4 * 0.24
    bar_h4 = 8 if add_bars else 0

    frames_yu: List[Tuple[torch.Tensor, torch.Tensor]] = []
    fg_masks_h: List[torch.Tensor] = []
    for t_idx in range(n_frames):
        t = float(t_idx)
        bg_y, bg_uv4 = _bg_at(xx - 2.0 * bg_vx * t, yy)
        fg_y, fg_uv4 = _fg_at(xx - 2.0 * fg_vx * t, yy)
        cx = cx0 + 2.0 * fg_vx * t
        fg_m4 = ((xx - cx).abs() <= rx) & ((yy - cy0).abs() <= ry)
        if bar_h4 > 0:
            fg_m4 = fg_m4 & (yy >= bar_h4) & (yy < H4 - bar_h4)
        Y4 = torch.where(fg_m4, fg_y, bg_y)
        UV4 = torch.where(fg_m4[None], fg_uv4, bg_uv4)
        if bar_h4 > 0:
            bar4 = (yy < bar_h4) | (yy >= H4 - bar_h4)
            Y4 = torch.where(bar4, torch.full_like(Y4, 64.0), Y4)
            UV4 = torch.where(bar4[None], torch.full_like(UV4, 512.0), UV4)
        UV_h = Fn.avg_pool2d(UV4[None], 2)[0]
        if bar_h4 > 0:
            bar_h = bar4[::2, ::2]
            UV_h = torch.where(bar_h[None], torch.full_like(UV_h, 512.0), UV_h)
        frames_yu.append((Y4, UV_h))
        fg_masks_h.append(fg_m4[::2, ::2])

    raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
    cam_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
    for k in range(n_frames - 1):
        fg_c_a = Fn.avg_pool2d(fg_masks_h[k][None, None].float(), 4)[0, 0] > 0.5
        fg_c_b = Fn.avg_pool2d(fg_masks_h[k + 1][None, None].float(), 4)[0, 0] > 0.5
        F = torch.zeros(3, HC, WC)
        G = torch.zeros(3, HC, WC)
        F[0] = torch.where(fg_c_a, fg_vx, bg_vx)
        G[0] = torch.where(fg_c_b, -fg_vx, -bg_vx)
        F[2] = 2.0
        G[2] = 2.0
        raw_pairs[k] = (F, G)
        cam_f = torch.zeros(2, HC, WC)
        cam_b = torch.zeros(2, HC, WC)
        cam_f[0] = bg_vx
        cam_b[0] = -bg_vx
        cam_pairs[k] = (cam_f, cam_b)

    src = SyntheticSource(frames_yu=frames_yu, raw_pairs=raw_pairs, camera_pairs=cam_pairs, source_id="syn_move")
    return src, frames_yu


class TestRegistryAndManifestIntegrity(unittest.TestCase):
    def test_registry_schema_and_one_rule_one_station(self):
        reg = load_registry()
        self.assertEqual(set(reg.stations.keys()), {1, 2, 3, 4, 5, 6, 7})
        seen = set()
        for name, spec in reg.rules.items():
            self.assertNotIn(name, seen)
            seen.add(name)
            self.assertIn(spec.station, (1, 2, 3, 4, 5, 6, 7))
            self.assertIn(spec.state, ("proven", "in test", "out", "planned"))
            self.assertTrue(spec.reason.strip(), f"Rule {name} missing reason")
            self.assertTrue(len(spec.test_places) >= 1, f"Rule {name} missing test_places")
            if spec.state == "out":
                self.assertTrue(spec.result.strip(), f"Out rule {name} missing mandatory result")
                self.assertFalse(bool(spec.default), f"Out rule {name} must default to False")
        # Every station 1..7 owns at least one switch
        for st in range(1, 8):
            self.assertGreaterEqual(len(reg.rules_for_station(st)), 1, f"Station {st} has 0 rules")

    def test_entry23_station3_and_station4_card_form_metadata_and_best_guard(self):
        """Entry #23: every Station 3 & 4 rule carries valid card_form, finite card_ms_est, and non-empty
        card_ms_basis; invalid/missing fields fail loudly; card_form='not possible' may be tested on L12
        but is blocked from BEST."""
        import copy
        import json
        from settings import VALID_CARD_FORMS

        reg = load_registry()
        s34_rules = [r for r in reg.rules.values() if r.station in (3, 4)]
        self.assertGreaterEqual(len(s34_rules), 14)
        for r in s34_rules:
            self.assertIn(r.card_form, VALID_CARD_FORMS, f"Rule {r.name} invalid card_form={r.card_form!r}")
            self.assertIsNotNone(r.card_ms_est)
            self.assertGreaterEqual(r.card_ms_est, 0.0)
            self.assertTrue(r.card_ms_basis.strip(), f"Rule {r.name} missing card_ms_basis")

        # Negative controls via temporary settings.json copies
        with tempfile.TemporaryDirectory() as tmpdir:
            def _write_cfg(raw_d, name):
                p = os.path.join(tmpdir, name)
                with open(p, "w", encoding="utf-8") as fh:
                    json.dump(raw_d, fh)
                return p

            # 1. Missing card_form on Station 3 rule -> ValueError
            d_miss = copy.deepcopy(reg.raw)
            r_6b = next(e for e in d_miss["rules"] if e["name"] == "opt6b_piece_checks")
            r_6b.pop("card_form")
            with self.assertRaises(ValueError):
                SettingsRegistry(_write_cfg(d_miss, "miss_cf.json"))

            # 2. Invalid card_form enum value on Station 4 rule -> ValueError
            d_bad = copy.deepcopy(reg.raw)
            r_bs = next(e for e in d_bad["rules"] if e["name"] == "bend_smooth")
            r_bs["card_form"] = "cells + outline tiles"
            with self.assertRaises(ValueError):
                SettingsRegistry(_write_cfg(d_bad, "bad_cf.json"))

            # 3. Empty card_ms_basis on Station 4 rule -> ValueError
            d_nb = copy.deepcopy(reg.raw)
            next(e for e in d_nb["rules"] if e["name"] == "bend_smooth")["card_ms_basis"] = "   "
            with self.assertRaises(ValueError):
                SettingsRegistry(_write_cfg(d_nb, "empty_basis.json"))

            # 4. card_form='not possible' with state='in test': testable on L12, hard-blocked on BEST
            #    AND on any derived preset whose inherits chain reaches BEST!
            d_np = copy.deepcopy(reg.raw)
            next(e for e in d_np["rules"] if e["name"] == "bend_smooth")["card_form"] = "not possible"
            d_np["presets"]["BEST_child"] = {"engine": "dj_base", "inherits": "BEST", "switches": {}}
            d_np["presets"]["BEST_grandchild"] = {"engine": "dj_base", "inherits": "BEST_child", "switches": {}}
            reg_np = SettingsRegistry(_write_cfg(d_np, "not_possible.json"))
            _, sw_test = reg_np.resolve_preset("L12", overrides={"bend_smooth": True})
            self.assertTrue(sw_test["bend_smooth"])
            for best_like in ("BEST", "BEST_child", "BEST_grandchild"):
                with self.assertRaises(ValueError, msg=f"{best_like} allowed card_form='not possible'"):
                    reg_np.resolve_preset(best_like, overrides={"bend_smooth": True})
                with self.assertRaises(ValueError, msg=f"{best_like} allowed never_in_best=True"):
                    reg_np.resolve_preset(best_like, overrides={"fallback": True})

            # 5. Derived BEST preset baking a card_form='not possible' switch into settings.json fails at load time!
            d_np_baked = copy.deepcopy(d_np)
            d_np_baked["presets"]["BEST_grandchild"]["switches"] = {"bend_smooth": True}
            with self.assertRaises(ValueError):
                SettingsRegistry(_write_cfg(d_np_baked, "not_possible_baked.json"))

            # 6. Cyclic 'inherits' raises ValueError cleanly (never RecursionError) in resolve_preset()!
            d_cyc = copy.deepcopy(reg.raw)
            d_cyc["presets"]["CYC_A"] = {"engine": "dj_base", "inherits": "CYC_B", "switches": {}}
            d_cyc["presets"]["CYC_B"] = {"engine": "dj_base", "inherits": "CYC_A", "switches": {}}
            with self.assertRaises(ValueError):
                SettingsRegistry(_write_cfg(d_cyc, "cyclic.json"))
            reg_cyc = SettingsRegistry(_write_cfg(reg.raw, "base_for_cyc.json"))
            reg_cyc.presets["CYC_A"] = {"engine": "dj_base", "inherits": "CYC_B", "switches": {}}
            reg_cyc.presets["CYC_B"] = {"engine": "dj_base", "inherits": "CYC_A", "switches": {}}
            with self.assertRaises(ValueError):
                reg_cyc.resolve_preset("CYC_A")

    def test_out_rule_opt6_v5c_locked_and_rejected(self):
        reg = load_registry()
        self.assertIn("opt6_v5c_check_a", reg.rules)
        spec = reg.rules["opt6_v5c_check_a"]
        self.assertEqual(spec.state, "out")
        self.assertEqual(spec.station, 3)
        self.assertIn("6.7x", spec.result)
        # Negative control: attempting to enable an 'out' rule MUST fail loudly!
        with self.assertRaises(ValueError):
            reg.resolve_preset("L12", overrides={"opt6_v5c_check_a": True})

    def test_fallback_switch_planned_and_blocked_from_best_and_rule_comparisons(self):
        reg = load_registry()
        self.assertIn("fallback", reg.rules)
        fb_spec = reg.rules["fallback"]
        self.assertEqual(fb_spec.station, 7)
        self.assertFalse(fb_spec.default)
        self.assertEqual(fb_spec.state, "planned")
        self.assertTrue(fb_spec.never_in_best)
        self.assertTrue(fb_spec.never_in_rule_comparison)
        _, sw_best = reg.resolve_preset("BEST")
        self.assertFalse(sw_best["fallback"])
        # Negative controls: fallback MUST fail loudly on BEST, on rule_comparison, and while planned
        with self.assertRaises(ValueError):
            reg.resolve_preset("BEST", overrides={"fallback": True})
        with self.assertRaises(ValueError):
            reg.resolve_preset("L12", overrides={"fallback": True}, rule_comparison=True)
        with self.assertRaises(ValueError):
            reg.assert_allowed_for_comparison({**sw_best, "fallback": True})
        with self.assertRaises(NotImplementedError):
            reg.resolve_preset("L12", overrides={"fallback": True})
        # Ablations of BEST must never activate fallback
        for _lbl, _st, abl_sw in reg.ablation_configs_for_best():
            self.assertFalse(abl_sw["fallback"])

    def test_presets_F_L12_BEST_and_ablation(self):
        reg = load_registry()
        eng_f, _ = reg.resolve_preset("F")
        eng_l12, sw_l12 = reg.resolve_preset("L12")
        eng_best, sw_best = reg.resolve_preset("BEST")
        self.assertEqual(eng_f, "frozen_plain")
        self.assertEqual(eng_l12, "dj_base")
        self.assertEqual(eng_best, "dj_base")
        # BEST starts identical to L12
        self.assertEqual(sw_best, sw_l12)
        # Leave-one-out ablation turns off every active BEST switch one at a time
        abls = reg.ablation_configs_for_best()
        self.assertGreaterEqual(len(abls), 8)
        for lbl, st_k, abl_sw in abls:
            self.assertIn(st_k, range(1, 8))
            diffs = [k for k in sw_best if abl_sw[k] != sw_best[k]]
            self.assertEqual(len(diffs), 1, f"Ablation {lbl} changed !=1 switches: {diffs}")

    def test_parse_set_args(self):
        ov = parse_set_args(["motion_source=repaired", "opt5_rim_limits=true,opt5_scale=1.3"])
        self.assertEqual(ov["motion_source"], "repaired")
        self.assertEqual(ov["opt5_rim_limits"], "true")
        self.assertEqual(ov["opt5_scale"], "1.3")
        reg = load_registry()
        _, sw = reg.resolve_preset("L12", overrides=ov)
        self.assertEqual(sw["motion_source"], "repaired")
        self.assertTrue(sw["opt5_rim_limits"])
        self.assertAlmostEqual(sw["opt5_scale"], 1.3)

    def test_fixed_test_sets_manifest(self):
        m = load_manifest()
        self.assertEqual(len(m["full"]["races"]), 6)
        self.assertEqual(len(m["full"]["film_places"]), 14)
        self.assertEqual(len(m["full"]["made_figures"]), 5)
        expected_places = {"O04", "O05", "O08", "O10", "O14", "O15", "O16", "B01", "B10", "B12", "B16", "B20", "B21", "B26"}
        self.assertEqual({p["id"] for p in m["full"]["film_places"]}, expected_places)
        expected_figs = {"plain", "same", "bend", "flap", "fence"}
        self.assertEqual({f["id"] for f in m["full"]["made_figures"]}, expected_figs)
        quick_cases = resolve_test_cases("quick", m)
        self.assertEqual(len(quick_cases), 8)
        self.assertEqual({c["group"] for c in quick_cases}, {"races", "film_places", "made_figures"})
        full_cases = resolve_test_cases("full", m)
        self.assertEqual(len(full_cases), 54 + 14 + 5)


class TestZeroClipNamesAndSizesASTLint(unittest.TestCase):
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

    def test_lint_negative_control_catches_violations(self):
        bad_src = (
            'import opt6_pieces\n'
            'CLIP = "Jockey"\n'
            'CLIP_U = "ReadySetGo_362"\n'
            'PLACE = "O15"\n'
            'PLACE_U = "foo_B21_bar"\n'
            'W = 1920\n'
        )
        viols = self._scan_source(bad_src, "<synthetic_bad>")
        self.assertGreaterEqual(len(viols), 6, f"Lint negative control failed to catch violations: {viols}")

    def test_zero_clip_names_places_or_sizes_in_stations_and_ops(self):
        targets = [
            os.path.join(DJ_ROOT, "ops.py"),
            os.path.join(DJ_ROOT, "contracts.py"),
            os.path.join(DJ_ROOT, "cache.py"),
        ]
        st_dir = os.path.join(DJ_ROOT, "stations")
        for fn in sorted(os.listdir(st_dir)):
            if fn.endswith(".py"):
                targets.append(os.path.join(st_dir, fn))

        all_viols: List[str] = []
        for p in targets:
            with open(p, "r", encoding="utf-8") as fh:
                all_viols.extend(self._scan_source(fh.read(), os.path.relpath(p, DJ_ROOT)))
        self.assertEqual(all_viols, [], "Algorithm code lint violations found:\n" + "\n".join(all_viols))

    def test_no_opt6_pieces_imported_anywhere_in_dj_base(self):
        for root_dir, _, files in os.walk(DJ_ROOT):
            if os.path.basename(root_dir) == "tests":
                continue
            for fn in files:
                if not fn.endswith(".py"):
                    continue
                p = os.path.join(root_dir, fn)
                with open(p, "r", encoding="utf-8") as fh:
                    tree = ast.parse(fh.read(), filename=p)
                for node in ast.walk(tree):
                    if isinstance(node, ast.Import):
                        for alias in node.names:
                            self.assertNotIn("opt6_pieces", alias.name)
                            self.assertNotIn("opt6b_pieces", alias.name)
                    elif isinstance(node, ast.ImportFrom) and node.module:
                        self.assertNotIn("opt6_pieces", node.module)
                        self.assertNotIn("opt6b_pieces", node.module)


class TestStationContractsAndSwitchesCPU(unittest.TestCase):
    def setUp(self):
        self.dev = torch.device("cpu")
        self.reg = load_registry()
        self.src, _ = make_synthetic_moving_scene(32, 48)

    def test_station1_time_clock_mirror_and_tolerance(self):
        _, sw = self.reg.resolve_preset("L12")
        # Exact film frames pass through untouched bit-for-bit
        pipe = DejudderPipeline(registry=self.reg, cache=None, device=self.dev)
        out0 = pipe.run(self.src, 1, 0.0, preset="L12")
        out1 = pipe.run(self.src, 1, 1.0, preset="L12")
        self.assertTrue(out0.passthrough)
        self.assertTrue(out1.passthrough)
        self.assertTrue(torch.equal(out0.O, self.src.frame(1)[0]))
        self.assertTrue(torch.equal(out0.C, self.src.frame(1)[1]))
        self.assertTrue(torch.equal(out1.O, self.src.frame(2)[0]))
        self.assertTrue(torch.equal(out1.C, self.src.frame(2)[1]))

        # Tolerance switch: s=0.05 at 23.976 Hz on locked 24->60 grid (grid_num=5 -> 0.25/5 = 0.05)
        # passes through when tol=4.0, drawn when tol=0.0; unlocked with display_hz<=0 FAILS CLOSED (0.0)!
        t_tol, _ = run_station1_time(self.src, 1, 0.05, {**sw, "time_tolerance_ms": 4.0}, grid_num=5)
        t_zero, _ = run_station1_time(self.src, 1, 0.05, {**sw, "time_tolerance_ms": 0.0}, grid_num=5)
        t_closed, _ = run_station1_time(self.src, 1, 0.05, {**sw, "time_tolerance_ms": 4.0}, grid_num=0, display_hz=0.0)
        self.assertEqual(t_tol.passthrough_frame_idx, 1)
        self.assertIsNone(t_zero.passthrough_frame_idx)
        self.assertIsNone(t_closed.passthrough_frame_idx)

        # Mirror symmetry check
        t_fwd, _ = run_station1_time(self.src, 1, 0.4, sw)
        t_rev, _ = run_station1_time(self.src, 1, 0.8, sw)
        self.assertFalse(t_fwd.mirrored)
        self.assertAlmostEqual(t_fwd.s_eff, 0.4)
        self.assertTrue(t_rev.mirrored)
        self.assertAlmostEqual(t_rev.s_eff, 0.2)

        # Clock 24 on 60 produces exact 20% untouched refreshes
        clk = Clock(24000.0 / 1001.0, 60000.0 / 1001.0, tolerance_ms=4.0)
        hits = sum(1 for n in range(100) if clk.show(n, 0.0013, 100.0)[1] == 0.0)
        self.assertEqual(hits, 20)

    def test_station1_clock_all_rate_pairs_600_refreshes_and_negative_control(self):
        """Prove effective_tolerance_frames & single-decision-point Station 1 keep advance constant within
        0.001 frame across 600 refreshes on ALL 12 rate pairs (incl. 25->60, 50->60, 24->50, 24->100, 50->120),
        preserve exact untouched film-frame counts, never double-snap in run_station1_time, AND prove the
        old fixed 4 ms rule FAILS on the 5 fine-step rate pairs matching Claude's 10:55 table."""
        _, sw = self.reg.resolve_preset("L12")
        sw_4ms = {**sw, "time_tolerance_ms": 4.0}
        N_REF = 600

        rate_pairs = [
            ("24->60", 24.0, 60.0),
            ("24->120", 24.0, 120.0),
            ("24->144", 24.0, 144.0),
            ("30->60", 30.0, 60.0),
            ("60->120", 60.0, 120.0),
            ("23.976->59.94", 24000.0 / 1001.0, 60000.0 / 1001.0),
            ("29.97->59.94", 30000.0 / 1001.0, 60000.0 / 1001.0),
            ("25->60", 25.0, 60.0),
            ("50->60", 50.0, 60.0),
            ("24->50", 24.0, 50.0),
            ("24->100", 24.0, 100.0),
            ("50->120", 50.0, 120.0),
        ]

        # Direct helper unit checks: locked cap, drifting/unlocked 0.02*ideal cap, & fail-closed display_hz<=0
        self.assertAlmostEqual(effective_tolerance_frames(4.0, 25.0, 12, 60.0, True), 0.25 / 12.0, places=9)
        self.assertAlmostEqual(effective_tolerance_frames(4.0, 24.0, 5, 60.0, True), 0.25 / 5.0, places=9)
        self.assertAlmostEqual(effective_tolerance_frames(1.0, 24.0, 5, 60.0, True), 0.024, places=9)
        self.assertAlmostEqual(effective_tolerance_frames(4.0, 25.0, 12, 60.0, False), 0.02 * (25.0 / 60.0), places=9)
        self.assertAlmostEqual(effective_tolerance_frames(4.0, 25.0, 0, 60.0, False), 0.02 * (25.0 / 60.0), places=9)
        # Fail-closed guard: when not locked on a grid and display_hz <= 0, MUST return 0.0 (never legacy uncapped 4 ms!)
        self.assertEqual(effective_tolerance_frames(4.0, 25.0, 0, 0.0, False), 0.0)
        self.assertEqual(effective_tolerance_frames(4.0, 25.0, 0, -60.0, False), 0.0)
        self.assertEqual(effective_tolerance_frames(4.0, 25.0, 12, 0.0, False), 0.0)

        for name, fs, ds in rate_pairs:
            clk = Clock(fs, ds, tolerance_ms=4.0)
            self.assertIsNotNone(clk.grid, f"Expected locked rhythm grid for {name}")
            g_num = clk.grid[0]
            ideal = fs / ds
            seq = [clk.show(n, offset=0.0, motion=100.0) for n in range(N_REF)]
            positions = [k_n + s_n for k_n, s_n, _ in seq]
            advances = [positions[n] - positions[n - 1] for n in range(1, N_REF)]
            max_adv_err = max(abs(a - ideal) for a in advances)
            self.assertLess(
                max_adv_err,
                0.001,
                f"{name}: uneven advance (max err {max_adv_err:.5f}, range {min(advances):.3f}..{max(advances):.3f}, ideal {ideal:.3f})",
            )

            expected_hits = N_REF // g_num
            actual_hits = sum(1 for _, s_n, _ in seq if s_n == 0.0)
            self.assertEqual(
                actual_hits,
                expected_hits,
                f"{name}: expected {expected_hits} untouched film frames over {N_REF}, got {actual_hits}",
            )

            # Single decision point: run_station1_time(clock_state=st_n) MUST NEVER double-snap non-zero s_n
            seen_s = set()
            for _, s_n, st_n in seq[: g_num * 2]:
                s_key = round(s_n, 8)
                if s_key in seen_s:
                    continue
                seen_s.add(s_key)
                t_out, _ = run_station1_time(self.src, 1, s_n, sw_4ms, film_hz=fs, clock_state=st_n)
                if s_n == 0.0:
                    self.assertEqual(t_out.passthrough_frame_idx, 1, f"{name}: exact hit did not pass through")
                else:
                    self.assertIsNone(
                        t_out.passthrough_frame_idx,
                        f"{name}: run_station1_time double-snapped locked in-between s={s_n:.6f} (st={st_n})!",
                    )
                    # Direct mode WITH grid_num ALSO must never swallow a valid rhythm step
                    t_dir, _ = run_station1_time(
                        self.src, 1, s_n, sw_4ms, film_hz=fs, clock_state="direct", grid_num=g_num
                    )
                    self.assertIsNone(
                        t_dir.passthrough_frame_idx,
                        f"{name}: direct mode with grid_num={g_num} swallowed valid step s={s_n:.6f}!",
                    )

        # Mandatory in-test NEGATIVE CONTROL: old fixed 4.0 ms snap (without 0.25/grid_num cap) FAILS
        # on all 5 fine-step rate pairs with uneven advance matching Claude's 10:55 table!
        expected_broken = {
            "25->60": (25.0, 60.0, 0.333, 0.500),
            "50->60": (50.0, 60.0, 0.667, 1.000),
            "24->50": (24.0, 50.0, 0.400, 0.560),
            "24->100": (24.0, 100.0, 0.160, 0.320),
            "50->120": (50.0, 120.0, 0.250, 0.583),
        }
        for name, (fs, ds, exp_lo, exp_hi) in expected_broken.items():
            ideal = fs / ds
            tol_old = (4.0 / 1000.0) * fs
            old_pos = []
            for n in range(N_REF):
                p = n * ideal
                k_o = int(p + 1e-9)
                s_o = p - k_o
                if s_o <= tol_old:
                    s_o = 0.0
                elif (1.0 - s_o) <= tol_old:
                    k_o += 1
                    s_o = 0.0
                old_pos.append(k_o + s_o)
            old_adv = [old_pos[n] - old_pos[n - 1] for n in range(1, N_REF)]
            self.assertAlmostEqual(min(old_adv), exp_lo, places=2, msg=f"Neg control {name} min mismatch")
            self.assertAlmostEqual(max(old_adv), exp_hi, places=2, msg=f"Neg control {name} max mismatch")
            self.assertGreater(max(abs(a - ideal) for a in old_adv), 0.05, f"Neg control {name} should fail 0.001 gate")

        # Fail-closed guard for direct mode without grid_num or display_hz (never snaps s=1/12 with uncapped 4 ms!),
        # and single-decision-point check for clock_state='locked' vs direct with display_hz=60:
        t_closed_25, _ = run_station1_time(self.src, 1, 1.0 / 12.0, sw_4ms, film_hz=25.0, clock_state="direct", grid_num=0, display_hz=0.0)
        t_dir_disp, _ = run_station1_time(self.src, 1, 1.0 / 12.0, sw_4ms, film_hz=25.0, clock_state="direct", grid_num=0, display_hz=60.0)
        t_locked, _ = run_station1_time(self.src, 1, 1.0 / 12.0, sw_4ms, film_hz=25.0, clock_state="locked")
        self.assertIsNone(t_closed_25.passthrough_frame_idx)
        self.assertIsNone(t_dir_disp.passthrough_frame_idx)
        self.assertIsNone(t_locked.passthrough_frame_idx)

        # Non-zero constant offsets (0.0013s, -0.0039s) stay locked with even advance & exact rhythm hits
        for name, fs, ds in (("24->60", 24.0, 60.0), ("25->60", 25.0, 60.0)):
            for off_s in (0.0013, -0.0039):
                clk_off = Clock(fs, ds, tolerance_ms=4.0)
                g_num = clk_off.grid[0]
                ideal = fs / ds
                seq_o = [clk_off.show(n, offset=off_s, motion=100.0) for n in range(N_REF)]
                pos_o = [k_n + s_n for k_n, s_n, _ in seq_o]
                adv_o = [pos_o[n] - pos_o[n - 1] for n in range(1, N_REF)]
                self.assertLess(max(abs(a - ideal) for a in adv_o), 0.001, f"{name} off={off_s} uneven")
                self.assertEqual(sum(1 for _, s_n, _ in seq_o if s_n == 0.0), N_REF // g_num)

        # Fast-pan drifting pixel-motion veto proof (Added 11:10 + Rule-2 sibling veto cap max(0, hard - lim)):
        # At fast whip pans (motion=100 and 200 px/frame, px=0.5), EVERY single drifting refresh MUST strictly obey
        # |adv - ideal| * motion <= px + 1e-3 (<= 0.50 px!), while negative control without veto cap jumps >3 px!
        for name, fs, ds, jump_s in (("24->60", 24.0, 60.0, 0.008), ("25->60", 25.0, 60.0, 0.004)):
            for mot in (100.0, 200.0):
                clk_d = Clock(fs, ds, px=0.5, tolerance_ms=4.0)
                ideal = fs / ds
                drift_seen = False
                pos_d = []
                pos_broken = []
                tol_cap = effective_tolerance_frames(4.0, fs, clk_d.grid[0], ds, locked_on_grid=True)
                for n in range(200):
                    off_cur = 0.0 if n < 5 else jump_s
                    k_d, s_d, st_d = clk_d.show(n, offset=off_cur, motion=mot)
                    if st_d == "drifting":
                        drift_seen = True
                    pos_d.append(k_d + s_d)
                    # Negative control: simulate old 10:55 rule snapping by quarter-step even while drifting
                    kb, sb = k_d, s_d
                    if sb <= tol_cap:
                        sb = 0.0
                    elif (1.0 - sb) <= tol_cap:
                        kb += 1
                        sb = 0.0
                    pos_broken.append(kb + sb)
                self.assertTrue(drift_seen, f"{name} mot={mot}: offset jump did not enter drifting state")
                if mot >= 200.0:
                    self.assertGreater(clk_d.vetoed, 0, f"{name} mot={mot}: pixel-motion veto was not engaged")
                max_px_err = max(abs((pos_d[n] - pos_d[n - 1]) - ideal) * mot for n in range(1, len(pos_d)))
                self.assertLessEqual(
                    max_px_err,
                    0.5 + 1e-3,
                    f"{name} mot={mot}: drifting step error {max_px_err:.4f} px violated 0.5 px pixel-motion veto!",
                )
                broken_px_err = max(abs((pos_broken[n] - pos_broken[n - 1]) - ideal) * mot for n in range(1, len(pos_broken)))
                self.assertGreater(
                    broken_px_err,
                    2.0,
                    f"{name} mot={mot}: negative control old 10:55 drifting snap should exceed 2 px, got {broken_px_err:.3f}",
                )

        # "no rhythm" clock case (24 -> 67 Hz): uses min(tol_ms, 0.02 * ideal = 0.007164 frames = 0.299 ms)
        clk_nr = Clock(24.0, 67.0, tolerance_ms=4.0)
        self.assertIsNone(clk_nr.grid)
        # 0.2 ms = 0.0048 frames <= 0.007164 -> practically on the film frame -> snaps to 0.0
        k_nr, s_nr, st_nr = clk_nr.show(0, offset=0.0002, motion=50.0)
        self.assertEqual(st_nr, "no rhythm")
        self.assertEqual((k_nr, s_nr), (0, 0.0))
        # 2.0 ms = 0.048 frames > 0.007164 -> NOT pulled onto film frame (would have pulled under old 4 ms!)
        _, s_nr_mid, st_nr_mid = clk_nr.show(0, offset=0.002, motion=50.0)
        self.assertEqual(st_nr_mid, "no rhythm")
        self.assertAlmostEqual(s_nr_mid, 0.002 * 24.0, places=5)
        _, s_nr2, st_nr2 = clk_nr.show(1, offset=0.0, motion=50.0)
        self.assertEqual(st_nr2, "no rhythm")
        self.assertAlmostEqual(s_nr2, 24.0 / 67.0, places=5)

    def test_station1_clock_10min_36000_drifting_and_jitter_added_1110(self):
        """10-minute (36,000-refresh) verification of Claude's final 'Added 11:10' clock rule matching clockchk2.py:
        steady locked, drifting (23.976 on 60, 24 on 60.003, 50 on 60.003, 50 on 59.94), jitter (0.5 ms & 3 ms),
        and mandatory negative controls proving BOTH the old 10:55 rule and old fixed 4 ms rule FAIL!"""
        import random

        N = 36000

        def _run_clock(sf: float, sd: float, rs: float = 0.0, rd: float = 0.0, jit: float = 0.0, seed: int = 1):
            rs_eff = rs if rs > 0.0 else sf
            rd_eff = rd if rd > 0.0 else sd
            rnd = random.Random(seed)
            clk = Clock(sf, sd, tolerance_ms=4.0)
            out_pos = []
            hits = 0
            for n in range(N):
                off = n / rd_eff * (rs_eff / sf) - n / sd + (rnd.uniform(-jit, jit) / 1000.0 if jit > 0.0 else 0.0)
                k_n, s_n, _ = clk.show(n, offset=off, motion=0.0)
                if s_n == 0.0:
                    hits += 1
                out_pos.append(k_n + s_n)
            steps = [out_pos[i] - out_pos[i - 1] for i in range(1, N)]
            return clk, steps, 100.0 * hits / N

        # 1. Steady locked over 36,000 refreshes: constant within 0.001 frame + exact untouched count
        for name, sf, sd in (
            ("24/60", 24.0, 60.0),
            ("23.976/59.94", 23.976, 59.94),
            ("25/60", 25.0, 60.0),
            ("50/60", 50.0, 60.0),
            ("24/50", 24.0, 50.0),
            ("24/100", 24.0, 100.0),
            ("50/120", 50.0, 120.0),
            ("60/120", 60.0, 120.0),
        ):
            clk, steps, unt_pct = _run_clock(sf, sd)
            ideal = sf / sd
            self.assertLess(max(abs(x - ideal) for x in steps), 0.001, f"{name} 36k steady uneven")
            self.assertAlmostEqual(unt_pct, 100.0 / clk.grid[0], places=2, msg=f"{name} 36k untouched %")

        # 2. Drifting over 10 minutes (36,000 refreshes): no pulling while drifting (matching Claude 11:10 table)
        # 23.976 on 60: .389..402, ~18.3% untouched, 100% of steps within 0.02 frame of ideal
        _, st_23976_60, unt_23976_60 = _run_clock(23.976, 60.0)
        self.assertLess(max(abs(x - 23.976 / 60.0) for x in st_23976_60), 0.02)
        self.assertGreaterEqual(min(st_23976_60), 0.385)
        self.assertLessEqual(max(st_23976_60), 0.405)
        self.assertGreaterEqual(unt_23976_60, 17.5)
        self.assertLessEqual(unt_23976_60, 19.2)

        # 24 on 60.003: .388..404, 100% of steps within 0.02 frame of ideal
        _, st_24_60003, _ = _run_clock(24.0, 60.0, rd=60.003)
        self.assertLess(max(abs(x - 24.0 / 60.0) for x in st_24_60003), 0.02)
        self.assertGreaterEqual(min(st_24_60003), 0.385)
        self.assertLessEqual(max(st_24_60003), 0.408)

        # 50 on 59.94: .832..853, 100% of steps within 0.02 frame of ideal
        _, st_50_5994, _ = _run_clock(50.0, 59.94)
        self.assertLess(max(abs(x - 50.0 / 59.94) for x in st_50_5994), 0.02)
        self.assertGreaterEqual(min(st_50_5994), 0.828)
        self.assertLessEqual(max(st_50_5994), 0.858)

        # 50 on 60.003: .808..842 (clockchk2.py reports 0.0% uneven, >99.95% within 0.02 frame, 100% within 0.03*ideal+0.002)
        _, st_50_60003, _ = _run_clock(50.0, 60.0, rd=60.003)
        bad_50 = sum(abs(x - 50.0 / 60.0) > 0.02 for x in st_50_60003)
        self.assertLess(100.0 * bad_50 / len(st_50_60003), 0.05)
        self.assertGreaterEqual(min(st_50_60003), 0.805)
        self.assertLessEqual(max(st_50_60003), 0.845)

        # 3. Jitter 0.5 ms and 3 ms over 36,000 refreshes
        for jit_ms in (0.5, 3.0):
            _, st_j24, unt_j24 = _run_clock(24.0, 60.0, jit=jit_ms)
            self.assertLess(max(abs(x - 0.4) for x in st_j24), 0.001, f"24/60 jit={jit_ms}ms moved!")
            self.assertAlmostEqual(unt_j24, 20.0, places=2)
        for name, sf, sd in (("25/60", 25.0, 60.0), ("50/60", 50.0, 60.0)):
            _, st_j, _ = _run_clock(sf, sd, jit=0.5)
            self.assertLess(max(abs(x - sf / sd) for x in st_j), 0.02, f"{name} jit=0.5ms uneven!")

        # 4. Mandatory NEGATIVE CONTROL for old 'Added 10:55' rule (quarter-step cap even while drifting):
        #    MUST FAIL on 23.976 on 60 with min/max ~ .347 .. .444 (> 0.02 frame pulling)!
        g_n = 5
        tol_1055 = min((4.0 / 1000.0) * 23.976, 0.25 / g_n)
        ideal_n = 23.976 / 60.0
        pos_1055 = []
        p_cur = None
        for n in range(N):
            true = n * ideal_n
            h = 1.0 / g_n
            tg = round(true / h) * h
            if p_cur is None:
                p_cur = tg
            else:
                a = p_cur + ideal_n
                lim = 0.01 * ideal_n
                d = tg - a
                p_cur = tg if abs(d) <= lim else a + (lim if d > 0 else -lim)
            k_c = int(p_cur + 1e-9)
            s_c = p_cur - k_c
            q_c = float(k_c) if s_c <= tol_1055 else (float(k_c + 1) if (1.0 - s_c) <= tol_1055 else p_cur)
            pos_1055.append(q_c)
        st_1055 = [pos_1055[i] - pos_1055[i - 1] for i in range(1, N)]
        self.assertLess(min(st_1055), 0.36, f"Neg control 10:55 min should be ~0.347, got {min(st_1055):.3f}")
        self.assertGreater(max(st_1055), 0.43, f"Neg control 10:55 max should be ~0.444, got {max(st_1055):.3f}")
        self.assertGreater(max(abs(x - ideal_n) for x in st_1055), 0.04)

    def test_all_7_station_contracts_sequentially(self):
        _, sw = self.reg.resolve_preset("L12")
        st1, eff = run_station1_time(self.src, 1, 0.4, sw)
        self.assertIsInstance(st1, TimeOutput)
        st2 = run_station2_motion_in(eff, st1, sw, self.dev)
        self.assertIsInstance(st2, MotionInOutput)
        self.assertEqual(st2.motion_source, "raw")
        st3 = run_station3_things_order(eff, st1, st2, sw, self.dev)
        self.assertIsInstance(st3, ThingsOrderOutput)
        self.assertIn(1, st3.cuts_final)
        self.assertIn(2, st3.cuts_final)
        st4 = run_station4_thing_motion(eff, st1, st2, st3, sw, self.dev)
        self.assertIsInstance(st4, ThingMotionOutput)
        self.assertEqual(st4.motions[1].ma.shape, (2, 32, 48))
        st5 = run_station5_background(eff, st1, st2, st3, sw, self.dev)
        self.assertIsInstance(st5, BackgroundOutput)
        self.assertEqual(st5.O_bg.shape, (64, 96))
        st6 = run_station6_drawing(eff, st1, st2, st3, st4, st5, sw, self.dev)
        self.assertIsInstance(st6, DrawingOutput)
        self.assertEqual(st6.O.shape, (64, 96))
        st7 = run_station7_limits_checks(eff, st1, st3, st4, st5, st6, sw, self.dev)
        self.assertIsInstance(st7, FinalOutput)
        self.assertTrue(torch.isfinite(st7.O).all())
        self.assertTrue(torch.isfinite(st7.C).all())

    def test_station3_hooks_fail_loudly_when_unregistered_and_invoke_when_registered(self):
        import stations.station3_things_order as st3_mod
        import stations.station4_thing_motion as st4_mod

        pipe = DejudderPipeline(registry=self.reg, cache=None, device=self.dev)
        # Negative control: enabling 6b/6f/6n/bend_smooth without registered hooks MUST raise NotImplementedError
        saved_s3 = dict(st3_mod.STATION3_HOOKS)
        saved_s4 = dict(st4_mod.STATION4_HOOKS)
        orig_auto3 = st3_mod._try_autoload_opt6b_hook
        orig_auto4 = st4_mod._try_autoload_station4_hooks
        try:
            for k_h in st3_mod.STATION3_HOOKS:
                st3_mod.STATION3_HOOKS[k_h] = None
            for k_h in st4_mod.STATION4_HOOKS:
                st4_mod.STATION4_HOOKS[k_h] = None
            st3_mod._try_autoload_opt6b_hook = lambda: None
            st4_mod._try_autoload_station4_hooks = lambda: None
            for hname in ("opt6b_piece_checks", "opt6f_fold_rule", "opt6n_borrow", "bend_smooth"):
                with self.assertRaises(NotImplementedError):
                    pipe.run(self.src, 1, 0.4, preset="L12", overrides={hname: True})
        finally:
            st3_mod.STATION3_HOOKS.update(saved_s3)
            st4_mod.STATION4_HOOKS.update(saved_s4)
            st3_mod._try_autoload_opt6b_hook = orig_auto3
            st4_mod._try_autoload_station4_hooks = orig_auto4

        # Positive test: register a hook cleanly, verify invocation, restore cleanly
        called = []

        def _mock_6b(cuts_final, cuts_r0, motion_in, time_out, eff_src, switches, grid):
            called.append(time_out.pair_k)
            return {"mock_ran": True}

        old_hook = STATION3_HOOKS["opt6b_piece_checks"]
        try:
            register_station3_hook("opt6b_piece_checks", _mock_6b)
            out = pipe.run(self.src, 1, 0.4, preset="L12", overrides={"opt6b_piece_checks": True})
            self.assertEqual(called, [1])
            self.assertTrue(torch.isfinite(out.O).all())
        finally:
            STATION3_HOOKS["opt6b_piece_checks"] = old_hook

    def test_opt1_read_only_0_ulp_and_opt5_and_opt2_black_bar_and_preset_F(self):
        pipe = DejudderPipeline(registry=self.reg, cache=None, device=self.dev)
        base_out = pipe.run(self.src, 1, 0.4, preset="L12")

        # Option 1 marks only: picture MUST be 0.0 ULP unchanged
        opt1_out = pipe.run(self.src, 1, 0.4, preset="L12", overrides={"opt1_check_marks": True})
        self.assertTrue(torch.equal(base_out.O, opt1_out.O), "Option 1 modified O!")
        self.assertTrue(torch.equal(base_out.C, opt1_out.C), "Option 1 modified C!")
        self.assertIn("opt1_stats", opt1_out.checks)

        # Option 5 rim limits: behavioral bound check + negative control vs off
        opt5_out = pipe.run(self.src, 1, 0.4, preset="L12", overrides={"opt5_rim_limits": True})
        self.assertTrue(torch.isfinite(opt5_out.O).all())
        self.assertTrue(torch.isfinite(opt5_out.C).all())
        # Negative control: opt5 MUST genuinely alter rim pixels relative to unbounded L12 rim exchange
        self.assertFalse(
            torch.equal(base_out.O, opt5_out.O) and torch.equal(base_out.C, opt5_out.C),
            "opt5_rim_limits produced 0.0 ULP identical output to L12 (no-op!)",
        )
        # Physical convex envelope bound: opt5 must never overshoot outside [min(src), max(src)] in Luma O,
        # and on every rim chroma pixel touched by opt5 (excluding interior 4-tap cubic Catmull-Rom sidelobes),
        # opt5_out.C must stay strictly inside [min(src_U), max(src_U)] with zero rim overshoot!
        src_y_all = torch.stack([self.src.frame(i)[0] for i in range(4)])
        src_u_all = torch.stack([self.src.frame(i)[1] for i in range(4)])
        self.assertGreaterEqual(float(opt5_out.O.min()), float(src_y_all.min()) - 1e-3)
        self.assertLessEqual(float(opt5_out.O.max()), float(src_y_all.max()) + 1e-3)
        rim_c_changed = (opt5_out.C - base_out.C).abs().amax(0) > 1e-4
        self.assertTrue(bool(rim_c_changed.any()), "opt5_rim_limits did not touch any rim chroma pixels!")
        opt5_rim_c = opt5_out.C[:, rim_c_changed]
        self.assertGreaterEqual(float(opt5_rim_c.min()), float(src_u_all.min()) - 1e-3)
        self.assertLessEqual(float(opt5_rim_c.max()), float(src_u_all.max()) + 1e-3)

        # Option 2 black bar on barred synthetic scene locks bars strictly to still studio black (Y=64, UV=512)
        bar_src, _ = make_synthetic_moving_scene(32, 48, add_bars=True)
        opt2_out = pipe.run(bar_src, 1, 0.4, preset="L12", overrides={"opt2_black_bar": True})
        self.assertIsNotNone(opt2_out.bar_box4)
        self.assertGreater(opt2_out.bar_pct, 0.0)
        x0, y0, x1, y1 = opt2_out.bar_box4
        self.assertEqual(y0, 8)
        self.assertEqual(y1, 56)
        self.assertTrue(torch.equal(opt2_out.O[:8, :], torch.full_like(opt2_out.O[:8, :], 64.0)))
        self.assertTrue(torch.equal(opt2_out.O[56:, :], torch.full_like(opt2_out.O[56:, :], 64.0)))

        # Verify opt2 near_border checks SOURCE coordinates (ix_s, iy_s) AND ONLY sides with actual bars!
        # On letterbox-only bar_src (x0==0, x1==96, y0==8, y1==56):
        #  (a) Deep interior pixel (y=24, x=40) whose SOURCE tap is (iy_s=9, ix_s=40) near top bar y0=8
        #      MUST be clamp-refetched to the exact opt2.fetch_clamped chroma value (not left at poison 999.0)!
        #  (b) Left bar-free edge pixel (y=24, x=0) whose SOURCE tap is (iy_s=24, ix_s=0) (far from top/bottom bars,
        #      on bar-free side x0==0) MUST preserve Station 6 rim chroma sentinel 777.0 untouched!
        _, sw_o2 = self.reg.resolve_preset("L12", overrides={"opt2_black_bar": True})
        st1_b, eff_b = run_station1_time(bar_src, 1, 0.4, sw_o2)
        st2_b = run_station2_motion_in(eff_b, st1_b, sw_o2, self.dev)
        st3_b = run_station3_things_order(eff_b, st1_b, st2_b, sw_o2, self.dev)
        st4_b = run_station4_thing_motion(eff_b, st1_b, st2_b, st3_b, sw_o2, self.dev)
        st5_b = run_station5_background(eff_b, st1_b, st2_b, st3_b, sw_o2, self.dev)
        st6_b = run_station6_drawing(eff_b, st1_b, st2_b, st3_b, st4_b, st5_b, sw_o2, self.dev)
        st6_b.fr[24, 40] = 0
        st6_b.idx[24, 40] = 9 * 96 + 40  # source iy_s=9 < y0+4=12, destination y=24 is deep interior!
        st6_b.C[:, 12, 20] = 999.0
        st6_b.fr[24, 0] = 0
        st6_b.idx[24, 0] = 24 * 96 + 0   # source ix_s=0 on bar-free left edge (x0==0)!
        st6_b.C[:, 12, 0] = 777.0
        st7_b = run_station7_limits_checks(eff_b, st1_b, st3_b, st4_b, st5_b, st6_b, sw_o2, self.dev)

        opt2_mod = ext_modules.load_opt2()
        grid_b = ops.get_grid(32, 48, self.dev)
        F4_b = [
            tuple(t.to(self.dev) for t in eff_b.frame(idx_f)) if eff_b.lo <= idx_f <= eff_b.hi else None
            for idx_f in (1, 2, 0, 3)
        ]
        _, C_cl_ref = opt2_mod.fetch_clamped(F4_b, st6_b.fr, st6_b.idx, st7_b.bar_box4, grid_b.X4, grid_b.Y4)
        self.assertTrue(
            torch.allclose(st7_b.C[:, 12, 20], C_cl_ref[:, 12, 20], atol=1e-4),
            f"opt2_black_bar did not match exact clamped chroma: got {st7_b.C[:, 12, 20]} vs {C_cl_ref[:, 12, 20]}",
        )
        self.assertTrue(
            torch.equal(st7_b.C[:, 12, 0], torch.full((2,), 777.0)),
            "opt2_black_bar overwrote Station 6 rim chroma on a bar-free left edge (x0==0)!",
        )

        # Preset F (frozen_plain) uses the EXACT SAME unified doubt definition as L12/BEST,
        # excluding black bars from both numerator & denominator and keeping unfilled/beside disjoint!
        f_bar_out = pipe.run(bar_src, 1, 0.4, preset="F")
        self.assertEqual(f_bar_out.O.shape, opt2_out.O.shape)
        self.assertFalse(bool(f_bar_out.unsure_mask4[:8, :].any()), "Preset F counted top black bar as unsure!")
        self.assertFalse(bool(f_bar_out.unsure_mask4[56:, :].any()), "Preset F counted bottom black bar as unsure!")
        self.assertEqual(
            set(f_bar_out.unsure_breakdown.keys()),
            set(opt2_out.unsure_breakdown.keys()),
            "Preset F and L12 must expose the exact same unified unsure_breakdown schema!",
        )
        self.assertIn("frozen_plain_beside_pct", f_bar_out.diagnostics)
        self.assertAlmostEqual(
            f_bar_out.diagnostics["frozen_plain_unfilled_pct"]
            + f_bar_out.diagnostics["frozen_plain_beside_pct"],
            f_bar_out.unsure_breakdown["unseen_pct"],
            places=3,
        )

        # 2-frame occluded-gap scene with 8-px black bars & coherent static outer wall:
        # Two foreground halves split outward while a third occluder moves up across the revealed center in B,
        # leaving a genuine kind==2 hole hidden in both frames surrounded by sure wall -> exercises BOTH
        # frozen_plain_unfilled_pct > 0 AND frozen_plain_beside_pct > 0, with overlapping raw unfilled & beside_unseen
        # masks proving pipeline.py's disjoint accounting avoids double-counting and excludes black bars!
        H_d, W_d = 48, 64
        H4_d, W4_d = 2 * H_d, 2 * W_d
        HC_d, WC_d = H_d // 4, W_d // 4
        yyd, xxd = torch.meshgrid(
            torch.arange(H4_d, dtype=torch.float32),
            torch.arange(W4_d, dtype=torch.float32),
            indexing="ij",
        )
        bar4_d = (yyd < 8) | (yyd >= H4_d - 8)
        bar_hd = bar4_d[::2, ::2]
        bgY_d = (240.0 + 110.0 * torch.sin(xxd * 0.25) + 90.0 * torch.cos(yyd * 0.23)).clamp(80.0, 920.0)
        bgU_d = Fn.avg_pool2d(
            torch.stack([460.0 + 40.0 * torch.cos(xxd * 0.2), 540.0 + 40.0 * torch.sin(yyd * 0.2)], dim=0)[None],
            2,
        )[0]
        fgY_d = (780.0 + 90.0 * torch.cos(xxd * 0.41) * torch.sin(yyd * 0.37)).clamp(80.0, 920.0)
        fg2Y_d = (120.0 + 60.0 * torch.sin(xxd * 0.37) * torch.cos(yyd * 0.43)).clamp(80.0, 920.0)
        m0_d = (yyd >= 32) & (yyd < 64) & (xxd >= 48) & (xxd < 80)
        m1L_d = (yyd >= 32) & (yyd < 64) & (xxd >= 32) & (xxd < 48)
        m1R_d = (yyd >= 32) & (yyd < 64) & (xxd >= 80) & (xxd < 96)
        m0B_d = (yyd >= 64) & (yyd < 88) & (xxd >= 48) & (xxd < 80)
        m1B_d = (yyd >= 32) & (yyd < 56) & (xxd >= 48) & (xxd < 80)
        Y0_d = torch.where(bar4_d, torch.full_like(bgY_d, 64.0), torch.where(m0_d, fgY_d, torch.where(m0B_d, fg2Y_d, bgY_d)))
        Y1_d = torch.where(bar4_d, torch.full_like(bgY_d, 64.0), torch.where(m1L_d | m1R_d, fgY_d, torch.where(m1B_d, fg2Y_d, bgY_d)))
        U0_d = torch.where(
            bar_hd[None],
            torch.full((2, H_d, W_d), 512.0),
            torch.where(m0_d[::2, ::2][None], torch.full((2, H_d, W_d), 640.0), bgU_d),
        )
        U1_d = torch.where(
            bar_hd[None],
            torch.full((2, H_d, W_d), 512.0),
            torch.where((m1L_d | m1R_d)[::2, ::2][None], torch.full((2, H_d, W_d), 640.0), bgU_d),
        )
        F_div = torch.zeros(3, HC_d, WC_d)
        G_div = torch.zeros(3, HC_d, WC_d)
        F_div[0, 4:8, 6:8] = -8.0
        F_div[0, 4:8, 8:10] = 8.0
        G_div[0, 4:8, 4:6] = 8.0
        G_div[0, 4:8, 10:12] = -8.0
        F_div[1, 8:11, 6:10] = -16.0
        G_div[1, 4:7, 6:10] = 16.0
        F_div[2] = 2.0
        G_div[2] = 2.0
        div_src = SyntheticSource(frames_yu=[(Y0_d, U0_d), (Y1_d, U1_d)], raw_pairs={0: (F_div, G_div)}, source_id="syn_div_2f")
        f_2f_out = pipe.run(div_src, 0, 0.5, preset="F")
        _, _, info_2f = ext_modules.run_frozen_plain(div_src, 0, 0.5, self.dev)
        active4_d = ~bar4_d
        raw_unfilled_h = (info_2f["kind"] == 2) & (info_2f["plate"] < 0.5)
        raw_beside_h = info_2f["beside_unseen"].bool()
        raw_beside_filled_h = raw_beside_h & (info_2f["plate"] >= 0.5)
        # Non-tautological: raw unfilled and raw beside_unseen genuinely overlap, AND both buckets are non-empty!
        self.assertTrue(bool((raw_unfilled_h & raw_beside_h).any()), "Expected overlapping raw unfilled & beside_unseen!")
        self.assertGreater(int(raw_unfilled_h.sum()), 0, "Expected non-empty unfilled pixels on occluded-gap scene!")
        self.assertGreater(int(raw_beside_filled_h.sum()), 0, "Expected non-empty beside-filled pixels on occluded-gap scene!")
        expected_unfilled4 = raw_unfilled_h.repeat_interleave(2, -2).repeat_interleave(2, -1) & active4_d
        expected_beside4 = raw_beside_filled_h.repeat_interleave(2, -2).repeat_interleave(2, -1) & active4_d
        expected_unseen4 = ((raw_unfilled_h | raw_beside_h).repeat_interleave(2, -2).repeat_interleave(2, -1)) & active4_d
        self.assertTrue(
            torch.equal(f_2f_out.unsure_parts4["unseen"], expected_unseen4),
            "Preset F unseen part does not match info_2f returned kind/plate/beside_unseen masks!",
        )
        # Unified unsure_mask4 is the exact union of all unified parts (excluding black bars)
        union_parts = torch.zeros_like(expected_unseen4)
        for pm in f_2f_out.unsure_parts4.values():
            union_parts |= pm
        self.assertTrue(torch.equal(f_2f_out.unsure_mask4, union_parts))
        self.assertTrue(bool((f_2f_out.unsure_mask4 & expected_unseen4).sum() == expected_unseen4.sum()))
        denom_d = float(active4_d.float().sum())
        self.assertGreater(f_2f_out.diagnostics["frozen_plain_unfilled_pct"], 0.0)
        self.assertGreater(f_2f_out.diagnostics["frozen_plain_beside_pct"], 0.0)
        self.assertAlmostEqual(
            f_2f_out.diagnostics["frozen_plain_unfilled_pct"],
            round(100.0 * float(expected_unfilled4.float().sum()) / denom_d, 4),
            places=4,
        )
        self.assertAlmostEqual(
            f_2f_out.diagnostics["frozen_plain_beside_pct"],
            round(100.0 * float(expected_beside4.float().sum()) / denom_d, 4),
            places=4,
        )
        self.assertAlmostEqual(
            f_2f_out.diagnostics["frozen_plain_unfilled_pct"]
            + f_2f_out.diagnostics["frozen_plain_beside_pct"],
            f_2f_out.unsure_breakdown["unseen_pct"],
            places=3,
        )
        self.assertFalse(bool(f_2f_out.unsure_mask4[:8, :].any()), "Preset F counted top bar on occluded-gap scene!")
        self.assertFalse(bool(f_2f_out.unsure_mask4[H4_d - 8 :, :].any()), "Preset F counted bottom bar on occluded-gap scene!")
        self.assertGreaterEqual(f_2f_out.would_need_fallback_pct, f_2f_out.unsure_breakdown["unseen_pct"])

    def test_would_need_fallback_pct_exact_share_on_synthetic_unsure_patches(self):
        """Verify would_need_fallback_pct computes exact active pixel fraction on BOTH unbarred AND barred scenes."""
        pipe = DejudderPipeline(registry=self.reg, cache=None, device=self.dev)
        # Passthrough film frame MUST need 0.0% fallback
        out0 = pipe.run(self.src, 1, 0.0, preset="L12")
        self.assertEqual(out0.would_need_fallback_pct, 0.0)

        # Inject a known 16x16 unsure patch inside the active region (256 px) PLUS 160 unsure pixels
        # inside the top black bar [0:5, 10:42] to prove black bars are excluded from BOTH numerator & denominator!
        H4, W4 = 64, 96
        injected_active_only = torch.zeros((H4, W4), dtype=torch.bool)
        injected_active_only[20:36, 30:46] = True  # exact 256 active pixels
        injected_with_bar = injected_active_only.clone()
        injected_with_bar[0:5, 10:42] = True  # extra 160 pixels strictly inside top 8-px black bar

        cur_mask = [injected_active_only]

        def _hook_with_unsure(cuts_final, cuts_r0, motion_in, time_out, eff_src, switches, grid):
            return {"unsure_mask4": cur_mask[0].to(grid.device)}

        old_hook = STATION3_HOOKS["opt6b_piece_checks"]
        try:
            register_station3_hook("opt6b_piece_checks", _hook_with_unsure)
            # 1. Unbarred scene: denominator = 64 * 96 = 6144
            out_base = pipe.run(self.src, 1, 0.4, preset="L12")
            out_hook = pipe.run(self.src, 1, 0.4, preset="L12", overrides={"opt6b_piece_checks": True})
            expected_mask = out_base.unsure_mask4 | injected_active_only
            expected_pct = round(100.0 * float(expected_mask.float().sum()) / float(H4 * W4), 4)
            self.assertAlmostEqual(out_hook.would_need_fallback_pct, expected_pct, places=3)
            self.assertAlmostEqual(
                out_hook.unsure_breakdown["hook_unsure_pct"],
                round(100.0 * 256.0 / float(H4 * W4), 4),
                places=3,
            )
            # Negative control: output pixels O/C must remain 0.0 ULP unchanged when only marking unsure!
            self.assertTrue(torch.equal(out_base.O, out_hook.O))
            self.assertTrue(torch.equal(out_base.C, out_hook.C))

            # 2. Barred scene (8 top + 8 bottom bars => active = 48 * 96 = 4608 px) with unsure pixels injected
            #    in BOTH active band (256 px) AND inside top black bar (160 px):
            #    numerator MUST exclude the 160 in-bar px AND denominator MUST be 4608 (NOT 6144)!
            bar_src, _ = make_synthetic_moving_scene(32, 48, add_bars=True)
            cur_mask[0] = injected_with_bar
            out_bar_base = pipe.run(bar_src, 1, 0.4, preset="L12", overrides={"opt2_black_bar": True})
            out_bar_hook = pipe.run(
                bar_src, 1, 0.4, preset="L12", overrides={"opt2_black_bar": True, "opt6b_piece_checks": True}
            )
            active_px = float((H4 - 16) * W4)  # 4608.0
            expected_bar_hook_pct = round(100.0 * 256.0 / active_px, 4)  # 5.5556%
            self.assertFalse(bool(out_bar_hook.unsure_mask4[:8, :].any()), "Top bar unsure px leaked into numerator!")
            self.assertFalse(bool(out_bar_hook.unsure_mask4[56:, :].any()), "Bottom bar unsure px leaked into numerator!")
            self.assertAlmostEqual(
                out_bar_hook.unsure_breakdown["hook_unsure_pct"], expected_bar_hook_pct, places=3
            )
            # Negative control against unbarred denominator: 256/4608 (5.5556%) != 256/6144 (4.1667%)
            self.assertGreater(
                out_bar_hook.unsure_breakdown["hook_unsure_pct"],
                out_hook.unsure_breakdown["hook_unsure_pct"] + 1.0,
            )
            expected_bar_union = (out_bar_base.unsure_mask4 | injected_active_only)
            expected_bar_union[:8, :] = False
            expected_bar_union[56:, :] = False
            self.assertAlmostEqual(
                out_bar_hook.would_need_fallback_pct,
                round(100.0 * float(expected_bar_union.float().sum()) / active_px, 4),
                places=3,
            )
        finally:
            STATION3_HOOKS["opt6b_piece_checks"] = old_hook

    def test_opt4_unsure_no_vote_and_opt4_hold_behavioral_cpu(self):
        """Prove opt4_unsure_no_vote=True & opt4_hold=True run end-to-end on CPU (OW.Frame shim works!),
        reject corrupted unsure matcher cells on a low-texture foreground patch to move measurably closer to
        exact analytical ground truth than raw L12, and hold unconfirmed foreground under opt4_hold=True."""
        H_h, W_h = 32, 48
        H4, W4 = 2 * H_h, 2 * W_h
        HC, WC = H_h // 4, W_h // 4
        bg_vx, fg_vx = 0.0, 4.0
        yy, xx = torch.meshgrid(
            torch.arange(H4, dtype=torch.float32),
            torch.arange(W4, dtype=torch.float32),
            indexing="ij",
        )
        cx0, cy0 = W4 * 0.30, H4 * 0.50
        rx, ry = W4 * 0.22, H4 * 0.28

        def _render_analytic(t: float) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
            # Textured static background + moving foreground whose left half is textured (confirmed) and right half
            # is smooth flat bright cloth (photometrically ambiguous, matching the real opt4 white-cloth regime!)
            bx = xx - 2.0 * bg_vx * t
            bg_y = (220.0 + 70.0 * torch.sin(bx * 0.23) + 55.0 * torch.cos(yy * 0.19)).clamp(80.0, 920.0)
            bg_u = torch.stack([450.0 + 30.0 * torch.cos(bx * 0.17), 550.0 + 30.0 * torch.sin(yy * 0.21)], dim=0)
            cx = cx0 + 2.0 * fg_vx * t
            fg_m4 = ((xx - cx).abs() <= rx) & ((yy - cy0).abs() <= ry)
            fx = xx - 2.0 * fg_vx * t
            # Left half of foreground: crisp texture; right half of foreground: flat smooth cloth (Y=780)
            is_flat_half = (xx - cx) >= 0.0
            fg_tex_y = (780.0 + 95.0 * torch.sin(fx * 0.55) * torch.cos(yy * 0.45)).clamp(80.0, 920.0)
            fg_y = torch.where(is_flat_half, torch.full_like(fg_tex_y, 780.0), fg_tex_y)
            fg_u = torch.stack([torch.full_like(fg_y, 620.0), torch.full_like(fg_y, 410.0)], dim=0)
            Y4 = torch.where(fg_m4, fg_y, bg_y)
            U4 = torch.where(fg_m4[None], fg_u, bg_u)
            return Y4, Fn.avg_pool2d(U4[None], 2)[0], fg_m4

        frames_flat_yu = []
        fg_masks_h = []
        flat_masks_h = []
        for t_idx in range(4):
            Y4_t, Uh_t, fg_m4_t = _render_analytic(float(t_idx))
            frames_flat_yu.append((Y4_t, Uh_t))
            fg_masks_h.append(fg_m4_t[::2, ::2])
            cx_t = cx0 + 2.0 * fg_vx * float(t_idx)
            flat_masks_h.append((fg_m4_t & ((xx - cx_t) >= 0.0))[::2, ::2])
        truth_Y_04, _, truth_fg_04 = _render_analytic(1.4)  # exact analytical ground truth at pair k=1, s=0.4!

        corrupt_raw = {}
        trust_partial = {}
        cam_pairs = {}
        for k in range(3):
            fg_a = Fn.avg_pool2d(fg_masks_h[k][None, None].float(), 4)[0, 0] > 0.5
            fg_b = Fn.avg_pool2d(fg_masks_h[k + 1][None, None].float(), 4)[0, 0] > 0.5
            flat_a = Fn.avg_pool2d(flat_masks_h[k][None, None].float(), 4)[0, 0] > 0.5
            flat_b = Fn.avg_pool2d(flat_masks_h[k + 1][None, None].float(), 4)[0, 0] > 0.5
            F = torch.zeros(3, HC, WC)
            G = torch.zeros(3, HC, WC)
            F[0] = torch.where(fg_a, fg_vx, bg_vx)
            G[0] = torch.where(fg_b, -fg_vx, -bg_vx)
            F[2] = 2.0
            G[2] = 2.0
            # Corrupt the smooth flat right half of the foreground with bogus backward motion (-8, +6) and trust=0!
            # Background & textured left half of foreground remain confirmed (trust=1) with true motion.
            tf = torch.where(flat_a, torch.zeros((HC, WC)), torch.ones((HC, WC)))
            tg = torch.where(flat_b, torch.zeros((HC, WC)), torch.ones((HC, WC)))
            F[0] = torch.where(flat_a, torch.full_like(F[0], -8.0), F[0])
            F[1] = torch.where(flat_a, torch.full_like(F[1], 6.0), F[1])
            G[0] = torch.where(flat_b, torch.full_like(G[0], 8.0), G[0])
            G[1] = torch.where(flat_b, torch.full_like(G[1], -6.0), G[1])
            corrupt_raw[k] = (F, G)
            trust_partial[k] = (tf, tg)
            c_f = torch.zeros(2, HC, WC)
            c_g = torch.zeros(2, HC, WC)
            c_f[0] = bg_vx
            c_g[0] = -bg_vx
            cam_pairs[k] = (c_f, c_g)

        src_partial = SyntheticSource(
            frames_yu=frames_flat_yu,
            raw_pairs=corrupt_raw,
            trust_pairs=trust_partial,
            camera_pairs=cam_pairs,
            source_id="syn_opt4_flat_partial",
        )

        # Second source on standard scene where foreground is 100% unconfirmed (tests opt4_hold vs mark-only)
        base_src, base_frames = make_synthetic_moving_scene(H_h, W_h)
        trust_all_zero_fg = {}
        for k in range(3):
            F0, G0 = base_src.raw_motion(k)
            tf0 = torch.where(F0[0].abs() > 3.5, torch.zeros((HC, WC)), torch.ones((HC, WC)))
            tg0 = torch.where(G0[0].abs() > 3.5, torch.zeros((HC, WC)), torch.ones((HC, WC)))
            trust_all_zero_fg[k] = (tf0, tg0)
        src_unconf = SyntheticSource(
            frames_yu=base_frames,
            raw_pairs={k: base_src.raw_motion(k) for k in range(3)},
            trust_pairs=trust_all_zero_fg,
            camera_pairs={k: base_src.camera_pair(k, HC, WC, self.dev) for k in range(3)},
            source_id="syn_opt4_unconf",
        )

        pipe = DejudderPipeline(registry=self.reg, cache=None, device=self.dev)
        out_raw = pipe.run(src_partial, 1, 0.4, preset="L12")
        out_opt4 = pipe.run(src_partial, 1, 0.4, preset="L12", overrides={"opt4_unsure_no_vote": True})
        self.assertTrue(torch.isfinite(out_opt4.O).all())
        self.assertIn("opt4_stats", out_opt4.diagnostics["draw"])
        # Behavioral accuracy check against exact analytical ground truth at s=0.4 (no self-referenced oracle!):
        err_raw = float((out_raw.O - truth_Y_04).abs().mean())
        err_opt4 = float((out_opt4.O - truth_Y_04).abs().mean())
        fg_err_raw = float((out_raw.O[truth_fg_04] - truth_Y_04[truth_fg_04]).abs().mean())
        fg_err_opt4 = float((out_opt4.O[truth_fg_04] - truth_Y_04[truth_fg_04]).abs().mean())
        self.assertLess(
            err_opt4,
            err_raw - 2.0,
            f"opt4_unsure_no_vote did not move measurably closer to analytical truth (MAE opt4={err_opt4:.2f} vs raw={err_raw:.2f})!",
        )
        self.assertLess(
            fg_err_opt4,
            fg_err_raw - 10.0,
            f"opt4_unsure_no_vote did not cut fg error vs analytical truth (FG MAE opt4={fg_err_opt4:.2f} vs raw={fg_err_raw:.2f})!",
        )

        # Test opt4_hold=True vs opt4_hold=False on fully unconfirmed foreground with real behavioral assertions
        out_mark = pipe.run(src_unconf, 1, 0.4, preset="L12", overrides={"opt4_unsure_no_vote": True, "opt4_hold": False})
        out_hold = pipe.run(src_unconf, 1, 0.4, preset="L12", overrides={"opt4_unsure_no_vote": True, "opt4_hold": True})
        st_mark = out_mark.diagnostics["draw"]["opt4_stats"]
        st_hold = out_hold.diagnostics["draw"]["opt4_stats"]
        self.assertGreater(st_mark["pct_unconfirmed"], 0.0, "100%-unconfirmed fg was not marked by opt4!")
        self.assertFalse(st_mark["hold_used"])
        self.assertEqual(st_mark["pct_held"], 0.0)
        self.assertGreater(out_mark.unsure_breakdown["opt4_unconf_pct"], 0.0)

        self.assertGreater(st_hold["pct_unconfirmed"], 0.0)
        self.assertTrue(st_hold["hold_used"])
        self.assertGreater(st_hold["pct_held"], 0.0, "opt4_hold=True did not hold unconfirmed foreground!")
        H4, W4 = out_hold.O.shape[-2:]
        id_A = torch.arange(H4 * W4, dtype=out_hold.idx.dtype).reshape(H4, W4)
        held_px = (out_hold.fr == 0) & (out_hold.idx == id_A) & (out_hold.O != out_mark.O)
        self.assertTrue(bool(held_px.any()), "opt4_hold=True did not replace any pixels with closest film frame A!")
        self.assertTrue(torch.equal(out_hold.O[held_px], src_unconf.frame(1)[0][held_px]))

    def test_opt3_water_alone_updates_idx_and_station7_unsure_and_opt1_cpu(self):
        """Prove opt3_water_alone runs directly through Station 3, updates fr/idx on replaced pixels
        (both hold_film and F with exact 0/1/2/3 frame slots), keeps Station 7 free of stale L12 C.un leaks,
        and keeps opt1 read-only 0.0 ULP."""
        _, sw_l12 = self.reg.resolve_preset("L12")
        st1, eff = run_station1_time(self.src, 1, 0.4, sw_l12)
        st2 = run_station2_motion_in(eff, st1, sw_l12, self.dev)
        st3 = run_station3_things_order(eff, st1, st2, sw_l12, self.dev)
        st4 = run_station4_thing_motion(eff, st1, st2, st3, sw_l12, self.dev)
        st5 = run_station5_background(eff, st1, st2, st3, sw_l12, self.dev)

        # 0. Exercise run_station3_things_order(..., opt3_water_alone=True) directly on BOTH a calm scene
        #    (negative control: pct_opt3 == 0.0!) and a wide chaotic/incoherent motion scene (pct_opt3 > 0.0!)
        st3_opt3_calm = run_station3_things_order(eff, st1, st2, {**sw_l12, "opt3_water_alone": True}, self.dev)
        self.assertIsNotNone(st3_opt3_calm.water_mask_half)
        self.assertEqual(st3_opt3_calm.water_mode, "F")
        self.assertEqual(
            st3_opt3_calm.water_stats["pct_opt3"],
            0.0,
            f"opt3_water_alone false-fired on calm coherent synthetic scene ({st3_opt3_calm.water_stats['pct_opt3']}%)!",
        )
        self.assertFalse(bool(st3_opt3_calm.water_mask_half.any()))

        H_w, W_w = 48, 64
        HC_w, WC_w = H_w // 4, W_w // 4
        w_src_base, w_frames = make_synthetic_moving_scene(H_w, W_w)
        gen_w = torch.Generator().manual_seed(7)
        chaotic_raw = {}
        for k_w in range(3):
            Fw = torch.zeros(3, HC_w, WC_w)
            Gw = torch.zeros(3, HC_w, WC_w)
            Fw[:2] = (torch.rand(2, HC_w, WC_w, generator=gen_w) - 0.5) * 28.0
            Gw[:2] = (torch.rand(2, HC_w, WC_w, generator=gen_w) - 0.5) * 28.0
            Fw[2] = 12.0
            Gw[2] = 12.0
            chaotic_raw[k_w] = (Fw, Gw)
        w_src = SyntheticSource(
            frames_yu=w_frames,
            raw_pairs=chaotic_raw,
            camera_pairs={k_w: w_src_base.camera_pair(k_w, HC_w, WC_w, self.dev) for k_w in range(3)},
            source_id="syn_water_chaotic",
        )
        sw_o3 = {**sw_l12, "opt3_water_alone": True}
        st1_w, eff_w = run_station1_time(w_src, 1, 0.4, sw_o3)
        st2_w = run_station2_motion_in(eff_w, st1_w, sw_o3, self.dev)
        st3_w = run_station3_things_order(eff_w, st1_w, st2_w, sw_o3, self.dev)
        self.assertIsNotNone(st3_w.water_mask_half)
        self.assertGreater(st3_w.water_stats["pct_opt3"], 0.0, "Station 3 opt3 detector did not fire on chaotic water!")

        H, W = 32, 48
        H4, W4 = 64, 96
        water_h = torch.zeros((H, W), dtype=torch.bool)
        water_h[4:20, 4:24] = True  # 16x20 half-px = 32x40 = 1280 4K pixels replaced
        water_4 = ops.u2(water_h)

        # Negative-control trap: set C.un=True everywhere in P_cut so any stale L12 idx lookup inside
        # opt3-replaced pixels would falsely inflate bg_un_pct!
        st3.cuts_final[1].un = torch.ones((H, W), dtype=torch.bool)

        # 1. hold_film mode: idx MUST become identity arange(H4*W4), O == A[0], and replaced pixels NOT in bg_un_pct
        st3_hold = ThingsOrderOutput(
            cuts_final=st3.cuts_final,
            cuts_round0=st3.cuts_round0,
            water_mask_half=water_h,
            water_mode="hold_film",
            water_stats={"pct_opt3": 100.0 * float(water_h.float().mean()), "mode": "hold_film"},
        )
        st6_hold = run_station6_drawing(eff, st1, st2, st3_hold, st4, st5, sw_l12, self.dev)
        id_identity = torch.arange(H4 * W4, dtype=torch.long).reshape(H4, W4)
        self.assertTrue(torch.equal(st6_hold.O[water_4], eff.frame(1)[0][water_4]))
        self.assertTrue(torch.equal(st6_hold.idx[water_4], id_identity[water_4]))
        self.assertTrue(torch.equal(st6_hold.water_replaced4, water_4))

        st7_hold = run_station7_limits_checks(eff, st1, st3_hold, st4, st5, st6_hold, sw_l12, self.dev)
        # Replaced hold_film pixels must NEVER be flagged as unsure by stale L12 C.un!
        self.assertFalse(bool(st7_hold.unsure_mask4[water_4].any()))

        # 2. F mode: O, fr, idx match exact run_frozen_plain outputs (with exact 0/1/2/3 frame slots, never hardcoded 2!)
        st3_f = ThingsOrderOutput(
            cuts_final=st3.cuts_final,
            cuts_round0=st3.cuts_round0,
            water_mask_half=water_h,
            water_mode="F",
            water_stats={"pct_opt3": 100.0 * float(water_h.float().mean()), "mode": "F"},
        )
        O_F_ref, _, info_F_ref = ext_modules.run_frozen_plain(self.src, 1, 0.4, self.dev)
        self.assertIn("fr", info_F_ref)
        self.assertTrue(bool(((info_F_ref["fr"] >= 0) & (info_F_ref["fr"] <= 3)).all()))
        st6_f = run_station6_drawing(eff, st1, st2, st3_f, st4, st5, sw_l12, self.dev)
        self.assertTrue(torch.equal(st6_f.O[water_4], O_F_ref[water_4]))
        self.assertTrue(torch.equal(st6_f.fr[water_4], info_F_ref["fr"][water_4]))
        self.assertTrue(torch.equal(st6_f.idx[water_4], info_F_ref["idx"][water_4]))

        st7_f = run_station7_limits_checks(eff, st1, st3_f, st4, st5, st6_f, sw_l12, self.dev)
        st7_f_opt1 = run_station7_limits_checks(
            eff, st1, st3_f, st4, st5, st6_f, {**sw_l12, "opt1_check_marks": True}, self.dev
        )
        self.assertTrue(torch.equal(st7_f.O, st7_f_opt1.O))
        self.assertTrue(torch.equal(st7_f.C, st7_f_opt1.C))
        self.assertIn("opt1_stats", st7_f_opt1.checks)

    def test_motion_source_repaired_and_shim_device_isolation_cpu(self):
        """Prove load_frozen_m_rep NEVER clobbers global shim .dev attributes, motion_source='repaired' runs
        end-to-end across Stations 2..7, and half-missing disk frozen_M computes the missing side loudly."""
        # 1. Shim device isolation proof (zero CUDA calls: pure string sentinel check on sys.modules shims)
        ext_modules._ensure_compat_shims(32, 48, self.dev)
        saved_devs = {}
        sentinel = "cuda:sentinel_preserve"
        for mname in ("field", "cam", "wall", "owner"):
            saved_devs[mname] = sys.modules[mname].dev
            sys.modules[mname].dev = sentinel
        try:
            ext_modules._LOADED.pop("dj_ext_frozen_m_rep_M", None)
            rep_mod = ext_modules.load_frozen_m_rep(32, 48)
            self.assertEqual(rep_mod.H, 32)
            self.assertEqual(rep_mod.W, 48)
            for mname in ("field", "cam", "wall", "owner"):
                self.assertEqual(
                    sys.modules[mname].dev,
                    sentinel,
                    f"load_frozen_m_rep clobbered sys.modules[{mname!r}].dev!",
                )
        finally:
            for mname, old_d in saved_devs.items():
                sys.modules[mname].dev = old_d

        # 2. Full end-to-end motion_source='repaired' on synthetic source (on-the-fly finished owner map + rep_M)
        pipe = DejudderPipeline(registry=self.reg, cache=None, device=self.dev)
        _, sw_rep = self.reg.resolve_preset("L12", overrides={"motion_source": "repaired"})
        st1, eff = run_station1_time(self.src, 1, 0.4, sw_rep)
        st2 = run_station2_motion_in(eff, st1, sw_rep, self.dev)
        self.assertIsNotNone(st2.repaired)
        for fi in st1.stencil_indices:
            self.assertIn(fi, st2.repaired)
        self.assertIn("computed_rep_M", st2.repaired_status)

        out_rep = pipe.run(self.src, 1, 0.4, preset="L12", overrides={"motion_source": "repaired"})
        self.assertTrue(torch.isfinite(out_rep.O).all())
        self.assertTrue(out_rep.diagnostics["bg"]["repaired_bg_applied"])

        # 3. Half-missing disk frozen_M (side a on disk, side b missing -> MUST compute side b loudly, never None!)
        HC, WC = 8, 12
        dummy_T = torch.zeros((32, 48), dtype=torch.long)
        dummy_T[10:22, 14:28] = 1
        dummy_z_a = {
            "a_v": torch.zeros((2, 2, HC, WC), dtype=torch.float32),
            "a_thing": torch.stack([torch.zeros((HC, WC), dtype=torch.long), torch.full((HC, WC), -1, dtype=torch.long)]),
            "a_mark": torch.ones((2, HC, WC), dtype=torch.long),
        }

        class _HalfMissingDiskSource(SyntheticSource):
            def stored_thing_labels(self, i: int):
                return dummy_T if i == 1 else None

            def stored_repaired_motion(self, k: int):
                return dummy_z_a if k == 1 else None  # pair 1 (side a of frame 1) exists; pair 0 (side b) missing!

        src_half = _HalfMissingDiskSource(
            frames_yu=[self.src.frame(i)[:2] for i in range(4)],
            raw_pairs={k: self.src.raw_motion(k) for k in range(3)},
            camera_pairs={k: self.src.camera_pair(k, HC, WC, self.dev) for k in range(3)},
            source_id="syn_half_disk_m",
        )
        st1_h, eff_h = run_station1_time(src_half, 1, 0.4, sw_rep)
        st2_h = run_station2_motion_in(eff_h, st1_h, sw_rep, self.dev)
        rm1 = st2_h.repaired[1]
        self.assertIsNotNone(rm1.a)
        self.assertIsNotNone(rm1.b, "Half-missing disk frozen_M silently left side b as None!")
        self.assertIn("disk_frozen_M+computed_rep_M_side_b", rm1.source)


class TestStageCacheInvalidationCPU(unittest.TestCase):
    def test_stage_cache_station_k_reuses_1_to_k_minus_1_mem_and_disk(self):
        reg = load_registry()
        dev = torch.device("cpu")
        src, _ = make_synthetic_moving_scene(32, 48)

        with tempfile.TemporaryDirectory() as tmpdir:
            cache = StageCache(reg, cache_dir=tmpdir, enable_disk=True)
            pipe = DejudderPipeline(registry=reg, cache=cache, device=dev)

            # 1. Cold run: all 7 stations compute
            r1 = pipe.run(src, 1, 0.4, preset="L12", case_key="cache_case")
            self.assertEqual([r1.station_cache_hit[i] for i in range(1, 8)], [False] * 7)

            # 2. Exact repeat: all 7 stations hit cache, output bit-for-bit identical
            r2 = pipe.run(src, 1, 0.4, preset="L12", case_key="cache_case")
            self.assertEqual([r2.station_cache_hit[i] for i in range(1, 8)], [True] * 7)
            self.assertTrue(torch.equal(r1.O, r2.O))
            self.assertTrue(torch.equal(r1.C, r2.C))

            # 3. Change Station 6 switch (`outline_pull=False`): stations 1..5 MUST hit, ONLY 6..7 recompute!
            r3 = pipe.run(src, 1, 0.4, preset="L12", overrides={"outline_pull": False}, case_key="cache_case")
            self.assertEqual(
                [r3.station_cache_hit[i] for i in range(1, 8)],
                [True, True, True, True, True, False, False],
            )

            # 4. Change Station 4 switch (`thing_outlier_rule=False`): stations 1..3 MUST hit, ONLY 4..7 recompute!
            r4 = pipe.run(src, 1, 0.4, preset="L12", overrides={"thing_outlier_rule": False}, case_key="cache_case")
            self.assertEqual(
                [r4.station_cache_hit[i] for i in range(1, 8)],
                [True, True, True, False, False, False, False],
            )

            # 5. Change Station 2 switch (`opt4_scale=1.3`): station 1 MUST hit, stations 2..7 recompute!
            r5 = pipe.run(src, 1, 0.4, preset="L12", overrides={"opt4_scale": 1.3}, case_key="cache_case")
            self.assertEqual(
                [r5.station_cache_hit[i] for i in range(1, 8)],
                [True, False, False, False, False, False, False],
            )

            # 6. Fresh StageCache on same disk directory (simulating new CLI process):
            #    changing Station 6 (`soft_share=False`) MUST hit disk cache on stations 1..5!
            #    AND default disk_stages=(1..5) must NOT bloat disk with st6/st7 full-4K images.
            self.assertFalse(os.path.isdir(os.path.join(tmpdir, "st6")))
            self.assertFalse(os.path.isdir(os.path.join(tmpdir, "st7")))
            cache2 = StageCache(reg, cache_dir=tmpdir, enable_disk=True)
            self.assertLessEqual(cache2.max_mem_entries, 12)
            pipe2 = DejudderPipeline(registry=reg, cache=cache2, device=dev)
            r6 = pipe2.run(src, 1, 0.4, preset="L12", overrides={"soft_share": False}, case_key="cache_case")
            self.assertEqual(
                [r6.station_cache_hit[i] for i in range(1, 8)],
                [True, True, True, True, True, False, False],
            )
            self.assertGreaterEqual(cache2.stats["disk_hits"], 5)

    def test_stage_cache_runtime_key_collision_and_mutation_safety(self):
        """Prove stage_hash separates different (source_id, pair_k, s, film_hz, step) even with identical
        case_key, AND prove CPU tensor aliasing can NEVER corrupt cached tensors."""
        reg = load_registry()
        dev = torch.device("cpu")
        _, sw = reg.resolve_preset("L12")
        src, _ = make_synthetic_moving_scene(32, 48)

        with tempfile.TemporaryDirectory() as tmpdir:
            cache = StageCache(reg, cache_dir=tmpdir, enable_disk=True)
            # 1. Distinct runtime keys MUST produce distinct hashes even with identical case_key
            h_a = cache.stage_hash("dup", 3, sw, runtime_key={"source_id": "A", "pair_k": 1, "s": 0.4, "film_hz": 24.0, "step": 1})
            h_b = cache.stage_hash("dup", 3, sw, runtime_key={"source_id": "A", "pair_k": 1, "s": 0.8, "film_hz": 24.0, "step": 1})
            h_c = cache.stage_hash("dup", 3, sw, runtime_key={"source_id": "A", "pair_k": 2, "s": 0.4, "film_hz": 24.0, "step": 1})
            h_d = cache.stage_hash("dup", 3, sw, runtime_key={"source_id": "B", "pair_k": 1, "s": 0.4, "film_hz": 24.0, "step": 1})
            self.assertEqual(len({h_a, h_b, h_c, h_d}), 4)

            # 2. Pipeline calls sharing the SAME case_key string for s=0.4 and s=0.8 MUST NOT collide!
            pipe = DejudderPipeline(registry=reg, cache=cache, device=dev)
            r_04 = pipe.run(src, 1, 0.4, preset="L12", case_key="shared_key")
            r_08 = pipe.run(src, 1, 0.8, preset="L12", case_key="shared_key")
            self.assertFalse(torch.equal(r_04.O, r_08.O), "s=0.4 and s=0.8 collided on shared case_key!")
            pipe_nocache = DejudderPipeline(registry=reg, cache=None, device=dev)
            self.assertTrue(torch.equal(r_08.O, pipe_nocache.run(src, 1, 0.8, preset="L12").O))

            # 3. CPU mutation isolation: mutating caller tensor after put() or mutating tensor returned by get()
            #    MUST NEVER corrupt self._mem!
            orig = torch.ones((4, 4), dtype=torch.float32)
            cache.put("mut", 2, sw, {"t": orig})
            orig.fill_(999.0)
            got1 = cache.get("mut", 2, sw, dev)
            self.assertTrue(torch.equal(got1["t"], torch.ones((4, 4))))
            got1["t"].fill_(-777.0)
            got2 = cache.get("mut", 2, sw, dev)
            self.assertTrue(torch.equal(got2["t"], torch.ones((4, 4))))


class TestBitForBitParityAgainstFrozenL12CPU(unittest.TestCase):
    def test_4k_coordinate_constants_exact_ieee754_identity(self):
        """Prove ops.py size-agnostic basis formulas reduce bit-for-bit to frozen_L12 4K constants."""
        H, W = 1080, 1920
        x = torch.tensor([2.0, 480.5, 960.0, 1919.5])
        y = torch.tensor([2.0, 270.5, 540.0, 1079.5])
        B_ops = ops.stiff_basis(x, y, H, W)
        X_ref, Y_ref = (x - 960) / 960, (y - 540) / 960
        o, z = torch.ones_like(X_ref), torch.zeros_like(X_ref)
        B_ref = torch.stack([torch.stack([o, z, X_ref, -Y_ref], -1), torch.stack([z, o, Y_ref, X_ref], -1)], -2)
        self.assertTrue(torch.equal(B_ops, B_ref))
        self.assertEqual((W * 5) / 24.0, 400.0)
        self.assertEqual(W // 16, 120)

    def test_l12_pipeline_matches_frozen_l12_bit_for_bit_on_cpu(self):
        """Run unmodified frozen_L12/setL (redirected strictly to CPU & synthetic H=32,W=48) side-by-side
        with dj-base preset L12 and prove 0.0 ULP bit-for-bit equality for BOTH s=0.4 (forward) and
        s=0.8 (mirrored), matching the exact stored-owner-map (maps/v5) workflow AND on-the-fly Frame k=1."""
        H_h, W_h = 32, 48
        HC, WC = H_h // 4, W_h // 4
        src_live, _ = make_synthetic_moving_scene(H_h, W_h)

        # Load frozen_L12/setL modules cleanly into isolated temporary module names on CPU
        l12_dir = os.path.join(os.environ.get("DJ_BASE_EXTERNAL_FIXTURES", ""), "soft", "owner", "frozen_L12", "setL")
        saved_mods = {
            nm: sys.modules.pop(nm, None)
            for nm in ("field", "cam", "wall", "owner", "stiff", "own_plain", "plain")
        }
        try:
            def _load_cpu(mod_name: str, filename: str, reps=()):
                path = os.path.join(l12_dir, filename)
                with open(path, "r", encoding="utf-8") as fh:
                    s_code = fh.read()
                s_code = s_code.replace('dev="cuda"', 'dev="cpu"')
                for old, new in reps:
                    assert old in s_code, f"Pattern {old!r} missing in {filename}"
                    s_code = s_code.replace(old, new)
                m = types.ModuleType(mod_name)
                m.__file__ = path
                sys.modules[mod_name] = m
                exec(compile(s_code, path, "exec"), m.__dict__)
                return m

            _load_cpu("field", "field.py")
            _load_cpu("cam", "cam.py")
            _load_cpu("wall", "wall.py")
            _load_cpu(
                "owner",
                "owner.py",
                reps=[("H,W,HC,WC=1080,1920,270,480", f"H,W,HC,WC={H_h},{W_h},{HC},{WC}")],
            )
            _load_cpu(
                "stiff",
                "stiff.py",
                reps=[
                    ("(x-960)/960,(y-540)/960", f"(x-{W_h/2.0})/{W_h/2.0},(y-{H_h/2.0})/{W_h/2.0}"),
                    ("/960*400<=25", f"/{W_h/2.0}*{(W_h*5)/24.0}<=25"),
                    (">=24", f">={min(24.0, max(4.0, W_h/80.0))}"),
                ],
            )
            op_l12 = _load_cpu("own_plain", "own_plain.py")
            # Override own_plain.walls to use the exact same SyntheticSource camera_pair
            def _syn_walls(V, i):
                if hasattr(V, "V"):
                    return _syn_walls(V.V, 2 * V.k + 1 - i)[::-1]
                r_obj = getattr(V, "R", V)
                c_n = r_obj.camera_pair(i, HC, WC, torch.device("cpu")) if V.lo <= i < V.hi else None
                c_p = r_obj.camera_pair(i - 1, HC, WC, torch.device("cpu")) if V.lo <= i - 1 < V.hi else None
                return (c_n[0] if c_n else None), (c_p[1] if c_p else None)

            op_l12.walls = _syn_walls
            pl_l12 = _load_cpu("plain", "plain.py")

            class _ViewL12:
                def __init__(self, R, k):
                    self.R, self.k = R, k
                    self.lo, self.hi = R.lo, min(R.hi, k + 2)
                def frame(self, i): return self.R.frame(i)
                def raw(self, i): return self.R.raw_motion(i) if self.lo <= i and i + 1 <= self.hi else None

            class _MirrorL12:
                def __init__(self, V, k):
                    self.V, self.k = V, k
                    self.lo, self.hi = 2 * k + 1 - V.hi, 2 * k + 1 - V.lo
                def frame(self, i): return self.V.frame(2 * self.k + 1 - i)
                def raw(self, i):
                    r = self.V.raw(2 * self.k - i)
                    return (r[1], r[0]) if r else None

            # 1. Precompute stored owner maps (identical to frozen_L12/place.py & prep.py -> maps/v5)
            V_prep = _ViewL12(src_live, 1)
            stored_maps: Dict[int, Dict[str, object]] = {}
            for i_f in range(src_live.lo, src_live.hi + 1):
                op_l12.FR.clear()
                Q_m = op_l12.ready_(V_prep, i_f, None, op_l12.D0)
                c_cpu = lambda z: z.cpu() if torch.is_tensor(z) else z
                stored_maps[i_f] = dict(
                    va=Q_m.va.half().cpu(),
                    vb=Q_m.vb.half().cpu(),
                    trust=Q_m.trust.half().cpu(),
                    S4=Q_m.S4.int().cpu(),
                    D=Q_m.D.half().cpu(),
                    a=Q_m.a.cpu(),
                    b=Q_m.b.cpu(),
                    n=Q_m.n,
                    bad4=None,
                    ej=Q_m.ej.half().cpu(),
                    ek=Q_m.ek.half().cpu(),
                    s=Q_m.s,
                    q=c_cpu(Q_m.q),
                    wa=c_cpu(Q_m.wa),
                    wb=c_cpu(Q_m.wb),
                )

            # Bind frozen_L12 own_plain.ready to load the exact same stored_maps (matching MAPS='v5')
            def _syn_ready(V, i, Wl, o):
                if i < V.lo or i > V.hi:
                    return None
                if hasattr(V, "V"):
                    return op_l12.Flip(_syn_ready(V.V, 2 * V.k + 1 - i, Wl, o))
                return op_l12.Stored(stored_maps[i])

            op_l12.ready = _syn_ready
            pl_l12.ready = _syn_ready

            class _StoredOwnerSyntheticSource(SyntheticSource):
                def __init__(self, frames_yu, raw_pairs, camera_pairs, owner_maps, source_id):
                    super().__init__(frames_yu=frames_yu, raw_pairs=raw_pairs, camera_pairs=camera_pairs, source_id=source_id)
                    self._owner_maps = dict(owner_maps)

                def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0):
                    return None if opt4_active else self._owner_maps.get(i)

            src_stored = _StoredOwnerSyntheticSource(
                frames_yu=[src_live.frame(i)[:2] for i in range(4)],
                raw_pairs={k: src_live.raw_motion(k) for k in range(3)},
                camera_pairs={k: src_live.camera_pair(k, HC, WC, torch.device("cpu")) for k in range(3)},
                owner_maps=stored_maps,
                source_id="syn_stored_parity",
            )

            pipe = DejudderPipeline(registry=load_registry(), cache=None, device=torch.device("cpu"))
            for s_test in (0.4, 0.8):
                pl_l12.CUT.clear()
                pl_l12.PRE.clear()
                op_l12.FR.clear()
                op_l12.ST_.clear()
                V0 = _ViewL12(src_stored, 1)
                mirrored = s_test > 0.5
                V_eff = _MirrorL12(V0, 1) if mirrored else V0
                s_eff = (1.0 - s_test) if mirrored else s_test
                Wl = types.SimpleNamespace(R=V_eff, k=1)
                Y_ref, U_ref = pl_l12.draw(V_eff.frame(1), V_eff.frame(2), None, None, s_eff, {}, {}, None, Wl)

                out_dj = pipe.run(src_stored, 1, s_test, preset="L12")
                dy = float((Y_ref - out_dj.O).abs().max())
                du = float((U_ref - out_dj.C).abs().max())
                self.assertTrue(
                    torch.equal(Y_ref, out_dj.O),
                    f"L12 luma parity mismatch at s={s_test}: max_abs_diff={dy}",
                )
                self.assertTrue(
                    torch.equal(U_ref, out_dj.C),
                    f"L12 chroma parity mismatch at s={s_test}: max_abs_diff={du}",
                )

            # Negative control: disabling an active L12 switch MUST produce a different output
            out_no_share = pipe.run(src_stored, 1, 0.4, preset="L12", overrides={"soft_share": False, "outline_pull": False})
            out_l12_04 = pipe.run(src_stored, 1, 0.4, preset="L12")
            self.assertFalse(
                torch.equal(out_l12_04.O, out_no_share.O),
                "Negative control failed: disabling soft_share+outline_pull did not alter drawn output!",
            )

            # 2. Also prove on-the-fly owner-map parity for frame k=1 (no stored map) is exact 0.0 ULP
            op_l12.FR.clear()
            P_live_ref = op_l12.ready_(V_prep, 1, None, op_l12.D0)
            _, sw_l12 = load_registry().resolve_preset("L12")
            st1, eff = run_station1_time(src_live, 1, 0.4, sw_l12)
            st2 = run_station2_motion_in(eff, st1, sw_l12, torch.device("cpu"))
            st3 = run_station3_things_order(eff, st1, st2, sw_l12, torch.device("cpu"))
            P_live_dj = st3.cuts_final[1].owner_map
            self.assertTrue(torch.equal(P_live_ref.va, P_live_dj.va))
            self.assertTrue(torch.equal(P_live_ref.vb, P_live_dj.vb))
            self.assertTrue(torch.equal(P_live_ref.S4, P_live_dj.S4))
        finally:
            for nm in ("field", "cam", "wall", "owner", "stiff", "own_plain", "plain"):
                sys.modules.pop(nm, None)
                if saved_mods[nm] is not None:
                    sys.modules[nm] = saved_mods[nm]

    def test_preset_F_matches_isolated_unmodified_frozen_plain_cpu(self):
        """Prove dj-base preset F matches unmodified frozen_plain/plain.py (KEPT.txt) bit-for-bit (0.0 ULP)
        on CPU synthetic tensors for BOTH s=0.4 (forward) and s=0.8 (mirrored), NOT tautologically."""
        H_h, W_h = 32, 48
        src, _ = make_synthetic_moving_scene(H_h, W_h)
        fp_dir = os.path.join(os.environ.get("DJ_BASE_EXTERNAL_FIXTURES", ""), "soft", "behind", "frozen_plain")
        with open(os.path.join(fp_dir, "KEPT.txt"), encoding="utf-8") as fh:
            kept_str = fh.read().strip()
        kept_opts = eval(f"dict({kept_str})")

        saved_mods = {nm: sys.modules.pop(nm, None) for nm in ("field", "cam", "wall", "plain")}
        try:
            def _load_fp(mod_name: str, filename: str, reps=()):
                path = os.path.join(fp_dir, filename)
                with open(path, "r", encoding="utf-8") as fh:
                    code = fh.read()
                code = code.replace('dev="cuda"', 'dev="cpu"')
                for old, new in reps:
                    code = code.replace(old, new)
                m = types.ModuleType(mod_name)
                m.__file__ = path
                sys.modules[mod_name] = m
                exec(compile(code, path, "exec"), m.__dict__)
                return m

            fd_ref = _load_fp("field", "field.py")
            _load_fp(
                "cam",
                "cam.py",
                reps=[
                    ("(x-960)/960,(y-540)/960", f"(x-{W_h/2.0})/{W_h/2.0},(y-{H_h/2.0})/{W_h/2.0}"),
                    ("if len(k)<200:", f"if len(k)<{min(200, max(12, (H_h*W_h)//64))}:"),
                    (
                        "cell=(Y//120).long()*16+(X//120).long(); n=torch.zeros(9*16+16",
                        f"cell=(Y//{max(1, W_h//16)}).long()*16+(X//{max(1, W_h//16)}).long(); n=torch.zeros({((H_h-1)//max(1, W_h//16)+2)*16}",
                    ),
                    (".clamp(min=60)", f".clamp(min={max(1.0, (max(1, W_h//16)/4.0)**2 / 15.0)})"),
                    ("<60 or", f"<{max(4.0, W_h/32.0)} or"),
                ],
            )
            wl_ref = _load_fp(
                "wall",
                "wall.py",
                reps=[
                    ("W=1920,H=1080", f"W={W_h},H={H_h}"),
                    ("clamp(0,1079)", f"clamp(0,{H_h-1})"),
                    ("clamp(0,1919)", f"clamp(0,{W_h-1})"),
                    ("(1080,1920)", f"({H_h},{W_h})"),
                    ("arange(1080,", f"arange({H_h},"),
                    ("arange(1920,", f"arange({W_h},"),
                ],
            )
            pl_ref = _load_fp("plain", "plain.py", reps=[("H,W=1080,1920", f"H,W={H_h},{W_h}")])

            pipe = DejudderPipeline(registry=load_registry(), cache=None, device=torch.device("cpu"))
            for s_test in (0.4, 0.8):
                mirrored = s_test > 0.5
                s_eff = (1.0 - s_test) if mirrored else s_test
                V_ref = ext_modules._FSourceView(src, 1, mirrored, torch.device("cpu"))
                A_r, B_r = V_ref.frame(1), V_ref.frame(2)
                Kp = V_ref.frame(0)[2] if 0 >= V_ref.lo else None
                Kn = V_ref.frame(3)[2] if 3 <= V_ref.hi else None
                f_p, g_p = ext_modules._fp_products(
                    fd_ref, V_ref.raw(0), V_ref.raw(1), V_ref.raw(2), Kp, A_r[2], B_r[2], Kn, torch.device("cpu")
                )
                Wl_r = wl_ref.Walls(V_ref, 1)
                Y_ref, U_ref = pl_ref.draw(A_r, B_r, f_p, g_p, s_eff, dict(kept_opts), {}, None, Wl_r)

                out_f = pipe.run(src, 1, s_test, preset="F")
                self.assertTrue(torch.equal(Y_ref, out_f.O), f"Preset F luma mismatch at s={s_test}")
                self.assertTrue(torch.equal(U_ref, out_f.C), f"Preset F chroma mismatch at s={s_test}")
        finally:
            for nm in ("field", "cam", "wall", "plain"):
                sys.modules.pop(nm, None)
                if saved_mods[nm] is not None:
                    sys.modules[nm] = saved_mods[nm]


class TestMetricsFlickerAndSheetsCPU(unittest.TestCase):
    def test_metrics_area_flicker_and_sheet_width_limit(self):
        H4, W4 = 256, 320
        t_y = torch.full((H4, W4), 500.0)
        a_y = torch.full((H4, W4), 620.0)
        cand_y = torch.full((H4, W4), 510.0)
        ref_y = torch.full((H4, W4), 560.0)

        sc = score_picture(cand_y, a_y, t_y, margin=16)
        self.assertGreater(sc["removed_pct"], 80.0)
        cmp_res = compare_area_vs_reference(cand_y, ref_y, t_y, margin=16)
        self.assertEqual(cmp_res["area_better_pct"], 100.0)
        self.assertEqual(cmp_res["area_worse_pct"], 0.0)

        # Flicker in shown order across film frame + drawn frames
        img_a = np.full((128, 160, 3), 120, dtype=np.uint8)
        img_b = np.full((128, 160, 3), 140, dtype=np.uint8)
        fl = compute_shown_order_flicker([None, img_b, img_a, None], [None, img_a, img_a, None])
        self.assertIn("fixed", fl)
        self.assertIn("scene", fl)
        self.assertGreater(fl["fixed"]["worst_1pct_jump_255"], 10.0)

        # Sheet width strictly <= 1800 px and unified report generation
        with tempfile.TemporaryDirectory() as tmpdir:
            sheet_p, shape = build_worst_places_sheet(
                [
                    {
                        "title": "synthetic worst place",
                        "crop_xy": (0, 0),
                        "real": img_a,
                        "F": img_b,
                        "BEST": img_a,
                        "cand": img_a,
                        "cand_label": "L12",
                    }
                ],
                os.path.join(tmpdir, "sheet.png"),
                "Test sheet",
            )
            self.assertTrue(os.path.isfile(sheet_p))
            self.assertLessEqual(shape[1], SHEET_MAX_W)
            rep = write_unified_report(
                [
                    {
                        "label": "L12",
                        "group": "races",
                        "case_id": "syn_race_0",
                        "removed_pct": sc["removed_pct"],
                        "damaged_pct": sc["damaged_pct"],
                        "soft_tiles_pct": sc["soft_tiles_pct"],
                        "would_need_fallback_pct": 1.25,
                        "better_vs_BEST_pct": 0.0,
                        "worse_vs_BEST_pct": 0.0,
                        "better_vs_F_pct": 10.0,
                        "worse_vs_F_pct": 1.0,
                        **{f"st{i}_ms": 1.0 for i in range(1, 8)},
                        "total_ms": 7.0,
                    },
                    {
                        "label": "L12",
                        "group": "races",
                        "case_id": "syn_race_1",
                        "removed_pct": sc["removed_pct"],
                        "damaged_pct": sc["damaged_pct"],
                        "soft_tiles_pct": sc["soft_tiles_pct"],
                        "would_need_fallback_pct": 3.75,
                        "better_vs_BEST_pct": 0.0,
                        "worse_vs_BEST_pct": 0.0,
                        "better_vs_F_pct": 10.0,
                        "worse_vs_F_pct": 1.0,
                        **{f"st{i}_ms": 1.0 for i in range(1, 8)},
                        "total_ms": 7.0,
                    },
                    {
                        "label": "L12",
                        "group": "film_places",
                        "case_id": "syn_film_0",
                        "removed_pct": "N/A(24p)",
                        "damaged_pct": "N/A(24p)",
                        "soft_tiles_pct": "N/A(24p)",
                        "would_need_fallback_pct": 5.5,
                        "better_vs_BEST_pct": "-",
                        "worse_vs_BEST_pct": "-",
                        "better_vs_F_pct": "-",
                        "worse_vs_F_pct": "-",
                        **{f"st{i}_ms": 1.0 for i in range(1, 8)},
                        "total_ms": 7.0,
                    },
                ],
                tmpdir,
                "unit_test",
                flicker_summary=fl,
            )
            for p in rep.values():
                self.assertTrue(os.path.isfile(p))
            with open(rep["md"], "r", encoding="utf-8") as fh:
                md_txt = fh.read()
            self.assertIn("Would need fallback %", md_txt)
            self.assertIn("Races vs Film Places Apart", md_txt)
            self.assertIn("3.75 (syn_race_1)", md_txt)
            self.assertIn("5.5 (syn_film_0)", md_txt)
            with open(rep["json"], "r", encoding="utf-8") as fh:
                import json
                jdata = json.load(fh)
            self.assertAlmostEqual(jdata["group_summary"]["L12"]["races"]["mean_would_need_fallback_pct"], 2.5)
            self.assertEqual(jdata["group_summary"]["L12"]["races"]["worst_would_need_fallback_case"], "syn_race_1")
            self.assertAlmostEqual(jdata["group_summary"]["L12"]["film_places"]["worst_would_need_fallback_pct"], 5.5)

    def test_run_evaluation_flicker_per_config_sheets_and_manifest_disk_paths_cpu(self):
        """Prove run.run_evaluation computes & writes shown-order flicker_summary, emits per-config <=1800px sheets,
        reuses BEST cache for L12, separates made_figures clearly_wrong_px from damaged_pct, and manifest paths exist."""
        # 1. Verify external manifest disk paths + lk.sh path actually exist on disk
        manifest = load_manifest()
        for pk, pval in manifest["paths"].items():
            if pk == "local_maps_dir":
                continue
            self.assertTrue(os.path.exists(pval), f"Manifest path {pk}={pval!r} does not exist on disk!")
        self.assertTrue(os.path.isfile(os.path.join(os.environ.get("DJ_BASE_EXTERNAL_FIXTURES", ""), "soft", "owner", "frozen_L12", "lk.sh")))

        # 2. End-to-end run_evaluation on a synthetic 5-frame sequence with flicker_k0=0 + made_figure row
        src_base, _ = make_synthetic_moving_scene(32, 48, n_frames=5)
        H4, W4 = 64, 96

        class _TruthSyntheticRace(SyntheticSource):
            def __init__(self, base: SyntheticSource):
                self.lo, self.hi = base.lo, base.hi
                self.source_id = "syn_eval_race"
                self.hdr = False
                self.crop = None
                self._frames = base._frames
                self._raw = base._raw
                self._trust = base._trust
                self._cam = base._cam

            def truth(self, k: int, j: int):
                # Synthetic ground truth interpolating luma/chroma cleanly for judging only
                Y0, U0, _ = self.frame(k)
                Y1, U1, _ = self.frame(k + 1)
                a = float(j) / 5.0
                return (1.0 - a) * Y0 + a * Y1, (1.0 - a) * U0 + a * U1

        class _TruthSyntheticFig(SyntheticSource):
            def __init__(self, base: SyntheticSource):
                self.lo, self.hi = base.lo, base.hi
                self.source_id = "syn_eval_fig"
                self.hdr = False
                self.crop = None
                self._frames = base._frames
                self._raw = base._raw
                self._trust = base._trust
                self._cam = base._cam

            def truth(self, k: int, s: float):
                Y0, U0, _ = self.frame(k)
                lbl = torch.zeros_like(Y0)
                lbl[16:48, 24:64] = 1.0
                return Y0, U0, lbl

        src_race = _TruthSyntheticRace(src_base)
        src_fig = _TruthSyntheticFig(src_base)

        syn_manifest = {
            "shown_order_seq": [[0, 0], [0, 2], [0, 4], [1, 1], [1, 3]],
        }
        race_spec = {"id": "SynRace_0", "spacing": 5, "crop": [0, 0, W4, H4], "flicker_k0": 0, "film_hz": 24000.0 / 1001.0}
        fig_spec = {"id": "syn_fig", "kind": "plain", "s": 0.4}
        cases = [
            {"group": "races", "case_id": "SynRace_0_k0_j2", "spec": race_spec, "pair_k": 0, "j": 2, "s": 0.4, "film_hz": 24000.0 / 1001.0},
            {"group": "races", "case_id": "SynRace_0_k0_j4", "spec": race_spec, "pair_k": 0, "j": 4, "s": 0.8, "film_hz": 24000.0 / 1001.0},
            {"group": "races", "case_id": "SynRace_0_k1_j1", "spec": race_spec, "pair_k": 1, "j": 1, "s": 0.2, "film_hz": 24000.0 / 1001.0},
            {"group": "races", "case_id": "SynRace_0_k1_j3", "spec": race_spec, "pair_k": 1, "j": 3, "s": 0.6, "film_hz": 24000.0 / 1001.0},
            {"group": "made_figures", "case_id": "fig_syn_s0.4", "spec": fig_spec, "pair_k": 1, "j": None, "s": 0.4, "film_hz": 24000.0 / 1001.0},
        ]

        def _src_builder(case, _m, _dev, _pool):
            return src_race if case["group"] == "races" else src_fig

        reg = load_registry()
        _, sw_l12 = reg.resolve_preset("L12")
        _, sw_nopull = reg.resolve_preset("L12", overrides={"outline_pull": False})
        with tempfile.TemporaryDirectory() as tmpdir:
            res = dj_run.run_evaluation(
                configs=[("L12", "dj_base", sw_l12), ("L12_no_pull", "dj_base", sw_nopull)],
                mode="quick",
                device=torch.device("cpu"),
                out_dir=tmpdir,
                run_tag="syn_eval_test",
                use_cache=True,
                make_sheets=True,
                manifest_override=syn_manifest,
                cases_override=cases,
                source_builder=_src_builder,
                cache_dir=os.path.join(tmpdir, "cache"),
            )
            # Flicker MUST be computed and present for BOTH configs
            fl = res["flicker_summary"]
            self.assertIn("L12", fl)
            self.assertIn("L12_no_pull", fl)
            self.assertIn("SynRace_0", fl["L12"])
            self.assertIn("fixed", fl["L12"]["SynRace_0"])
            self.assertIn("scene", fl["L12"]["SynRace_0"])
            with open(res["report_paths"]["md"], "r", encoding="utf-8") as fh:
                md_txt = fh.read()
            self.assertIn("## Flicker in Shown Order", md_txt)
            self.assertIn("Mean Clearly wrong px", md_txt)

            # Per-config sheets emitted for BOTH configs (not only configs[-1]!)
            self.assertIn("L12:races", res["sheet_paths"])
            self.assertIn("L12_no_pull:races", res["sheet_paths"])
            for sp in res["sheet_paths"].values():
                self.assertTrue(os.path.isfile(sp))

            # made_figures must NOT mislabel clearly_wrong_px as Mean Damaged %
            fig_gs = res["group_summary"]["L12"]["made_figures"]
            self.assertIsNone(fig_gs["mean_damaged_pct"])
            self.assertIsNotNone(fig_gs["mean_clearly_wrong_px"])


class TestFrameFetchUnitCPU(unittest.TestCase):
    """Pure-CPU verification of Added 11:40 shared single-frame fetch unit (`stations/frame_fetch.py`)."""

    def setUp(self):
        self.dev = torch.device("cpu")
        self.reg = load_registry()

    @staticmethod
    def _make_dummy_cut(
        frame_idx: int,
        H: int,
        W: int,
        *,
        zone: torch.Tensor | None = None,
        un: torch.Tensor | None = None,
        fg: torch.Tensor | None = None,
        unk: torch.Tensor | None = None,
        unconfirmed_fg: torch.Tensor | None = None,
    ) -> FrameCutState:
        z_b = torch.zeros((H, W), dtype=torch.bool)
        z_f = torch.zeros((2, H, W), dtype=torch.float32)
        fg_m = fg if fg is not None else z_b.clone()
        return FrameCutState(
            frame_idx=int(frame_idx),
            owner_map=None,
            fg=fg_m,
            fg4_pre_pull=ops.u2(fg_m),
            zone=zone if zone is not None else z_b.clone(),
            un=un if un is not None else z_b.clone(),
            bar=z_b.clone(),
            barp=0.0,
            wa=z_f.clone(),
            wb=z_f.clone(),
            sc=1.0,
            unk=unk if unk is not None else z_b.clone(),
            mats=(),
            low="",
            unconfirmed_fg=unconfirmed_fg,
        )

    def test_arbitrary_frame_indices_chaining_and_out_of_range_fail_closed(self):
        """fetch_frame_place accepts ANY integer frame_idx (k-2..k+4), chains motion, and fails closed cleanly."""
        H, W = 24, 32
        H4, W4 = 2 * H, 2 * W
        grid = ops.get_grid(H, W, self.dev)
        n_frames = 7  # indices 0..6, anchor k=2 -> covers k-2, k-1, k, k+1, k+2, k+3, k+4
        k = 2
        s = 0.4
        vx_h, vy_h = 1.5, 0.5  # +3.0, +1.0 full-res px/frame

        yy4, xx4 = torch.meshgrid(
            torch.arange(H4, dtype=torch.float32),
            torch.arange(W4, dtype=torch.float32),
            indexing="ij",
        )
        frames_yu = []
        cuts: Dict[int, FrameCutState] = {}
        fwd_motion: Dict[int, torch.Tensor] = {}
        bwd_motion: Dict[int, torch.Tensor] = {}
        for f_i in range(n_frames):
            Y_i = (200.0 + 4.0 * (xx4 - 2.0 * vx_h * f_i) + 2.0 * (yy4 - 2.0 * vy_h * f_i)).clamp(64.0, 940.0)
            U_i = torch.full((2, H, W), 512.0, dtype=torch.float32)
            frames_yu.append((Y_i, U_i))
            cuts[f_i] = self._make_dummy_cut(f_i, H, W)
            m_f = torch.zeros((2, H, W), dtype=torch.float32)
            m_f[0] = vx_h
            m_f[1] = vy_h
            fwd_motion[f_i] = m_f
            bwd_motion[f_i] = -m_f

        src = SyntheticSource(frames_yu=frames_yu, source_id="syn_fetch_7f")

        # Count frame() calls to prove fetch_picture=False NEVER fetches extra frames
        frame_calls = []
        orig_frame = src.frame

        def _counting_frame(idx: int):
            frame_calls.append(idx)
            return orig_frame(idx)

        src.frame = _counting_frame  # type: ignore[method-assign]

        # 1. Arbitrary frame indices across k-2, k-1, k, k+1, k+2, k+3, k+4
        for target_f in (k - 2, k - 1, k, k + 1, k + 2, k + 3, k + 4):
            res_np = fetch_frame_place(
                target_f,
                anchor_frame_idx=k,
                moment=s,
                thing=FRAME_FETCH_THING_BG,
                eff_source=src,
                cuts=cuts,
                fwd_motion=fwd_motion,
                bwd_motion=bwd_motion,
                grid=grid,
                device=self.dev,
                part_pixel=True,
                fetch_picture=False,
            )
            self.assertIsInstance(res_np, FrameFetchResult)
            self.assertEqual(res_np.frame_idx, target_f)
            self.assertIsNone(res_np.luma)
            self.assertIsNone(res_np.chroma)
            # Zero-extra-memory invariant: whole_x4/whole_y4 are lazy properties, NOT stored tensors!
            self.assertNotIn("whole_x4", res_np.__dict__)
            self.assertNotIn("whole_y4", res_np.__dict__)
            self.assertEqual(res_np.width4, W4)
            self.assertTrue(
                torch.equal(res_np.whole_x4, res_np.position_x4.floor().long().clamp(0, W4 - 1))
            )
            self.assertTrue(
                torch.equal(res_np.whole_y4, res_np.position_y4.floor().long().clamp(0, H4 - 1))
            )

            # Analytical continuous 4K coordinates: (X4 + 0.5) + (target_f - k - s) * (2*vx_h, 2*vy_h)
            exp_x4 = (grid.X4.float() + 0.5) + (float(target_f - k) - s) * (2.0 * vx_h)
            exp_y4 = (grid.Y4.float() + 0.5) + (float(target_f - k) - s) * (2.0 * vy_h)
            self.assertTrue(
                torch.allclose(res_np.position_x4, exp_x4, atol=1e-4),
                f"frame_idx={target_f} position_x4 mismatch",
            )
            self.assertTrue(
                torch.allclose(res_np.position_y4, exp_y4, atol=1e-4),
                f"frame_idx={target_f} position_y4 mismatch",
            )
            exp_ins = (
                (exp_x4.floor().long() >= 0)
                & (exp_x4.floor().long() < W4)
                & (exp_y4.floor().long() >= 0)
                & (exp_y4.floor().long() < H4)
            )
            self.assertTrue(torch.equal(res_np.visibility == int(FrameFetchVisibility.VISIBLE), exp_ins))
            self.assertTrue(torch.equal(res_np.visibility == int(FrameFetchVisibility.OUTSIDE), ~exp_ins))
            self.assertTrue(torch.equal(res_np.trust, exp_ins.float()))

        self.assertEqual(frame_calls, [], "fetch_picture=False must NOT invoke eff_source.frame()!")

        # 2. Out-of-range frame_idx (k+5=7 > hi=6, k-3=-1 < lo=0) fails closed cleanly to OUTSIDE, trust=0.0
        for oob_f in (k + 5, k - 3, 999, -42):
            res_oob = fetch_frame_place(
                oob_f,
                anchor_frame_idx=k,
                moment=s,
                thing=FRAME_FETCH_THING_BG,
                eff_source=src,
                cuts=cuts,
                fwd_motion=fwd_motion,
                bwd_motion=bwd_motion,
                grid=grid,
                device=self.dev,
                part_pixel=True,
                fetch_picture=True,
            )
            self.assertEqual(res_oob.frame_idx, oob_f)
            self.assertTrue((res_oob.visibility == int(FrameFetchVisibility.OUTSIDE)).all())
            self.assertTrue((res_oob.trust == 0.0).all())
            self.assertIsNotNone(res_oob.luma)
            self.assertIsNotNone(res_oob.chroma)
            self.assertTrue((res_oob.luma == 0.0).all())
            self.assertTrue((res_oob.chroma == 0.0).all())

        # 3. Missing intermediate motion or missing cut fails closed to OUTSIDE, trust=0.0
        fwd_broken = {idx: m for idx, m in fwd_motion.items() if idx != 3}
        res_nomot = fetch_frame_place(
            k + 3,
            anchor_frame_idx=k,
            moment=s,
            eff_source=src,
            cuts=cuts,
            fwd_motion=fwd_broken,
            bwd_motion=bwd_motion,
            grid=grid,
            fetch_picture=True,
        )
        self.assertTrue((res_nomot.visibility == int(FrameFetchVisibility.OUTSIDE)).all())
        self.assertTrue((res_nomot.trust == 0.0).all())

        cuts_missing = {idx: c for idx, c in cuts.items() if idx != 4}
        res_nocut = fetch_frame_place(
            k + 2,
            anchor_frame_idx=k,
            moment=s,
            eff_source=src,
            cuts=cuts_missing,
            fwd_motion=fwd_motion,
            bwd_motion=bwd_motion,
            grid=grid,
            fetch_picture=True,
        )
        self.assertTrue((res_nocut.visibility == int(FrameFetchVisibility.OUTSIDE)).all())
        self.assertTrue((res_nocut.trust == 0.0).all())

        # 4. Non-finite motion NaN fails closed per-pixel to OUTSIDE, trust=0.0 without NaN in luma/chroma
        fwd_nan = dict(fwd_motion)
        m_nan = fwd_motion[k].clone()
        m_nan[:, 4:8, 6:10] = float("nan")
        fwd_nan[k] = m_nan
        res_nan = fetch_frame_place(
            k,
            anchor_frame_idx=k,
            moment=s,
            eff_source=src,
            cuts=cuts,
            fwd_motion=fwd_nan,
            grid=grid,
            fetch_picture=True,
        )
        nan_mask = ~torch.isfinite(res_nan.position_x4)
        self.assertTrue(bool(nan_mask.any()))
        self.assertTrue((res_nan.visibility[nan_mask] == int(FrameFetchVisibility.OUTSIDE)).all())
        self.assertTrue((res_nan.trust[nan_mask] == 0.0).all())
        self.assertTrue(torch.isfinite(res_nan.luma).all())
        self.assertTrue(torch.isfinite(res_nan.chroma).all())

    def test_bg_and_fg_visibility_states_and_trust_values(self):
        """Verify VISIBLE(1.0), VISIBLE-uncertain(0.5), HIDDEN(0.0), OUTSIDE(0.0) for thing==0 and thing>0."""
        H, W = 20, 28
        H4, W4 = 2 * H, 2 * W
        grid = ops.get_grid(H, W, self.dev)

        zone = torch.zeros((H, W), dtype=torch.bool)
        un = torch.zeros((H, W), dtype=torch.bool)
        fg = torch.zeros((H, W), dtype=torch.bool)
        unk = torch.zeros((H, W), dtype=torch.bool)
        unconf = torch.zeros((H, W), dtype=torch.bool)
        labels = torch.zeros((H, W), dtype=torch.long)

        # Layout in half-res coords:
        #   rows [2..8), cols [2..8):   clean bg (zone=F, un=F, fg=F)
        #   rows [2..8), cols [10..16): uncertain bg (zone=F, un=T, fg=F)
        #   rows [10..16), cols [2..8): thing 1 clean (zone=T, fg=T, lbl=1, unk=F)
        #   rows [10..16), cols [10..14): thing 1 uncertain via unk (zone=T, fg=T, lbl=1, unk=T)
        #   rows [10..16), cols [14..18): thing 1 uncertain via unconfirmed_fg (zone=T, fg=T, lbl=1, unconf=T)
        #   rows [10..16), cols [20..24): thing 2 clean (zone=T, fg=T, lbl=2)
        un[2:8, 10:16] = True
        zone[10:16, 2:24] = True
        fg[10:16, 2:18] = True
        fg[10:16, 20:24] = True
        labels[10:16, 2:18] = 1
        labels[10:16, 20:24] = 2
        unk[10:16, 10:14] = True
        unconf[10:16, 14:18] = True

        cut_k = self._make_dummy_cut(1, H, W, zone=zone, un=un, fg=fg, unk=unk, unconfirmed_fg=unconf)
        cut_k1 = self._make_dummy_cut(2, H, W, zone=zone, un=un, fg=fg, unk=unk, unconfirmed_fg=unconf)
        Y_f = torch.full((H4, W4), 400.0, dtype=torch.float32)
        UV_f = torch.full((2, H, W), 512.0, dtype=torch.float32)
        zero_m = torch.zeros((2, H, W), dtype=torch.float32)

        # Explicit 1D place coordinates hitting all 4 regions + 1 out-of-bounds coord (-5.0, 4.0)
        # (Remember 4K coord = 2 * half_coord)
        q_x4 = torch.tensor([8.0, 24.0, 8.0, 22.0, 30.0, 42.0, -5.0], dtype=torch.float32)
        q_y4 = torch.tensor([8.0, 8.0, 24.0, 24.0, 24.0, 24.0, 8.0], dtype=torch.float32)

        # A. Background query (thing=0)
        res_bg = fetch_frame_place(
            1,
            anchor_frame_idx=1,
            moment=0.0,
            thing=FRAME_FETCH_THING_BG,
            place=(q_x4, q_y4),
            cuts={1: cut_k},
            fwd_motion={1: zero_m},
            grid=grid,
            part_pixel=True,
            fetch_picture=True,
            target_frame_yu=(Y_f, UV_f),
        )
        self.assertEqual(res_bg.visibility.shape, (7,))
        self.assertEqual(res_bg.luma.shape, (7,))
        self.assertEqual(res_bg.chroma.shape, (2, 7))
        exp_bg_vis = [
            int(FrameFetchVisibility.VISIBLE),  # clean bg
            int(FrameFetchVisibility.VISIBLE),  # uncertain bg (un=True)
            int(FrameFetchVisibility.HIDDEN),   # thing 1 (zone=True)
            int(FrameFetchVisibility.HIDDEN),   # thing 1 unk (zone=True)
            int(FrameFetchVisibility.HIDDEN),   # thing 1 unconf (zone=True)
            int(FrameFetchVisibility.HIDDEN),   # thing 2 (zone=True)
            int(FrameFetchVisibility.OUTSIDE),  # x=-5 outside
        ]
        exp_bg_tr = [1.0, 0.5, 0.0, 0.0, 0.0, 0.0, 0.0]
        self.assertEqual(res_bg.visibility.tolist(), exp_bg_vis)
        self.assertEqual(res_bg.trust.tolist(), exp_bg_tr)
        self.assertEqual(float(res_bg.luma[-1]), 0.0)
        self.assertEqual(float(res_bg.luma[0]), 400.0)

        # B. Foreground query for thing=1 with thing_labels
        res_fg1 = fetch_frame_place(
            1,
            anchor_frame_idx=1,
            moment=0.0,
            thing=1,
            place=(q_x4, q_y4),
            cuts={1: cut_k},
            fwd_motion={1: zero_m},
            thing_labels={1: labels},
            grid=grid,
            part_pixel=True,
            fetch_picture=True,
            target_frame_yu=(Y_f, UV_f),
        )
        exp_fg1_vis = [
            int(FrameFetchVisibility.HIDDEN),   # clean bg -> hidden for thing 1
            int(FrameFetchVisibility.HIDDEN),   # uncertain bg -> hidden for thing 1
            int(FrameFetchVisibility.VISIBLE),  # thing 1 clean
            int(FrameFetchVisibility.UNKNOWN),  # thing 1 unk -> UNKNOWN, trust 0.0
            int(FrameFetchVisibility.VISIBLE),  # thing 1 unconfirmed_fg -> trust 0.5
            int(FrameFetchVisibility.HIDDEN),   # thing 2 -> hidden when asking for thing 1!
            int(FrameFetchVisibility.OUTSIDE),  # x=-5 outside
        ]
        exp_fg1_tr = [0.0, 0.0, 1.0, 0.0, 0.5, 0.0, 0.0]
        self.assertEqual(res_fg1.visibility.tolist(), exp_fg1_vis)
        self.assertEqual(res_fg1.trust.tolist(), exp_fg1_tr)

        # C. Foreground query for thing=2 at frame k+1 via direct backward lookback bwd_motion[k+1]
        mb_k1 = torch.zeros((2, H, W), dtype=torch.float32)
        mb_k1[0] = -2.0  # -4 4K px from k+1 back to k => at moment s=0.25, 1-s=0.75 shifts +3 4K px
        res_fg2 = fetch_frame_place(
            2,
            anchor_frame_idx=1,
            moment=0.25,
            thing=2,
            place=(torch.tensor([39.0]), torch.tensor([24.0])),  # 39 + 3 = 42 -> lands inside thing 2 [40..48)!
            cuts={2: cut_k1},
            bwd_motion={2: mb_k1},
            thing_labels={2: labels},
            grid=grid,
            part_pixel=True,
            fetch_picture=True,
            target_frame_yu=(Y_f, UV_f),
        )
        self.assertAlmostEqual(float(res_fg2.position_x4[0]), 42.5, places=4)
        self.assertEqual(int(res_fg2.visibility[0]), int(FrameFetchVisibility.VISIBLE))
        self.assertEqual(float(res_fg2.trust[0]), 1.0)

        # D. Fail-closed check (Rule 4 — zero silent fallback):
        #    When thing_labels IS provided but lacks an entry for frame_idx, thing > 0 MUST fail closed
        #    to UNKNOWN with trust=0.0 (never silently borrowing an unrelated foreground object via cut.fg)!
        res_missing_lbl = fetch_frame_place(
            2,
            anchor_frame_idx=1,
            moment=0.25,
            thing=1,
            place=(torch.tensor([8.0, 42.0]), torch.tensor([24.0, 24.0])),
            cuts={2: cut_k1},
            bwd_motion={2: zero_m},
            thing_labels={1: labels},  # frame 2 intentionally missing!
            grid=grid,
            part_pixel=True,
            fetch_picture=True,
            target_frame_yu=(Y_f, UV_f),
        )
        self.assertTrue((res_missing_lbl.visibility == int(FrameFetchVisibility.UNKNOWN)).all())
        self.assertTrue((res_missing_lbl.trust == 0.0).all())
        self.assertTrue((res_missing_lbl.luma == 0.0).all())
        self.assertTrue((res_missing_lbl.chroma == 0.0).all())

        # Background (thing == 0) is unaffected by an empty thing_labels dict
        res_bg_empty_lbl = fetch_frame_place(
            1,
            anchor_frame_idx=1,
            moment=0.0,
            thing=FRAME_FETCH_THING_BG,
            place=(torch.tensor([8.0]), torch.tensor([8.0])),
            cuts={1: cut_k},
            fwd_motion={1: zero_m},
            thing_labels={},
            grid=grid,
            part_pixel=True,
            fetch_picture=True,
            target_frame_yu=(Y_f, UV_f),
        )
        self.assertEqual(int(res_bg_empty_lbl.visibility[0]), int(FrameFetchVisibility.VISIBLE))
        self.assertEqual(float(res_bg_empty_lbl.trust[0]), 1.0)

        # E. Without per-thing labels (`thing_labels=None`), ANY foreground query (`thing > 0`) MUST return
        #    `FrameFetchVisibility.UNKNOWN (3)` with `trust = 0.0` on foreground pixels (NEVER `VISIBLE`!),
        #    `HIDDEN (1)` on background pixels, and `OUTSIDE (2)` out of bounds; `VISIBLE` requires `thing_labels`!
        self.assertEqual(int(FrameFetchVisibility.UNKNOWN), 3)
        res_fg_nolbl = fetch_frame_place(
            1,
            anchor_frame_idx=1,
            moment=0.0,
            thing=1,
            place=(q_x4, q_y4),
            cuts={1: cut_k},
            fwd_motion={1: zero_m},
            thing_labels=None,
            grid=grid,
            part_pixel=True,
            fetch_picture=True,
            target_frame_yu=(Y_f, UV_f),
        )
        exp_nolbl_vis = [
            int(FrameFetchVisibility.HIDDEN),   # clean bg -> not a thing
            int(FrameFetchVisibility.HIDDEN),   # uncertain bg -> not a thing
            int(FrameFetchVisibility.UNKNOWN),  # thing 1 clean -> UNKNOWN without labels!
            int(FrameFetchVisibility.UNKNOWN),  # thing 1 unk -> UNKNOWN without labels!
            int(FrameFetchVisibility.UNKNOWN),  # thing 1 unconf -> UNKNOWN without labels!
            int(FrameFetchVisibility.UNKNOWN),  # thing 2 -> UNKNOWN without labels!
            int(FrameFetchVisibility.OUTSIDE),  # x=-5 outside
        ]
        self.assertEqual(res_fg_nolbl.visibility.tolist(), exp_nolbl_vis)
        self.assertEqual(res_fg_nolbl.trust.tolist(), [0.0] * 7)
        self.assertFalse(bool((res_fg_nolbl.visibility == int(FrameFetchVisibility.VISIBLE)).any()))

    def test_part_pixel_linear_ramp_accuracy_and_whole_pixel_negative_control(self):
        """part_pixel=True reproduces linear luma+chroma ramps at sub-pixel shifts; part_pixel=False fails as neg control."""
        H, W = 24, 32
        H4, W4 = 2 * H, 2 * W
        grid = ops.get_grid(H, W, self.dev)

        yy4, xx4 = torch.meshgrid(
            torch.arange(H4, dtype=torch.float32),
            torch.arange(W4, dtype=torch.float32),
            indexing="ij",
        )
        yyh, xxh = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )
        # Pure linear ramps: bicubic reproduces linear functions exactly on interior pixels
        Y_ramp = 120.0 + 9.0 * xx4 + 4.0 * yy4
        U_ramp = 400.0 + 6.0 * xxh + 2.0 * yyh
        V_ramp = 560.0 - 4.0 * xxh + 3.0 * yyh
        UV_ramp = torch.stack([U_ramp, V_ramp], dim=0)

        cut0 = self._make_dummy_cut(0, H, W)
        # Velocity (+0.5, +0.25) half-px = (+1.0, +0.5) full-res px/frame; moment s=0.35 -> shift (-0.35, -0.175) 4K px
        v_half = torch.zeros((2, H, W), dtype=torch.float32)
        v_half[0] = 0.5
        v_half[1] = 0.25
        s = 0.35
        dx4 = -2.0 * s * 0.5   # -0.35 full-res px
        dy4 = -2.0 * s * 0.25  # -0.175 full-res px

        res_part = fetch_frame_place(
            0,
            anchor_frame_idx=0,
            moment=s,
            thing=FRAME_FETCH_THING_BG,
            place=None,
            cuts={0: cut0},
            fwd_motion={0: v_half},
            grid=grid,
            part_pixel=True,
            fetch_picture=True,
            target_frame_yu=(Y_ramp, UV_ramp),
        )
        res_whole = fetch_frame_place(
            0,
            anchor_frame_idx=0,
            moment=s,
            thing=FRAME_FETCH_THING_BG,
            place=None,
            cuts={0: cut0},
            fwd_motion={0: v_half},
            grid=grid,
            part_pixel=False,
            fetch_picture=True,
            target_frame_yu=(Y_ramp, UV_ramp),
        )

        # Interior slice away from 2-px bicubic border
        sl4 = (slice(6, H4 - 6), slice(6, W4 - 6))
        slh = (slice(3, H - 3), slice(3, W - 3))
        Y_true = 120.0 + 9.0 * (xx4 + dx4) + 4.0 * (yy4 + dy4)
        U_true = 400.0 + 6.0 * (xxh + dx4 * 0.5) + 2.0 * (yyh + dy4 * 0.5)
        V_true = 560.0 - 4.0 * (xxh + dx4 * 0.5) + 3.0 * (yyh + dy4 * 0.5)

        err_part_y = float((res_part.luma[sl4] - Y_true[sl4]).abs().max())
        err_part_u = float((res_part.chroma[0][slh] - U_true[slh]).abs().max())
        err_part_v = float((res_part.chroma[1][slh] - V_true[slh]).abs().max())
        self.assertLess(err_part_y, 1e-3, f"part_pixel=True luma ramp error too high: {err_part_y}")
        self.assertLess(err_part_u, 1e-3, f"part_pixel=True chroma U ramp error too high: {err_part_u}")
        self.assertLess(err_part_v, 1e-3, f"part_pixel=True chroma V ramp error too high: {err_part_v}")

        # Negative control: part_pixel=False snaps to whole pixel (rounding error = |9*0.35 + 4*0.175| = 3.85!)
        err_whole_y = float((res_whole.luma[sl4] - Y_true[sl4]).abs().max())
        self.assertGreater(
            err_whole_y,
            2.5,
            f"Negative control part_pixel=False should show whole-pixel quantization error > 2.5, got {err_whole_y}",
        )

        # Verify part_pixel=False at place=None matches ops.fetch bit-for-bit on inside pixels!
        O_ref, C_ref = ops.fetch(
            [(Y_ramp, UV_ramp)],
            torch.zeros((H4, W4), dtype=torch.long),
            res_whole.flat_idx,
            grid,
        )
        self.assertTrue(torch.equal(res_whole.luma[sl4], O_ref[sl4]), "part_pixel=False luma drifted from ops.fetch!")
        self.assertTrue(torch.equal(res_whole.chroma[:, 3 : H - 3, 3 : W - 3], C_ref[:, 3 : H - 3, 3 : W - 3]))

        # Explicit 0.0 ULP exact-pixel-center identity check for part_pixel=True (moment=0.0 -> zero shift!)
        res_center = fetch_frame_place(
            0,
            anchor_frame_idx=0,
            moment=0.0,
            thing=FRAME_FETCH_THING_BG,
            place=None,
            cuts={0: cut0},
            fwd_motion={0: v_half},
            grid=grid,
            part_pixel=True,
            fetch_picture=True,
            target_frame_yu=(Y_ramp, UV_ramp),
        )
        self.assertTrue(torch.equal(res_center.luma, Y_ramp), "part_pixel=True drifted from 0.0 ULP at exact pixel centers!")
        self.assertTrue(torch.equal(res_center.chroma, UV_ramp), "part_pixel=True chroma drifted from 0.0 ULP at exact pixel centers!")

        # Also verify explicit 1D place sub-pixel accuracy on luma + chroma
        qx = torch.tensor([10.0, 20.0, 30.0], dtype=torch.float32)
        qy = torch.tensor([12.0, 18.0, 24.0], dtype=torch.float32)
        res_1d = fetch_frame_place(
            0,
            anchor_frame_idx=0,
            moment=s,
            thing=FRAME_FETCH_THING_BG,
            place=(qx, qy),
            cuts={0: cut0},
            fwd_motion={0: v_half},
            grid=grid,
            part_pixel=True,
            fetch_picture=True,
            target_frame_yu=(Y_ramp, UV_ramp),
        )
        y_1d_true = 120.0 + 9.0 * (qx + dx4) + 4.0 * (qy + dy4)
        u_1d_true = 400.0 + 6.0 * ((qx + dx4) * 0.5) + 2.0 * ((qy + dy4) * 0.5)
        self.assertLess(float((res_1d.luma - y_1d_true).abs().max()), 1e-3)
        self.assertLess(float((res_1d.chroma[0] - u_1d_true).abs().max()), 1e-3)

    def test_station5_background_zero_ulp_unchanged_after_frame_fetch_refactor(self):
        """Station 5 routed through fetch_frame_place MUST match pre-refactor inline math to 0.0 ULP."""
        src, _ = make_synthetic_moving_scene(32, 48)
        _, sw_base = self.reg.resolve_preset("L12")

        def _ref_assemble(eff_source, A_c, B_c, K_c, N_c, A_ba, A_bb, B_ba, s_t, skipA, use_agree, use_covered, grid):
            H, W = grid.H, grid.W
            x, y = ops.back(A_ba, s_t, grid)
            fr = torch.full((2 * H, 2 * W), -1, device=self.dev)
            id_ = torch.zeros_like(fr)
            vb = ops.bil(A_ba, x, y)
            xb, yb = x + vb[0], y + vb[1]
            L = [(0, A_c, x, y), (1, B_c, xb, yb)]
            if K_c is not None:
                v = ops.bil(A_bb, x, y)
                L.append((2, K_c, x + v[0], y + v[1]))
            if N_c is not None:
                v = ops.bil(B_ba, xb, yb)
                L.append((3, N_c, xb + v[0], yb + v[1]))
            VAL, LAST = [], []
            for n, C, px_, py_ in L:
                if skipA and n == 0:
                    continue
                I_c = eff_source.frame(C.frame_idx)[2].to(self.dev)
                ix, iy = (2 * px_).floor().long(), (2 * py_).floor().long()
                ins = (ix >= 0) & (ix < 2 * W) & (iy >= 0) & (iy < 2 * H)
                ok = ins & (ops.rd4(ops.u2(C.zone.long()), ix, iy) == 0)
                un_ = ops.rd4(ops.u2(C.un.long()), ix, iy) > 0
                flat_q = iy.clamp(0, 2 * H - 1) * 2 * W + ix.clamp(0, 2 * W - 1)
                if use_covered:
                    LAST.append((n, ok & un_, flat_q, None))
                VAL.append((n, ok & ~un_, flat_q, ops.bil(ops.soft3(I_c), px_, py_)[:, ::2, ::2]))
            odd_pct = 0.0
            if use_agree and len(VAL) > 2:
                sc = max(A_c.sc, B_c.sc)
                near_ = lambda a, b: Fn.avg_pool2d(((a - b).abs() * grid.WT).sum(0)[None, None], 5, 1, 2)[0, 0] < 1.5 * sc
                lo = lambda z: z[::2, ::2]
                bad = [torch.zeros(H, W, dtype=torch.bool, device=self.dev) for _ in VAL]
                for a_ in range(len(VAL)):
                    q_idx = [z for z in range(len(VAL)) if z != a_]
                    for u_ in range(len(q_idx)):
                        for w_ in range(u_ + 1, len(q_idx)):
                            c1, c2 = q_idx[u_], q_idx[w_]
                            g_m = lo(VAL[a_][1] & VAL[c1][1] & VAL[c2][1])
                            bad[a_] |= (
                                g_m
                                & near_(VAL[c1][3], VAL[c2][3])
                                & ~near_(VAL[a_][3], VAL[c1][3])
                                & ~near_(VAL[a_][3], VAL[c2][3])
                            )
                odd_pct = float(torch.stack(bad).any(0).float().mean()) * 100.0
                VAL = [(n, ok & ~ops.u2(bd), q, v) for (n, ok, q, v), bd in zip(VAL, bad)]
            for n, ok, q, _ in VAL + LAST:
                ok = ok & (fr < 0)
                fr = torch.where(ok, n, fr)
                id_ = torch.where(ok, q, id_)
            seen = fr >= 0
            iy, ix = torch.nonzero(~seen, as_tuple=True)
            if len(iy) > 0:
                w = ops.bil(A_ba, (ix[None] + 0.5) / 2, (iy[None] + 0.5) / 2)[:, 0]
                u = w / w.norm(dim=0).clamp(min=1)
                bc = torch.full(iy.shape, 1e9, device=self.dev)
                f2 = torch.full_like(iy, -1)
                i2 = torch.zeros_like(iy)
                for r in (8, 16, 32, 64, 128, 256):
                    for j, i_ in ops.N8:
                        y0, x0 = iy + j * r, ix + i_ * r
                        ins = (y0 >= 0) & (y0 < 2 * H) & (x0 >= 0) & (x0 < 2 * W)
                        f_v = torch.where(ins, ops.rd4(fr, x0, y0), -1)
                        c_v = r * (2 - (u[0] * i_ + u[1] * j).abs() / ((i_ * i_ + j * j) ** 0.5))
                        g_m = (f_v >= 0) & (c_v < bc)
                        bc = torch.where(g_m, c_v, bc)
                        f2 = torch.where(g_m, f_v, f2)
                        i2 = torch.where(g_m, ops.rd4(id_, x0, y0), i2)
                fr = fr.clone()
                id_ = id_.clone()
                fr[iy, ix] = f2
                id_[iy, ix] = i2
            return fr, id_, seen, odd_pct

        for s_req in (0.4, 0.8):
            st1, eff = run_station1_time(src, 1, s_req, sw_base)
            st2 = run_station2_motion_in(eff, st1, sw_base, self.dev)
            st3 = run_station3_things_order(eff, st1, st2, sw_base, self.dev)
            k = st1.pair_k
            fr_ = lambda idx: tuple(t.to(self.dev) for t in eff.frame(idx)) if eff.lo <= idx <= eff.hi else None
            F4 = [fr_(k), fr_(k + 1), fr_(k - 1), fr_(k + 2)]
            H, W = F4[0][2].shape[-2:]
            grid = ops.get_grid(H, W, self.dev)
            A_c = st3.cuts_final[k]
            B_c = st3.cuts_final[k + 1]
            K_c = st3.cuts_round0.get(k - 1)
            N_c = st3.cuts_round0.get(k + 2)

            for use_agree in (True, False):
                for use_covered in (True, False):
                    sw = {**sw_base, "bg_frame_agreement": use_agree, "bg_covered_stays_bg": use_covered}
                    st5 = run_station5_background(eff, st1, st2, st3, sw, self.dev)

                    fb_ref, ib_ref, seen_ref, odd_ref = _ref_assemble(
                        eff, A_c, B_c, K_c, N_c, st5.ba_k, st5.bb_k, st5.ba_k1, st1.s_eff, False, use_agree, use_covered, grid
                    )
                    O_ref, C_ref = ops.fetch(F4, fb_ref, ib_ref, grid)
                    f0_ref, i0_ref, s0_ref, _ = _ref_assemble(
                        eff, A_c, B_c, K_c, N_c, st5.ba_k, st5.bb_k, st5.ba_k1, 0.0, True, use_agree, use_covered, grid
                    )
                    WoY_ref, WoC_ref = ops.fetch(F4, f0_ref, i0_ref, grid)

                    tag = f"s={s_req}, agree={use_agree}, covered={use_covered}"
                    self.assertTrue(torch.equal(st5.fb, fb_ref), f"Station 5 fb drifted ({tag})")
                    self.assertTrue(torch.equal(st5.ib, ib_ref), f"Station 5 ib drifted ({tag})")
                    self.assertTrue(torch.equal(st5.seen, seen_ref), f"Station 5 seen drifted ({tag})")
                    self.assertEqual(st5.odd_frame_pct, odd_ref, f"Station 5 odd_frame_pct drifted ({tag})")
                    self.assertTrue(torch.equal(st5.O_bg, O_ref), f"Station 5 O_bg drifted ({tag})")
                    self.assertTrue(torch.equal(st5.C_bg, C_ref), f"Station 5 C_bg drifted ({tag})")
                    self.assertTrue(torch.equal(st5.Wo_Y0, WoY_ref), f"Station 5 Wo_Y0 drifted ({tag})")
                    self.assertTrue(torch.equal(st5.Wo_C0, WoC_ref), f"Station 5 Wo_C0 drifted ({tag})")
                    self.assertTrue(torch.equal(st5.Wo_seen, s0_ref), f"Station 5 Wo_seen drifted ({tag})")


class TestAuditPreRunFixesCPU(unittest.TestCase):
    """Comprehensive pure-CPU regression & negative-control proofs for Claude's pre-run audit
    (MUST-FIX #1, #2, #3 + all 6 dj-base SHOULD-FIXes)."""

    def setUp(self):
        self.dev = torch.device("cpu")
        self.reg = load_registry()

    def test_must_fix_1_no_truth_worst_crop_corner_fault_and_sheet_label(self):
        """Without truth, find_worst_crop must locate corner faults using A/B motion + F + unsure (NOT centre!),
        warp_pair_bgr_for_worst_check must have zero 0.5-px chroma center shift + OOB valid_mask=False,
        and the rendered contact sheet must visibly draw the worst-crop method banner."""
        import cv2
        from metrics import find_worst_crop, warp_pair_bgr_for_worst_check

        # 0. Must-Fix #3 + OOB valid_mask check: non-zero motion on a sharp chroma edge (zero 0.5-px shift!)
        Hw, Ww = 16, 24
        H4w, W4w = 2 * Hw, 2 * Ww
        Ay_w = torch.full((H4w, W4w), 500.0, dtype=torch.float32)
        Au_w = torch.full((2, Hw, Ww), 512.0, dtype=torch.float32)
        Au_w[0, :, : Ww // 2] = 200.0
        Au_w[0, :, Ww // 2 :] = 820.0
        Au_w[1, :, : Ww // 2] = 760.0
        Au_w[1, :, Ww // 2 :] = 260.0
        ma_w = torch.zeros((2, Hw, Ww), dtype=torch.float32)
        ma_w[0] = 2.0  # +2 half-px/frame => at s=0.5 samples x_h - 1.0 (exact -1 chroma px, -2 4K px)
        mb_w = -ma_w
        Au_exp = torch.zeros_like(Au_w)
        Au_exp[:, :, 1:] = Au_w[:, :, :-1]
        Au_exp[:, :, 0] = Au_w[:, :, 0]
        exp_w_bgr = yuv_to_bgr8(Ay_w, Au_exp)

        a_w_bgr, a_w_val, b_w_bgr, b_w_val = warp_pair_bgr_for_worst_check((Ay_w, Au_w), (Ay_w, Au_w), ma_w, mb_w, 0.5)
        self.assertIsNotNone(a_w_bgr)
        self.assertIsNotNone(b_w_bgr)
        # OOB checks: A shifts left -> first 2 4K cols invalid; B shifts right -> last 2 4K cols invalid!
        self.assertFalse(bool(a_w_val[:, :2].any()), "OOB left border not marked valid_mask=False for A!")
        self.assertTrue(bool(a_w_val[:, 4:].all()))
        self.assertFalse(bool(b_w_val[:, -2:].any()), "OOB right border not marked valid_mask=False for B!")
        edge_diff = int(np.abs(a_w_bgr[:, 4:].astype(np.int32) - exp_w_bgr[:, 4:].astype(np.int32)).max())
        self.assertLessEqual(edge_diff, 1, f"Chroma center shift detected on sharp edge (max RGB diff={edge_diff})!")

        # Mandatory negative control: old unshifted `ops.bil(Au_w, sx_h[::2, ::2], sy_h[::2, ::2])` produces >20 RGB blur error!
        grid_w = ops.get_grid(Hw, Ww, self.dev)
        xa_w, ya_w = ops.back(ma_w, 0.5, grid_w)
        sx_old = torch.where((xa_w >= 0) & (xa_w < Ww), xa_w, torch.zeros_like(xa_w))
        sy_old = torch.where((ya_w >= 0) & (ya_w < Hw), ya_w, torch.zeros_like(ya_w))
        old_u_w = ops.bil(Au_w, sx_old[::2, ::2], sy_old[::2, ::2])
        old_bgr_w = yuv_to_bgr8(ops.bil(Ay_w[None], 2.0 * sx_old, 2.0 * sy_old)[0], old_u_w)
        old_edge_diff = int(np.abs(old_bgr_w[:, 4:].astype(np.int32) - exp_w_bgr[:, 4:].astype(np.int32)).max())
        self.assertGreater(old_edge_diff, 20, f"Negative control expected >20 RGB chroma blur, got {old_edge_diff}")

        H, W = 320, 480
        cw, ch = 120, 80
        base = np.full((H, W, 3), 128, dtype=np.uint8)
        cand = base.copy()
        cand[16:56, 16:56] = 10  # stark corner crack/speck strictly in top-left corner

        # Mandatory negative control: old centre fallback misses the corner fault completely!
        old_x0 = max(0, min(W - cw, W // 2 - cw // 2))
        old_y0 = max(0, min(H - ch, H // 2 - ch // 2))
        self.assertGreater(old_x0, 56)
        self.assertGreater(old_y0, 56)

        # 1. Disagreement with BOTH film frames along motion + F
        x0, y0, reason_ab = find_worst_crop(
            cand,
            None,
            crop_w=cw,
            crop_h=ch,
            a_warped_bgr=base,
            b_warped_bgr=base,
            f_bgr=base,
            unsure_mask=np.zeros((H, W), dtype=bool),
            return_reason=True,
        )
        self.assertLessEqual(x0, 20)
        self.assertLessEqual(y0, 20)
        self.assertIn("A/B motion", reason_ab)
        self.assertIn("F", reason_ab)

        # 2. Disagreement with F alone in bottom-right corner
        f_alt = base.copy()
        f_alt[264:304, 424:464] = 240
        xb, yb, reason_f = find_worst_crop(
            base,
            None,
            crop_w=cw,
            crop_h=ch,
            a_warped_bgr=base,
            b_warped_bgr=base,
            f_bgr=f_alt,
            unsure_mask=np.zeros((H, W), dtype=bool),
            return_reason=True,
        )
        self.assertGreaterEqual(xb + cw, 440)
        self.assertGreaterEqual(yb + ch, 280)
        self.assertIn("F", reason_f)

        # 3. Unsure mask alone in top-right corner (excluding black bars in active_mask!)
        uns = np.zeros((H, W), dtype=bool)
        uns[16:56, 424:464] = True
        uns[0:8, :] = True  # bar strip that MUST be ignored via active_mask
        act = np.ones((H, W), dtype=bool)
        act[0:8, :] = False
        xc, yc, reason_u = find_worst_crop(
            base,
            None,
            crop_w=cw,
            crop_h=ch,
            a_warped_bgr=base,
            b_warped_bgr=base,
            f_bgr=base,
            unsure_mask=uns,
            active_mask=act,
            return_reason=True,
        )
        self.assertGreaterEqual(xc + cw, 440)
        self.assertLessEqual(yc, 20)
        self.assertIn("unsure", reason_u)

        # 4. With truth provided, method explicitly says "worst: vs true"
        _, _, reason_t = find_worst_crop(cand, base, crop_w=cw, crop_h=ch, return_reason=True)
        self.assertEqual(reason_t, "worst: vs true")

        # 5. Sheet embeds method string cleanly, stays <= 1800 px wide, AND visibly draws method banner pixels!
        with tempfile.TemporaryDirectory() as tmpdir:
            sp_with, shp = build_worst_places_sheet(
                [
                    {
                        "title": "O15_test | L12",
                        "worst_crop_method": reason_ab,
                        "crop_xy": (x0, y0),
                        "real": None,
                        "F": base,
                        "BEST": cand,
                        "cand": cand,
                        "cand_label": "L12",
                    }
                ],
                os.path.join(tmpdir, "corner_sheet.png"),
                "Corner worst-crop method check",
            )
            sp_nomethod, _ = build_worst_places_sheet(
                [
                    {
                        "title": "O15_test | L12",
                        "worst_crop_method": "",
                        "crop_xy": (x0, y0),
                        "real": None,
                        "F": base,
                        "BEST": cand,
                        "cand": cand,
                        "cand_label": "L12",
                    }
                ],
                os.path.join(tmpdir, "corner_sheet_nomethod.png"),
                "Corner worst-crop method check",
            )
            self.assertTrue(os.path.isfile(sp_with))
            self.assertLessEqual(shp[1], SHEET_MAX_W)
            img_with = cv2.imread(sp_with)
            img_nomethod = cv2.imread(sp_nomethod)
            self.assertIsNotNone(img_with)
            # Row header banner occupies rows [36:62] (bg=42, text ~240); method text must paint distinct bright pixels!
            rhdr_diff = np.abs(img_with[36:62, :, :].astype(np.int32) - img_nomethod[36:62, :, :].astype(np.int32))
            self.assertGreater(
                int((rhdr_diff.max(axis=2) > 40).sum()),
                40,
                "Printed worst_crop_method banner text was not visibly rendered onto contact sheet row header!",
            )

    def test_must_fix_2_cache_hashes_code_and_input_data_mem_and_disk(self):
        """Changing station k code invalidates ONLY stations k..7 (shared ops.py invalidates 1..7),
        file-backed RaceCutoutSource hashes soft_own .f16 & bwd files, active opt3/frozen_plain & dict/list
        hook closures invalidate cache, missing external files fail loudly, and camera/trust/unfiltered-raw
        mutations all invalidate Station 2."""
        import shutil
        from cache import fingerprint_source_inputs
        from datasets import RaceCutoutSource

        _, sw = self.reg.resolve_preset("L12")
        src1, frames1 = make_synthetic_moving_scene(32, 48)

        with tempfile.TemporaryDirectory() as tmpdir:
            code_copy = os.path.join(tmpdir, "code")
            os.makedirs(os.path.join(code_copy, "stations"), exist_ok=True)
            for fn in ("ops.py", "contracts.py", "settings.py", "settings.json", "ext_modules.py", "cache.py"):
                shutil.copy2(os.path.join(DJ_ROOT, fn), os.path.join(code_copy, fn))
            for fn in os.listdir(os.path.join(DJ_ROOT, "stations")):
                if fn.endswith(".py"):
                    shutil.copy2(os.path.join(DJ_ROOT, "stations", fn), os.path.join(code_copy, "stations", fn))

            cache_dir = os.path.join(tmpdir, "cache")
            cache = StageCache(self.reg, cache_dir=cache_dir, enable_disk=True, code_root=code_copy)

            h0 = {st: cache.stage_hash("code_case", st, sw) for st in range(1, 8)}
            with open(os.path.join(code_copy, "stations", "station4_thing_motion.py"), "a", encoding="utf-8") as fh:
                fh.write("\n# audit-st4-sentinel\n")
            h_st4 = {st: cache.stage_hash("code_case", st, sw) for st in range(1, 8)}
            for st in (1, 2, 3):
                self.assertEqual(h0[st], h_st4[st])
            for st in (4, 5, 6, 7):
                self.assertNotEqual(h0[st], h_st4[st])

            with open(os.path.join(code_copy, "ops.py"), "a", encoding="utf-8") as fh:
                fh.write("\n# audit-ops-sentinel\n")
            h_ops = {st: cache.stage_hash("code_case", st, sw) for st in range(1, 8)}
            for st in range(1, 8):
                self.assertNotEqual(h_st4[st], h_ops[st])

            # Active external module hashing: opt3_water_alone + frozen_plain + loud failure on missing ext file!
            fp_tmp = os.path.join(tmpdir, "frozen_plain_copy")
            os.makedirs(fp_tmp, exist_ok=True)
            for fn in ("field.py", "cam.py", "wall.py", "plain.py"):
                shutil.copy2(os.path.join(ext_modules.FROZEN_PLAIN_DIR, fn), os.path.join(fp_tmp, fn))
            old_fp_dir = ext_modules.FROZEN_PLAIN_DIR
            old_v5c_dir = ext_modules.SETL_V5C_DIR
            try:
                ext_modules.FROZEN_PLAIN_DIR = fp_tmp
                sw_o3f = {**sw, "opt3_water_alone": True, "opt3_hold": False}
                sw_o3h = {**sw, "opt3_water_alone": True, "opt3_hold": True}
                h5_o3_a = cache.code_hash_up_to_station(5, sw_o3f)
                h6_o3_a = cache.code_hash_up_to_station(6, sw_o3f)
                h6_hold_a = cache.code_hash_up_to_station(6, sw_o3h)
                with open(os.path.join(fp_tmp, "plain.py"), "a", encoding="utf-8") as fh:
                    fh.write("\n# opt3-fp-sentinel\n")
                self.assertEqual(h5_o3_a, cache.code_hash_up_to_station(5, sw_o3f))
                self.assertNotEqual(h6_o3_a, cache.code_hash_up_to_station(6, sw_o3f))
                self.assertEqual(h6_hold_a, cache.code_hash_up_to_station(6, sw_o3h))

                # Loud failure (no swallowed exception) when an active external module file is missing!
                ext_modules.SETL_V5C_DIR = os.path.join(tmpdir, "does_not_exist_ext")
                with self.assertRaises(FileNotFoundError):
                    cache.code_hash_up_to_station(3, sw_o3f)
            finally:
                ext_modules.FROZEN_PLAIN_DIR = old_fp_dir
                ext_modules.SETL_V5C_DIR = old_v5c_dir

            # Hook closure container (dict/list) mutation invalidates Station 3+ code hash!
            hook_cfg = {"params": [1, 2], "tag": "a"}

            def _hook_dict_list(cf, cr, mi, to, es, sw_, g):
                return {"p": hook_cfg["params"][0], "t": hook_cfg["tag"]}

            old_s3_h = STATION3_HOOKS["opt6b_piece_checks"]
            try:
                register_station3_hook("opt6b_piece_checks", _hook_dict_list)
                sw_6b = {**sw, "opt6b_piece_checks": True}
                hc_before = cache.code_hash_up_to_station(3, sw_6b)
                hook_cfg["params"][0] = 77
                hc_after = cache.code_hash_up_to_station(3, sw_6b)
                self.assertNotEqual(hc_before, hc_after, "Dict/list hook closure mutation did not change code hash!")
            finally:
                STATION3_HOOKS["opt6b_piece_checks"] = old_s3_h

            # File-backed RaceCutoutSource.input_files_for_stage includes soft_own_{A|B} fwd .f16 & bwd files!
            vec_dir = os.path.join(tmpdir, "soft_own_A", "vec")
            own_dir = os.path.join(tmpdir, "soft_own")
            os.makedirs(vec_dir, exist_ok=True)
            os.makedirs(own_dir, exist_ok=True)
            fwd_f16 = os.path.join(vec_dir, "SynClip_10_film_4k_seed-live_240x135.f16")
            bwd_f16 = os.path.join(vec_dir, "SynClip_10_bwd_240x135_live.f16")
            vid_f = os.path.join(tmpdir, "syn_rc.yuv")
            for p_w, b_w in ((fwd_f16, b"\x01" * 64), (bwd_f16, b"\x02" * 64), (vid_f, b"\x00" * 128)):
                with open(p_w, "wb") as fh:
                    fh.write(b_w)
            with open(os.path.join(own_dir, "own.py"), "w", encoding="utf-8") as fh:
                fh.write(
                    f"O = {os.path.join(tmpdir, 'soft_own_%s', 'vec')!r}\n"
                    f"B = {{('SynClip', 100): ('A', 95, 5)}}\n"
                )
            rc = RaceCutoutSource.__new__(RaceCutoutSource)
            rc.clip_name = "SynClip"
            rc.start_frame = 100
            rc.key = ("SynClip", 100)
            rc.lo = 0
            rc.hi = 3
            rc.spacing = 5
            rc.source_id = "race_SynClip_100"
            rc._clip = {"path": vid_f, "y4m": False, "header": 0}
            rc.manifest = {
                "paths": {
                    "soft_n_dir": os.path.join(tmpdir, "soft_n"),
                    "soft_own_dir": own_dir,
                    "soft_camera_dir": os.path.join(tmpdir, "soft_cam"),
                    "soft_repair_fld_dir": os.path.join(tmpdir, "soft_rep"),
                    "soft_owner_maps_dir": os.path.join(tmpdir, "soft_om"),
                }
            }
            desc_rc = rc.input_files_for_stage(2, (0, 1, 2), (0, 1), sw)
            abs_rc = {os.path.abspath(p) for p in desc_rc["files"]}
            self.assertIn(os.path.abspath(fwd_f16), abs_rc)
            self.assertIn(os.path.abspath(bwd_f16), abs_rc)
            fp_rc_0 = fingerprint_source_inputs(rc, 1, 1, sw)[2]
            with open(fwd_f16, "wb") as fh:
                fh.write(b"\x07" * 64)
            fp_rc_1 = fingerprint_source_inputs(rc, 1, 1, sw)[2]
            self.assertNotEqual(fp_rc_0, fp_rc_1, "Editing forward soft_own .f16 did not invalidate Station 2!")
            with open(bwd_f16, "wb") as fh:
                fh.write(b"\x08" * 64)
            fp_rc_2 = fingerprint_source_inputs(rc, 1, 1, sw)[2]
            self.assertNotEqual(fp_rc_1, fp_rc_2, "Editing backward soft_own bwd_240x135_* did not invalidate Station 2!")

            # camera_pair, matcher_trust, and opt4_active unfiltered raw_motion mutations all invalidate Station 2!
            base_fp = fingerprint_source_inputs(src1, 1, 1, sw)[2]
            cam_mod = {k: (src1.camera_pair(k, 8, 12, self.dev)[0].clone(), src1.camera_pair(k, 8, 12, self.dev)[1].clone()) for k in range(3)}
            cam_mod[1][0][0] = cam_mod[1][0][0] + 1.5
            src_cam = SyntheticSource(
                frames_yu=frames1,
                raw_pairs={k: src1.raw_motion(k) for k in range(3)},
                camera_pairs=cam_mod,
                source_id=src1.source_id,
            )
            self.assertNotEqual(base_fp, fingerprint_source_inputs(src_cam, 1, 1, sw)[2])

            tr_lo = {k: (torch.zeros((8, 12)), torch.ones((8, 12))) for k in range(3)}
            src_tr = SyntheticSource(
                frames_yu=frames1,
                raw_pairs={k: src1.raw_motion(k) for k in range(3)},
                trust_pairs=tr_lo,
                camera_pairs={k: src1.camera_pair(k, 8, 12, self.dev) for k in range(3)},
                source_id=src1.source_id,
            )
            self.assertNotEqual(base_fp, fingerprint_source_inputs(src_tr, 1, 1, sw)[2])

            class _Opt4DualRaw(SyntheticSource):
                def __init__(self, b_src, shift_v):
                    self.__dict__.update(b_src.__dict__)
                    self._sv = shift_v

                def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False):
                    r = super().raw_motion(k, opt4_unsure_no_vote=opt4_unsure_no_vote)
                    return r if (r is None or opt4_unsure_no_vote) else (r[0] + self._sv, r[1] + self._sv)

            sw_o4 = {**sw, "opt4_unsure_no_vote": True}
            self.assertNotEqual(
                fingerprint_source_inputs(_Opt4DualRaw(src1, 0.0), 1, 1, sw_o4)[2],
                fingerprint_source_inputs(_Opt4DualRaw(src1, 4.0), 1, 1, sw_o4)[2],
            )

            # Input frame mutation under identical case_key & source_id MUST MISS (never return stale O)
            pipe = DejudderPipeline(registry=self.reg, cache=cache, device=self.dev)
            r1 = pipe.run(src1, 1, 0.4, preset="L12", case_key="input_mut_key")

            frames2 = [(Y.clone(), U.clone()) for Y, U in frames1]
            frames2[1][0][18:46, 22:66] = (frames2[1][0][18:46, 22:66] + 140.0).clamp(80.0, 920.0)
            src2 = SyntheticSource(
                frames_yu=frames2,
                raw_pairs={k: src1.raw_motion(k) for k in range(3)},
                camera_pairs={k: src1.camera_pair(k, 8, 12, self.dev) for k in range(3)},
                source_id=src1.source_id,
            )
            r2 = pipe.run(src2, 1, 0.4, preset="L12", case_key="input_mut_key")
            self.assertFalse(r2.station_cache_hit[2])
            self.assertFalse(r2.station_cache_hit[3])
            self.assertFalse(torch.equal(r1.O, r2.O))
            r2_nocache = DejudderPipeline(registry=self.reg, cache=None, device=self.dev).run(src2, 1, 0.4, preset="L12")
            self.assertTrue(torch.equal(r2.O, r2_nocache.O))

            # Fresh disk StageCache MUST ALSO miss after raw_motion tensor mutation
            raw_mod = {k: (src1.raw_motion(k)[0].clone(), src1.raw_motion(k)[1].clone()) for k in range(3)}
            raw_mod[1][0][0] = raw_mod[1][0][0] + 3.0
            src3 = SyntheticSource(
                frames_yu=frames1,
                raw_pairs=raw_mod,
                camera_pairs={k: src1.camera_pair(k, 8, 12, self.dev) for k in range(3)},
                source_id=src1.source_id,
            )
            cache_disk = StageCache(self.reg, cache_dir=cache_dir, enable_disk=True, code_root=code_copy)
            pipe_disk = DejudderPipeline(registry=self.reg, cache=cache_disk, device=self.dev)
            r3 = pipe_disk.run(src3, 1, 0.4, preset="L12", case_key="input_mut_key")
            self.assertFalse(r3.station_cache_hit[2])

    def test_must_fix_3_unified_fallback_every_doubt_source_F_and_L12(self):
        """Every doubt source (unseen/un/unk, matcher trust < 0.5, odd-frame disagreement on L12 & F,
        real owner_map |q|<0.3 & |owner_rel|<0.3 + F undecided order + 6f hook, and repaired unknown on
        bg + fg thing layer>=1 with bars excluded + loud fail when motion_in=None) increases would_need_fallback_pct
        in its named breakdown part with ONE unified definition across F and L12."""
        from stations.station7_limits_checks import compute_owner_undecided_order_half

        H_h, W_h = 32, 48
        HC, WC = H_h // 4, W_h // 4
        bar_src, bar_frames = make_synthetic_moving_scene(H_h, W_h, add_bars=True)
        pipe = DejudderPipeline(registry=self.reg, cache=None, device=self.dev)
        _, sw_l12 = self.reg.resolve_preset("L12")

        # 1. Matcher trust < 0.5 increases would_need_fallback_pct in BOTH L12 AND F (bars excluded!)
        trust_hi = {k: (torch.ones((HC, WC)), torch.ones((HC, WC))) for k in range(3)}
        trust_lo = {k: (torch.ones((HC, WC)), torch.ones((HC, WC))) for k in range(3)}
        for k in range(3):
            trust_lo[k][0][3:5, 2:5] = 0.0
            trust_lo[k][1][3:5, 2:5] = 0.0
            trust_lo[k][0][0:1, :] = 0.0  # inside top black bar -> MUST be excluded!
            trust_lo[k][1][0:1, :] = 0.0

        src_thi = SyntheticSource(
            frames_yu=bar_frames,
            raw_pairs={k: bar_src.raw_motion(k) for k in range(3)},
            trust_pairs=trust_hi,
            camera_pairs={k: bar_src.camera_pair(k, HC, WC, self.dev) for k in range(3)},
            source_id="syn_u_thi",
        )
        src_tlo = SyntheticSource(
            frames_yu=bar_frames,
            raw_pairs={k: bar_src.raw_motion(k) for k in range(3)},
            trust_pairs=trust_lo,
            camera_pairs={k: bar_src.camera_pair(k, HC, WC, self.dev) for k in range(3)},
            source_id="syn_u_tlo",
        )
        out_l12_hi = pipe.run(src_thi, 1, 0.4, preset="L12", overrides={"opt2_black_bar": True})
        out_l12_lo = pipe.run(src_tlo, 1, 0.4, preset="L12", overrides={"opt2_black_bar": True})
        out_f_hi = pipe.run(src_thi, 1, 0.4, preset="F")
        out_f_lo = pipe.run(src_tlo, 1, 0.4, preset="F")
        self.assertEqual(set(out_l12_hi.unsure_breakdown), set(out_f_hi.unsure_breakdown))
        for tag, r_hi, r_lo in (("L12", out_l12_hi, out_l12_lo), ("F", out_f_hi, out_f_lo)):
            self.assertEqual(r_hi.unsure_breakdown["matcher_trust_low_pct"], 0.0, f"{tag} false trust fire")
            self.assertGreater(r_lo.unsure_breakdown["matcher_trust_low_pct"], 0.0, f"{tag} missed trust < 0.5")
            self.assertGreater(r_lo.would_need_fallback_pct, r_hi.would_need_fallback_pct)
            self.assertFalse(bool(r_lo.unsure_mask4[:8, :].any()), f"{tag} leaked top black bar!")
            self.assertFalse(bool(r_lo.unsure_mask4[56:, :].any()), f"{tag} leaked bottom black bar!")

        # 2. Odd-frame disagreement in BOTH L12 (Station 5 -> Station 7) AND Preset F!
        src_clean, clean_frames = make_synthetic_moving_scene(H_h, W_h, bg_vx=0.0, fg_vx=6.0)
        frames_odd = [(Y.clone(), U.clone()) for Y, U in clean_frames]
        frames_odd[0][0][4:20, 4:24] = 900.0  # frame K disagrees with A, B, N
        src_odd = SyntheticSource(
            frames_yu=frames_odd,
            raw_pairs={k: src_clean.raw_motion(k) for k in range(3)},
            camera_pairs={k: src_clean.camera_pair(k, HC, WC, self.dev) for k in range(3)},
            source_id="syn_u_odd",
        )
        r_clean = pipe.run(src_clean, 1, 0.4, preset="L12")
        r_odd = pipe.run(src_odd, 1, 0.4, preset="L12")
        self.assertGreater(r_odd.unsure_breakdown["odd_frame_disagree_pct"], 0.0)
        self.assertGreater(r_odd.would_need_fallback_pct, r_clean.would_need_fallback_pct)

        rf_clean = pipe.run(src_clean, 1, 0.4, preset="F")
        rf_odd = pipe.run(src_odd, 1, 0.4, preset="F")
        self.assertGreater(rf_odd.unsure_breakdown["odd_frame_disagree_pct"], rf_clean.unsure_breakdown["odd_frame_disagree_pct"])
        self.assertGreater(rf_odd.unsure_breakdown["odd_frame_disagree_pct"], 0.0, "Preset F missed odd-frame disagreement!")
        self.assertGreater(rf_clean.unsure_breakdown["undecided_order_pct"], 0.0, "Preset F missed undecided order at motion boundary!")

        # 3. Undecided order: REAL owner_map |P.q| < 0.3 AND real |owner_rel| < 0.3 (NOT only mocked 6f hook!)
        st1_c, eff_c = run_station1_time(src_clean, 1, 0.4, sw_l12)
        st2_c = run_station2_motion_in(eff_c, st1_c, sw_l12, self.dev)
        st3_c = run_station3_things_order(eff_c, st1_c, st2_c, sw_l12, self.dev)
        st4_c = run_station4_thing_motion(eff_c, st1_c, st2_c, st3_c, sw_l12, self.dev)
        st5_c = run_station5_background(eff_c, st1_c, st2_c, st3_c, sw_l12, self.dev)
        st6_c = run_station6_drawing(eff_c, st1_c, st2_c, st3_c, st4_c, st5_c, sw_l12, self.dev)
        grid_c = ops.get_grid(H_h, W_h, self.dev)
        P_c = st3_c.cuts_final[1].owner_map
        self.assertIsNotNone(P_c)
        orig_q = P_c.q.clone() if P_c.q is not None else None
        orig_D = P_c.D.clone()
        try:
            # 3a. Confident q=0.9, D=0.9 -> zero owner undecided order (negative control!)
            P_c.q = torch.full((HC, WC), 0.9, dtype=torch.float32)
            P_c.D = torch.full_like(orig_D, 0.9)
            u_none = compute_owner_undecided_order_half(st3_c.cuts_final[1], grid_c, self.dev)
            self.assertFalse(bool(u_none.any()), "Confident owner map (|q|=0.9, |D|=0.9) falsely triggered undecided_order!")

            # 3b. Real |P.q| < 0.3 on foreground (with |D|=0.9) -> triggers owner undecided order!
            P_c.q = torch.full((HC, WC), 0.1, dtype=torch.float32)
            u_q = compute_owner_undecided_order_half(st3_c.cuts_final[1], grid_c, self.dev)
            self.assertTrue(bool(u_q.any()), "Real owner_map |P.q|=0.1 < 0.3 did not trigger undecided_order!")

            # 3c. Real |owner_rel| < 0.3 at P.va motion boundary (with |q|=0.9 so |P.q| cannot fire!)
            P_c.q = torch.full((HC, WC), 0.9, dtype=torch.float32)
            P_c.D = torch.full_like(orig_D, 0.05)
            u_rel = compute_owner_undecided_order_half(st3_c.cuts_final[1], grid_c, self.dev)
            self.assertTrue(bool(u_rel.any()), "Real |owner_rel|=0.05 < 0.3 at motion boundary did not trigger undecided_order!")
            st7_rel = run_station7_limits_checks(eff_c, st1_c, st3_c, st4_c, st5_c, st6_c, sw_l12, self.dev, motion_in=st2_c)
            self.assertGreater(st7_rel.unsure_breakdown["undecided_order_pct"], 0.0)
        finally:
            P_c.q = orig_q
            P_c.D = orig_D

        # 3d. Station 3 6f undecided_order_mask4 hook also feeds unified undecided_order_pct
        ord_mask4 = torch.zeros((2 * H_h, 2 * W_h), dtype=torch.bool)
        ord_mask4[12:24, 60:76] = True
        old_6f = STATION3_HOOKS["opt6f_fold_rule"]
        try:
            register_station3_hook(
                "opt6f_fold_rule",
                lambda cf, cr, mi, to, es, sw, g: {"undecided_order_mask4": ord_mask4.to(g.device)},
            )
            r_ord = pipe.run(src_clean, 1, 0.4, preset="L12", overrides={"opt6f_fold_rule": True})
            self.assertGreater(r_ord.unsure_breakdown["undecided_order_pct"], r_clean.unsure_breakdown["undecided_order_pct"])
            self.assertGreater(r_ord.would_need_fallback_pct, r_clean.would_need_fallback_pct)
        finally:
            STATION3_HOOKS["opt6f_fold_rule"] = old_6f

        # 4. Repaired motion "unknown" mark: BOTH bg layer 0 AND foreground thing layer>=1 (T==1),
        #    bars strictly excluded, AND Station 7 raises ValueError when motion_source=='repaired' with motion_in=None!
        with self.assertRaises(ValueError):
            run_station7_limits_checks(
                eff_c, st1_c, st3_c, st4_c, st5_c, st6_c, {**sw_l12, "motion_source": "repaired"}, self.dev, motion_in=None
            )

        # Build foreground thing label T (T=1 on foreground region of barred scene, T=0 on bg)
        st1_b, eff_b = run_station1_time(bar_src, 1, 0.4, sw_l12)
        st2_b = run_station2_motion_in(eff_b, st1_b, sw_l12, self.dev)
        st3_b = run_station3_things_order(eff_b, st1_b, st2_b, sw_l12, self.dev)
        fg_T = st3_b.cuts_final[1].fg.long()
        self.assertTrue(bool((fg_T == 1).any()))

        z_bar_only = {
            "a_v": torch.zeros((2, 2, HC, WC), dtype=torch.float32),
            "b_v": torch.zeros((2, 2, HC, WC), dtype=torch.float32),
            "a_thing": torch.stack([torch.zeros((HC, WC), dtype=torch.long), torch.ones((HC, WC), dtype=torch.long)]),
            "b_thing": torch.stack([torch.zeros((HC, WC), dtype=torch.long), torch.ones((HC, WC), dtype=torch.long)]),
            "a_mark": torch.ones((2, HC, WC), dtype=torch.long),
            "b_mark": torch.ones((2, HC, WC), dtype=torch.long),
        }
        # Put UNK=0 strictly inside the top black bar on layer 0 -> must report 0.0% active repaired_unknown!
        z_bar_only["a_mark"][0, 0:1, :] = 0
        z_bar_only["b_mark"][0, 0:1, :] = 0

        # Put UNK=0 strictly on foreground THING layer 1 (T==1) while bg layer 0 active cells stay confirmed (1)!
        z_fg_unk = {k_: v_.clone() for k_, v_ in z_bar_only.items()}
        z_fg_unk["a_mark"][1, :, :] = 0
        z_fg_unk["b_mark"][1, :, :] = 0

        class _RepUnkSrc(SyntheticSource):
            def __init__(self, z_d, t_lbl, **kw):
                super().__init__(**kw)
                self._z = z_d
                self._t = t_lbl

            def stored_thing_labels(self, i: int):
                return self._t

            def stored_repaired_motion(self, k: int):
                return self._z

        src_rbar = _RepUnkSrc(
            z_bar_only,
            fg_T,
            frames_yu=bar_frames,
            raw_pairs={k: bar_src.raw_motion(k) for k in range(3)},
            camera_pairs={k: bar_src.camera_pair(k, HC, WC, self.dev) for k in range(3)},
            source_id="syn_u_rbar",
        )
        src_rfg = _RepUnkSrc(
            z_fg_unk,
            fg_T,
            frames_yu=bar_frames,
            raw_pairs={k: bar_src.raw_motion(k) for k in range(3)},
            camera_pairs={k: bar_src.camera_pair(k, HC, WC, self.dev) for k in range(3)},
            source_id="syn_u_rfg",
        )
        r_rbar = pipe.run(src_rbar, 1, 0.4, preset="L12", overrides={"motion_source": "repaired", "opt2_black_bar": True})
        r_rfg = pipe.run(src_rfg, 1, 0.4, preset="L12", overrides={"motion_source": "repaired", "opt2_black_bar": True})
        self.assertEqual(r_rbar.unsure_breakdown["repaired_unknown_pct"], 0.0, "In-bar repaired_unknown leaked into active pct!")
        self.assertGreater(r_rfg.unsure_breakdown["repaired_unknown_pct"], 0.0, "Foreground thing layer>=1 repaired_unknown missed!")
        self.assertFalse(bool(r_rfg.unsure_parts4["repaired_unknown"][:8, :].any()))
        self.assertFalse(bool(r_rfg.unsure_parts4["repaired_unknown"][56:, :].any()))
        self.assertGreater(r_rfg.would_need_fallback_pct, r_rbar.would_need_fallback_pct)

    def test_should_fix_1_2_3_cold_timing_colour_scoring_and_flicker_visibility(self):
        """Verify: (1) cold station compute ms even with pre-warmed BEST cache (contention-safe),
        (2) COLOUR (chroma U, V) scores & worse-area catch pure chroma errors invisible to luma,
        (3) compute_shown_order_flicker_notruth + scene_offsets + non-blank single-frame flicker status +
            non-overlapping fb_other_union_pct in unified report."""
        from metrics import compute_shown_order_flicker_notruth

        # A. Pure-chroma defect with ZERO luma error (negative control: luma misses it, COLOUR catches it!)
        H4, W4 = 128, 160
        H, W = H4 // 2, W4 // 2
        t_y = torch.full((H4, W4), 500.0)
        a_y = torch.full((H4, W4), 580.0)
        cand_y = t_y.clone()
        ref_y = t_y.clone()
        t_uv = torch.full((2, H, W), 512.0)
        a_uv = torch.full((2, H, W), 512.0)
        ref_uv = t_uv.clone()
        cand_uv = t_uv.clone()
        cand_uv[0, 16:48, 20:60] = 600.0  # +88 10-bit U error, 0.0 Y error!

        sc = score_picture(cand_y, a_y, t_y, margin=8, o_uv=cand_uv, a_uv=a_uv, t_uv=t_uv)
        self.assertEqual(sc["damaged_pct"], 0.0)
        self.assertEqual(sc["worst_1pct"], 0.0)
        self.assertGreater(sc["colour_damaged_pct"], 0.0)
        self.assertGreater(sc["colour_worst_1pct"], 10.0)

        cmp_c = compare_area_vs_reference(
            cand_y, ref_y, t_y, margin=8, cand_uv=cand_uv, ref_uv=ref_uv, truth_uv=t_uv
        )
        self.assertEqual(cmp_c["area_worse_pct"], 0.0)
        self.assertGreater(cmp_c["colour_area_worse_pct"], 0.0)
        self.assertEqual(cmp_c["colour_area_better_pct"], 0.0)

        # B. Direct test of compute_shown_order_flicker_notruth (temporal spike + scene-offset tracking + length check)
        im_steady = np.full((128, 160, 3), 100, dtype=np.uint8)
        im_spike = im_steady.copy()
        im_spike[32:64, 32:64] = 220  # 120-level 1-frame flicker spike on one 32x32 tile
        fl_zero = compute_shown_order_flicker_notruth([im_steady, im_steady, im_steady])
        fl_sp = compute_shown_order_flicker_notruth([im_steady, im_spike, im_steady])
        self.assertEqual(fl_zero["fixed"]["worst_1pct_spike_255"], 0.0)
        self.assertGreater(fl_sp["fixed"]["worst_1pct_spike_255"], 100.0)
        self.assertGreater(fl_sp["fixed"]["spike_tiles"], 0.0)

        # Scene-tracked negative control: a 32x32 bright square panning by +32 px/frame (1 tile/frame)
        # passes cleanly through tile col 2 on frame 1 (fixed spike = 120.0), while scene-tracked
        # coordinates with exact scene_offsets keep the square stationary (scene spike = 0.0, jump = 0.0)!
        im_p0 = np.full((128, 192, 3), 80, dtype=np.uint8)
        im_p1 = np.full((128, 192, 3), 80, dtype=np.uint8)
        im_p2 = np.full((128, 192, 3), 80, dtype=np.uint8)
        im_p0[32:64, 32:64] = 200
        im_p1[32:64, 64:96] = 200
        im_p2[32:64, 96:128] = 200
        fl_pan = compute_shown_order_flicker_notruth(
            [im_p0, im_p1, im_p2],
            scene_offsets=[np.array([0.0, 0.0]), np.array([32.0, 0.0]), np.array([64.0, 0.0])],
        )
        self.assertGreater(fl_pan["fixed"]["worst_1pct_spike_255"], 100.0)
        self.assertLess(fl_pan["scene"]["worst_1pct_spike_255"], 1.0)
        self.assertLess(fl_pan["scene"]["worst_1pct_jump_255"], 1.0)
        with self.assertRaises(ValueError):
            compute_shown_order_flicker_notruth([im_p0, im_p1, im_p2], scene_offsets=[np.zeros(2)])

        # C. Cold station timing + explicit flicker visibility (both single-frame n/a AND multi-moment notruth 24p)
        #    + no-truth worst-crop metadata + non-overlapping fb_other_union_pct in run_evaluation
        src_base, _ = make_synthetic_moving_scene(32, 48, n_frames=4)
        _, sw_l12 = self.reg.resolve_preset("L12")

        class _SynFilmPlace(SyntheticSource):
            def __init__(self, base):
                self.__dict__.update(base.__dict__)

            def truth(self, k, j):
                return None

        src_film = _SynFilmPlace(src_base)
        cases = [
            {
                "group": "film_places",
                "case_id": "SynFilm_m1_k1_j2",
                "spec": {"id": "SynFilm", "name": "SynFilm", "mode": 1, "k": 1, "j": 2, "step": 5, "has_truth": False},
                "pair_k": 1,
                "j": 2,
                "s": 0.4,
                "film_hz": 24.0,
            }
        ]
        with tempfile.TemporaryDirectory() as tmpdir:
            cdir = os.path.join(tmpdir, "cache")
            # Pre-warm cache with BEST beforehand, and measure warm cache-hit ms for contention-safe comparison!
            pre_cache = StageCache(self.reg, cache_dir=cdir, enable_disk=True)
            pre_pipe = DejudderPipeline(registry=self.reg, cache=pre_cache, device=self.dev)
            pre_pipe.run(src_film, 1, 0.4, preset="BEST", case_key="SynFilm_m1_k1_j2", film_hz=24.0)
            warm_hit = pre_pipe.run(src_film, 1, 0.4, preset="BEST", case_key="SynFilm_m1_k1_j2", film_hz=24.0)
            self.assertTrue(warm_hit.station_cache_hit[3])

            res = dj_run.run_evaluation(
                configs=[("L12", "dj_base", sw_l12)],
                mode="quick",
                device=self.dev,
                out_dir=tmpdir,
                run_tag="audit_eval",
                use_cache=True,
                make_sheets=True,
                manifest_override={"shown_order_seq": [[0, 0], [0, 2], [0, 4]]},
                cases_override=cases,
                source_builder=lambda c, m, d, p: src_film,
                cache_dir=cdir,
            )
            row = res["rows"][0]
            # Contention-safe proof: st3_ms > 0 and far above warm cache-load ms (never cache-load ms!)
            self.assertGreater(row["st3_ms"], 0.0)
            self.assertGreater(row["st3_ms"], max(5.0, warm_hit.station_time_ms[3] * 5.0))
            self.assertLessEqual(row["fb_other_union_pct"], row["would_need_fallback_pct"] + 1e-4)
            self.assertIn("n/a (single-frame place, no truth 24p)", row["flicker_status"])
            self.assertIn("worst: vs", row["worst_crop_method"])
            with open(res["report_paths"]["md"], "r", encoding="utf-8") as fh:
                md_txt = fh.read()
            self.assertIn("## Flicker in Shown Order", md_txt)
            self.assertIn("Colour Rem/Dmg/W1%", md_txt)
            self.assertIn("single-frame place", md_txt)

    def test_should_fix_4_film_place_verifier_against_place_py_cpu(self):
        """Exercise dj_run.verify_film_place_bitexact end-to-end on CPU (wall.Pair stand-in camera,
        tf<0.5->99.0 raw_motion, place.py:19 FP16 owner-map schema, s=0.4 & mirrored s=0.8) + negative control."""
        import inspect

        self.assertIn("O15", inspect.getsource(dj_run.verify_presets_bitexact))
        src_base, frames_base = make_synthetic_moving_scene(32, 48, n_frames=4)
        # Mimic place.py: camera_pair -> None (uses stand-in wall.Pair fit) and tf<0.5 -> 99.0 on raw_motion
        raw_pl = {}
        for k_p in range(3):
            F_p, G_p = src_base.raw_motion(k_p)
            F_c, G_c = F_p.clone(), G_p.clone()
            F_c[2, 0:2, 0:2] = 99.0
            G_c[2, 0:2, 0:2] = 99.0
            raw_pl[k_p] = (F_c, G_c)
        src_pl = SyntheticSource(
            frames_yu=frames_base,
            raw_pairs=raw_pl,
            camera_pairs={},  # None -> exercises stand-in wall.Pair camera path just like place.py!
            source_id="syn_place_o15_cpu",
        )
        pl_spec = {"id": "SynO15", "name": "SynO15", "mode": 1, "k": 1, "j": 2, "step": 5, "has_truth": False}
        ok = dj_run.verify_film_place_bitexact(
            pl_spec,
            load_manifest(),
            self.dev,
            shifts=(("s=0.40", 0.4), ("s=0.80", 0.8)),
            source_override=src_pl,
        )
        self.assertTrue(ok, "Film-place L12 verifier failed 0.0 ULP parity against frozen_L12/place.py math!")

        # Mandatory negative control: 1.0-code perturbation in reference MUST make verifier return False!
        bad_ok = dj_run.verify_film_place_bitexact(
            pl_spec,
            load_manifest(),
            self.dev,
            shifts=(("s=0.40", 0.4),),
            source_override=src_pl,
            ref_y_perturbation=1.0,
        )
        self.assertFalse(bad_ok, "Negative control failed: verifier passed despite 1-code reference perturbation!")

    def test_should_fix_5_station4_6b_borrowed_motion_survives_to_station6(self):
        """Station 4 6b hook (BOTH direct mutation AND dict-return form covering ma AND mb!) AND Station 3
        cut.borrowed_ma handoff must NEVER be overwritten by Station 4 and must survive cleanly into Station 6."""
        from stations.station4_thing_motion import STATION4_HOOKS, register_station4_hook

        src, _ = make_synthetic_moving_scene(32, 48)
        pipe = DejudderPipeline(registry=self.reg, cache=None, device=self.dev)
        _, sw_l12 = self.reg.resolve_preset("L12")
        base_out = pipe.run(src, 1, 0.4, preset="L12")

        borrowed_vx, borrowed_vy = -7.0, 5.0

        # 1. Direct mutation form on motions[k].ma
        def _hook_st4_6b(motions, things_out, motion_in, time_out, eff_source, switches, grid):
            k_cur = time_out.pair_k
            fg_m = things_out.cuts_final[k_cur].fg
            ma_new = motions[k_cur].ma.clone()
            ma_new[0] = torch.where(fg_m, torch.full_like(ma_new[0], borrowed_vx), ma_new[0])
            ma_new[1] = torch.where(fg_m, torch.full_like(ma_new[1], borrowed_vy), ma_new[1])
            motions[k_cur].ma = ma_new
            return {"borrowed_applied": True}

        old_s4 = STATION4_HOOKS["opt6b_piece_checks"]
        try:
            register_station4_hook("opt6b_piece_checks", _hook_st4_6b)
            sw_6b = {**sw_l12, "opt6b_piece_checks": True}
            st1, eff = run_station1_time(src, 1, 0.4, sw_6b)
            st2 = run_station2_motion_in(eff, st1, sw_6b, self.dev)
            st3 = run_station3_things_order(eff, st1, st2, sw_6b, self.dev)
            st4 = run_station4_thing_motion(eff, st1, st2, st3, sw_6b, self.dev)
            fg_k = st3.cuts_final[1].fg
            self.assertTrue(bool(fg_k.any()))
            self.assertTrue(torch.equal(st4.motions[1].ma[0][fg_k], torch.full((int(fg_k.sum()),), borrowed_vx)))
            self.assertTrue(torch.equal(st4.motions[1].ma[1][fg_k], torch.full((int(fg_k.sum()),), borrowed_vy)))
            st5 = run_station5_background(eff, st1, st2, st3, sw_6b, self.dev)
            st6 = run_station6_drawing(eff, st1, st2, st3, st4, st5, sw_6b, self.dev)
            # Negative control: Station 6 output with borrowed motion MUST differ from unhooked L12!
            self.assertFalse(torch.equal(base_out.O, st6.O))
            self.assertFalse(torch.equal(base_out.idx, st6.idx))

            # 2. Dict-return form `{"borrowed_motion": {fi: (b_ma, b_mb, b_mask)}}` verifying BOTH ma AND mb
            #    (and proving mb-only on frame k+1 survives cleanly into Station 6 Q-paste!)
            mb_vx, mb_vy = -40.0, 10.0  # shifts Q outside A (out_q=True) & vertically off P so Q-paste writes fr==1!

            def _hook_st4_dict_return(motions, things_out, motion_in, time_out, eff_source, switches, grid):
                k_cur = time_out.pair_k
                fg_k1 = things_out.cuts_final[k_cur + 1].fg
                b_mb_q = torch.zeros((2, grid.H, grid.W), dtype=torch.float32, device=grid.device)
                b_mb_q[0] = mb_vx
                b_mb_q[1] = mb_vy
                return {
                    "borrowed_motion": {
                        k_cur + 1: (None, b_mb_q, fg_k1),
                    }
                }

            register_station4_hook("opt6b_piece_checks", _hook_st4_dict_return)
            st4_mb = run_station4_thing_motion(eff, st1, st2, st3, sw_6b, self.dev)
            fg_k1 = st3.cuts_final[2].fg
            self.assertTrue(bool(fg_k1.any()))
            self.assertTrue(torch.equal(st4_mb.motions[2].mb[0][fg_k1], torch.full((int(fg_k1.sum()),), mb_vx)))
            self.assertTrue(torch.equal(st4_mb.motions[2].mb[1][fg_k1], torch.full((int(fg_k1.sum()),), mb_vy)))
            # Frame k's ma stays untouched while frame k+1's mb drives Station 6 Q-paste directly!
            st6_mb = run_station6_drawing(eff, st1, st2, st3, st4_mb, st5, sw_6b, self.dev)
            self.assertFalse(
                torch.equal(base_out.O, st6_mb.O),
                "Dict-returned Station 4 borrowed mb on frame k+1 did not survive into Station 6 drawing!",
            )
            self.assertTrue(
                bool(((st6_mb.fr == 1) & (base_out.fr != 1)).any()),
                "Dict-returned borrowed mb did not produce visible Q-side (fr==1) pixels in Station 6!",
            )
        finally:
            STATION4_HOOKS["opt6b_piece_checks"] = old_s4

        # 3. Station 3 cut.borrowed_ma + cut.borrowed_mask handoff is preserved by Station 4!
        def _hook_st3_borrow(cuts_final, cuts_r0, motion_in, time_out, eff_source, switches, grid):
            k_cur = time_out.pair_k
            c_k = cuts_final[k_cur]
            c_k.borrowed_mask = c_k.fg.clone()
            b_ma = torch.zeros((2, grid.H, grid.W), dtype=torch.float32, device=grid.device)
            b_ma[0] = borrowed_vx
            b_ma[1] = borrowed_vy
            c_k.borrowed_ma = b_ma
            return {"s3_borrowed": True}

        old_s3 = STATION3_HOOKS["opt6n_borrow"]
        try:
            register_station3_hook("opt6n_borrow", _hook_st3_borrow)
            sw_6n = {**sw_l12, "opt6n_borrow": True}
            st1_n, eff_n = run_station1_time(src, 1, 0.4, sw_6n)
            st2_n = run_station2_motion_in(eff_n, st1_n, sw_6n, self.dev)
            st3_n = run_station3_things_order(eff_n, st1_n, st2_n, sw_6n, self.dev)
            st4_n = run_station4_thing_motion(eff_n, st1_n, st2_n, st3_n, sw_6n, self.dev)
            fg_n = st3_n.cuts_final[1].fg
            self.assertTrue(torch.equal(st4_n.motions[1].ma[0][fg_n], torch.full((int(fg_n.sum()),), borrowed_vx)))
            self.assertTrue(torch.equal(st4_n.motions[1].ma[1][fg_n], torch.full((int(fg_n.sum()),), borrowed_vy)))
        finally:
            STATION3_HOOKS["opt6n_borrow"] = old_s3


class _StoredOwnerMapSource(SyntheticSource):
    """Fast pure-CPU SyntheticSource serving prebuilt owner maps (matches Race/FilmPlace stored-map path)."""

    def __init__(
        self,
        frames_yu: List[Tuple[torch.Tensor, torch.Tensor]],
        owner_maps: Dict[int, Dict[str, object]],
        camera_pairs: Optional[Dict[int, Tuple[torch.Tensor, torch.Tensor]]] = None,
        source_id: str = "syn_stored_6b",
    ):
        super().__init__(
            frames_yu=frames_yu,
            raw_pairs={},
            camera_pairs=camera_pairs or {},
            source_id=source_id,
        )
        self._owner_maps = dict(owner_maps)

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0):
        return None if opt4_active else self._owner_maps.get(i)


def _make_stored_owner_dict(
    va: torch.Tensor,
    vb: Optional[torch.Tensor] = None,
    *,
    trust_val: float = 1.7,
    ej: Optional[torch.Tensor] = None,
    ek: Optional[torch.Tensor] = None,
    sc: float = 12.0,
    q_val: float = 0.75,
    extra_cands: Optional[List[torch.Tensor]] = None,
) -> Dict[str, object]:
    H, W = va.shape[-2:]
    HC, WC = H // 4, W // 4
    vb_t = (-va.clone()) if vb is None else vb.clone()
    wa = torch.zeros((2, HC, WC), dtype=torch.float32)
    cands = [wa]
    if extra_cands:
        cands.extend(extra_cands)
    else:
        cands.append(torch.stack([torch.full((HC, WC), 12.0), torch.zeros((HC, WC))]))
    a_c = torch.stack(cands, dim=0)
    n_c = a_c.shape[0]
    ej_t = torch.full((H, W), 3.0, dtype=torch.float32) if ej is None else ej.float()
    ek_t = ej_t.clone() if ek is None else ek.float()
    return dict(
        va=va.half(),
        vb=vb_t.half(),
        trust=torch.full((H, W), trust_val, dtype=torch.float16),
        S4=ops.u2(torch.arange(H * W, dtype=torch.int32).reshape(H, W)),
        D=torch.zeros((n_c, n_c, HC, WC), dtype=torch.float16),
        a=a_c,
        b=-a_c.clone(),
        n=n_c,
        bad4=None,
        ej=ej_t.half(),
        ek=ek_t.half(),
        s=float(sc),
        q=torch.full((HC, WC), q_val, dtype=torch.float32),
        wa=wa,
        wb=wa.clone(),
    )


def _make_textured_bg_4k(H: int, W: int, seed: int = 19) -> Tuple[torch.Tensor, torch.Tensor]:
    g = torch.Generator().manual_seed(seed)
    H4, W4 = 2 * H, 2 * W
    y4, x4 = torch.meshgrid(torch.arange(H4, dtype=torch.float32), torch.arange(W4, dtype=torch.float32), indexing="ij")
    Y4 = (
        260.0
        + 55.0 * torch.sin(x4 * 0.07) * torch.cos(y4 * 0.06)
        + 30.0 * torch.cos((x4 - 0.7 * y4) * 0.105)
        + 2.0 * torch.randn((H4, W4), generator=g)
    ).clamp(64.0, 960.0)
    U_h = torch.full((2, H, W), 512.0, dtype=torch.float32)
    return Y4, U_h


class TestOpt6b6f6nBendSmoothHooksCPU(unittest.TestCase):
    """Pure-CPU verification of Hand-over B drop-in switches: opt6b_piece_checks, opt6n_borrow,
    opt6f_fold_rule, separate bend_smooth, companion scales/thresholds, Station 7 unsure accounting,
    and switch-gated StageCache hashing (ZERO GPU execution!)."""

    def setUp(self):
        self.dev = torch.device("cpu")
        self.reg = load_registry()
        self.pipe = DejudderPipeline(registry=self.reg, cache=None, device=self.dev)

    def test_1_all_off_l12_zero_ulp_with_opt6b_hook_loaded(self):
        """With opt6b_hook loaded and registered, all-OFF L12 & BEST stay 0.0 ULP bit-identical in
        (O, C, fr, idx, ma, mb, would_need_fallback_pct), and old opt6_pieces stays forbidden."""
        import stations.opt6b_hook as hook_mod
        import stations.station3_things_order as st3_mod
        import stations.station4_thing_motion as st4_mod

        # Verify all 5 new companion switches exist with expected station & off defaults
        for nm, exp_st, exp_def in (
            ("opt6b_scale", 3, 1.0),
            ("opt6f_scale", 3, 1.0),
            ("opt6n_thr", 3, 0.5),
            ("bend_smooth", 4, False),
            ("bend_smooth_scale", 4, 1.0),
        ):
            self.assertIn(nm, self.reg.rules)
            self.assertEqual(self.reg.rules[nm].station, exp_st)
            self.assertEqual(self.reg.rules[nm].default, exp_def)
            self.assertEqual(self.reg.rules[nm].off_value, exp_def)
        self.assertIn("bend_smooth", st4_mod.STATION4_HOOKS)

        # Negative control: old opt6_pieces stays forbidden in ext_modules & settings
        with self.assertRaises(RuntimeError):
            ext_modules._load_file_module("bad_opt6_test", os.path.join(ext_modules.SETL_V5C_DIR, "opt6_pieces.py"))
        with self.assertRaises(ValueError):
            self.reg.resolve_preset("L12", overrides={"opt6_v5c_check_a": True})

        H, W = 48, 72
        HC, WC = H // 4, W // 4
        y4, x4 = torch.meshgrid(torch.arange(2 * H, dtype=torch.float32), torch.arange(2 * W, dtype=torch.float32), indexing="ij")
        frames_yu = []
        omaps = {}
        cams = {}
        wa0 = torch.zeros((2, HC, WC), dtype=torch.float32)
        for i in range(4):
            Y = (280.0 + 50.0 * torch.sin(x4 * 0.10) * torch.cos(y4 * 0.09)).clamp(64.0, 960.0)
            ox0, ox1 = 32 + 12 * i, 68 + 12 * i
            Y[24:72, ox0:ox1] = 780.0
            U = torch.full((2, H, W), 512.0, dtype=torch.float32)
            frames_yu.append((Y, U))
            va = torch.zeros((2, H, W), dtype=torch.float32)
            va[0, 12:36, ox0 // 2 : ox1 // 2] = 6.0
            omaps[i] = _make_stored_owner_dict(va, sc=12.0)
            if i < 3:
                cams[i] = (wa0.clone(), wa0.clone())
        src = _StoredOwnerMapSource(frames_yu, omaps, cams, source_id="syn_6b_all_off")
        _, sw_l12 = self.reg.resolve_preset("L12")
        _, sw_best = self.reg.resolve_preset("BEST")
        self.assertEqual(sw_l12, sw_best)

        # Baseline with hooks explicitly cleared and autoload disabled
        saved_s3 = dict(st3_mod.STATION3_HOOKS)
        saved_s4 = dict(st4_mod.STATION4_HOOKS)
        orig_auto3 = st3_mod._try_autoload_opt6b_hook
        orig_auto4 = st4_mod._try_autoload_station4_hooks
        try:
            for k_h in st3_mod.STATION3_HOOKS:
                st3_mod.STATION3_HOOKS[k_h] = None
            for k_h in st4_mod.STATION4_HOOKS:
                st4_mod.STATION4_HOOKS[k_h] = None
            st3_mod._try_autoload_opt6b_hook = lambda: None
            st4_mod._try_autoload_station4_hooks = lambda: None
            ref_runs = {}
            for s_val in (0.4, 0.8):
                st1_r, eff_r = run_station1_time(src, 1, s_val, sw_l12)
                st2_r = run_station2_motion_in(eff_r, st1_r, sw_l12, self.dev)
                st3_r = run_station3_things_order(eff_r, st1_r, st2_r, sw_l12, self.dev)
                st4_r = run_station4_thing_motion(eff_r, st1_r, st2_r, st3_r, sw_l12, self.dev)
                out_r = self.pipe.run(src, 1, s_val, preset="L12")
                ref_runs[s_val] = (out_r, st4_r)
        finally:
            st3_mod.STATION3_HOOKS.update(saved_s3)
            st4_mod.STATION4_HOOKS.update(saved_s4)
            st3_mod._try_autoload_opt6b_hook = orig_auto3
            st4_mod._try_autoload_station4_hooks = orig_auto4

        # Now register opt6b_hook cleanly and verify 0.0 ULP equality with all switches OFF
        hook_mod.register(st3_mod.register_station3_hook)
        hook_mod.register_station4(st4_mod.register_station4_hook)
        self.assertIsNotNone(st3_mod.STATION3_HOOKS["opt6b_piece_checks"])
        self.assertIsNotNone(st4_mod.STATION4_HOOKS["bend_smooth"])

        for s_val in (0.4, 0.8):
            out_r, st4_r = ref_runs[s_val]
            st1_n, eff_n = run_station1_time(src, 1, s_val, sw_l12)
            st2_n = run_station2_motion_in(eff_n, st1_n, sw_l12, self.dev)
            st3_n = run_station3_things_order(eff_n, st1_n, st2_n, sw_l12, self.dev)
            st4_n = run_station4_thing_motion(eff_n, st1_n, st2_n, st3_n, sw_l12, self.dev)
            out_n = self.pipe.run(src, 1, s_val, preset="L12")
            self.assertTrue(torch.equal(out_n.O, out_r.O), f"All-OFF O drifted at s={s_val}")
            self.assertTrue(torch.equal(out_n.C, out_r.C), f"All-OFF C drifted at s={s_val}")
            self.assertTrue(torch.equal(out_n.fr, out_r.fr), f"All-OFF fr drifted at s={s_val}")
            self.assertTrue(torch.equal(out_n.idx, out_r.idx), f"All-OFF idx drifted at s={s_val}")
            self.assertTrue(torch.equal(st4_n.motions[1].ma, st4_r.motions[1].ma))
            self.assertTrue(torch.equal(st4_n.motions[1].mb, st4_r.motions[1].mb))
            self.assertTrue(torch.equal(st4_n.motions[2].ma, st4_r.motions[2].ma))
            self.assertTrue(torch.equal(st4_n.motions[2].mb, st4_r.motions[2].mb))
            self.assertEqual(out_n.would_need_fallback_pct, out_r.would_need_fallback_pct)
            self.assertEqual(out_n.unsure_breakdown, out_r.unsure_breakdown)

    def test_2_opt6b_piece_checks_alone_bending_cloth_stationary_post_and_hook_unsure(self):
        """opt6b_piece_checks=True alone: (a) preserves strongly bending cloth (6, 12, 20 half-px),
        (b) reclassifies visible stationary white post with accurate P.va=(0,0) to scene, and
        (c) propagates unresolved occluded post into cuts_final.hook_unsure & Station 7 would_need_fallback_pct."""
        _, sw_l12 = self.reg.resolve_preset("L12")
        _, sw_6b = self.reg.resolve_preset("L12", overrides={"opt6b_piece_checks": True})

        # --- (A) Strongly bending lettered cloth at 6, 12, and 20 half-px off its rigid thing ---
        H, W = 72, 144
        HC, WC = H // 4, W // 4
        Y_bg, U_bg = _make_textured_bg_4k(H, W, seed=141)
        I_bg = torch.cat([Fn.avg_pool2d(Y_bg[None, None], 2)[0], U_bg], dim=0)
        y4, x4 = torch.meshgrid(torch.arange(2 * H, dtype=torch.float32), torch.arange(2 * W, dtype=torch.float32), indexing="ij")
        yh, xh = torch.meshgrid(torch.arange(H, dtype=torch.float32) + 0.5, torch.arange(W, dtype=torch.float32) + 0.5, indexing="ij")
        wa0 = torch.zeros((2, HC, WC), dtype=torch.float32)
        cams_a = {i: (wa0.clone(), wa0.clone()) for i in range(3)}

        v_th = 10.0
        thing_A = (yh >= 12.0) & (yh < 60.0) & (xh >= 26.0) & (xh < 90.0)
        patch_A = (yh >= 28.0) & (yh < 44.0) & (xh >= 40.0) & (xh < 56.0)
        weave4 = (540.0 + 45.0 * torch.sin(x4 * 0.18) * torch.cos(y4 * 0.18)).clamp(120.0, 940.0)
        badge4 = (
            220.0
            + 520.0 * (((x4.long() // 4 + y4.long() // 4) % 2).float())
            + 65.0 * torch.sin(x4 * 0.65) * torch.cos(y4 * 0.55)
        ).clamp(120.0, 940.0)

        for delta_half in (6.0, 12.0, 20.0):
            frames_yu = []
            omaps = {}
            for t_i in range(4):
                dt = float(t_i - 1)  # frame 1 is A (dt=0), frame 0 is K (dt=-1), frame 2 is B (dt=+1)
                Y_t = Y_bg.clone()
                bx4 = x4 - 2.0 * v_th * dt
                th4 = (y4 >= 24.0) & (y4 < 120.0) & (bx4 >= 52.0) & (bx4 < 180.0)
                w4_s = (540.0 + 45.0 * torch.sin(bx4 * 0.18) * torch.cos(y4 * 0.18)).clamp(120.0, 940.0)
                Y_t = torch.where(th4, w4_s, Y_t)

                px4 = x4 - 2.0 * (v_th + delta_half) * dt
                pt4 = (y4 >= 56.0) & (y4 < 88.0) & (px4 >= 80.0) & (px4 < 112.0)
                b4_s = (
                    220.0
                    + 520.0 * (((px4.floor().long() // 4 + y4.long() // 4) % 2).float())
                    + 65.0 * torch.sin(px4 * 0.65) * torch.cos(y4 * 0.55)
                ).clamp(120.0, 940.0)
                Y_t = torch.where(pt4, b4_s, Y_t)
                frames_yu.append((Y_t, U_bg.clone()))

                th_h = (yh >= 12.0) & (yh < 60.0) & ((xh - v_th * dt) >= 26.0) & ((xh - v_th * dt) < 90.0)
                pt_h = (yh >= 28.0) & (yh < 44.0) & ((xh - (v_th + delta_half) * dt) >= 40.0) & ((xh - (v_th + delta_half) * dt) < 56.0)
                va = torch.zeros((2, H, W), dtype=torch.float32)
                va[0] = torch.where(th_h, torch.full((H, W), v_th), va[0])
                va[0] = torch.where(pt_h, torch.full((H, W), v_th + delta_half), va[0])
                ej = torch.full((H, W), 3.0, dtype=torch.float32)
                if t_i == 1:
                    ej[pt_h] = 240.0  # force patch to be evaluated by 6b Check (a) while stiff fit stays v_th!
                omaps[t_i] = _make_stored_owner_dict(
                    va,
                    ej=ej,
                    sc=12.0,
                    extra_cands=[torch.stack([torch.full((HC, WC), v_th), torch.zeros((HC, WC))])],
                )

            src_bend = _StoredOwnerMapSource(frames_yu, omaps, cams_a, source_id=f"syn_bend_{int(delta_half)}")
            st1_b, eff_b = run_station1_time(src_bend, 1, 0.4, sw_6b)
            st2_b = run_station2_motion_in(eff_b, st1_b, sw_6b, self.dev)
            st3_l12 = run_station3_things_order(eff_b, st1_b, st2_b, sw_l12, self.dev)
            st3_6b = run_station3_things_order(eff_b, st1_b, st2_b, sw_6b, self.dev)
            self.assertTrue(bool(st3_l12.cuts_final[1].fg[patch_A].all()), f"Fixture patch not in fg at delta={delta_half}")
            # Non-vacuous check: 6b genuinely tried the bending patch and kept it via Rule 1!
            stats_6b = st3_6b.hook_diagnostics["opt6b_piece_checks"]["opt6b_stats"]
            self.assertGreaterEqual(
                stats_6b["kept_rule1_things"],
                1,
                f"Expected Rule 1 to keep bending cloth at delta={delta_half} half-px, stats={stats_6b}",
            )
            self.assertTrue(
                torch.equal(st3_6b.cuts_final[1].fg[patch_A], st3_l12.cuts_final[1].fg[patch_A]),
                f"6b altered strongly bending cloth at delta={delta_half} half-px!",
            )
            self.assertEqual(stats_6b["changed_things"], 0, f"6b changed cloth pixels at delta={delta_half}!")
            self.assertEqual(stats_6b["changed_bg"], 0, f"6b changed background pixels at delta={delta_half}!")
            # Zero-change override_ba/bb gating: unconditionally verify override_ba/bb stay None
            # and full-pipeline O & C stay 0.0 ULP bit-identical to L12!
            self.assertIsNone(st3_6b.cuts_final[1].override_ba, f"Zero-change frame set override_ba at delta={delta_half}!")
            self.assertIsNone(st3_6b.cuts_final[1].override_bb, f"Zero-change frame set override_bb at delta={delta_half}!")
            out_b_l12 = self.pipe.run(src_bend, 1, 0.4, preset="L12")
            out_b_6b = self.pipe.run(src_bend, 1, 0.4, preset="L12", overrides={"opt6b_piece_checks": True})
            self.assertTrue(torch.equal(out_b_6b.O, out_b_l12.O), f"Zero-change 6b altered O at delta={delta_half}!")
            self.assertTrue(torch.equal(out_b_6b.C, out_b_l12.C), f"Zero-change 6b altered C at delta={delta_half}!")

        # --- (B) Visible stationary white post wrongly in fg with accurate P.va = (0, 0) ---
        # White vertical post [6:58, 38:52] (14 half-px wide) seen through an arm/body window [18:48, 38:52]
        # inside a moving dark rider [12:54, 30:82] (v = +24 half-px): in K [6:58] the rider genuinely
        # occludes the post, in A [30:82] L12 fills the interior post hole into fg (dragging a ghost post
        # at s=0.5) even though P.va == (0, 0) is accurate, and in B [54:106] the post [38:52] is 100%
        # visible -> opt6b_piece_checks=True ALONE reclassifies it cleanly to scene!
        H2, W2 = 64, 112
        HC2, WC2 = H2 // 4, W2 // 4
        Y_bg2, U_bg2 = _make_textured_bg_4k(H2, W2, seed=196)
        wa2 = torch.zeros((2, HC2, WC2), dtype=torch.float32)
        cams2 = {i: (wa2.clone(), wa2.clone()) for i in range(3)}
        post_h = torch.zeros((H2, W2), dtype=torch.bool)
        post_h[18:48, 38:52] = True
        v_rid = 24.0
        frames_p = []
        omaps_p = {}
        for t_i in range(4):
            dt = t_i - 1
            Y_t = Y_bg2.clone()
            Y_t[12:116, 76:104] = 935.0  # stationary vertical white post
            rx0, rx1 = max(0, 30 + 24 * dt), min(W2, 82 + 24 * dt)
            rid_h = torch.zeros((H2, W2), dtype=torch.bool)
            rid_h[12:54, rx0:rx1] = True
            # On frame A (t_i=1), post shows through the rider's arm window [18:48, 38:52]
            rid_vis_h = rid_h & (~post_h) if t_i == 1 else rid_h
            Y_t = torch.where(ops.u2(rid_vis_h), torch.full_like(Y_t, 440.0), Y_t)
            frames_p.append((Y_t, U_bg2.clone()))
            va = torch.zeros((2, H2, W2), dtype=torch.float32)
            # Post keeps ACCURATE P.va = (0, 0) while high ej/ek + enclosed hole drags post into L12 fg!
            va[0, rid_vis_h] = v_rid
            ej = torch.full((H2, W2), 3.0, dtype=torch.float32)
            if t_i == 1:
                ej[post_h] = 280.0
            omaps_p[t_i] = _make_stored_owner_dict(
                va,
                ej=ej,
                sc=12.0,
                extra_cands=[torch.stack([torch.full((HC2, WC2), v_rid), torch.zeros((HC2, WC2))])],
            )
        src_post_vis = _StoredOwnerMapSource(frames_p, omaps_p, cams2, source_id="syn_post_vis_pva0")
        st1_p, eff_p = run_station1_time(src_post_vis, 1, 0.5, sw_6b)
        st2_p = run_station2_motion_in(eff_p, st1_p, sw_6b, self.dev)
        st3_p_l12 = run_station3_things_order(eff_p, st1_p, st2_p, sw_l12, self.dev)
        st3_p_6b = run_station3_things_order(eff_p, st1_p, st2_p, sw_6b, self.dev)
        # Negative control: L12 has post wrongly dragged into fg while raw P.va == (0, 0) is accurate!
        self.assertGreater(float(st3_p_l12.cuts_final[1].fg[post_h].float().mean()), 0.90)
        self.assertEqual(float(st3_p_l12.cuts_final[1].owner_map.va[:, post_h].abs().max()), 0.0)
        # Positive proof: 6b alone reclassifies post to scene (Helium SF #2 prevents Rule 1 locking it to fg!)
        self.assertLess(
            float(st3_p_6b.cuts_final[1].fg[post_h].float().mean()),
            0.15,
            "6b failed to reclassify visible stationary post with P.va=(0,0) to scene!",
        )
        # Because pixels genuinely changed on frame 1, recomputed override_ba/bb MUST be populated!
        self.assertIsNotNone(st3_p_6b.cuts_final[1].override_ba)
        self.assertIsNotNone(st3_p_6b.cuts_final[1].override_bb)
        st4_p_l12 = run_station4_thing_motion(eff_p, st1_p, st2_p, st3_p_l12, sw_l12, self.dev)
        st5_p_l12 = run_station5_background(eff_p, st1_p, st2_p, st3_p_l12, sw_l12, self.dev)
        st6_p_l12 = run_station6_drawing(eff_p, st1_p, st2_p, st3_p_l12, st4_p_l12, st5_p_l12, sw_l12, self.dev)
        st4_p_6b = run_station4_thing_motion(eff_p, st1_p, st2_p, st3_p_6b, sw_6b, self.dev)
        st5_p_6b = run_station5_background(eff_p, st1_p, st2_p, st3_p_6b, sw_6b, self.dev)
        st6_p_6b = run_station6_drawing(eff_p, st1_p, st2_p, st3_p_6b, st4_p_6b, st5_p_6b, sw_6b, self.dev)
        # Ghost dragged post at x4 in [104:124] (shifted +24 4K px at s=0.5) disappears under 6b,
        # Station 5 background plate cleanly holds the stationary post (>850), and its unoccluded strip [77:83] stays >850!
        self.assertGreater(float(st6_p_l12.O[44:88, 104:124].mean()), 750.0)
        self.assertLess(float(st6_p_6b.O[44:88, 104:124].mean()), 550.0)
        self.assertGreater(float(st5_p_6b.O_bg[44:88, 80:100].mean()), 850.0)
        self.assertGreater(float(st6_p_6b.O[44:88, 77:83].mean()), 850.0)

        # --- (C) Sandwiched (occluded) white post: 6b alone marks unresolved & raises Station 7 fallback % ---
        src_post_occ, post_occ_h = self._make_sandwiched_post_source()
        out_occ_l12 = self.pipe.run(src_post_occ, 1, 0.5, preset="L12")
        out_occ_6b = self.pipe.run(src_post_occ, 1, 0.5, preset="L12", overrides={"opt6b_piece_checks": True})
        st1_o, eff_o = run_station1_time(src_post_occ, 1, 0.5, sw_6b)
        st2_o = run_station2_motion_in(eff_o, st1_o, sw_6b, self.dev)
        st3_o_6b = run_station3_things_order(eff_o, st1_o, st2_o, sw_6b, self.dev)
        self.assertIsNotNone(st3_o_6b.cuts_final[1].hook_unsure)
        self.assertTrue(bool(st3_o_6b.cuts_final[1].hook_unsure.any()))
        self.assertGreater(out_occ_6b.unsure_breakdown["hook_unsure_pct"], 0.0)
        self.assertGreater(out_occ_6b.would_need_fallback_pct, out_occ_l12.would_need_fallback_pct)
        # 6b alone must NOT guess on 100%-occluded post (zero hidden sentinel!)
        self.assertGreater(float(st3_o_6b.cuts_final[1].fg[post_occ_h].float().mean()), 0.85)

    def _make_sandwiched_post_source(self) -> Tuple[_StoredOwnerMapSource, torch.Tensor]:
        H, W = 64, 96
        HC, WC = H // 4, W // 4
        bg4 = torch.full((2 * H, 2 * W), 240.0, dtype=torch.float32)
        U0 = torch.full((2, H, W), 512.0, dtype=torch.float32)
        wa = torch.zeros((2, HC, WC), dtype=torch.float32)
        cams = {i: (wa.clone(), wa.clone()) for i in range(3)}
        # Two riders moving +12 half-px (+24 4K px) sandwiching stationary white post [12:96, 84:94]
        r_spans = {
            0: ((72, 104), (16, 48)),
            1: ((96, 128), (40, 72)),
            2: ((120, 152), (64, 96)),
            3: ((144, 176), (88, 120)),
        }
        frames_yu = []
        omaps = {}
        post_low_h = torch.zeros((H, W), dtype=torch.bool)
        post_low_h[16:48, 42:47] = True
        for t_i in range(4):
            Y = bg4.clone()
            Y[12:96, 84:94] = 940.0
            for x0, x1 in r_spans[t_i]:
                Y[28:104, x0:x1] = 520.0
            frames_yu.append((Y, U0.clone()))
            va = torch.zeros((2, H, W), dtype=torch.float32)
            for x0, x1 in r_spans[t_i]:
                va[0, 14:52, x0 // 2 : x1 // 2] = 12.0
            ej = torch.full((H, W), 4.0, dtype=torch.float32)
            if t_i == 1:
                va[0, post_low_h] = 12.0
                ej[post_low_h] = 320.0
            omaps[t_i] = _make_stored_owner_dict(
                va,
                ej=ej,
                sc=14.0,
                extra_cands=[torch.stack([torch.full((HC, WC), 12.0), torch.zeros((HC, WC))])],
            )
        return _StoredOwnerMapSource(frames_yu, omaps, cams, source_id="syn_sandwiched_post"), post_low_h

    def test_3_opt6n_borrow_rescues_post_protects_breeches_5_30_and_borrowed_motion_survives(self):
        """opt6n_borrow=True: (a) rescues sandwiched white post, (b) keeps fast white breeches (5 & 30 half-px)
        100% on rider, and (c) borrowed ma/mb from was_fg=False -> to_fg survives Station 4 into Station 6."""
        # --- (A) Sandwiched white post rescue with 6b + 6n vs 6b alone ---
        src_post, post_h = self._make_sandwiched_post_source()
        out_6b_only = self.pipe.run(src_post, 1, 0.5, preset="L12", overrides={"opt6b_piece_checks": True})
        out_6b_6n = self.pipe.run(
            src_post, 1, 0.5, preset="L12", overrides={"opt6b_piece_checks": True, "opt6n_borrow": True, "opt6n_thr": 0.50}
        )
        # Negative control: 6b alone leaves bright ghost at x4 in [97:105]; 6b+6n removes ghost and keeps true post!
        self.assertGreater(float(out_6b_only.O[40:88, 97:105].mean()), 800.0)
        self.assertLess(float(out_6b_6n.O[40:88, 97:105].mean()), 580.0)
        self.assertGreater(float(out_6b_6n.O[40:88, 85:93].mean()), 850.0)

        # --- (B) Fast white breeches at BOTH 5 and 30 half-px stay 100% on rider ---
        H_b, W_b = 72, 144
        HC_b, WC_b = H_b // 4, W_b // 4
        Y_bg_b, U_bg_b = _make_textured_bg_4k(H_b, W_b, seed=151)
        wa_b = torch.zeros((2, HC_b, WC_b), dtype=torch.float32)
        cams_b = {i: (wa_b.clone(), wa_b.clone()) for i in range(3)}
        for speed in (5.0, 30.0):
            s_i = int(round(speed))
            frames_b = []
            omaps_b = {}
            white_sc_h = torch.zeros((H_b, W_b), dtype=torch.bool)
            white_sc_h[12:60, 8:46] = True
            leg_A_h = torch.zeros((H_b, W_b), dtype=torch.bool)
            leg_A_h[14:58, 46:82] = True
            breeches_h = torch.zeros((H_b, W_b), dtype=torch.bool)
            breeches_h[26:46, 46:56] = True  # seamless with white leg on 3 sides; white scene on Left!
            occ_cov_h = torch.zeros((H_b, W_b), dtype=torch.bool)
            occ_cov_h[24:48, 44:58] = True
            for t_i in range(4):
                dt = t_i - 1
                Y_t = Y_bg_b.clone()
                Y_t[24:120, 16:92] = 900.0  # white scene on left
                lx0 = max(2, min(W_b - 6, 46 + s_i * dt))
                lx1 = max(lx0 + 4, min(W_b - 2, 82 + s_i * dt))
                leg_t = torch.zeros((H_b, W_b), dtype=torch.bool)
                leg_t[14:58, lx0:lx1] = True
                Y_t[28:116, 2 * lx0 : 2 * lx1] = 900.0
                # Single crossing line across x_h=46 boundary between white scene & white breeches
                if t_i == 1:
                    Y_t[70:76, 60:110] = 360.0
                else:
                    Y_t[70:76, 60:92] = 360.0
                    # Force breeches patch to fail check (a) in K & B while healthy leg passes cleanly
                    px0 = max(2, min(W_b - 12, 46 + s_i * dt))
                    px1 = max(px0 + 4, min(W_b - 2, 56 + s_i * dt))
                    Y_t[52:92, 2 * px0 : 2 * px1] = 430.0
                frames_b.append((Y_t, U_bg_b.clone()))
                fg_t = leg_t | (occ_cov_h if t_i in (0, 2) else torch.zeros_like(leg_t))
                va = torch.zeros((2, H_b, W_b), dtype=torch.float32)
                va[0, fg_t] = speed
                ej = torch.full((H_b, W_b), 3.0, dtype=torch.float32)
                if t_i == 1:
                    ej[breeches_h] = 260.0
                omaps_b[t_i] = _make_stored_owner_dict(
                    va,
                    ej=ej,
                    sc=14.0,
                    extra_cands=[torch.stack([torch.full((HC_b, WC_b), speed), torch.zeros((HC_b, WC_b))])],
                )
            src_br = _StoredOwnerMapSource(frames_b, omaps_b, cams_b, source_id=f"syn_breeches_{s_i}")
            _, sw_br = self.reg.resolve_preset(
                "L12", overrides={"opt6b_piece_checks": True, "opt6n_borrow": True, "opt6n_thr": 0.35}
            )
            st1_br, eff_br = run_station1_time(src_br, 1, 0.4, sw_br)
            st2_br = run_station2_motion_in(eff_br, st1_br, sw_br, self.dev)
            st3_br = run_station3_things_order(eff_br, st1_br, st2_br, sw_br, self.dev)
            stats_br = st3_br.hook_diagnostics["opt6b_piece_checks"]["opt6b_stats"]
            self.assertGreaterEqual(
                stats_br["tried_things"],
                1,
                f"6b/6n did not evaluate breeches patch at speed={speed} half-px (vacuous!): stats={stats_br}",
            )
            self.assertEqual(
                stats_br["changed_things"],
                0,
                f"6b/6n altered thing pieces on breeches scene at speed={speed} half-px: stats={stats_br}",
            )
            self.assertTrue(
                bool(st3_br.cuts_final[1].fg[breeches_h].all()),
                f"Breeches stolen by scene at speed={speed} half-px!",
            )

        # --- (C) was_fg=False -> to_fg borrowed ma/mb survives Station 4 into Station 6 ---
        H_f, W_f = 64, 112
        HC_f, WC_f = H_f // 4, W_f // 4
        Y_bg_f, U_bg_f = _make_textured_bg_4k(H_f, W_f, seed=152)
        wa_f = torch.zeros((2, HC_f, WC_f), dtype=torch.float32)
        cams_f = {i: (wa_f.clone(), wa_f.clone()) for i in range(3)}
        v_fg = 16.0
        missed_h = torch.zeros((H_f, W_f), dtype=torch.bool)
        missed_h[20:44, 38:48] = True  # missed piece seamless with healthy fg [20:44, 48:66]
        healthy_A = torch.zeros((H_f, W_f), dtype=torch.bool)
        healthy_A[20:44, 48:66] = True
        frames_f = []
        omaps_f = {}
        for t_i in range(4):
            dt = t_i - 1
            Y_t = Y_bg_f.clone()
            fx0 = max(2, min(W_f - 8, 38 + 16 * dt))
            fx1 = max(fx0 + 4, min(W_f - 2, 66 + 16 * dt))
            Y_t[40:88, 2 * fx0 : 2 * fx1] = 900.0
            # Horizontal crossing stripe from missed piece into healthy fg
            Y_t[60:66, 2 * fx0 : 2 * fx1] = 350.0
            frames_f.append((Y_t, U_bg_f.clone()))
            va = torch.zeros((2, H_f, W_f), dtype=torch.float32)
            if t_i == 1:
                va[0, healthy_A] = v_fg  # missed_h stays at (0, 0) -> was_fg=False!
            else:
                fg_t = torch.zeros((H_f, W_f), dtype=torch.bool)
                fg_t[20:44, fx0:fx1] = True
                if t_i == 0:
                    # Cover missed_h in K so in_bounds_cov_pres == 1.0 > thr while unoccluded in B!
                    fg_t[18:46, 36:50] = True
                va[0, fg_t] = v_fg
            ej = torch.full((H_f, W_f), 3.0, dtype=torch.float32)
            omaps_f[t_i] = _make_stored_owner_dict(
                va,
                ej=ej,
                sc=14.0,
                extra_cands=[torch.stack([torch.full((HC_f, WC_f), v_fg), torch.zeros((HC_f, WC_f))])],
            )
        src_fgb = _StoredOwnerMapSource(frames_f, omaps_f, cams_f, source_id="syn_6n_borrow_fg")
        _, sw_l12 = self.reg.resolve_preset("L12")
        _, sw_6n_fg = self.reg.resolve_preset("L12", overrides={"opt6n_borrow": True, "opt6n_thr": 0.35})
        st1_f, eff_f = run_station1_time(src_fgb, 1, 0.5, sw_6n_fg)
        st2_f = run_station2_motion_in(eff_f, st1_f, sw_6n_fg, self.dev)
        st3_f_l12 = run_station3_things_order(eff_f, st1_f, st2_f, sw_l12, self.dev)
        st3_f_6n = run_station3_things_order(eff_f, st1_f, st2_f, sw_6n_fg, self.dev)
        # Negative control: L12 leaves missed_h in background
        self.assertLess(float(st3_f_l12.cuts_final[1].fg[missed_h].float().mean()), 0.15)
        # 6n promotes missed_h to fg with borrowed motion, and Station 4 preserves it!
        self.assertGreater(float(st3_f_6n.cuts_final[1].fg[missed_h].float().mean()), 0.80)
        self.assertIsNotNone(st3_f_6n.cuts_final[1].borrowed_mask)
        bm = st3_f_6n.cuts_final[1].borrowed_mask
        st4_f_6n = run_station4_thing_motion(eff_f, st1_f, st2_f, st3_f_6n, sw_6n_fg, self.dev)
        self.assertGreater(float(st4_f_6n.motions[1].ma[0][bm].mean()), 12.0)
        self.assertTrue(torch.equal(st4_f_6n.motions[1].ma[:, bm], st3_f_6n.cuts_final[1].borrowed_ma[:, bm]))
        out_fgb_l12 = self.pipe.run(src_fgb, 1, 0.5, preset="L12")
        out_fgb_6n = self.pipe.run(src_fgb, 1, 0.5, preset="L12", overrides={"opt6n_borrow": True, "opt6n_thr": 0.35})
        # At s=0.5, missed_h [38:48] moving +16 half-px lands at x4 in [92:112] -> bright foreground (>820)!
        self.assertGreater(float(out_fgb_6n.O[44:56, 94:110].mean()), float(out_fgb_l12.O[44:56, 94:110].mean()) + 200.0)

    def _make_face_bend_source(self) -> Tuple[_StoredOwnerMapSource, _StoredOwnerMapSource]:
        """Forward & time-reversed sources with a connected face carrying >=40 local departing pixels (0.4..1.0 half-px)."""
        H, W = 64, 112
        HC, WC = H // 4, W // 4
        y4, x4 = torch.meshgrid(torch.arange(2 * H, dtype=torch.float32), torch.arange(2 * W, dtype=torch.float32), indexing="ij")
        yh, xh = torch.meshgrid(torch.arange(H, dtype=torch.float32) + 0.5, torch.arange(W, dtype=torch.float32) + 0.5, indexing="ij")
        wa0 = torch.zeros((2, HC, WC), dtype=torch.float32)
        cams = {i: (wa0.clone(), wa0.clone()) for i in range(3)}
        frames_f, omaps_f = [], {}
        for t_i in range(4):
            dt = t_i - 1
            Y = (250.0 + 40.0 * torch.sin(x4 * 0.12) * torch.cos(y4 * 0.10)).clamp(64.0, 960.0)
            U0 = (512.0 + 20.0 * torch.cos(xh * 0.14)).clamp(128.0, 896.0)
            V0 = (512.0 - 20.0 * torch.sin(yh * 0.13)).clamp(128.0, 896.0)
            hx0, hx1 = max(0, 14 + 8 * dt), min(W, 90 + 8 * dt)
            face_tex = (620.0 + 75.0 * torch.sin((x4 - 16.0 * dt) * 0.27) * torch.cos(y4 * 0.22)).clamp(420.0, 840.0)
            Y[28:100, 2 * hx0 : 2 * hx1] = face_tex[28:100, 2 * hx0 : 2 * hx1]
            U0[14:50, hx0:hx1] = (470.0 + 30.0 * torch.sin((xh - 8.0 * dt) * 0.30))[14:50, hx0:hx1]
            V0[14:50, hx0:hx1] = (555.0 + 25.0 * torch.cos(yh * 0.25))[14:50, hx0:hx1]
            frames_f.append((Y, torch.stack([U0, V0], dim=0)))

            va = torch.zeros((2, H, W), dtype=torch.float32)
            va[0, 14:50, hx0:hx1] = 8.0
            bx0, bx1 = max(hx0, min(hx1, 20 + 8 * dt)), max(hx0, min(hx1, 34 + 8 * dt))
            if bx1 > bx0:
                wx = xh[22:38, bx0:bx1] - float(20 + 8 * dt)
                wy = yh[22:38, bx0:bx1] - 22.0
                lobe = torch.sin(wx * (np.pi / 14.0)).clamp(min=0.0) * torch.sin(wy * (np.pi / 16.0)).clamp(min=0.0)
                va[0, 22:38, bx0:bx1] = 8.0 + 0.85 * lobe
                va[1, 22:38, bx0:bx1] = 0.40 * lobe
            omaps_f[t_i] = _make_stored_owner_dict(
                va,
                sc=12.0,
                extra_cands=[torch.stack([torch.full((HC, WC), 8.0), torch.zeros((HC, WC))])],
            )

        frames_r = [frames_f[3 - t_i] for t_i in range(4)]
        omaps_r = {}
        for t_i in range(4):
            sf = omaps_f[3 - t_i]
            omaps_r[t_i] = dict(
                va=sf["vb"].clone(),
                vb=sf["va"].clone(),
                trust=sf["trust"].clone(),
                S4=sf["S4"].clone(),
                D=sf["D"].clone(),
                a=sf["b"].clone(),
                b=sf["a"].clone(),
                n=sf["n"],
                bad4=None,
                ej=sf["ek"].clone(),
                ek=sf["ej"].clone(),
                s=sf["s"],
                q=sf["q"].clone(),
                wa=sf["wb"].clone(),
                wb=sf["wa"].clone(),
            )
        return (
            _StoredOwnerMapSource(frames_f, omaps_f, cams, source_id="syn_face_bend_fwd"),
            _StoredOwnerMapSource(frames_r, omaps_r, cams, source_id="syn_face_bend_rev"),
        )

    def test_4_opt6f_fold_rule_alone_0_ulp_faces_undecided_and_decided_folds_plus_st7(self):
        """opt6f_fold_rule=True alone (bend_smooth=False):
        (a) Faces & undecided folds stay 0.0 ULP bit-identical to L12 in BOTH motion AND picture,
        (b) Undecided folds raise Station 7 undecided_order_pct & would_need_fallback_pct,
        (c) Decided folds resolve cleanly (including equal-colour) and fetch trailing wake from B."""
        _, sw_l12 = self.reg.resolve_preset("L12")
        _, sw_6f = self.reg.resolve_preset("L12", overrides={"opt6f_fold_rule": True})

        # --- (A) Face with >=40 departing pixels (0.4..1.0 half-px): 0.0 ULP in BOTH motion AND picture ---
        src_face, _ = self._make_face_bend_source()
        for s_val in (0.4, 0.8):
            st1_0, eff_0 = run_station1_time(src_face, 1, s_val, sw_l12)
            st2_0 = run_station2_motion_in(eff_0, st1_0, sw_l12, self.dev)
            st3_0 = run_station3_things_order(eff_0, st1_0, st2_0, sw_l12, self.dev)
            st4_0 = run_station4_thing_motion(eff_0, st1_0, st2_0, st3_0, sw_l12, self.dev)
            out_0 = self.pipe.run(src_face, 1, s_val, preset="L12")

            st1_f, eff_f = run_station1_time(src_face, 1, s_val, sw_6f)
            st2_f = run_station2_motion_in(eff_f, st1_f, sw_6f, self.dev)
            st3_f = run_station3_things_order(eff_f, st1_f, st2_f, sw_6f, self.dev)
            st4_f = run_station4_thing_motion(eff_f, st1_f, st2_f, st3_f, sw_6f, self.dev)
            out_f = self.pipe.run(src_face, 1, s_val, preset="L12", overrides={"opt6f_fold_rule": True})

            if s_val == 0.4:
                dep = (st3_0.cuts_final[1].owner_map.va.float() - st4_0.motions[1].ma.float()).norm(dim=0)
                self.assertGreaterEqual(int(((dep >= 0.4) & (dep <= 1.0) & st3_0.cuts_final[1].fg).sum()), 40)
            self.assertTrue(torch.equal(st4_f.motions[1].ma, st4_0.motions[1].ma), f"6f altered face ma at s={s_val}!")
            self.assertTrue(torch.equal(st4_f.motions[1].mb, st4_0.motions[1].mb), f"6f altered face mb at s={s_val}!")
            self.assertTrue(torch.equal(out_f.motion_a_half, out_0.motion_a_half))
            self.assertTrue(torch.equal(out_f.motion_b_half, out_0.motion_b_half))
            self.assertTrue(torch.equal(out_f.O, out_0.O), f"6f altered face O at s={s_val}!")
            self.assertTrue(torch.equal(out_f.C, out_0.C), f"6f altered face C at s={s_val}!")
            self.assertTrue(torch.equal(out_f.fr, out_0.fr))
            self.assertTrue(torch.equal(out_f.idx, out_0.idx))

        # --- (B) Undecided folds (neither meets & both meet within blur width): 0.0 ULP L12 + raises Station 7 undecided_order_pct ---
        H, W = 64, 112
        HC, WC = H // 4, W // 4
        y4, x4 = torch.meshgrid(torch.arange(2 * H, dtype=torch.float32), torch.arange(2 * W, dtype=torch.float32), indexing="ij")
        U0 = torch.full((2, H, W), 512.0, dtype=torch.float32)
        wa0 = torch.zeros((2, HC, WC), dtype=torch.float32)
        cams_u = {i: (wa0.clone(), wa0.clone()) for i in range(3)}

        for mode_b in ("none", "both"):
            frames_u, omaps_u = [], {}
            for t_i in range(4):
                dt = t_i - 1
                Yu = (260.0 + 40.0 * torch.sin(x4 * 0.13) * torch.cos(y4 * 0.11)).clamp(64.0, 960.0)
                fx0, fx1 = max(0, 2 * (16 + 12 * dt)), min(2 * W, 2 * (52 + 12 * dt))
                fg_tex = (740.0 + 90.0 * torch.sin((x4 - 24.0 * dt) * 0.45) * torch.cos(y4 * 0.35)).clamp(550.0, 940.0)
                Yu[24:104, fx0:fx1] = fg_tex[24:104, fx0:fx1]
                frames_u.append((Yu, U0.clone()))
                va_u = torch.zeros((2, H, W), dtype=torch.float32)
                if t_i != 2:
                    va_u[0, 12:52, max(0, 16 + 12 * dt) : min(W, 52 + 12 * dt)] = 12.0
                elif mode_b == "both":
                    va_u[0, 10:54, 53:64] = 12.0
                omaps_u[t_i] = _make_stored_owner_dict(va_u, sc=12.0)

            src_u = _StoredOwnerMapSource(frames_u, omaps_u, cams_u, source_id=f"syn_undec_{mode_b}")
            out_u0 = self.pipe.run(src_u, 1, 0.5, preset="L12")
            out_uf = self.pipe.run(src_u, 1, 0.5, preset="L12", overrides={"opt6f_fold_rule": True})
            fstats = out_uf.diagnostics["draw"]["opt6_fold_stats"]
            self.assertEqual(fstats["n_fold_resolved_half"], 0, f"Undecided ({mode_b}) falsely resolved!")
            self.assertGreater(fstats["n_fold_undecided_half"], 0, f"Undecided ({mode_b}) not detected!")
            self.assertTrue(torch.equal(out_uf.O, out_u0.O), f"Undecided ({mode_b}) altered O!")
            self.assertTrue(torch.equal(out_uf.C, out_u0.C), f"Undecided ({mode_b}) altered C!")
            self.assertTrue(torch.equal(out_uf.motion_a_half, out_u0.motion_a_half), f"Undecided ({mode_b}) altered ma!")
            self.assertTrue(torch.equal(out_uf.motion_b_half, out_u0.motion_b_half), f"Undecided ({mode_b}) altered mb!")
            self.assertGreater(
                out_uf.unsure_breakdown["undecided_order_pct"],
                out_u0.unsure_breakdown["undecided_order_pct"],
                f"Undecided fold ({mode_b}) did not raise Station 7 undecided_order_pct!",
            )
            self.assertGreater(out_uf.would_need_fallback_pct, out_u0.would_need_fallback_pct)

        # --- (C) Decided internal fold (textured & equal-colour flapping cloth) ---
        def _build_flap_src(equal_colour: bool) -> _StoredOwnerMapSource:
            frames_fl, omaps_fl = [], {}
            cands_fl = [
                torch.stack([torch.full((HC, WC), 4.0), torch.zeros((HC, WC))]),
                torch.stack([torch.full((HC, WC), 16.0), torch.zeros((HC, WC))]),
            ]
            for t_i in range(4):
                dt = t_i - 1
                if equal_colour:
                    Yf = torch.full((2 * H, 2 * W), 540.0, dtype=torch.float32)
                else:
                    Yf = torch.full((2 * H, 2 * W), 220.0, dtype=torch.float32)
                    bx0, bx1 = max(0, 2 * (16 + 4 * dt)), min(2 * W, 2 * (84 + 4 * dt))
                    Yf[24:104, bx0:bx1] = 460.0
                    fx0, fx1 = max(0, 2 * (28 + 16 * dt)), min(2 * W, 2 * (48 + 16 * dt))
                    Yf[40:88, fx0:fx1] = 880.0
                frames_fl.append((Yf, U0.clone()))
                va_f = torch.zeros((2, H, W), dtype=torch.float32)
                va_f[0, 12:52, max(0, 16 + 4 * dt) : min(W, 84 + 4 * dt)] = 4.0
                va_f[0, 20:44, max(0, 28 + 16 * dt) : min(W, 48 + 16 * dt)] = 16.0
                omaps_fl[t_i] = _make_stored_owner_dict(va_f, sc=12.0, q_val=0.8, extra_cands=cands_fl)
            return _StoredOwnerMapSource(frames_fl, omaps_fl, cams_u, source_id=f"syn_flap_{int(equal_colour)}")

        src_tx = _build_flap_src(equal_colour=False)
        src_eq = _build_flap_src(equal_colour=True)
        out_tx_l12 = self.pipe.run(src_tx, 1, 0.5, preset="L12")
        out_tx_6f = self.pipe.run(src_tx, 1, 0.5, preset="L12", overrides={"opt6f_fold_rule": True})
        out_eq_6f = self.pipe.run(src_eq, 1, 0.5, preset="L12", overrides={"opt6f_fold_rule": True})

        # Negative control: L12 fails on leading flap overlap; 6f resolves leading flap (>850) & wake (<500)!
        self.assertLess(float(out_tx_l12.O[52:76, 102:110].mean()), 650.0)
        self.assertGreater(float(out_tx_6f.O[52:76, 102:110].mean()), 850.0)
        self.assertLess(float(out_tx_6f.O[52:76, 65:71].mean()), 500.0)
        self.assertTrue(torch.equal(out_eq_6f.idx[52:76, 74:110], out_tx_6f.idx[52:76, 74:110]))
        self.assertGreater(float((out_eq_6f.fr[52:76, 65:71] == 1).float().mean()), 0.80)

    def test_5_bend_smooth_alone_strictly_local_no_cross_gap_bleed_and_independent_scale(self):
        """bend_smooth=True alone (opt6f_fold_rule=False): strictly local on departing component,
        0.0 ULP on distant pixels AND nearby unrelated object across 6 half-px gap, independent
        bend_smooth_scale, and temporal mirror symmetry."""
        _, sw_l12 = self.reg.resolve_preset("L12")
        _, sw_bs = self.reg.resolve_preset("L12", overrides={"bend_smooth": True})

        # --- (A) Single face: local bend adjusts x in [20:34], distant x>=52 stays 0.0 ULP + mirror parity ---
        src_f, src_r = self._make_face_bend_source()
        st1_0, eff_0 = run_station1_time(src_f, 1, 0.4, sw_l12)
        st2_0 = run_station2_motion_in(eff_0, st1_0, sw_l12, self.dev)
        st3_0 = run_station3_things_order(eff_0, st1_0, st2_0, sw_l12, self.dev)
        st4_0 = run_station4_thing_motion(eff_0, st1_0, st2_0, st3_0, sw_l12, self.dev)
        out_l12 = self.pipe.run(src_f, 1, 0.4, preset="L12")

        st4_bs = run_station4_thing_motion(eff_0, st1_0, st2_0, st3_0, sw_bs, self.dev)
        out_bs = self.pipe.run(src_f, 1, 0.4, preset="L12", overrides={"bend_smooth": True})
        loc_delta = float((st4_bs.motions[1].ma[:, 22:38, 20:34] - st4_0.motions[1].ma[:, 22:38, 20:34]).norm(dim=0).max())
        self.assertGreater(loc_delta, 0.20, f"bend_smooth=True did not adjust local bend (delta={loc_delta})")
        self.assertTrue(torch.equal(st4_bs.motions[1].ma[:, :, 52:], st4_0.motions[1].ma[:, :, 52:]))
        self.assertTrue(torch.equal(st4_bs.motions[1].mb[:, :, 52:], st4_0.motions[1].mb[:, :, 52:]))
        self.assertTrue(torch.equal(out_bs.O[:, 120:], out_l12.O[:, 120:]))
        self.assertTrue(torch.equal(out_bs.C[:, :, 60:], out_l12.C[:, :, 60:]))

        # Independent bend_smooth_scale vs opt6f_scale
        _, sw_indep = self.reg.resolve_preset("L12", overrides={"bend_smooth": True, "opt6f_scale": 1.3})
        st4_indep = run_station4_thing_motion(eff_0, st1_0, st2_0, st3_0, sw_indep, self.dev)
        self.assertEqual(st4_indep.hook_diagnostics["bend_smooth"]["scale"], 1.0)
        self.assertTrue(torch.equal(st4_indep.motions[1].ma, st4_bs.motions[1].ma))

        _, sw_sc13 = self.reg.resolve_preset("L12", overrides={"bend_smooth": True, "bend_smooth_scale": 1.3})
        _, sw_sc07 = self.reg.resolve_preset("L12", overrides={"bend_smooth": True, "bend_smooth_scale": 0.7})
        st4_sc13 = run_station4_thing_motion(eff_0, st1_0, st2_0, st3_0, sw_sc13, self.dev)
        st4_sc07 = run_station4_thing_motion(eff_0, st1_0, st2_0, st3_0, sw_sc07, self.dev)
        self.assertEqual(st4_sc13.hook_diagnostics["bend_smooth"]["scale"], 1.3)
        self.assertLessEqual(
            st4_sc13.hook_diagnostics["bend_smooth"]["n_changed_half_A"],
            st4_sc07.hook_diagnostics["bend_smooth"]["n_changed_half_A"],
        )

        # Temporal mirror symmetry: s=0.8 on forward == s=0.2 on time-reversed
        out_f8 = self.pipe.run(src_f, 1, 0.8, preset="L12", overrides={"bend_smooth": True})
        out_r2 = self.pipe.run(src_r, 1, 0.2, preset="L12", overrides={"bend_smooth": True})
        self.assertTrue(torch.equal(out_f8.O, out_r2.O))
        self.assertTrue(torch.equal(out_f8.C, out_r2.C))

        # --- (B) Nearby unrelated Object 2 across a 6 half-px gap (< _LOCAL_TAPER_R=12): 0.0 ULP untouched ---
        H, W = 64, 112
        HC, WC = H // 4, W // 4
        y4, x4 = torch.meshgrid(torch.arange(2 * H, dtype=torch.float32), torch.arange(2 * W, dtype=torch.float32), indexing="ij")
        yh, xh = torch.meshgrid(torch.arange(H, dtype=torch.float32) + 0.5, torch.arange(W, dtype=torch.float32) + 0.5, indexing="ij")
        wa0 = torch.zeros((2, HC, WC), dtype=torch.float32)
        cams_g = {i: (wa0.clone(), wa0.clone()) for i in range(3)}
        frames_g, omaps_g = [], {}
        for t_i in range(4):
            dt = t_i - 1
            Y = (240.0 + 35.0 * torch.sin(x4 * 0.11) * torch.cos(y4 * 0.09)).clamp(64.0, 960.0)
            U0 = torch.full((H, W), 500.0, dtype=torch.float32)
            V0 = torch.full((H, W), 524.0, dtype=torch.float32)
            o1x0, o1x1 = max(0, 10 + 8 * dt), min(W, 36 + 8 * dt)
            o2x0, o2x1 = max(0, 42 + 8 * dt), min(W, 82 + 8 * dt)  # 6 half-px gap [36:42]
            Y[28:100, 2 * o1x0 : 2 * o1x1] = (700.0 + 70.0 * torch.sin((x4 - 16.0 * dt) * 0.25) * torch.cos(y4 * 0.21)).clamp(450.0, 880.0)[28:100, 2 * o1x0 : 2 * o1x1]
            Y[28:100, 2 * o2x0 : 2 * o2x1] = (610.0 + 65.0 * torch.cos((x4 - 16.0 * dt) * 0.23) * torch.sin(y4 * 0.19)).clamp(420.0, 840.0)[28:100, 2 * o2x0 : 2 * o2x1]
            U0[14:50, o1x0:o1x1] = 460.0
            U0[14:50, o2x0:o2x1] = 560.0
            frames_g.append((Y, torch.stack([U0, V0], dim=0)))
            va = torch.zeros((2, H, W), dtype=torch.float32)
            va[0, 14:50, o1x0:o1x1] = 8.0
            va[0, 14:50, o2x0:o2x1] = 8.0
            b1_0, b1_1 = max(o1x0, o1x1 - 10), o1x1
            if b1_1 > b1_0:
                wx1 = xh[18:30, b1_0:b1_1] - float(b1_0)
                wy_t = yh[18:30, b1_0:b1_1] - 18.0
                wy_b = yh[34:46, b1_0:b1_1] - 34.0
                rx = torch.sin(wx1 * (np.pi / 14.0)).clamp(min=0.0)
                va[0, 18:30, b1_0:b1_1] = 8.0 + 1.15 * rx * torch.sin(wy_t * (np.pi / 12.0)).clamp(min=0.0)
                va[0, 34:46, b1_0:b1_1] = 8.0 - 1.15 * rx * torch.sin(wy_b * (np.pi / 12.0)).clamp(min=0.0)
            if o2x1 > o2x0:
                va[0, 18:46, o2x0:o2x1] = 8.0 + 0.16 * torch.sin((xh[18:46, o2x0:o2x1] - float(o2x0)) * 0.45)
            omaps_g[t_i] = _make_stored_owner_dict(
                va,
                sc=12.0,
                extra_cands=[torch.stack([torch.full((HC, WC), 8.0), torch.zeros((HC, WC))])],
            )
        src_gap = _StoredOwnerMapSource(frames_g, omaps_g, cams_g, source_id="syn_two_obj_gap")
        st1_g, eff_g = run_station1_time(src_gap, 1, 0.4, sw_l12)
        st2_g = run_station2_motion_in(eff_g, st1_g, sw_l12, self.dev)
        st3_g = run_station3_things_order(eff_g, st1_g, st2_g, sw_l12, self.dev)
        st4_g0 = run_station4_thing_motion(eff_g, st1_g, st2_g, st3_g, sw_l12, self.dev)
        st4_gb = run_station4_thing_motion(eff_g, st1_g, st2_g, st3_g, sw_bs, self.dev)
        out_g0 = self.pipe.run(src_gap, 1, 0.4, preset="L12")
        out_gb = self.pipe.run(src_gap, 1, 0.4, preset="L12", overrides={"bend_smooth": True})

        self.assertGreater(float((st4_gb.motions[1].ma[:, 18:46, 26:36] - st4_g0.motions[1].ma[:, 18:46, 26:36]).norm(dim=0).max()), 0.20)
        self.assertTrue(torch.equal(st4_gb.motions[1].ma[:, :, 40:], st4_g0.motions[1].ma[:, :, 40:]))
        self.assertTrue(torch.equal(st4_gb.motions[1].mb[:, :, 40:], st4_g0.motions[1].mb[:, :, 40:]))
        self.assertTrue(torch.equal(out_gb.O[:, 92:], out_g0.O[:, 92:]))
        self.assertTrue(torch.equal(out_gb.C[:, :, 46:], out_g0.C[:, :, 46:]))

    def test_6_cache_invalidation_6b_6f_6n_bend_smooth_and_all_off_isolation(self):
        """StageCache.code_hash_up_to_station hashes opt6b_hook.py / stations/opt6b_referee.py / opt6_fold.py
        strictly when their switches are active (failing loudly if missing) and NEVER when all off."""
        import shutil

        _, sw_l12 = self.reg.resolve_preset("L12")
        _, sw_6b = self.reg.resolve_preset("L12", overrides={"opt6b_piece_checks": True})
        _, sw_6n = self.reg.resolve_preset("L12", overrides={"opt6n_borrow": True})
        _, sw_6f = self.reg.resolve_preset("L12", overrides={"opt6f_fold_rule": True})
        _, sw_bs = self.reg.resolve_preset("L12", overrides={"bend_smooth": True})

        with tempfile.TemporaryDirectory() as tmpdir:
            code_copy = os.path.join(tmpdir, "code")
            ext_copy = os.path.join(tmpdir, "setL_v5c")
            os.makedirs(os.path.join(code_copy, "stations"), exist_ok=True)
            os.makedirs(ext_copy, exist_ok=True)
            for fn in ("ops.py", "contracts.py", "settings.py", "settings.json", "ext_modules.py", "cache.py"):
                shutil.copy2(os.path.join(DJ_ROOT, fn), os.path.join(code_copy, fn))
            for fn in os.listdir(os.path.join(DJ_ROOT, "stations")):
                if fn.endswith(".py"):
                    shutil.copy2(os.path.join(DJ_ROOT, "stations", fn), os.path.join(code_copy, "stations", fn))
            for ep in (
                ext_modules.opt6_fold_module_path(),
                os.path.join(ext_modules.SETL_V5C_DIR, "opt1_checks.py"),
            ):
                shutil.copy2(ep, os.path.join(ext_copy, os.path.basename(ep)))
            opt6b_copy_p = os.path.join(code_copy, "stations", "opt6b_referee.py")

            old_v5c = ext_modules.SETL_V5C_DIR
            try:
                ext_modules.SETL_V5C_DIR = ext_copy
                cache = StageCache(self.reg, cache_dir=os.path.join(tmpdir, "cache"), enable_disk=True, code_root=code_copy)

                h_l12_0 = {st: cache.code_hash_up_to_station(st, sw_l12) for st in range(1, 8)}
                h_6b_0 = {st: cache.code_hash_up_to_station(st, sw_6b) for st in range(1, 8)}
                h_6n_0 = {st: cache.code_hash_up_to_station(st, sw_6n) for st in range(1, 8)}
                h_6f_0 = {st: cache.code_hash_up_to_station(st, sw_6f) for st in range(1, 8)}
                h_bs_0 = {st: cache.code_hash_up_to_station(st, sw_bs) for st in range(1, 8)}

                # 1. Edit opt6b_hook.py -> all-OFF L12 untouched (1..7); 6b/6n/6f invalidate 3..7; bend_smooth invalidates 4..7!
                hook_p = os.path.join(code_copy, "stations", "opt6b_hook.py")
                with open(hook_p, "a", encoding="utf-8") as fh:
                    fh.write("\n# sentinel-hook\n")
                for st in range(1, 8):
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_l12), h_l12_0[st])
                for st in (1, 2):
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_6b), h_6b_0[st])
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_6n), h_6n_0[st])
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_6f), h_6f_0[st])
                for st in range(3, 8):
                    self.assertNotEqual(cache.code_hash_up_to_station(st, sw_6b), h_6b_0[st])
                    self.assertNotEqual(cache.code_hash_up_to_station(st, sw_6n), h_6n_0[st])
                    self.assertNotEqual(cache.code_hash_up_to_station(st, sw_6f), h_6f_0[st])
                for st in (1, 2, 3):
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_bs), h_bs_0[st])
                for st in range(4, 8):
                    self.assertNotEqual(cache.code_hash_up_to_station(st, sw_bs), h_bs_0[st])

                # 2. Edit 6b module -> L12, 6f, bend_smooth ALL untouched; 6b & 6n invalidate 3..7!
                h_6b_1 = {st: cache.code_hash_up_to_station(st, sw_6b) for st in range(1, 8)}
                h_6n_1 = {st: cache.code_hash_up_to_station(st, sw_6n) for st in range(1, 8)}
                h_6f_1 = {st: cache.code_hash_up_to_station(st, sw_6f) for st in range(1, 8)}
                h_bs_1 = {st: cache.code_hash_up_to_station(st, sw_bs) for st in range(1, 8)}
                with open(opt6b_copy_p, "a", encoding="utf-8") as fh:
                    fh.write("\n# sentinel-6b\n")
                for st in range(1, 8):
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_l12), h_l12_0[st])
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_6f), h_6f_1[st])
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_bs), h_bs_1[st])
                for st in (1, 2):
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_6b), h_6b_1[st])
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_6n), h_6n_1[st])
                for st in range(3, 8):
                    self.assertNotEqual(cache.code_hash_up_to_station(st, sw_6b), h_6b_1[st])
                    self.assertNotEqual(cache.code_hash_up_to_station(st, sw_6n), h_6n_1[st])

                # 3. Edit opt6_fold.py -> L12, 6b, 6n untouched; 6f invalidates 3..7 (incl. 6..7); bend_smooth invalidates 4..7!
                h_6b_2 = {st: cache.code_hash_up_to_station(st, sw_6b) for st in range(1, 8)}
                with open(ext_modules.opt6_fold_module_path(), "a", encoding="utf-8") as fh:
                    fh.write("\n# sentinel-6f\n")
                for st in range(1, 8):
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_l12), h_l12_0[st])
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_6b), h_6b_2[st])
                for st in (1, 2):
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_6f), h_6f_1[st])
                for st in range(3, 8):
                    self.assertNotEqual(cache.code_hash_up_to_station(st, sw_6f), h_6f_1[st])
                for st in (1, 2, 3):
                    self.assertEqual(cache.code_hash_up_to_station(st, sw_bs), h_bs_1[st])
                for st in range(4, 8):
                    self.assertNotEqual(cache.code_hash_up_to_station(st, sw_bs), h_bs_1[st])

                # 4. Pipeline StageCache reuse: L12 -> bend_smooth=True reuses cached Stations 1..3!
                src_f, _ = self._make_face_bend_source()
                pipe_c = DejudderPipeline(registry=self.reg, cache=cache, device=self.dev)
                pipe_c.run(src_f, 1, 0.4, preset="L12", case_key="bend_cache_case")
                r_bs_c = pipe_c.run(src_f, 1, 0.4, preset="L12", overrides={"bend_smooth": True}, case_key="bend_cache_case")
                self.assertEqual([r_bs_c.station_cache_hit[i] for i in range(1, 8)], [True, True, True, False, False, False, False])

                # 5. Loud FileNotFoundError when active file is missing (never fails when all off!)
                os.remove(opt6b_copy_p)
                os.remove(ext_modules.opt6_fold_module_path())
                os.remove(hook_p)
                self.assertEqual(cache.code_hash_up_to_station(7, sw_l12), h_l12_0[7])
                with self.assertRaises(FileNotFoundError):
                    cache.code_hash_up_to_station(3, sw_6b)
                with self.assertRaises(FileNotFoundError):
                    cache.code_hash_up_to_station(4, sw_bs)
                with self.assertRaises(FileNotFoundError):
                    cache.code_hash_up_to_station(6, sw_6f)
            finally:
                ext_modules.SETL_V5C_DIR = old_v5c

    def test_7_cache_st4_st5_invalidation_and_float_knobs(self):
        """Red-green proof for Blind Audit MUST-FIX #1 (Station 4/5 code edits invalidate Station 3/4
        for 6b/6n/6f while leaving all-OFF L12 untouched) and companion float knob cache invalidation."""
        import shutil

        _, sw_l12 = self.reg.resolve_preset("L12")
        _, sw_6b = self.reg.resolve_preset("L12", overrides={"opt6b_piece_checks": True})
        _, sw_6n = self.reg.resolve_preset("L12", overrides={"opt6n_borrow": True})
        _, sw_6f = self.reg.resolve_preset("L12", overrides={"opt6f_fold_rule": True})
        _, sw_bs = self.reg.resolve_preset("L12", overrides={"bend_smooth": True})

        with tempfile.TemporaryDirectory() as tmpdir:
            code_copy = os.path.join(tmpdir, "code")
            os.makedirs(os.path.join(code_copy, "stations"), exist_ok=True)
            for fn in ("ops.py", "contracts.py", "settings.py", "settings.json", "ext_modules.py", "cache.py"):
                shutil.copy2(os.path.join(DJ_ROOT, fn), os.path.join(code_copy, fn))
            for fn in os.listdir(os.path.join(DJ_ROOT, "stations")):
                if fn.endswith(".py"):
                    shutil.copy2(os.path.join(DJ_ROOT, "stations", fn), os.path.join(code_copy, "stations", fn))

            cache = StageCache(self.reg, cache_dir=os.path.join(tmpdir, "c_hash"), enable_disk=True, code_root=code_copy)

            # --- MUST-FIX #1A: Edit station4_thing_motion.py -> invalidates St 3..7 for 6b/6n, leaves L12 St 1..3 unchanged ---
            h_l12_0 = {st: cache.code_hash_up_to_station(st, sw_l12) for st in range(1, 8)}
            h_6b_0 = {st: cache.code_hash_up_to_station(st, sw_6b) for st in range(1, 8)}
            h_6n_0 = {st: cache.code_hash_up_to_station(st, sw_6n) for st in range(1, 8)}
            h_6f_0 = {st: cache.code_hash_up_to_station(st, sw_6f) for st in range(1, 8)}
            h_bs_0 = {st: cache.code_hash_up_to_station(st, sw_bs) for st in range(1, 8)}

            st4_p = os.path.join(code_copy, "stations", "station4_thing_motion.py")
            with open(st4_p, "a", encoding="utf-8") as fh:
                fh.write("\n# sentinel-st4-edit\n")

            for st in (1, 2, 3):
                self.assertEqual(cache.code_hash_up_to_station(st, sw_l12), h_l12_0[st], f"L12 st={st} unexpectedly changed!")
                self.assertEqual(cache.code_hash_up_to_station(st, sw_6f), h_6f_0[st], f"6f st={st} unexpectedly changed!")
                self.assertEqual(cache.code_hash_up_to_station(st, sw_bs), h_bs_0[st], f"bend_smooth st={st} unexpectedly changed!")
            for st in (1, 2):
                self.assertEqual(cache.code_hash_up_to_station(st, sw_6b), h_6b_0[st])
                self.assertEqual(cache.code_hash_up_to_station(st, sw_6n), h_6n_0[st])
            for st in range(3, 8):
                self.assertNotEqual(cache.code_hash_up_to_station(st, sw_6b), h_6b_0[st], f"6b st={st} stale after st4 edit!")
                self.assertNotEqual(cache.code_hash_up_to_station(st, sw_6n), h_6n_0[st], f"6n st={st} stale after st4 edit!")
            for st in range(4, 8):
                self.assertNotEqual(cache.code_hash_up_to_station(st, sw_l12), h_l12_0[st])
                self.assertNotEqual(cache.code_hash_up_to_station(st, sw_6f), h_6f_0[st])
                self.assertNotEqual(cache.code_hash_up_to_station(st, sw_bs), h_bs_0[st])

            # --- MUST-FIX #1B: Edit station5_background.py -> invalidates St 3..7 for 6b/6n/6f, leaves L12 St 1..4 unchanged ---
            h_l12_1 = {st: cache.code_hash_up_to_station(st, sw_l12) for st in range(1, 8)}
            h_6b_1 = {st: cache.code_hash_up_to_station(st, sw_6b) for st in range(1, 8)}
            h_6n_1 = {st: cache.code_hash_up_to_station(st, sw_6n) for st in range(1, 8)}
            h_6f_1 = {st: cache.code_hash_up_to_station(st, sw_6f) for st in range(1, 8)}
            h_bs_1 = {st: cache.code_hash_up_to_station(st, sw_bs) for st in range(1, 8)}

            st5_p = os.path.join(code_copy, "stations", "station5_background.py")
            with open(st5_p, "a", encoding="utf-8") as fh:
                fh.write("\n# sentinel-st5-edit\n")

            for st in (1, 2, 3, 4):
                self.assertEqual(cache.code_hash_up_to_station(st, sw_l12), h_l12_1[st], f"L12 st={st} unexpectedly changed!")
                self.assertEqual(cache.code_hash_up_to_station(st, sw_bs), h_bs_1[st], f"bend_smooth st={st} unexpectedly changed!")
            for st in (1, 2):
                self.assertEqual(cache.code_hash_up_to_station(st, sw_6b), h_6b_1[st])
                self.assertEqual(cache.code_hash_up_to_station(st, sw_6n), h_6n_1[st])
                self.assertEqual(cache.code_hash_up_to_station(st, sw_6f), h_6f_1[st])
            for st in range(3, 8):
                self.assertNotEqual(cache.code_hash_up_to_station(st, sw_6b), h_6b_1[st], f"6b st={st} stale after st5 edit!")
                self.assertNotEqual(cache.code_hash_up_to_station(st, sw_6n), h_6n_1[st], f"6n st={st} stale after st5 edit!")
                self.assertNotEqual(cache.code_hash_up_to_station(st, sw_6f), h_6f_1[st], f"6f st={st} stale after st5 edit!")
            for st in range(5, 8):
                self.assertNotEqual(cache.code_hash_up_to_station(st, sw_l12), h_l12_1[st])
                self.assertNotEqual(cache.code_hash_up_to_station(st, sw_bs), h_bs_1[st])

            # --- Companion float knob cache key invalidation ---
            knob_checks = (
                ("opt6b_scale", 1.3, 3),
                ("opt6f_scale", 1.3, 3),
                ("opt6n_thr", 0.65, 3),
                ("bend_smooth_scale", 1.3, 4),
            )
            for knob_name, knob_val, owner_st in knob_checks:
                _, sw_k = self.reg.resolve_preset("L12", overrides={knob_name: knob_val})
                for st in range(1, owner_st):
                    self.assertEqual(
                        cache.stage_hash("k_case", st, sw_k),
                        cache.stage_hash("k_case", st, sw_l12),
                        f"Changing {knob_name} unexpectedly changed stage_hash at st={st} < {owner_st}",
                    )
                for st in range(owner_st, 8):
                    self.assertNotEqual(
                        cache.stage_hash("k_case", st, sw_k),
                        cache.stage_hash("k_case", st, sw_l12),
                        f"Changing {knob_name} did not invalidate stage_hash at st={st} >= {owner_st}",
                    )

    def test_8_cold_process_hook_hash_cache_hit(self):
        """Red-green proof for Blind Audit MUST-FIX #2: cold-process Run #1 -> Run #2 (and a second
        cold process reading the same disk cache) achieves 100% cache hit with identical code hashes,
        while all-OFF L12 leaves hooks completely unloaded."""
        import stations.station3_things_order as st3_mod
        import stations.station4_thing_motion as st4_mod

        _, sw_l12 = self.reg.resolve_preset("L12")
        src_cold, _ = self._make_face_bend_source()
        saved_s3 = dict(st3_mod.STATION3_HOOKS)
        saved_s4 = dict(st4_mod.STATION4_HOOKS)
        with tempfile.TemporaryDirectory() as tmpdir:
            try:
                for label, ov in (
                    ("cold_6b", {"opt6b_piece_checks": True}),
                    ("cold_bs", {"bend_smooth": True}),
                ):
                    for k_h in st3_mod.STATION3_HOOKS:
                        st3_mod.STATION3_HOOKS[k_h] = None
                    for k_h in st4_mod.STATION4_HOOKS:
                        st4_mod.STATION4_HOOKS[k_h] = None

                    cdir = os.path.join(tmpdir, f"cache_{label}")
                    c_run = StageCache(self.reg, cache_dir=cdir, enable_disk=True)

                    # All-OFF L12 code hash MUST leave hooks completely unloaded (None)!
                    _ = [c_run.code_hash_up_to_station(st, sw_l12) for st in range(1, 8)]
                    self.assertTrue(all(v is None for v in st3_mod.STATION3_HOOKS.values()))
                    self.assertTrue(all(v is None for v in st4_mod.STATION4_HOOKS.values()))

                    _, sw_ov = self.reg.resolve_preset("L12", overrides=ov)
                    pipe_cold = DejudderPipeline(registry=self.reg, cache=c_run, device=self.dev)
                    out1 = pipe_cold.run(src_cold, 1, 0.4, preset="L12", overrides=ov, case_key=label)
                    h_after_r1 = {st: c_run.code_hash_up_to_station(st, sw_ov) for st in range(1, 8)}
                    out2 = pipe_cold.run(src_cold, 1, 0.4, preset="L12", overrides=ov, case_key=label)
                    h_after_r2 = {st: c_run.code_hash_up_to_station(st, sw_ov) for st in range(1, 8)}

                    self.assertEqual(h_after_r1, h_after_r2, f"{label}: code hashes drifted between Run #1 and Run #2!")
                    self.assertEqual(
                        [out1.station_cache_hit[i] for i in range(1, 8)],
                        [False] * 7,
                        f"{label}: expected Run #1 cold misses",
                    )
                    self.assertEqual(
                        [out2.station_cache_hit[i] for i in range(1, 8)],
                        [True] * 7,
                        f"{label}: Run #2 missed cache (got {out2.station_cache_hit})!",
                    )
                    self.assertTrue(torch.equal(out1.O, out2.O))
                    self.assertTrue(torch.equal(out1.C, out2.C))

                    # Second cold-process simulation (empty RAM + cleared hooks, same disk cache_dir):
                    # Disk stages 1..5 MUST all be 100% cache hits!
                    for k_h in st3_mod.STATION3_HOOKS:
                        st3_mod.STATION3_HOOKS[k_h] = None
                    for k_h in st4_mod.STATION4_HOOKS:
                        st4_mod.STATION4_HOOKS[k_h] = None
                    c_cold2 = StageCache(self.reg, cache_dir=cdir, enable_disk=True)
                    pipe_cold2 = DejudderPipeline(registry=self.reg, cache=c_cold2, device=self.dev)
                    out3 = pipe_cold2.run(src_cold, 1, 0.4, preset="L12", overrides=ov, case_key=label)
                    self.assertEqual(
                        [out3.station_cache_hit[i] for i in range(1, 6)],
                        [True] * 5,
                        f"{label}: second cold process missed disk cache (got {out3.station_cache_hit})!",
                    )
                    self.assertTrue(torch.equal(out1.O, out3.O))
            finally:
                st3_mod.STATION3_HOOKS.update(saved_s3)
                st4_mod.STATION4_HOOKS.update(saved_s4)

    def test_9_all_four_switches_combined_and_opt6n_standalone_and_autoload_error_narrowing(self):
        """Verify: (a) all 4 switches (6b + 6n + 6f + bend_smooth) + opt2_black_bar run cleanly together,
        (b) opt6n_borrow=True standalone (opt6b_piece_checks=False) skips Rule 2 while running borrow cleanly,
        (c) autoloaders re-raise transitive ModuleNotFoundError loudly instead of swallowing it."""
        import sys
        import stations.station3_things_order as st3_mod
        import stations.station4_thing_motion as st4_mod

        # --- (A) Combined all-4 switches (+ opt2_black_bar) in a single pipe.run() ---
        src_face, _ = self._make_face_bend_source()
        ov_all4 = {
            "opt6b_piece_checks": True,
            "opt6n_borrow": True,
            "opt6f_fold_rule": True,
            "bend_smooth": True,
            "opt2_black_bar": True,
        }
        out_all4 = self.pipe.run(src_face, 1, 0.4, preset="L12", overrides=ov_all4)
        self.assertTrue(torch.isfinite(out_all4.O).all())
        self.assertTrue(torch.isfinite(out_all4.C).all())
        self.assertTrue(torch.isfinite(out_all4.motion_a_half).all())
        self.assertTrue(torch.isfinite(out_all4.motion_b_half).all())
        self.assertGreaterEqual(out_all4.would_need_fallback_pct, 0.0)
        self.assertLessEqual(out_all4.would_need_fallback_pct, 100.0)
        self.assertIn("opt6_fold_stats", out_all4.diagnostics["draw"])

        # Also inspect Station 3 & 4 diagnostics explicitly to verify ordering & non-duplication
        _, sw_all4 = self.reg.resolve_preset("L12", overrides=ov_all4)
        st1_a, eff_a = run_station1_time(src_face, 1, 0.4, sw_all4)
        st2_a = run_station2_motion_in(eff_a, st1_a, sw_all4, self.dev)
        st3_a = run_station3_things_order(eff_a, st1_a, st2_a, sw_all4, self.dev)
        st4_a = run_station4_thing_motion(eff_a, st1_a, st2_a, st3_a, sw_all4, self.dev)
        self.assertIn("opt6b_piece_checks", st3_a.hook_diagnostics)
        self.assertEqual(st3_a.hook_diagnostics["opt6n_borrow"], {"bundled_with_opt6b": True})
        self.assertIn("opt6f_fold_rule", st3_a.hook_diagnostics)
        self.assertIn("bend_smooth", st4_a.hook_diagnostics)
        self.assertGreater(st4_a.hook_diagnostics["bend_smooth"]["n_changed_half_A"], 0)

        # --- (B) opt6n_borrow=True STANDALONE (opt6b_piece_checks=False): skips Rule 2, runs borrow ---
        _, sw_6n_only = self.reg.resolve_preset("L12", overrides={"opt6b_piece_checks": False, "opt6n_borrow": True})
        # 1. Sandwiched occluded white post IS rescued by standalone opt6n_borrow (Rule 3 borrow runs!)
        src_post, _ = self._make_sandwiched_post_source()
        st1_s, eff_s = run_station1_time(src_post, 1, 0.5, sw_6n_only)
        st2_s = run_station2_motion_in(eff_s, st1_s, sw_6n_only, self.dev)
        st3_s = run_station3_things_order(eff_s, st1_s, st2_s, sw_6n_only, self.dev)
        stats_6n_s = st3_s.hook_diagnostics["opt6n_borrow"]["opt6b_stats"]
        self.assertEqual(stats_6n_s["changed_rule2_total"], 0, "Standalone 6n must NOT execute Rule 2!")
        self.assertGreaterEqual(
            stats_6n_s["changed_rule3_borrow_total"],
            1,
            f"Standalone 6n did not borrow-rescue sandwiched post: stats={stats_6n_s}",
        )
        out_6n_s = self.pipe.run(src_post, 1, 0.5, preset="L12", overrides={"opt6n_borrow": True})
        self.assertLess(float(out_6n_s.O[40:88, 97:105].mean()), 580.0)
        self.assertGreater(float(out_6n_s.O[40:88, 85:93].mean()), 850.0)

        # 2. Visible stationary post (requires Rule 2, NOT occluded) is NOT changed by standalone opt6n_borrow!
        H2, W2 = 64, 112
        HC2, WC2 = H2 // 4, W2 // 4
        Y_bg2, U_bg2 = _make_textured_bg_4k(H2, W2, seed=196)
        wa2 = torch.zeros((2, HC2, WC2), dtype=torch.float32)
        cams2 = {i: (wa2.clone(), wa2.clone()) for i in range(3)}
        post_h = torch.zeros((H2, W2), dtype=torch.bool)
        post_h[18:48, 38:52] = True
        frames_p, omaps_p = [], {}
        for t_i in range(4):
            dt = t_i - 1
            Y_t = Y_bg2.clone()
            Y_t[12:116, 76:104] = 935.0
            rx0, rx1 = max(0, 30 + 24 * dt), min(W2, 82 + 24 * dt)
            rid_h = torch.zeros((H2, W2), dtype=torch.bool)
            rid_h[12:54, rx0:rx1] = True
            rid_vis_h = rid_h & (~post_h) if t_i == 1 else rid_h
            Y_t = torch.where(ops.u2(rid_vis_h), torch.full_like(Y_t, 440.0), Y_t)
            frames_p.append((Y_t, U_bg2.clone()))
            va = torch.zeros((2, H2, W2), dtype=torch.float32)
            va[0, rid_vis_h] = 24.0
            ej = torch.full((H2, W2), 3.0, dtype=torch.float32)
            if t_i == 1:
                ej[post_h] = 280.0
            omaps_p[t_i] = _make_stored_owner_dict(
                va,
                ej=ej,
                sc=12.0,
                extra_cands=[torch.stack([torch.full((HC2, WC2), 24.0), torch.zeros((HC2, WC2))])],
            )
        src_vis_only = _StoredOwnerMapSource(frames_p, omaps_p, cams2, source_id="syn_vis_post_6n_standalone")
        st1_v, eff_v = run_station1_time(src_vis_only, 1, 0.5, sw_6n_only)
        st2_v = run_station2_motion_in(eff_v, st1_v, sw_6n_only, self.dev)
        st3_v = run_station3_things_order(eff_v, st1_v, st2_v, sw_6n_only, self.dev)
        stats_v = st3_v.hook_diagnostics["opt6n_borrow"]["opt6b_stats"]
        self.assertEqual(stats_v["changed_rule2_total"], 0, f"Standalone 6n ran Rule 2 on visible post: {stats_v}")
        self.assertGreater(
            float(st3_v.cuts_final[1].fg[post_h].float().mean()),
            0.90,
            "Standalone 6n (opt6b=False) wrongly stole visible post out of fg!",
        )

        # --- (B2) Pass-2 Audit MUST-FIX #1 red-green regression: 6b + 6f BOTH modify frame 1 ---
        # Left half: stationary white post inside moving dark rider (6b reclassifies post to scene -> sets override_ba/bb).
        # Right half: equal-colour moving sheet eroded by Cut.fix (6f restores it -> did_rest=True -> MUST clear
        # stale override_ba/bb so Station 5 recomputes ba/bb from the updated cut_f.zone!).
        Hb, Wb = 64, 160
        HCb, WCb = Hb // 4, Wb // 4
        Y_bg_c, U_bg_c = _make_textured_bg_4k(Hb, Wb, seed=211)
        # High-contrast static background texture on right half so Cut.fix sees st > 1 & D < 1 -> erodes
        # the moving equal-colour sheet, while 6f's colour-blind motion-break carry restores it!
        y4_c, x4_c = torch.meshgrid(
            torch.arange(2 * Hb, dtype=torch.float32),
            torch.arange(2 * Wb, dtype=torch.float32),
            indexing="ij",
        )
        Y_bg_c[:, 2 * 102 :] = (
            520.0 + 220.0 * torch.sin(x4_c[:, 2 * 102 :] * 0.45) * torch.cos(y4_c[:, 2 * 102 :] * 0.41)
        ).clamp(120.0, 920.0)
        wab = torch.zeros((2, HCb, WCb), dtype=torch.float32)
        cams_c = {i: (wab.clone(), wab.clone()) for i in range(3)}
        post_c_h = torch.zeros((Hb, Wb), dtype=torch.bool)
        post_c_h[18:48, 34:48] = True
        eq_sheet_A_h = torch.zeros((Hb, Wb), dtype=torch.bool)
        eq_sheet_A_h[14:50, 116:136] = True
        frames_c, omaps_c = [], {}
        cands_c = [
            torch.stack([torch.full((HCb, WCb), 24.0), torch.zeros((HCb, WCb))]),
            torch.stack([torch.full((HCb, WCb), 12.0), torch.zeros((HCb, WCb))]),
        ]
        for t_i in range(4):
            dt = t_i - 1
            Y_t = Y_bg_c.clone()
            Y_t[12:116, 68:96] = 935.0  # stationary vertical white post [34:48] half-res
            rx0, rx1 = max(0, 26 + 24 * dt), min(100, 78 + 24 * dt)
            rid_h = torch.zeros((Hb, Wb), dtype=torch.bool)
            rid_h[12:54, rx0:rx1] = True
            rid_vis_h = rid_h & (~post_c_h) if t_i == 1 else rid_h
            Y_t = torch.where(ops.u2(rid_vis_h), torch.full_like(Y_t, 440.0), Y_t)
            frames_c.append((Y_t, U_bg_c.clone()))
            va = torch.zeros((2, Hb, Wb), dtype=torch.float32)
            # Subtle background velocity ONLY on top-left strip (away from right-half equal-colour sheet
            # where static background must stay va=0 so D<1 in Cut.fix!) so even=2 vs even=4 ba differs cleanly!
            va[0, 2:10, 4:30] = 0.3
            va[0, rid_vis_h] = 24.0
            sx0, sx1 = max(104, 116 + 12 * dt), min(Wb, 136 + 12 * dt)
            va[0, 14:50, sx0:sx1] = 12.0  # equal-colour moving sheet on right half
            ej = torch.full((Hb, Wb), 3.0, dtype=torch.float32)
            if t_i == 1:
                ej[post_c_h] = 280.0
            omaps_c[t_i] = _make_stored_owner_dict(va, ej=ej, sc=12.0, q_val=0.8, extra_cands=cands_c)

        src_6b_6f = _StoredOwnerMapSource(frames_c, omaps_c, cams_c, source_id="syn_6b_plus_6f_same_frame")
        _, sw_6b_only = self.reg.resolve_preset("L12", overrides={"opt6b_piece_checks": True})
        _, sw_6b_6f = self.reg.resolve_preset(
            "L12", overrides={"opt6b_piece_checks": True, "opt6f_fold_rule": True}
        )
        st1_c, eff_c = run_station1_time(src_6b_6f, 1, 0.5, sw_6b_6f)
        st2_c = run_station2_motion_in(eff_c, st1_c, sw_6b_6f, self.dev)
        st3_c_6b = run_station3_things_order(eff_c, st1_c, st2_c, sw_6b_only, self.dev)
        # Prerequisite: 6b alone changes frame 1 and sets non-None override_ba/bb, while Cut.fix eroded eq_sheet_A_h!
        self.assertIsNotNone(st3_c_6b.cuts_final[1].override_ba, "Fixture prerequisite: 6b alone must set override_ba!")
        self.assertIsNotNone(st3_c_6b.cuts_final[1].override_bb, "Fixture prerequisite: 6b alone must set override_bb!")
        self.assertLess(
            float(st3_c_6b.cuts_final[1].fg[eq_sheet_A_h].float().mean()),
            0.15,
            "Fixture prerequisite: Cut.fix must erode equal-colour sheet before 6f runs!",
        )
        st3_c_both = run_station3_things_order(eff_c, st1_c, st2_c, sw_6b_6f, self.dev)
        self.assertTrue(
            bool(st3_c_both.hook_diagnostics["opt6f_fold_rule"].get("eq_colour_restored_A", False)),
            f"Fixture prerequisite: 6f must restore equal-colour sheet on frame A: {st3_c_both.hook_diagnostics['opt6f_fold_rule']}",
        )
        self.assertGreater(float(st3_c_both.cuts_final[1].fg[eq_sheet_A_h].float().mean()), 0.85)
        self.assertLess(float(st3_c_both.cuts_final[1].fg[post_c_h].float().mean()), 0.15)
        # Pass-2 Audit MUST-FIX #1 proof: override_ba/bb MUST be cleared to None so Station 5 recomputes from updated zone!
        self.assertIsNone(
            st3_c_both.cuts_final[1].override_ba,
            "Stale pre-6f override_ba survived after 6f restored equal-colour foreground!",
        )
        self.assertIsNone(
            st3_c_both.cuts_final[1].override_bb,
            "Stale pre-6f override_bb survived after 6f restored equal-colour foreground!",
        )
        st5_c_both = run_station5_background(eff_c, st1_c, st2_c, st3_c_both, sw_6b_6f, self.dev)
        # Verify Station 5 recomputed ba_k/bb_k directly from updated cut_f.zone (not stale pre-6f override_ba!)
        from stations.station5_background import _bg_motion_for_cut

        ref_ba, ref_bb, _ = _bg_motion_for_cut(st3_c_both.cuts_final[1], None, dict(ops.PLAIN_D0))
        self.assertTrue(torch.equal(st5_c_both.ba_k, ref_ba))
        self.assertTrue(torch.equal(st5_c_both.bb_k, ref_bb))
        self.assertFalse(
            torch.equal(st5_c_both.ba_k, st3_c_6b.cuts_final[1].override_ba),
            "Station 5 ba_k unexpectedly matched stale pre-6f override_ba!",
        )

        # --- (C) Narrowed ModuleNotFoundError in autoloaders re-raises broken transitive imports loudly ---
        import builtins

        saved_s3 = dict(st3_mod.STATION3_HOOKS)
        saved_s4 = dict(st4_mod.STATION4_HOOKS)
        orig_import = builtins.__import__
        saved_mod = sys.modules.pop("stations.opt6b_hook", None)
        try:
            for k_h in st3_mod.STATION3_HOOKS:
                st3_mod.STATION3_HOOKS[k_h] = None
            for k_h in st4_mod.STATION4_HOOKS:
                st4_mod.STATION4_HOOKS[k_h] = None

            def _broken_transitive_import(name, *args, **kwargs):
                if name == "stations.opt6b_hook":
                    raise ModuleNotFoundError("No module named 'broken_transitive_dep'", name="broken_transitive_dep")
                return orig_import(name, *args, **kwargs)

            builtins.__import__ = _broken_transitive_import
            with self.assertRaises(ModuleNotFoundError) as cm3:
                st3_mod._try_autoload_opt6b_hook()
            self.assertEqual(cm3.exception.name, "broken_transitive_dep")
            with self.assertRaises(ModuleNotFoundError) as cm4:
                st4_mod._try_autoload_station4_hooks()
            self.assertEqual(cm4.exception.name, "broken_transitive_dep")

            # Negative control: genuinely missing stations.opt6b_hook still returns cleanly without raising
            def _missing_opt6b_hook(name, *args, **kwargs):
                if name == "stations.opt6b_hook":
                    raise ModuleNotFoundError("No module named 'stations.opt6b_hook'", name="stations.opt6b_hook")
                return orig_import(name, *args, **kwargs)

            builtins.__import__ = _missing_opt6b_hook
            st3_mod._try_autoload_opt6b_hook()
            st4_mod._try_autoload_station4_hooks()
        finally:
            builtins.__import__ = orig_import
            if saved_mod is not None:
                sys.modules["stations.opt6b_hook"] = saved_mod
            st3_mod.STATION3_HOOKS.update(saved_s3)
            st4_mod.STATION4_HOOKS.update(saved_s4)


if __name__ == "__main__":
    unittest.main(verbosity=2)
