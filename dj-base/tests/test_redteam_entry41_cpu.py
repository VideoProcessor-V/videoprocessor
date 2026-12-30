"""Cross-Model Independent Adversarial Red-Team CPU Suite for Entry #41 (`dj-base`).

Covers ALL 4 Entry #41 items strictly on CPU (zero GPU / CUDA, zero bytecode files):
  - Item 1a: `L12_repaired` mirrored (`s > 0.5`) & `REPAIR_TAG_THING_PREFIX` / `T_v5` vs `T2_v5` wiring
  - Item 1b: Mirrored metric discrepancy (`select_judder_reference_idx`, `score_picture_dual_ref`)
  - Item 3A: Option 5 `ReadySetGo_362` bright sliver & foreground-envelope decontamination clamp
  - Item 3B: Outline-cut ablation (`run_station6_drawing(..., ablate_no_fullsize_cut=...)`)

Every test calls real production functions/classes (`datasets.RaceCutoutSource`,
`stations.station1_time.run_station1_time`, `stations.station2_motion_in.run_station2_motion_in`,
`stations.station6_drawing.run_station6_drawing`, `stations.pipeline.DejudderPipeline`,
`ext_modules.load_opt5`, `ext_modules.opt5_module_path`, `metrics.score_picture`,
`metrics.select_judder_reference_idx`, `metrics.score_picture_dual_ref`) with in-test
naive / pre-fix negative controls on the exact same inputs.
"""
from __future__ import annotations

import copy
import importlib.util
import os
import sys
import unittest
from typing import Any, Dict, List, Optional, Tuple

# Enforce pure CPU and zero .pyc / __pycache__ BEFORE importing torch or dj-base modules.
os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["ME_DEV"] = "cpu"
sys.dont_write_bytecode = True

DJ_BASE_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if DJ_BASE_ROOT not in sys.path:
    sys.path.insert(0, DJ_BASE_ROOT)

import torch
import torch.nn.functional as Fn

torch.set_num_threads(1)

import contracts
import datasets
import ext_modules
import metrics
import ops
from settings import load_registry
from stations.pipeline import DejudderPipeline
from stations.station1_time import build_effective_source, run_station1_time
from stations.station2_motion_in import run_station2_motion_in
from stations.station3_things_order import run_station3_things_order
from stations.station4_thing_motion import run_station4_thing_motion
from stations.station5_background import run_station5_background
from stations.station6_drawing import run_station6_drawing

CPU = torch.device("cpu")
_EXT_FIXTURES_ROOT = os.environ.get("DJ_BASE_EXTERNAL_FIXTURES", "").strip()
PREFIX_OPT5_PATH = os.path.join(_EXT_FIXTURES_ROOT, "layers-options", "setL_v5c", "opt5_rim.py") if _EXT_FIXTURES_ROOT else os.path.join("layers-options", "setL_v5c", "opt5_rim.py")
EXPECTED_PATCHED_OPT5_PATH = os.path.join(DJ_BASE_ROOT, "stations", "opt5_rim.py")
FROZEN_M_PLUG_PATH = os.path.join(_EXT_FIXTURES_ROOT, "soft", "repair", "frozen_M", "plug.py") if _EXT_FIXTURES_ROOT else os.path.join("soft", "repair", "frozen_M", "plug.py")
FLD_DIR = os.path.join(_EXT_FIXTURES_ROOT, "soft", "repair", "fld") if _EXT_FIXTURES_ROOT else os.path.join("soft", "repair", "fld")


def _load_readonly_module(unique_name: str, file_path: str) -> Any:
    if unique_name in sys.modules:
        return sys.modules[unique_name]
    spec = importlib.util.spec_from_file_location(unique_name, file_path)
    if spec is None or spec.loader is None:
        raise ImportError(f"Could not load read-only module at {file_path}")
    mod = importlib.util.module_from_spec(spec)
    sys.modules[unique_name] = mod
    spec.loader.exec_module(mod)
    return mod


def _load_prefix_opt5() -> Any:
    return _load_readonly_module("_rt_entry41_prefix_opt5_rim", PREFIX_OPT5_PATH)


def _load_frozen_m_plug() -> Any:
    return _load_readonly_module("_rt_entry41_frozen_m_plug", FROZEN_M_PLUG_PATH)


def _race_spec(manifest: Dict[str, Any], race_id: str) -> Dict[str, Any]:
    for r in manifest["full"]["races"]:
        if r["id"] == race_id:
            return r
    raise KeyError(f"Race {race_id!r} not found in manifest")


def _make_textured_plane(H: int, W: int, seed: int = 7, base_y: float = 240.0) -> Tuple[torch.Tensor, torch.Tensor]:
    gen = torch.Generator(device="cpu").manual_seed(seed)
    y4, x4 = torch.meshgrid(
        torch.arange(2 * H, dtype=torch.float32),
        torch.arange(2 * W, dtype=torch.float32),
        indexing="ij",
    )
    tex = 40.0 * torch.sin(x4 * 0.37 + 0.15) + 32.0 * torch.cos(y4 * 0.31 - 0.25)
    grain = (torch.rand((2 * H, 2 * W), generator=gen) - 0.5) * 14.0
    Y = (base_y + tex + grain).clamp(80.0, 900.0)
    yh, xh = torch.meshgrid(
        torch.arange(H, dtype=torch.float32),
        torch.arange(W, dtype=torch.float32),
        indexing="ij",
    )
    U = (485.0 + 20.0 * torch.sin(xh * 0.29)).clamp(128.0, 896.0)
    V = (535.0 + 20.0 * torch.cos(yh * 0.27)).clamp(128.0, 896.0)
    return Y, torch.stack([U, V], dim=0)


def _make_moving_rect_sequence(
    H: int = 24,
    W: int = 32,
    n_frames: int = 4,
    vx_half: float = 2.0,
    vy_half: float = 0.0,
    rect_h: int = 12,
    rect_w: int = 14,
    x0_start: int = 6,
    y0_start: int = 6,
) -> Tuple[List[Tuple[torch.Tensor, torch.Tensor]], Dict[int, Tuple[torch.Tensor, torch.Tensor]], List[torch.Tensor]]:
    """Build compact synthetic sequence with a crisp high-contrast moving rectangle and exact raw cell fields."""
    assert rect_h >= 10 and rect_w >= 12
    HC, WC = H // 4, W // 4
    bg_Y, bg_UV = _make_textured_plane(H, W, seed=101, base_y=220.0)
    fg_Y, fg_UV = _make_textured_plane(rect_h, rect_w, seed=202, base_y=700.0)
    # Give foreground distinct chroma so colour scoring & outline pull see strong separation.
    fg_UV[0] = 360.0
    fg_UV[1] = 690.0

    frames: List[Tuple[torch.Tensor, torch.Tensor]] = []
    masks_h: List[torch.Tensor] = []
    for t in range(n_frames):
        Y = bg_Y.clone()
        UV = bg_UV.clone()
        mh = torch.zeros((H, W), dtype=torch.bool)
        x0 = int(round(x0_start + t * vx_half))
        y0 = int(round(y0_start + t * vy_half))
        x1 = min(W, x0 + rect_w)
        y1 = min(H, y0 + rect_h)
        sx0, sy0 = max(0, -x0), max(0, -y0)
        dx0, dy0 = max(0, x0), max(0, y0)
        pw, ph = x1 - dx0, y1 - dy0
        if pw > 0 and ph > 0:
            UV[:, dy0 : dy0 + ph, dx0 : dx0 + pw] = fg_UV[:, sy0 : sy0 + ph, sx0 : sx0 + pw]
            Y[2 * dy0 : 2 * (dy0 + ph), 2 * dx0 : 2 * (dx0 + pw)] = fg_Y[
                2 * sy0 : 2 * (sy0 + ph), 2 * sx0 : 2 * (sx0 + pw)
            ]
            mh[dy0 : dy0 + ph, dx0 : dx0 + pw] = True
        frames.append((Y, UV))
        masks_h.append(mh)

    raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
    for k in range(n_frames - 1):
        F = torch.zeros((3, HC, WC), dtype=torch.float32)
        G = torch.zeros((3, HC, WC), dtype=torch.float32)
        cf = Fn.avg_pool2d(masks_h[k].float()[None, None], 4)[0, 0] > 0.5
        cg = Fn.avg_pool2d(masks_h[k + 1].float()[None, None], 4)[0, 0] > 0.5
        F[0][cf] = float(vx_half)
        F[1][cf] = float(vy_half)
        G[0][cg] = float(-vx_half)
        G[1][cg] = float(-vy_half)
        raw_pairs[k] = (F, G)

    return frames, raw_pairs, masks_h


class _SyntheticRepairedSource(datasets.SyntheticSource):
    """SyntheticSource carrying explicit thing labels and selective stored_repaired_motion dicts."""

    def __init__(
        self,
        frames_yu: List[Tuple[torch.Tensor, torch.Tensor]],
        raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]],
        thing_labels: Dict[int, torch.Tensor],
        repaired_pairs: Dict[int, Dict[str, Any]],
        source_id: str = "synth_rep",
    ):
        super().__init__(frames_yu, raw_pairs=raw_pairs, source_id=source_id)
        self._thing_labels = dict(thing_labels)
        self._repaired_pairs = dict(repaired_pairs)

    def stored_thing_labels(self, i: int) -> Optional[torch.Tensor]:
        t = self._thing_labels.get(i)
        return None if t is None else t.clone()

    def stored_repaired_motion(self, k: int) -> Optional[Dict[str, Any]]:
        return self._repaired_pairs.get(k)


def _fg_on_coverage(v: torch.Tensor, tl: torch.Tensor, T: torch.Tensor, plug_mod: Any) -> float:
    _, on = plug_mod.px(v.float(), tl.long(), T.long())
    fg = T.long() > 0
    denom = int(fg.sum().item())
    if denom == 0:
        return 1.0
    return float((on & fg).sum().item()) / float(denom)


def _make_opt5_rim_inputs(
    H_h: int = 32,
    W_h: int = 48,
    bg_old_y: float = 880.0,
    bg_old_uv: Tuple[float, float] = (512.0, 512.0),
    bg_new_y: float = 468.0,
    bg_new_uv: Tuple[float, float] = (512.0, 512.0),
    fg_y: float = 280.0,
    fg_uv: Tuple[float, float] = (480.0, 520.0),
    mv_x: float = 30.0,
    mv_y: float = 0.0,
    sc: float = 10.0,
    share: int = 1,
) -> Dict[str, Any]:
    """Construct compact 4K-ratio synthetic patch inputs for direct opt5_rim.apply_opt5_rim calls."""
    H4, W4 = 2 * H_h, 2 * W_h
    grid = ops.get_grid(H_h, W_h, CPU)

    F_y = torch.full((H4, W4), float(bg_old_y), dtype=torch.float32)
    F_uv = torch.empty((2, H_h, W_h), dtype=torch.float32)
    F_uv[0] = float(bg_old_uv[0])
    F_uv[1] = float(bg_old_uv[1])

    fg_h = torch.zeros((H_h, W_h), dtype=torch.bool)
    fg4 = torch.zeros((H4, W4), dtype=torch.bool)
    m = torch.zeros((2, H_h, W_h), dtype=torch.float32)
    m[0] = float(mv_x)
    m[1] = float(mv_y)

    O = torch.full((H4, W4), float(bg_new_y), dtype=torch.float32)
    C = torch.empty((2, H_h, W_h), dtype=torch.float32)
    C[0] = float(bg_new_uv[0])
    C[1] = float(bg_new_uv[1])

    wo = torch.full((H4, W4), float(bg_old_y), dtype=torch.float32)
    wc = torch.empty((2, H_h, W_h), dtype=torch.float32)
    wc[0] = float(bg_old_uv[0])
    wc[1] = float(bg_old_uv[1])
    kn = torch.ones((H4, W4), dtype=torch.bool)

    o_base = dict(ops.PLAIN_D0)
    o_base["share"] = int(share)
    o_base["smooth"] = 1
    o_base["grow"] = 0
    o_base["soft"] = 1

    return {
        "H_h": H_h,
        "W_h": W_h,
        "H4": H4,
        "W4": W4,
        "grid": grid,
        "F_y": F_y,
        "F_uv": F_uv,
        "fg_h": fg_h,
        "fg4": fg4,
        "m": m,
        "O": O,
        "C": C,
        "wo": wo,
        "wc": wc,
        "kn": kn,
        "sc": float(sc),
        "fg_y": float(fg_y),
        "fg_uv": fg_uv,
        "o_base": o_base,
    }


def _call_opt5_apply(opt5_mod: Any, d: Dict[str, Any], opt5_scale: float = 1.0):
    grid = d["grid"]
    H4, W4 = d["H4"], d["W4"]
    F_frame = (d["F_y"], d["F_uv"], ops.half_frame(d["F_y"], d["F_uv"]))
    fg4 = d["fg4"]
    o_base = d["o_base"]
    ix = grid.X4.long()
    iy = grid.Y4.long()
    ins = torch.ones((H4, W4), dtype=torch.bool)
    only = torch.ones((H4, W4), dtype=torch.bool)
    al = fg4.float()
    a = Fn.avg_pool2d(al[None, None], 5, 1, 2)[0, 0] if o_base["soft"] else al
    if o_base.get("grow", 0):
        g_r = int(o_base["grow"])
        al = Fn.max_pool2d(al[None, None], 2 * g_r + 1, 1, g_r)[0, 0]
    q = iy * W4 + ix
    y_ = d["F_y"].clone()
    c_ = d["F_uv"].clone()
    Wo = (d["wo"], d["wc"], d["kn"])

    class _CutProxy:
        fg = d["fg_h"]
        fg4 = d["fg4"]
        sc = d["sc"]
        bar = torch.zeros((d["H_h"], d["W_h"]), dtype=torch.bool)

    cub_wrap = lambda M_c, dx_c, dy_c: ops.cub(M_c, dx_c, dy_c, grid)
    return opt5_mod.apply_opt5_rim(
        _CutProxy(),
        F_frame,
        d["m"],
        ix,
        iy,
        q,
        ins,
        only,
        al,
        a,
        y_,
        c_,
        d["O"].clone(),
        d["C"].clone(),
        Wo,
        o_base,
        {"opt5": 1, "opt5_scale": float(opt5_scale), "opt2": 0},
        ops.fill,
        ops.along,
        cub_wrap,
        ops.rd4,
        ops.u2,
        grid.WT,
        grid.X4,
        grid.Y4,
    )


# ==============================================================================
# Item 1a: L12_repaired Mirrored (s > 0.5) & Thing-Label Wiring
# ==============================================================================
class TestEntry41Item1aMirroredRepairedWiringCPU(unittest.TestCase):
    """Verify repair_tag -> thing-label prefix wiring, mirrored 0.0 ULP equality, and missing-side symmetry."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.manifest = datasets.load_manifest()
        cls.plug = _load_frozen_m_plug()

    def test_01_all_six_races_fld_m_thing_label_coverage_and_negative_control(self) -> None:
        # Contract: REPAIR_TAG_THING_PREFIX mapping must exist and match spec exactly.
        expected_map = {"M": "T_v5", "I": "T_v5", "Ia": "T_v5", "N": "T2_v5", "N2": "T2_v5"}
        self.assertTrue(
            hasattr(datasets, "REPAIR_TAG_THING_PREFIX"),
            "datasets.REPAIR_TAG_THING_PREFIX missing",
        )
        for tag, pref in expected_map.items():
            self.assertEqual(datasets.REPAIR_TAG_THING_PREFIX.get(tag), pref, f"Bad prefix for tag {tag!r}")

        # Default repair_tag="M" must achieve >= 0.999 fg_on coverage across ALL 6 races and ALL pairs.
        checked_sides = 0
        for r_spec in self.manifest["full"]["races"]:
            src = datasets.RaceCutoutSource(r_spec, self.manifest, CPU)
            self.assertEqual(getattr(src, "repair_tag", None), "M")
            for k in r_spec["pairs"]:
                z = src.stored_repaired_motion(k)
                if z is None:
                    continue
                for side_key, fi in (("a", k), ("b", k + 1)):
                    T = src.stored_thing_labels(fi)
                    self.assertIsNotNone(T, f"Missing stored_thing_labels for {r_spec['id']} frame {fi}")
                    cov = _fg_on_coverage(z[f"{side_key}_v"], z[f"{side_key}_thing"], T, self.plug)
                    self.assertGreaterEqual(
                        cov,
                        0.999,
                        f"{r_spec['id']} pair {k} side {side_key} (frame {fi}): fg_on={cov:.4f} < 0.999 (wrong T prefix?)",
                    )
                    checked_sides += 1
        self.assertGreater(checked_sides, 20)

        # In-test negative control: explicitly pair Jockey_247 fld\M pair 0 side b with T2_v5 frame 1.
        z_j0 = torch.load(os.path.join(FLD_DIR, "M", "Jockey_247_0.pt"), map_location="cpu", weights_only=False)
        t2_j1 = torch.load(
            os.path.join(FLD_DIR, "T2_v5_Jockey_247_1_3.0_0.04_3.0_0.03_24_1.5.pt"),
            map_location="cpu",
            weights_only=False,
        )
        cov_bad = _fg_on_coverage(z_j0["b_v"], z_j0["b_thing"], t2_j1, self.plug)
        self.assertLess(
            cov_bad,
            0.25,
            f"Negative control expected Jockey_247 k=0 b vs T2_v5 collapse (<0.25), got {cov_bad:.4f}",
        )

        # Cache input hashing contract: default repair_tag="M" hashes T_v5 and NEVER T2_v5.
        j_spec = _race_spec(self.manifest, "Jockey_247")
        src_m = datasets.RaceCutoutSource(j_spec, self.manifest, CPU)
        inp_m = src_m.input_files_for_stage(2, (0, 1), (0,), {"motion_source": "repaired"})
        files_m = inp_m["files"]
        self.assertTrue(any("T_v5_Jockey_247_" in os.path.basename(p) for p in files_m), f"Missing T_v5 in {files_m}")
        self.assertFalse(any("T2_v5_" in os.path.basename(p) for p in files_m), f"Unexpected T2_v5 in {files_m}")
        self.assertTrue(any(os.path.sep + "M" + os.path.sep in p for p in files_m), f"Missing fld\\M in {files_m}")

        # repair_tag="N2" must suffix source_id, hash fld\N2 + T2_v5, and load T2_v5.
        src_n2 = datasets.RaceCutoutSource(j_spec, self.manifest, CPU, repair_tag="N2")
        self.assertNotEqual(src_n2.source_id, src_m.source_id)
        self.assertIn("N2", src_n2.source_id)
        inp_n2 = src_n2.input_files_for_stage(2, (0, 1), (0,), {"motion_source": "repaired"})
        files_n2 = inp_n2["files"]
        self.assertTrue(any("T2_v5_Jockey_247_" in os.path.basename(p) for p in files_n2), f"Missing T2_v5 in {files_n2}")
        self.assertFalse(any("T_v5_Jockey_247_" in os.path.basename(p) for p in files_n2), f"Unexpected T_v5 in {files_n2}")
        self.assertTrue(any(os.path.sep + "N2" + os.path.sep in p for p in files_n2), f"Missing fld\\N2 in {files_n2}")
        self.assertTrue(torch.equal(src_n2.stored_thing_labels(1).long(), t2_j1.long()))

        # Invalid repair_tag must raise ValueError.
        with self.assertRaises(ValueError):
            datasets.RaceCutoutSource(j_spec, self.manifest, CPU, repair_tag="BOGUS")

    def test_02_jockey247_mirrored_vs_unmirrored_0ulp_field_equality(self) -> None:
        j_spec = _race_spec(self.manifest, "Jockey_247")
        src = datasets.RaceCutoutSource(j_spec, self.manifest, CPU)
        sw_rep = {"motion_source": "repaired", "opt4_unsure_no_vote": False}

        # Direct ground-truth disk reference from fld\M + T_v5 (NOT T2_v5!).
        M_m1 = torch.load(os.path.join(FLD_DIR, "M", "Jockey_247_-1.pt"), map_location="cpu", weights_only=False)
        M_0 = torch.load(os.path.join(FLD_DIR, "M", "Jockey_247_0.pt"), map_location="cpu", weights_only=False)
        M_1 = torch.load(os.path.join(FLD_DIR, "M", "Jockey_247_1.pt"), map_location="cpu", weights_only=False)
        T5_0 = torch.load(
            os.path.join(FLD_DIR, "T_v5_Jockey_247_0_3.0_0.04_3.0_0.03_24_1.5.pt"),
            map_location="cpu",
            weights_only=False,
        ).long()
        T5_1 = torch.load(
            os.path.join(FLD_DIR, "T_v5_Jockey_247_1_3.0_0.04_3.0_0.03_24_1.5.pt"),
            map_location="cpu",
            weights_only=False,
        ).long()

        ref_0_to_1 = self.plug.px(M_0["a_v"].float(), M_0["a_thing"].long(), T5_0)
        ref_0_to_m1 = self.plug.px(M_m1["b_v"].float(), M_m1["b_thing"].long(), T5_0)
        ref_1_to_2 = self.plug.px(M_1["a_v"].float(), M_1["a_thing"].long(), T5_1)
        ref_1_to_0 = self.plug.px(M_0["b_v"].float(), M_0["b_thing"].long(), T5_1)

        t_fwd, eff_fwd = run_station1_time(src, 0, 0.4, sw_rep, film_hz=float(j_spec["film_hz"]))
        st2_fwd = run_station2_motion_in(eff_fwd, t_fwd, sw_rep, CPU)
        t_mir, eff_mir = run_station1_time(src, 0, 0.8, sw_rep, film_hz=float(j_spec["film_hz"]))
        st2_mir = run_station2_motion_in(eff_mir, t_mir, sw_rep, CPU)

        self.assertFalse(t_fwd.mirrored)
        self.assertTrue(t_mir.mirrored)
        self.assertIsNotNone(st2_fwd.repaired)
        self.assertIsNotNone(st2_mir.repaired)

        fwd_0 = st2_fwd.repaired[0]  # real frame 0
        fwd_1 = st2_fwd.repaired[1]  # real frame 1
        mir_1 = st2_mir.repaired[1]  # map_frame(1) = 2*0+1-1 = real frame 0
        mir_0 = st2_mir.repaired[0]  # map_frame(0) = 2*0+1-0 = real frame 1

        checks = [
            ("0->1", fwd_0.a, mir_1.b, ref_0_to_1),
            ("0->-1", fwd_0.b, mir_1.a, ref_0_to_m1),
            ("1->2", fwd_1.a, mir_0.b, ref_1_to_2),
            ("1->0", fwd_1.b, mir_0.a, ref_1_to_0),
        ]
        for label, f_pair, m_pair, r_pair in checks:
            self.assertIsNotNone(f_pair, f"unmirrored {label} is None")
            self.assertIsNotNone(m_pair, f"mirrored {label} is None")
            self.assertTrue(torch.equal(f_pair[0], r_pair[0]), f"unmirrored {label} v != plug.px(M, T_v5)")
            self.assertTrue(torch.equal(f_pair[1], r_pair[1]), f"unmirrored {label} on != plug.px(M, T_v5)")
            self.assertTrue(torch.equal(m_pair[0], r_pair[0]), f"mirrored {label} v != plug.px(M, T_v5)")
            self.assertTrue(torch.equal(m_pair[1], r_pair[1]), f"mirrored {label} on != plug.px(M, T_v5)")

        # thing_map and un_scene must match 0.0 ULP for both real frames across unmirrored vs mirrored.
        self.assertTrue(torch.equal(fwd_0.thing_map, T5_0))
        self.assertTrue(torch.equal(mir_1.thing_map, T5_0))
        self.assertTrue(torch.equal(fwd_1.thing_map, T5_1))
        self.assertTrue(torch.equal(mir_0.thing_map, T5_1))
        self.assertTrue(torch.equal(fwd_0.un_scene, mir_1.un_scene))
        self.assertTrue(torch.equal(fwd_1.un_scene, mir_0.un_scene))

    def test_03_missing_side_cpu_fallback_mirrored_symmetry(self) -> None:
        H, W = 24, 32
        HC, WC = H // 4, W // 4
        frames, raw_pairs, masks_h = _make_moving_rect_sequence(
            H=H, W=W, n_frames=4, vx_half=2.0, vy_half=0.0, rect_h=12, rect_w=14, x0_start=6, y0_start=6
        )
        # Explicit thing labels with non-zero thing ID 1 across all 4 frames.
        thing_labels = {i: masks_h[i].long() for i in range(4)}

        # Provide stored_repaired_motion on pair 1 ONLY (pair 0 and pair 2 missing -> forces _compute_rep_side!).
        def _mk_cell_dict(mh_a: torch.Tensor, mh_b: torch.Tensor) -> Dict[str, Any]:
            ca = Fn.avg_pool2d(mh_a.float()[None, None], 4)[0, 0] > 0.5
            cb = Fn.avg_pool2d(mh_b.float()[None, None], 4)[0, 0] > 0.5
            a_v = torch.zeros((2, 2, HC, WC), dtype=torch.float32)
            b_v = torch.zeros((2, 2, HC, WC), dtype=torch.float32)
            a_v[1, 0][ca] = 2.0
            b_v[1, 0][cb] = -2.0
            a_th = torch.stack([torch.zeros((HC, WC), dtype=torch.long), torch.where(ca, 1, -1)], dim=0)
            b_th = torch.stack([torch.zeros((HC, WC), dtype=torch.long), torch.where(cb, 1, -1)], dim=0)
            a_mk = torch.ones((2, HC, WC), dtype=torch.long)
            b_mk = torch.ones((2, HC, WC), dtype=torch.long)
            return {"a_v": a_v, "a_thing": a_th, "a_mark": a_mk, "b_v": b_v, "b_thing": b_th, "b_mark": b_mk}

        src = _SyntheticRepairedSource(frames, raw_pairs, thing_labels, {1: _mk_cell_dict(masks_h[1], masks_h[2])})
        sw_rep = {"motion_source": "repaired", "opt4_unsure_no_vote": False}

        # For k=1: mirrored map_frame(i) = 3 - i => fwd fi=1 == mir fi=2 (real 1), fwd fi=2 == mir fi=1 (real 2).
        t_fwd, eff_fwd = run_station1_time(src, 1, 0.4, sw_rep)
        st2_fwd = run_station2_motion_in(eff_fwd, t_fwd, sw_rep, CPU)
        t_mir, eff_mir = run_station1_time(src, 1, 0.8, sw_rep)
        st2_mir = run_station2_motion_in(eff_mir, t_mir, sw_rep, CPU)

        rm_fwd_1 = st2_fwd.repaired[1]
        rm_mir_2 = st2_mir.repaired[2]
        rm_fwd_2 = st2_fwd.repaired[2]
        rm_mir_1 = st2_mir.repaired[1]

        # Never silently leave missing sides None when raw motion exists.
        for tag, rm in (("fwd_1", rm_fwd_1), ("mir_2", rm_mir_2), ("fwd_2", rm_fwd_2), ("mir_1", rm_mir_1)):
            self.assertIsNotNone(rm.a, f"{tag}.a was silently left None")
            self.assertIsNotNone(rm.b, f"{tag}.b was silently left None")

        self.assertIn("computed_rep_M_side_b", rm_fwd_1.source)
        self.assertIn("computed_rep_M_side_a", rm_mir_2.source)
        self.assertIn("computed_rep_M_side_a", rm_fwd_2.source)
        self.assertIn("computed_rep_M_side_b", rm_mir_1.source)

        # Real 1 missing side (1->0): fwd_1.b vs mir_2.a must match symmetrically!
        self.assertTrue(torch.equal(rm_fwd_1.b[1], rm_mir_2.a[1]), "Missing side 1->0 on-mask mismatch across mirror")
        self.assertLess(
            float((rm_fwd_1.b[0] - rm_mir_2.a[0]).abs().max().item()),
            1e-5,
            "Missing side 1->0 velocity mismatch across mirror",
        )
        # Real 1 disk side (1->2): fwd_1.a vs mir_2.b must match exactly.
        self.assertTrue(torch.equal(rm_fwd_1.a[1], rm_mir_2.b[1]))
        self.assertTrue(torch.equal(rm_fwd_1.a[0], rm_mir_2.b[0]))

        # Real 2 missing side (2->3): fwd_2.a vs mir_1.b must match symmetrically!
        self.assertTrue(torch.equal(rm_fwd_2.a[1], rm_mir_1.b[1]), "Missing side 2->3 on-mask mismatch across mirror")
        self.assertLess(
            float((rm_fwd_2.a[0] - rm_mir_1.b[0]).abs().max().item()),
            1e-5,
            "Missing side 2->3 velocity mismatch across mirror",
        )

    def test_04_raw_motion_source_unchanged_0ulp_and_repaired_none(self) -> None:
        frames, raw_pairs, _ = _make_moving_rect_sequence(H=24, W=32, n_frames=4, vx_half=2.0)
        src = datasets.SyntheticSource(frames, raw_pairs=raw_pairs, source_id="synth_raw")
        registry = load_registry()
        _, sw_l12 = registry.resolve_preset("L12")
        self.assertEqual(sw_l12["motion_source"], "raw")
        pipe = DejudderPipeline(registry=registry, cache=None, device=CPU)

        for s_val in (0.4, 0.8):
            t_out, eff_src = run_station1_time(src, 1, s_val, sw_l12)
            st2 = run_station2_motion_in(eff_src, t_out, sw_l12, CPU)
            self.assertIsNone(st2.repaired)
            self.assertEqual(st2.repaired_status, "raw_only")

            out_pipe = pipe.run(src, 1, s_val, preset="L12")
            st3 = run_station3_things_order(eff_src, t_out, st2, sw_l12, CPU)
            st4 = run_station4_thing_motion(eff_src, t_out, st2, st3, sw_l12, CPU)
            st5 = run_station5_background(eff_src, t_out, st2, st3, sw_l12, CPU)
            st6 = run_station6_drawing(eff_src, t_out, st2, st3, st4, st5, sw_l12, CPU)
            self.assertTrue(torch.equal(out_pipe.O, st6.O))
            self.assertTrue(torch.equal(out_pipe.C, st6.C))


# ==============================================================================
# Item 1b: Mirrored Metric Discrepancy (hold_k vs nearest dual-reference scoring)
# ==============================================================================
class TestEntry41Item1bMirroredMetricCPU(unittest.TestCase):
    """Verify select_judder_reference_idx and score_picture_dual_ref mathematical identities."""

    def test_01_unmirrored_exact_identity(self) -> None:
        H4, W4 = 64, 96
        y4, x4 = torch.meshgrid(torch.arange(H4, dtype=torch.float32), torch.arange(W4, dtype=torch.float32), indexing="ij")
        mk = lambda shift: 400.0 + 180.0 * torch.sin((x4 - shift) * 0.21) + 90.0 * torch.cos(y4 * 0.17)
        mk_uv = lambda shift: torch.stack(
            [
                512.0 + 120.0 * torch.sin((x4[::2, ::2] - shift * 0.5) * 0.42),
                512.0 + 120.0 * torch.cos((x4[::2, ::2] - shift * 0.5) * 0.38),
            ],
            dim=0,
        )
        fk_y, fk1_y = mk(0.0), mk(20.0)
        fk_uv, fk1_uv = mk_uv(0.0), mk_uv(20.0)

        for s in (0.2, 0.4, 0.5):
            self.assertEqual(metrics.select_judder_reference_idx(3, s, "hold_k"), 3)
            self.assertEqual(metrics.select_judder_reference_idx(3, s, "nearest"), 3)
            t_y, t_uv = mk(20.0 * s), mk_uv(20.0 * s)
            o_y, o_uv = mk(20.0 * s - 2.0), mk_uv(20.0 * s - 2.0)
            dual = metrics.score_picture_dual_ref(
                o_y, fk_y, fk1_y, t_y, s, margin=8, o_uv=o_uv, frame_k_uv=fk_uv, frame_k1_uv=fk1_uv, t_uv=t_uv
            )
            self.assertFalse(dual["mirrored"])
            self.assertEqual(dual["hold_k_ref_offset"], 0)
            self.assertEqual(dual["nearest_ref_offset"], 0)
            self.assertEqual(dual["hold_k"], dual["nearest"])

    def test_02_mirrored_ratio_identity_and_negative_control(self) -> None:
        H4, W4 = 96, 128
        y4, x4 = torch.meshgrid(torch.arange(H4, dtype=torch.float32), torch.arange(W4, dtype=torch.float32), indexing="ij")
        mk = lambda shift: 450.0 + 220.0 * torch.sin((x4 - shift) * 0.19) + 60.0 * torch.cos(y4 * 0.13)
        mk_uv = lambda shift: torch.stack(
            [
                512.0 + 140.0 * torch.sin((x4[::2, ::2] - shift * 0.5) * 0.38),
                512.0 + 140.0 * torch.cos((x4[::2, ::2] - shift * 0.5) * 0.34),
            ],
            dim=0,
        )
        s = 0.8
        shift_px = 16.0
        fk_y, fk1_y, t_y = mk(0.0), mk(shift_px), mk(s * shift_px)
        fk_uv, fk1_uv, t_uv = mk_uv(0.0), mk_uv(shift_px), mk_uv(s * shift_px)
        # Candidate with small constant phase error so both removed_hold_k and removed_nearest are strictly in (0, 100).
        o_y, o_uv = mk(s * shift_px - 1.2), mk_uv(s * shift_px - 1.2)
        margin = 16

        self.assertEqual(metrics.select_judder_reference_idx(5, s, "hold_k"), 5)
        self.assertEqual(metrics.select_judder_reference_idx(5, s, "nearest"), 6)

        dual = metrics.score_picture_dual_ref(
            o_y, fk_y, fk1_y, t_y, s, margin=margin, o_uv=o_uv, frame_k_uv=fk_uv, frame_k1_uv=fk1_uv, t_uv=t_uv
        )
        self.assertTrue(dual["mirrored"])
        self.assertEqual(dual["hold_k_ref_offset"], 0)
        self.assertEqual(dual["nearest_ref_offset"], 1)

        hk, nr = dual["hold_k"], dual["nearest"]
        # In-test negative control: assuming hold_k and nearest agree at s=0.8 fails by > 10 pp!
        self.assertGreater(hk["removed_pct"] - nr["removed_pct"], 10.0)
        self.assertGreater(hk["colour_removed_pct"] - nr["colour_removed_pct"], 10.0)

        # Exact ratio identity: (100 - rem_hold_k) / (100 - rem_nearest) == sum(|fk1 - t|) / sum(|fk - t|).
        h0 = float((fk_y - t_y).abs()[margin : H4 - margin, margin : W4 - margin].sum())
        h1 = float((fk1_y - t_y).abs()[margin : H4 - margin, margin : W4 - margin].sum())
        lhs = (100.0 - hk["removed_pct"]) / (100.0 - nr["removed_pct"])
        self.assertAlmostEqual(lhs, h1 / h0, delta=0.01)

        mh = margin // 2
        Hc, Wc = H4 // 2, W4 // 2
        hc0 = float((fk_uv - t_uv).norm(dim=0)[mh : Hc - mh, mh : Wc - mh].sum())
        hc1 = float((fk1_uv - t_uv).norm(dim=0)[mh : Hc - mh, mh : Wc - mh].sum())
        lhs_c = (100.0 - hk["colour_removed_pct"]) / (100.0 - nr["colour_removed_pct"])
        self.assertAlmostEqual(lhs_c, hc1 / hc0, delta=0.01)

        # Reference-independent metrics must be 100% identical between hold_k and nearest.
        for key in (
            "worst_1pct",
            "worst_5pct",
            "soft_tiles_pct",
            "colour_worst_1pct",
            "colour_worst_5pct",
            "colour_mae_8bit",
        ):
            self.assertEqual(hk[key], nr[key], f"Reference-independent metric {key!r} differed!")

    def test_03_jockey247_pair0_j4_gap_ratio(self) -> None:
        manifest = datasets.load_manifest()
        j_spec = _race_spec(manifest, "Jockey_247")
        src = datasets.RaceCutoutSource(j_spec, manifest, CPU)
        fk_y, fk_uv = src.frame(0)[:2]
        fk1_y, fk1_uv = src.frame(1)[:2]
        t_y, t_uv = src.truth(0, 4)
        box = (1184, 224, 1920, 1088)
        margin = 96

        # Verify exact active interior 896x1728 == 1512 32x32 tiles.
        x, y, cw, ch = box
        ih, iw = ch - 2 * margin, cw - 2 * margin
        self.assertEqual((ih, iw), (896, 1728))
        self.assertEqual((ih // 32) * (iw // 32), 1512)

        h0 = float((fk_y[y + margin : y + ch - margin, x + margin : x + cw - margin] - t_y[y + margin : y + ch - margin, x + margin : x + cw - margin]).abs().sum())
        h1 = float((fk1_y[y + margin : y + ch - margin, x + margin : x + cw - margin] - t_y[y + margin : y + ch - margin, x + margin : x + cw - margin]).abs().sum())
        ratio = h1 / h0
        self.assertAlmostEqual(ratio, 0.630, delta=0.015)

        o_y = 0.2 * fk_y + 0.8 * fk1_y
        o_uv = 0.2 * fk_uv + 0.8 * fk1_uv
        dual = metrics.score_picture_dual_ref(
            o_y, fk_y, fk1_y, t_y, 0.8, box=box, margin=margin, o_uv=o_uv, frame_k_uv=fk_uv, frame_k1_uv=fk1_uv, t_uv=t_uv
        )
        self.assertTrue(dual["mirrored"])
        lhs = (100.0 - dual["hold_k"]["removed_pct"]) / (100.0 - dual["nearest"]["removed_pct"])
        self.assertAlmostEqual(lhs, ratio, delta=0.01)

    def test_04_invalid_ref_mode_raises_value_error(self) -> None:
        with self.assertRaises(ValueError):
            metrics.select_judder_reference_idx(0, 0.8, "invalid_mode")


# ==============================================================================
# Item 3A: Option 5 ReadySetGo_362 Bright Sliver & Decontamination Clamp Fix
# ==============================================================================
class TestEntry41Item3aOption5SliverCPU(unittest.TestCase):
    """Verify patched dj-base/stations/opt5_rim.py eliminates bright slivers and leaks without erasing thin strands."""

    def test_01_opt5_module_path_and_loader(self) -> None:
        mod_path = ext_modules.opt5_module_path()
        self.assertEqual(os.path.abspath(mod_path), os.path.abspath(EXPECTED_PATCHED_OPT5_PATH))
        opt5_mod = ext_modules.load_opt5()
        self.assertEqual(os.path.abspath(opt5_mod.__file__), os.path.abspath(EXPECTED_PATCHED_OPT5_PATH))
        self.assertNotIn("layers-options", os.path.abspath(opt5_mod.__file__).lower())

    def _build_sliver_scenario(self) -> Tuple[Dict[str, Any], torch.Tensor]:
        d = _make_opt5_rim_inputs(
            H_h=32,
            W_h=48,
            bg_old_y=880.0,
            bg_old_uv=(512.0, 512.0),
            bg_new_y=468.0,
            bg_new_uv=(512.0, 512.0),
            fg_y=280.0,
            fg_uv=(480.0, 520.0),
            mv_x=30.0,
            mv_y=0.0,
            sc=10.0,
            share=1,
        )
        # Dark foreground body: half-res rows 16..28, cols 10..38 (4K rows 32..56, cols 20..76).
        d["fg_h"][16:28, 10:38] = True
        d["fg4"][32:56, 20:76] = True
        d["F_y"][32:56, 20:76] = 280.0
        d["F_uv"][0, 16:28, 10:38] = 480.0
        d["F_uv"][1, 16:28, 10:38] = 520.0

        # 2-px-tall mis-cut sliver at 4K rows 24..26 (half-res row 12, cols 11..37 -> >3 half-px outside ins2_h!).
        # Its source pixels are actually the bright known old background (880.0).
        d["fg_h"][12, 11:37] = True
        d["fg4"][24:26, 22:74] = True
        sliver = torch.zeros((d["H4"], d["W4"]), dtype=torch.bool)
        sliver[24:26, 22:74] = True
        return d, sliver

    def test_02_bright_sliver_eliminated_all_scales_and_station6_wired(self) -> None:
        d, sliver = self._build_sliver_scenario()

        # In-test negative control: pre-fix layers-options/setL_v5c/opt5_rim.py on the EXACT same tensors!
        prefix_opt5 = _load_prefix_opt5()
        y_pre, c_pre, on_pre, aa_pre, _ = _call_opt5_apply(prefix_opt5, d, opt5_scale=1.0)
        self.assertGreater(
            float((y_pre[sliver] - d["O"][sliver]).max().item()),
            150.0,
            "Negative control failed: pre-fix opt5 did not produce >150-code bright sliver",
        )

        # Fixed opt5 loaded through real ext_modules.load_opt5() across all 3 scales.
        fixed_opt5 = ext_modules.load_opt5()
        for scale in (0.7, 1.0, 1.3):
            y_fix, c_fix, on_fix, aa_fix, al2_fix = _call_opt5_apply(fixed_opt5, d, opt5_scale=scale)
            self.assertTrue(bool(torch.isfinite(y_fix).all()), f"Non-finite y_fix at scale={scale}")
            self.assertTrue(bool(torch.isfinite(c_fix).all()), f"Non-finite c_fix at scale={scale}")
            self.assertGreaterEqual(float(aa_fix.min().item()), 0.0)
            self.assertLessEqual(float(aa_fix.max().item()), 1.0)
            self.assertLess(
                float((y_fix[sliver] - d["O"][sliver]).abs().max().item()),
                25.0,
                f"Bright sliver remained at scale={scale}: max|y-O|={float((y_fix[sliver] - d['O'][sliver]).abs().max().item()):.2f}",
            )
            self.assertLess(
                float(y_fix[sliver].max().item()),
                500.0,
                f"Bright sliver peak >= 500 at scale={scale}: {float(y_fix[sliver].max().item()):.2f}",
            )

        # Wire the exact same sliver scenario through REAL run_station6_drawing(..., opt5_rim_limits=True).
        H_h, W_h, H4, W4 = d["H_h"], d["W_h"], d["H4"], d["W4"]
        HC, WC = H_h // 4, W_h // 4
        # Shift sliver by s_eff * mv_x = 0.2 * 30 = 6 half-px (12 4K-px) in the output frame so we avoid passthrough.
        s_val = 0.2
        shift_4k = int(round(s_val * 30.0 * 2.0))
        F_frame = (d["F_y"], d["F_uv"], ops.half_frame(d["F_y"], d["F_uv"]))
        # Background frame B has no foreground (clean old bg).
        B_y = torch.full((H4, W4), 880.0, dtype=torch.float32)
        B_uv = torch.full((2, H_h, W_h), 512.0, dtype=torch.float32)
        B_frame = (B_y, B_uv, ops.half_frame(B_y, B_uv))
        src = datasets.SyntheticSource([(F_frame[0], F_frame[1]), (B_frame[0], B_frame[1])], source_id="sliver_st6")
        t_out, eff_src = run_station1_time(src, 0, s_val, {"time_tolerance_ms": 0.0})

        empty_h = torch.zeros((H_h, W_h), dtype=torch.bool)
        empty_4 = torch.zeros((H4, W4), dtype=torch.bool)
        zero_2h = torch.zeros((2, H_h, W_h), dtype=torch.float32)
        cut_P = contracts.FrameCutState(
            frame_idx=0,
            owner_map=None,
            fg=d["fg_h"].clone(),
            fg4_pre_pull=d["fg4"].clone(),
            zone=d["fg_h"].clone(),
            un=empty_h.clone(),
            bar=empty_h.clone(),
            barp=0.0,
            wa=zero_2h.clone(),
            wb=zero_2h.clone(),
            sc=d["sc"],
            unk=empty_h.clone(),
            mats=(),
            low="",
        )
        cut_Q = contracts.FrameCutState(
            frame_idx=1,
            owner_map=None,
            fg=empty_h.clone(),
            fg4_pre_pull=empty_4.clone(),
            zone=empty_h.clone(),
            un=empty_h.clone(),
            bar=empty_h.clone(),
            barp=0.0,
            wa=zero_2h.clone(),
            wb=zero_2h.clone(),
            sc=d["sc"],
            unk=empty_h.clone(),
            mats=(),
            low="",
        )
        motion_in = contracts.MotionInOutput(
            motion_source="raw",
            opt4_active=False,
            opt4_scale=1.0,
            opt4_hold=False,
            raw_pairs={},
            trust_pairs={},
            walls={0: (None, None), 1: (None, None)},
            camera_status={0: "none", 1: "none"},
        )
        things_out = contracts.ThingsOrderOutput(cuts_final={0: cut_P, 1: cut_Q}, cuts_round0={0: cut_P, 1: cut_Q})
        tm_P = contracts.FrameThingMotion(frame_idx=0, ma=d["m"].clone(), mb=zero_2h.clone(), stiff_models=[], thrown_pct=0.0)
        tm_Q = contracts.FrameThingMotion(frame_idx=1, ma=zero_2h.clone(), mb=zero_2h.clone(), stiff_models=[], thrown_pct=0.0)
        thing_motion = contracts.ThingMotionOutput(motions={0: tm_P, 1: tm_Q})
        bg_out = contracts.BackgroundOutput(
            ba_k=zero_2h.clone(),
            bb_k=zero_2h.clone(),
            ba_k1=zero_2h.clone(),
            bb_k1=zero_2h.clone(),
            fb=torch.zeros((H4, W4), dtype=torch.long),
            ib=torch.zeros((H4, W4), dtype=torch.long),
            seen=torch.ones((H4, W4), dtype=torch.bool),
            O_bg=d["O"].clone(),
            C_bg=d["C"].clone(),
            Wo_Y0=d["wo"].clone(),
            Wo_C0=d["wc"].clone(),
            Wo_seen=d["kn"].clone(),
        )
        sw = {
            "soft_share": True,
            "opt5_rim_limits": True,
            "opt5_scale": 1.0,
            "outline_pull": False,
            "outline_smoothing": True,
        }
        draw_out = run_station6_drawing(eff_src, t_out, motion_in, things_out, thing_motion, bg_out, sw, CPU)
        sliver_dst = torch.zeros((H4, W4), dtype=torch.bool)
        sliver_dst[24:26, 22 + shift_4k : min(W4, 74 + shift_4k)] = True
        self.assertLess(
            float((draw_out.O[sliver_dst] - d["O"][sliver_dst]).abs().max().item()),
            25.0,
            f"Station 6 opt5 still emitted bright sliver: max|O-O_bg|={float((draw_out.O[sliver_dst] - d['O'][sliver_dst]).abs().max().item()):.2f}",
        )

    def test_03_fg_decontamination_envelope_clamp_luma_and_chroma(self) -> None:
        d = _make_opt5_rim_inputs(
            H_h=32,
            W_h=48,
            bg_old_y=180.0,
            bg_old_uv=(380.0, 400.0),
            bg_new_y=900.0,
            bg_new_uv=(700.0, 720.0),
            fg_y=200.0,
            fg_uv=(400.0, 420.0),
            mv_x=0.0,
            mv_y=0.0,
            sc=10.0,
            share=0,
        )
        # Allow outer rim pixels (rows 30..32) to be active under share=0 so aa=0.20/0.40 and al2=0.30.
        d["o_base"]["grow"] = 2
        # Solid dark foreground block: 4K rows 32..56, cols 20..76 (half-res rows 16..28, cols 10..38).
        d["fg_h"][16:28, 10:38] = True
        d["fg4"][32:56, 20:76] = True
        d["F_y"][32:56, 20:76] = 200.0
        d["F_uv"][0, 16:28, 10:38] = 400.0
        d["F_uv"][1, 16:28, 10:38] = 420.0

        # Outer rim band just outside binary fg4 (4K rows 30..32 -> half-res row 15, cols 14..34):
        # 5x5 avg_pool gives aa=0.20 on row 30 and aa=0.40 on row 31; al2=al_src=0.30 at half-res row 15!
        # Perturbed measurement (y_=260, c_=(440, 460)) makes raw (y_-(1-aa)*wo)/aa shoot past hi_T4=200!
        d["F_y"][30:32, 28:68] = 260.0
        d["F_uv"][0, 15, 14:34] = 440.0
        d["F_uv"][1, 15, 14:34] = 460.0

        rim_4k = torch.zeros((d["H4"], d["W4"]), dtype=torch.bool)
        rim_4k[30:32, 28:68] = True
        rim_h = torch.zeros((d["H_h"], d["W_h"]), dtype=torch.bool)
        rim_h[15, 14:34] = True

        # In-test negative control: pre-fix leaks F_dec_Y and F_dec_C toward bright new bg (900 / 700).
        prefix_opt5 = _load_prefix_opt5()
        y_pre, c_pre, _, aa_pre, al2_pre = _call_opt5_apply(prefix_opt5, d, opt5_scale=1.0)
        self.assertTrue(bool(((aa_pre[rim_4k] >= 0.08) & (aa_pre[rim_4k] <= 0.45)).all()))
        env_pre_y = aa_pre[rim_4k] * 200.0 + (1.0 - aa_pre[rim_4k]) * 900.0
        env_pre_c0 = al2_pre[rim_h] * 400.0 + (1.0 - al2_pre[rim_h]) * 700.0
        self.assertGreater(
            float((y_pre[rim_4k] - env_pre_y).max().item()),
            30.0,
            "Negative control failed: pre-fix F_dec_Y did not leak past hi_T4=200",
        )
        self.assertGreater(
            float((c_pre[0][rim_h] - env_pre_c0).max().item()),
            30.0,
            "Negative control failed: pre-fix F_dec_C did not leak past hi_Tc=400",
        )

        # Fixed opt5 must keep F_dec_Y inside [lw_T4, hi_T4] and F_dec_C inside [lw_Tc, hi_Tc].
        fixed_opt5 = ext_modules.load_opt5()
        y_fix, c_fix, _, aa_fix, al2_fix = _call_opt5_apply(fixed_opt5, d, opt5_scale=1.0)
        env_fix_y = aa_fix[rim_4k] * 200.0 + (1.0 - aa_fix[rim_4k]) * 900.0
        env_fix_c0 = al2_fix[rim_h] * 400.0 + (1.0 - al2_fix[rim_h]) * 700.0
        self.assertLessEqual(
            float((y_fix[rim_4k] - env_fix_y).max().item()),
            1.0,
            f"Fixed opt5 F_dec_Y still leaked above foreground envelope: {float((y_fix[rim_4k] - env_fix_y).max().item()):.2f}",
        )
        self.assertLessEqual(
            float((c_fix[0][rim_h] - env_fix_c0).max().item()),
            1.0,
            f"Fixed opt5 F_dec_C still leaked above foreground envelope: {float((c_fix[0][rim_h] - env_fix_c0).max().item()):.2f}",
        )

    def test_04_genuine_thin_dark_strand_preserved(self) -> None:
        d = _make_opt5_rim_inputs(
            H_h=32,
            W_h=48,
            bg_old_y=860.0,
            bg_old_uv=(540.0, 540.0),
            bg_new_y=850.0,
            bg_new_uv=(535.0, 535.0),
            fg_y=150.0,
            fg_uv=(450.0, 450.0),
            mv_x=4.0,
            mv_y=0.0,
            sc=10.0,
            share=1,
        )
        # Genuine 2-4K-px-wide dark whip strand over bright sky (|P - W| = 710 >> 3*sc).
        d["fg_h"][16, 8:40] = True
        d["fg4"][32:34, 16:80] = True
        d["F_y"][32:34, 16:80] = 150.0
        d["F_uv"][0, 16, 8:40] = 450.0
        d["F_uv"][1, 16, 8:40] = 450.0
        strand_center = torch.zeros((d["H4"], d["W4"]), dtype=torch.bool)
        strand_center[32:34, 24:72] = True

        fixed_opt5 = ext_modules.load_opt5()
        for scale in (0.7, 1.0, 1.3):
            y_fix, _, _, _, _ = _call_opt5_apply(fixed_opt5, d, opt5_scale=scale)
            med_y = float(y_fix[strand_center].median().item())
            self.assertLess(
                med_y,
                450.0,
                f"Anti-over-fix violated: thin dark strand was erased toward O=850 (median={med_y:.1f}) at scale={scale}",
            )


# ==============================================================================
# Item 3B: Outline-Cut Ablation (`ablate_no_fullsize_cut`)
# ==============================================================================
class TestEntry41Item3bOutlineAblationCPU(unittest.TestCase):
    """Verify run_station6_drawing(..., ablate_no_fullsize_cut=...) contract, 0.0 ULP parity, and non-mutation."""

    @classmethod
    def setUpClass(cls) -> None:
        H, W = 24, 32
        frames, raw_pairs, _ = _make_moving_rect_sequence(H=H, W=W, n_frames=4, vx_half=4.0)
        cam_pairs = {k: (torch.zeros((2, H // 4, W // 4)), torch.zeros((2, H // 4, W // 4))) for k in range(3)}
        cls.src = datasets.SyntheticSource(frames, raw_pairs=raw_pairs, camera_pairs=cam_pairs, source_id="synth_ablate")
        cls.registry = load_registry()
        _, cls.sw_l12 = cls.registry.resolve_preset("L12")
        cls.t_out, cls.eff_src = run_station1_time(cls.src, 1, 0.4, cls.sw_l12)
        cls.st2 = run_station2_motion_in(cls.eff_src, cls.t_out, cls.sw_l12, CPU)
        cls.st3 = run_station3_things_order(cls.eff_src, cls.t_out, cls.st2, cls.sw_l12, CPU)
        cls.st4 = run_station4_thing_motion(cls.eff_src, cls.t_out, cls.st2, cls.st3, cls.sw_l12, CPU)
        cls.st5 = run_station5_background(cls.eff_src, cls.t_out, cls.st2, cls.st3, cls.sw_l12, CPU)

        # Ensure P_cut.fg4_pre_pull genuinely differs from ops.u2(P_cut.fg) along the 4K outline
        # (matching P.S4 full-size sub-half-px cut refinement on real scenes).
        cls.st3_mod = copy.deepcopy(cls.st3)
        p_cut = cls.st3_mod.cuts_final[1]
        base_u2 = ops.u2(p_cut.fg)
        fg4_ref = base_u2.clone()
        edge_top = fg4_ref & (~Fn.max_pool2d((-fg4_ref.float())[None, None], 3, 1, 1)[0, 0].bool())
        # Shift/carve a 1-4K-px stripe along the outline so fg4_pre_pull != u2(fg) cleanly.
        fg4_ref = fg4_ref & (~edge_top)
        # Also add a 1-px outer overhang on the right edge if in bounds.
        shift_right = torch.zeros_like(base_u2)
        shift_right[:, 1:] = base_u2[:, :-1]
        fg4_ref = fg4_ref | (shift_right & (~base_u2))
        assert not torch.equal(fg4_ref, base_u2), "Test setup failed to make fg4_pre_pull != u2(fg)"
        p_cut.fg4_pre_pull = fg4_ref

    def test_01_default_false_0ulp_parity_with_no_kwarg(self) -> None:
        out_default = run_station6_drawing(
            self.eff_src, self.t_out, self.st2, self.st3_mod, self.st4, self.st5, self.sw_l12, CPU
        )
        out_false = run_station6_drawing(
            self.eff_src,
            self.t_out,
            self.st2,
            self.st3_mod,
            self.st4,
            self.st5,
            self.sw_l12,
            CPU,
            ablate_no_fullsize_cut=False,
        )
        self.assertTrue(torch.equal(out_default.O, out_false.O))
        self.assertTrue(torch.equal(out_default.C, out_false.C))
        self.assertIn("ablate_no_fullsize_cut", out_false.diagnostics)
        self.assertFalse(out_false.diagnostics["ablate_no_fullsize_cut"])

    def test_02_ablate_no_fullsize_cut_parity_diff_and_no_mutation(self) -> None:
        orig_fg4 = self.st3_mod.cuts_final[1].fg4_pre_pull.clone()

        out_l12 = run_station6_drawing(
            self.eff_src,
            self.t_out,
            self.st2,
            self.st3_mod,
            self.st4,
            self.st5,
            self.sw_l12,
            CPU,
            ablate_no_fullsize_cut=False,
        )
        out_no_full = run_station6_drawing(
            self.eff_src,
            self.t_out,
            self.st2,
            self.st3_mod,
            self.st4,
            self.st5,
            self.sw_l12,
            CPU,
            ablate_no_fullsize_cut=True,
        )

        # Must NOT mutate cuts_final[k].fg4_pre_pull.
        self.assertTrue(
            torch.equal(self.st3_mod.cuts_final[1].fg4_pre_pull, orig_fg4),
            "ablate_no_fullsize_cut mutated cuts_final[k].fg4_pre_pull!",
        )
        self.assertTrue(out_no_full.diagnostics.get("ablate_no_fullsize_cut"))

        # Must be 0.0 ULP bit-identical to running Station 6 on a copy whose fg4_pre_pull = ops.u2(cut.fg).
        st3_u2 = copy.deepcopy(self.st3_mod)
        for fi in (1, 2):
            st3_u2.cuts_final[fi].fg4_pre_pull = ops.u2(st3_u2.cuts_final[fi].fg)
        out_copy_u2 = run_station6_drawing(
            self.eff_src, self.t_out, self.st2, st3_u2, self.st4, self.st5, self.sw_l12, CPU
        )
        self.assertTrue(torch.equal(out_no_full.O, out_copy_u2.O))
        self.assertTrue(torch.equal(out_no_full.C, out_copy_u2.C))

        # Must genuinely differ from L12 on the 4K outline pixels.
        max_diff = float((out_no_full.O - out_l12.O).abs().max().item())
        self.assertGreater(max_diff, 10.0, f"Expected outline diff > 10.0 codes, got {max_diff:.3f}")

    def test_03_all_five_ablation_configs_clean_and_diagnostics(self) -> None:
        configs = [
            ("L12", True, True, False),
            ("no_outline_pull", False, True, False),
            ("no_outline_smoothing", True, False, False),
            ("no_fullsize_cut", True, True, True),
            ("all_three_off", False, False, True),
        ]
        for name, pull, smooth, no_full in configs:
            sw = dict(self.sw_l12)
            sw["outline_pull"] = pull
            sw["outline_smoothing"] = smooth
            out = run_station6_drawing(
                self.eff_src,
                self.t_out,
                self.st2,
                self.st3_mod,
                self.st4,
                self.st5,
                sw,
                CPU,
                ablate_no_fullsize_cut=no_full,
            )
            self.assertTrue(bool(torch.isfinite(out.O).all()), f"Non-finite O for {name}")
            self.assertTrue(bool(torch.isfinite(out.C).all()), f"Non-finite C for {name}")
            self.assertEqual(out.diagnostics.get("outline_pull"), pull, f"{name} outline_pull diag mismatch")
            self.assertEqual(out.diagnostics.get("outline_smoothing"), smooth, f"{name} outline_smoothing diag mismatch")
            self.assertEqual(
                out.diagnostics.get("ablate_no_fullsize_cut"), no_full, f"{name} ablate_no_fullsize_cut diag mismatch"
            )


if __name__ == "__main__":
    unittest.main()
