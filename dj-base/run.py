"""run.py: ONE runner, ONE command for dj-base (the unified 7-station de-judder reference).

Examples:
  1. Verify preset bit-for-bit parity (L12 == frozen_L12 on all 6 race cut-outs + O15 vs place.py; F == frozen_plain):
     python run.py --verify-presets --device cuda

  2. Run a preset or custom switch override on quick (8 pics, < 5 min) or full test set:
     python run.py --preset L12 --mode quick --device cuda
     python run.py --preset L12 --set motion_source=repaired --mode full --device cuda
     python run.py --preset F --mode full --device cuda

  3. Leave-one-out ablation of every active switch in BEST (reusing cached stations 1..k-1):
     python run.py --ablate-best --mode quick --device cuda
"""
from __future__ import annotations

import argparse
import ast
import contextlib
import hashlib
import importlib
import json
import os
import sys
import time
import types
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple
import numpy as np
import torch

ROOT = os.path.dirname(os.path.abspath(__file__))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)

from cache import StageCache, fingerprint_source_inputs
from datasets import (
    FilmPlaceSource,
    MadeFigureSource,
    RaceCutoutSource,
    load_manifest,
    resolve_test_cases,
)
from metrics import (
    build_worst_places_sheet,
    compare_area_vs_reference,
    compute_shown_order_flicker,
    compute_shown_order_flicker_notruth,
    find_worst_crop,
    score_made_figure,
    score_picture,
    score_picture_dual_ref,
    select_judder_reference_idx,
    summarize_by_group,
    warp_pair_bgr_for_worst_check,
    write_unified_report,
    yuv_to_bgr8,
)
from settings import load_registry, parse_set_args
from stations.pipeline import DejudderPipeline
from stations.station7_limits_checks import OTHER_DOUBT_PARTS, UNIFIED_DOUBT_PARTS


def _sha1_file(path: str) -> str:
    with open(path, "rb") as fh:
        return hashlib.sha1(fh.read()).hexdigest()


_ISOLATED_FROZEN_MODS = (
    "data",
    "field",
    "cam",
    "wall",
    "owner",
    "stiff",
    "own_plain",
    "plain",
    "pair",
    "steps",
    "clock",
    "chk",
    "draw",
    "draw5",
    "strip",
)


@contextlib.contextmanager
def _isolated_module_dir(dir_path: str, mod_names: Tuple[str, ...] = _ISOLATED_FROZEN_MODS):
    """Temporarily import an unmodified frozen directory in isolation and fully restore sys.path/sys.modules."""
    prev_path = list(sys.path)
    saved_mods = {nm: sys.modules.get(nm) for nm in mod_names}
    for nm in mod_names:
        sys.modules.pop(nm, None)
    sys.path.insert(0, dir_path)
    try:
        yield
    finally:
        sys.path[:] = prev_path
        for nm in mod_names:
            sys.modules.pop(nm, None)
            if saved_mods[nm] is not None:
                sys.modules[nm] = saved_mods[nm]


def _serialize_owner_map_place_py(Q_m: Any) -> Dict[str, Any]:
    """Exact frozen_L12/place.py:19 FP16 owner-map dict schema (read-only in-memory, zero disk writes)."""
    c_cpu = lambda z: z.cpu() if torch.is_tensor(z) else z
    return dict(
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


def verify_film_place_bitexact(
    place_spec: Dict[str, Any],
    manifest: Dict[str, Any],
    device: torch.device,
    *,
    shifts: Sequence[Tuple[str, float]] = (("s=0.40", 0.4), ("s=0.80", 0.8)),
    source_override: Optional[Any] = None,
    l12_setl_dir: str = r"D:\codex\reviews-scratch\soft\owner\frozen_L12\setL",
    ref_y_perturbation: float = 0.0,
) -> bool:
    """Prove preset L12 == frozen_L12/place.py bit-for-bit (0.0 ULP) on a film place (e.g. O15).

    Follows exact `frozen_L12/place.py` workflow completely read-only (ZERO writes to frozen dirs):
      1. Film-place source with stand-in `wall.Pair` camera fit (`camera_pair -> None`) and `tf < 0.5 -> 99.0`.
      2. Exact `place.py:19` FP16 owner-map build (`OP.ready_`) served in-memory to BOTH `place.py` and `dj-base`.
      3. Proves 0.0 ULP `torch.equal` on BOTH `Y` and `UV` for forward (`s <= 0.5`) AND mirrored (`s > 0.5`),
         plus exact `s = 0.0` untouched passthrough AND on-the-fly owner-map parity.
    Works on both 4K CUDA (real O15) and synthetic CPU tensors (pure-CPU unit test).
    """
    dev = torch.device(device)
    registry = load_registry()
    pipe = DejudderPipeline(registry=registry, cache=None, device=dev)
    k = int(place_spec["k"])
    nm = str(place_spec["name"])
    mode = int(place_spec["mode"])

    src_base = source_override if source_override is not None else FilmPlaceSource(place_spec, manifest, dev)
    Y_sample, U_sample, _ = src_base.frame(k)
    H_h, W_h = int(U_sample.shape[-2]), int(U_sample.shape[-1])
    HC, WC = H_h // 4, W_h // 4
    dev_str = str(dev)
    is_default_4k = (H_h == 1080 and W_h == 1920 and dev.type == "cuda")

    saved_mods = {nm_m: sys.modules.pop(nm_m, None) for nm_m in _ISOLATED_FROZEN_MODS}
    prev_env = {ek: os.environ.get(ek) for ek in ("MAPS", "CAM", "SV")}
    os.environ["MAPS"] = "pl"
    os.environ["CAM"] = "0"
    all_ok = True

    try:
        def _load_frozen_mod(mod_name: str, filename: str, reps: Sequence[Tuple[str, str]] = ()):
            path = os.path.join(l12_setl_dir, filename)
            with open(path, "r", encoding="utf-8") as fh:
                code = fh.read()
            if dev.type != "cuda":
                code = code.replace('dev="cuda"', f'dev="{dev_str}"')
            for old, new in reps:
                assert old in code, f"Pattern {old!r} missing in {filename}"
                code = code.replace(old, new)
            mod = types.ModuleType(mod_name)
            mod.__file__ = path
            sys.modules[mod_name] = mod
            exec(compile(code, path, "exec"), mod.__dict__)
            return mod

        fd_l12 = _load_frozen_mod("field", "field.py")
        cm_reps: List[Tuple[str, str]] = []
        wl_reps: List[Tuple[str, str]] = []
        ow_reps: List[Tuple[str, str]] = []
        sf_reps: List[Tuple[str, str]] = []
        if not is_default_4k:
            cm_reps = [
                ("(x-960)/960,(y-540)/960", f"(x-{W_h/2.0})/{W_h/2.0},(y-{H_h/2.0})/{W_h/2.0}"),
                ("if len(k)<200:", f"if len(k)<{min(200, max(12, (HC*WC)//4))}:"),
                (
                    "cell=(Y//120).long()*16+(X//120).long(); n=torch.zeros(9*16+16",
                    f"cell=(Y//{max(1, W_h//16)}).long()*{(W_h-1)//max(1, W_h//16)+1}+(X//{max(1, W_h//16)}).long(); n=torch.zeros({((H_h-1)//max(1, W_h//16)+2)*((W_h-1)//max(1, W_h//16)+1)}",
                ),
                (".clamp(min=60)", f".clamp(min={max(1.0, (max(1, W_h//16)/4.0)**2 / 15.0)})"),
                ("<60 or", f"<{max(4.0, W_h/32.0)} or"),
            ]
            wl_reps = [
                ("W=1920,H=1080", f"W={W_h},H={H_h}"),
                ("clamp(0,1079)", f"clamp(0,{H_h-1})"),
                ("clamp(0,1919)", f"clamp(0,{W_h-1})"),
                ("(1080,1920)", f"({H_h},{W_h})"),
                ("arange(1080,", f"arange({H_h},"),
                ("arange(1920,", f"arange({W_h},"),
            ]
            ow_reps = [("H,W,HC,WC=1080,1920,270,480", f"H,W,HC,WC={H_h},{W_h},{HC},{WC}")]
            sf_reps = [
                ("(x-960)/960,(y-540)/960", f"(x-{W_h/2.0})/{W_h/2.0},(y-{H_h/2.0})/{W_h/2.0}"),
                ("/960*400<=25", f"/{W_h/2.0}*{(W_h*5)/24.0}<=25"),
                (">=24", f">={min(24.0, max(4.0, W_h/80.0))}"),
            ]

        _load_frozen_mod("cam", "cam.py", reps=cm_reps)
        _load_frozen_mod("wall", "wall.py", reps=wl_reps)
        _load_frozen_mod("owner", "owner.py", reps=ow_reps)
        _load_frozen_mod("stiff", "stiff.py", reps=sf_reps)
        op_l12 = _load_frozen_mod("own_plain", "own_plain.py")
        pl_l12 = _load_frozen_mod("plain", "plain.py")

        # Build authentic place.py My(Place) adapter (or wrap source_override)
        if source_override is None:
            # Verify raw frames & own_film raw_motion match place.py's My(Place) bit-for-bit!
            of_dir = manifest["paths"]["own_film_dir"]
            if of_dir not in sys.path:
                sys.path.append(of_dir)
            import own_film as OF

            class _PlacePyRef:
                def __init__(self, dj_src: FilmPlaceSource):
                    self._s = dj_src
                    self.nm = dj_src.name
                    self.mode = dj_src.mode
                    self.lo = dj_src.lo
                    self.hi = dj_src.hi
                    self.key = (self.nm, self.mode)
                    self._r: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}

                def frame(self, i: int):
                    return self._s.frame(i)

                def raw(self, p_i: int):
                    if not (self.lo <= p_i < self.hi):
                        return None
                    if p_i not in self._r:
                        q = OF.own(self.nm, self.mode, p_i, True, dev="cpu")
                        if q is None:
                            return None
                        f_, g_ = [z.to(dev) / 2.0 for z in q[:2]]
                        tf_, tg_ = [z.to(dev).repeat_interleave(2, 0).repeat_interleave(2, 1) for z in q[2:]]
                        I_, J_ = self.frame(p_i)[2], self.frame(p_i + 1)[2]
                        a_, b_ = fd_l12.lean(I_, J_, f_, g_), fd_l12.lean(J_, I_, g_, f_)
                        a_[2] = torch.where(tf_ < 0.5, 99.0, a_[2])
                        b_[2] = torch.where(tg_ < 0.5, 99.0, b_[2])
                        self._r[p_i] = (a_, b_)
                    return self._r[p_i]

            R_place = _PlacePyRef(src_base)
            # Check raw_motion parity between place.py and dj-base FilmPlaceSource!
            raw_ref_k = R_place.raw(k)
            raw_dj_k = src_base.raw_motion(k, opt4_unsure_no_vote=False)
            assert raw_ref_k is not None and raw_dj_k is not None
            if not (torch.equal(raw_ref_k[0], raw_dj_k[0]) and torch.equal(raw_ref_k[1], raw_dj_k[1])):
                print(f"[verify place.py] {nm} raw_motion mismatch vs place.py!", flush=True)
                all_ok = False
        else:
            class _SyntheticPlaceRef:
                def __init__(self, dj_src: Any):
                    self._s = dj_src
                    self.lo = dj_src.lo
                    self.hi = dj_src.hi
                    self.key = (nm, mode)

                def frame(self, i: int):
                    return self._s.frame(i)

                def raw(self, p_i: int):
                    return self._s.raw_motion(p_i, opt4_unsure_no_vote=False) if self.lo <= p_i < self.hi else None

            R_place = _SyntheticPlaceRef(src_base)

        class _ViewPlace:
            def __init__(self, R, k_p: int):
                self.R, self.k = R, k_p
                self.lo, self.hi = R.lo, min(R.hi, k_p + 2)

            def frame(self, i: int):
                return self.R.frame(i)

            def raw(self, i: int):
                return self.R.raw(i) if self.lo <= i and i + 1 <= self.hi else None

        class _MirrorPlace:
            def __init__(self, V, k_p: int):
                self.V, self.k = V, k_p
                self.lo, self.hi = 2 * k_p + 1 - V.hi, 2 * k_p + 1 - V.lo

            def frame(self, i: int):
                return self.V.frame(2 * self.k + 1 - i)

            def raw(self, i: int):
                r = self.V.raw(2 * self.k - i)
                return (r[1], r[0]) if r else None

        # Exact place.py lines 15-19: build FP16 stored maps in memory (read-only; NEVER writes to soft/owner)
        stored_pl_maps: Dict[int, Dict[str, Any]] = {}
        for fi in range(max(R_place.lo, k - 2), min(R_place.hi, k + 3) + 1):
            op_l12.FR.clear()
            op_l12.WM.clear()
            Q_m = op_l12.ready_(R_place, fi, None, op_l12.D0)
            stored_pl_maps[fi] = _serialize_owner_map_place_py(Q_m)
            del Q_m
            if dev.type == "cuda" and torch.cuda.is_available():
                torch.cuda.empty_cache()

        def _ready_from_pl_mem(V, i, Wl, o):
            if i < V.lo or i > V.hi:
                return None
            if hasattr(V, "V"):
                return op_l12.Flip(_ready_from_pl_mem(V.V, 2 * V.k + 1 - i, Wl, o))
            return op_l12.Stored(stored_pl_maps[i])

        op_l12.ready = _ready_from_pl_mem
        pl_l12.ready = _ready_from_pl_mem

        class _OverlayStoredMapSource:
            """Read-only wrapper supplying the exact place.py:19 in-memory FP16 maps to dj-base."""

            def __init__(self, inner: Any, maps: Dict[int, Dict[str, Any]]):
                self._inner = inner
                self._maps = maps
                self.lo = inner.lo
                self.hi = inner.hi
                self.source_id = inner.source_id

            def frame(self, i: int):
                return self._inner.frame(i)

            def raw_motion(self, p_i: int, opt4_unsure_no_vote: bool = False):
                return self._inner.raw_motion(p_i, opt4_unsure_no_vote=opt4_unsure_no_vote)

            def matcher_trust(self, p_i: int):
                return self._inner.matcher_trust(p_i)

            def camera_pair(self, p_i: int, hc: int, wc: int, dev_: torch.device):
                return self._inner.camera_pair(p_i, hc, wc, dev_)

            def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0):
                return None if opt4_active else self._maps.get(i)

            def stored_repaired_motion(self, p_i: int):
                return self._inner.stored_repaired_motion(p_i)

            def stored_thing_labels(self, i: int):
                return self._inner.stored_thing_labels(i)

        src_dj_pl = _OverlayStoredMapSource(src_base, stored_pl_maps)

        for tag_s, s_val in shifts:
            pl_l12.CUT.clear()
            pl_l12.PRE.clear()
            op_l12.FR.clear()
            op_l12.ST_.clear()
            op_l12.WM.clear()
            if dev.type == "cuda" and torch.cuda.is_available():
                torch.cuda.empty_cache()

            V0 = _ViewPlace(R_place, k)
            mirrored = s_val > 0.5
            V_eff = _MirrorPlace(V0, k) if mirrored else V0
            s_eff = (1.0 - s_val) if mirrored else s_val
            Wl = types.SimpleNamespace(R=V_eff, k=k)
            Y_ref, U_ref = pl_l12.draw(V_eff.frame(k), V_eff.frame(k + 1), None, None, s_eff, {}, {}, None, Wl)
            Y_ref_c = Y_ref.detach().cpu()
            U_ref_c = U_ref.detach().cpu()
            if ref_y_perturbation != 0.0:
                Y_ref_c = Y_ref_c.clone()
                Y_ref_c[0, 0] = Y_ref_c[0, 0] + float(ref_y_perturbation)
            del Y_ref, U_ref
            pl_l12.CUT.clear()
            pl_l12.PRE.clear()
            op_l12.WM.clear()
            if dev.type == "cuda" and torch.cuda.is_available():
                torch.cuda.empty_cache()

            out_dj = pipe.run(src_dj_pl, k, s_val, preset="L12", film_hz=24000.0 / 1001.0)
            Y_dj, U_dj = out_dj.O.detach().cpu(), out_dj.C.detach().cpu()
            eq_y = torch.equal(Y_ref_c, Y_dj)
            eq_u = torch.equal(U_ref_c, U_dj)
            dy = float((Y_ref_c - Y_dj).abs().max())
            du = float((U_ref_c - U_dj).abs().max())
            print(
                f"[verify place.py] {nm} m{mode} k={k} {tag_s} (s={s_val:.2f}): "
                f"equal=({eq_y},{eq_u}) max_abs_diff=(dY={dy:g}, dU={du:g})",
                flush=True,
            )
            if not (eq_y and eq_u):
                all_ok = False

        # Verify s=0.0 untouched film-frame passthrough on film place
        A0_y, A0_u, _ = src_dj_pl.frame(k)
        out0 = pipe.run(src_dj_pl, k, 0.0, preset="L12")
        if not (out0.passthrough and torch.equal(out0.O.cpu(), A0_y.cpu()) and torch.equal(out0.C.cpu(), A0_u.cpu())):
            all_ok = False
    finally:
        for nm_m in _ISOLATED_FROZEN_MODS:
            sys.modules.pop(nm_m, None)
            if saved_mods[nm_m] is not None:
                sys.modules[nm_m] = saved_mods[nm_m]
        for ek, ev in prev_env.items():
            if ev is None:
                os.environ.pop(ek, None)
            else:
                os.environ[ek] = ev
        if source_override is None and hasattr(src_base, "clear_buffers"):
            src_base.clear_buffers()
        if dev.type == "cuda" and torch.cuda.is_available():
            torch.cuda.empty_cache()

    return all_ok


def verify_presets_bitexact(device: torch.device, shifts_per_clip: str = "2,4") -> bool:
    """Prove preset L12 == unmodified frozen_L12 (all 6 races + real film place O15 vs place.py)
    AND preset F == unmodified frozen_plain bit-for-bit across all 6 race cut-outs."""
    manifest = load_manifest()
    registry = load_registry()
    pipe = DejudderPipeline(registry=registry, cache=None, device=device)

    # 1. Verify frozen_L12 SHA1 integrity read-only
    l12_root = r"D:\codex\reviews-scratch\soft\owner\frozen_L12"
    fp_root = r"D:\codex\reviews-scratch\soft\behind\frozen_plain"
    with open(os.path.join(l12_root, "L12.sha1"), encoding="utf-8") as fh_sha:
        for line in fh_sha:
            h, fn = line.strip().split(" *")
            got = _sha1_file(os.path.join(l12_root, "setL", fn))
            assert got == h, f"frozen_L12 SHA1 mismatch on {fn}: expected {h}, got {got}"
    print("[verify-presets] frozen_L12 L12.sha1 verified PASS", flush=True)

    req_j = [int(x) for x in shifts_per_clip.split(",") if x.strip()]
    all_ok = True

    def _s_values_for_race(r_spec: Dict[str, Any]) -> List[Tuple[str, float]]:
        sp = int(r_spec["spacing"])
        js = [j for j in req_j if j < sp]
        if js:
            vals = [(f"j={j}", j / float(sp)) for j in js]
            if not any(s > 0.5 for _, s in vals):
                vals.append(("s=0.75", 0.75))
            return vals
        return [("s=0.50", 0.5), ("s=0.75", 0.75)]

    # 2. Prove preset L12 == unmodified frozen_L12/setL bit-for-bit across all 6 race cut-outs (s<=0.5 & s>0.5)
    prev_env = {k: os.environ.get(k) for k in ("MAPS", "CAM", "SV")}
    os.environ["MAPS"] = "v5"
    os.environ["CAM"] = "1"
    os.environ["SV"] = "ours"
    l12_setl = os.path.join(l12_root, "setL")
    try:
        with _isolated_module_dir(l12_setl):
            FrozenPair = importlib.import_module("pair")
            FrozenST = importlib.import_module("steps")
            FrozenPlainL12 = importlib.import_module("plain")
            FrozenOP = importlib.import_module("own_plain")

            def _clear_frozen_l12():
                FrozenPlainL12.CUT.clear()
                FrozenPlainL12.PRE.clear()
                FrozenOP.ST_.clear()
                FrozenOP.FR.clear()
                FrozenOP.WM.clear()
                if device.type == "cuda" and torch.cuda.is_available():
                    torch.cuda.empty_cache()

            for r_spec in manifest["full"]["races"]:
                clip, start_f = r_spec["clip"], int(r_spec["start_frame"])
                key = (clip, start_f)
                k = int(r_spec["pairs"][0])
                src = RaceCutoutSource(r_spec, manifest, device)
                R_ref = FrozenPair.Run(key, "leanf")

                for tag_s, s in _s_values_for_race(r_spec):
                    _clear_frozen_l12()
                    P_ref = FrozenST.Pic(FrozenST.View(R_ref, k, 1), k, 1)
                    Y_ref, U_ref = P_ref.plain(s, {}, {})
                    Y_ref_c, U_ref_c = Y_ref.detach().cpu(), U_ref.detach().cpu()
                    del Y_ref, U_ref, P_ref
                    _clear_frozen_l12()

                    out_l12 = pipe.run(src, k, s, preset="L12", film_hz=float(r_spec["film_hz"]))
                    Y_dj, U_dj = out_l12.O.detach().cpu(), out_l12.C.detach().cpu()
                    eq_y = torch.equal(Y_ref_c, Y_dj)
                    eq_u = torch.equal(U_ref_c, U_dj)
                    dy = float((Y_ref_c - Y_dj).abs().max())
                    du = float((U_ref_c - U_dj).abs().max())
                    print(
                        f"[verify L12] {clip}_{start_f} k={k} {tag_s} (s={s:.2f}): "
                        f"equal=({eq_y},{eq_u}) max_abs_diff=(dY={dy:g}, dU={du:g})",
                        flush=True,
                    )
                    if not (eq_y and eq_u):
                        all_ok = False

                    # Verify s=0 untouched bit-for-bit (MUST-KEEP #2)
                    A0_y, A0_u, _ = src.frame(k)
                    out0 = pipe.run(src, k, 0.0, preset="L12")
                    assert (
                        out0.passthrough
                        and torch.equal(out0.O.cpu(), A0_y.cpu())
                        and torch.equal(out0.C.cpu(), A0_u.cpu())
                    )

                src.clear_buffers()
                del R_ref
                _clear_frozen_l12()

        # 3. Prove preset L12 == frozen_L12/place.py bit-for-bit on real film place O15 (mode=1, k=4, s=0.4 & s=0.8)
        o15_spec = next(p for p in manifest["full"]["film_places"] if p["id"] == "O15")
        o15_ok = verify_film_place_bitexact(
            o15_spec,
            manifest,
            device,
            shifts=(("j=2", float(o15_spec["j"]) / float(o15_spec["step"])), ("j=4", 0.8)),
            l12_setl_dir=l12_setl,
        )
        if not o15_ok:
            all_ok = False

        # 4. Prove preset F == unmodified frozen_plain bit-for-bit across ALL 6 race cut-outs (s<=0.5 & s>0.5)
        with open(os.path.join(fp_root, "KEPT.txt"), encoding="utf-8") as fh_kept:
            kept_str = fh_kept.read().strip()
        _kept_expr = ast.parse(f"dict({kept_str})", mode="eval")
        if (
            not isinstance(_kept_expr.body, ast.Call)
            or not isinstance(_kept_expr.body.func, ast.Name)
            or _kept_expr.body.func.id != "dict"
            or _kept_expr.body.args
        ):
            raise ValueError(f"Unexpected KEPT.txt syntax: {kept_str!r}")
        kept_dict = {}
        for _kw in _kept_expr.body.keywords:
            if _kw.arg is None:
                raise ValueError(f"Unexpected **kwargs unpacking in KEPT.txt: {kept_str!r}")
            kept_dict[_kw.arg] = ast.literal_eval(_kw.value)

        with _isolated_module_dir(fp_root):
            FP_Pair = importlib.import_module("pair")
            FP_Steps = importlib.import_module("steps")
            for r_spec in manifest["full"]["races"]:
                clip, start_f = r_spec["clip"], int(r_spec["start_frame"])
                key = (clip, start_f)
                k = int(r_spec["pairs"][0])
                src = RaceCutoutSource(r_spec, manifest, device)
                R_fp = FP_Pair.Run(key, "leanf")

                for tag_s, s in _s_values_for_race(r_spec):
                    P_fp = FP_Steps.Pic(FP_Steps.View(R_fp, k, 1), k, 1)
                    Y_fp, U_fp = P_fp.plain(s, dict(kept_dict), {})
                    Y_fp_c, U_fp_c = Y_fp.detach().cpu(), U_fp.detach().cpu()
                    del Y_fp, U_fp, P_fp
                    if device.type == "cuda" and torch.cuda.is_available():
                        torch.cuda.empty_cache()

                    out_f = pipe.run(src, k, s, preset="F")
                    Y_dj_f, U_dj_f = out_f.O.detach().cpu(), out_f.C.detach().cpu()
                    eq_fy = torch.equal(Y_fp_c, Y_dj_f)
                    eq_fu = torch.equal(U_fp_c, U_dj_f)
                    dy_f = float((Y_fp_c - Y_dj_f).abs().max())
                    du_f = float((U_fp_c - U_dj_f).abs().max())
                    print(
                        f"[verify F  ] {clip}_{start_f} k={k} {tag_s} (s={s:.2f}): "
                        f"equal=({eq_fy},{eq_fu}) max_abs_diff=(dY={dy_f:g}, dU={du_f:g})",
                        flush=True,
                    )
                    if not (eq_fy and eq_fu):
                        all_ok = False

                src.clear_buffers()
                del R_fp
                if device.type == "cuda" and torch.cuda.is_available():
                    torch.cuda.empty_cache()
    finally:
        for k_e, v_e in prev_env.items():
            if v_e is None:
                os.environ.pop(k_e, None)
            else:
                os.environ[k_e] = v_e

    assert all_ok, "Preset bit-for-bit verification FAILED!"
    print("[verify-presets] ALL PASS: L12 == frozen_L12 (6 races + O15 vs place.py) & F == frozen_plain bit-for-bit!", flush=True)
    return True


def _build_source_for_case(case: Dict[str, Any], manifest: Dict[str, Any], device: torch.device, source_pool: Dict[str, Any]):
    grp = case["group"]
    spec = case["spec"]
    key = f"{grp}:{spec['id']}"
    if key not in source_pool:
        # Keep only 1 heavy source resident in VRAM at a time (4 GB VRAM safe)
        for old_s in source_pool.values():
            if hasattr(old_s, "clear_buffers"):
                old_s.clear_buffers()
        source_pool.clear()
        if device.type == "cuda" and torch.cuda.is_available():
            torch.cuda.empty_cache()
        if grp == "races":
            source_pool[key] = RaceCutoutSource(spec, manifest, device)
        elif grp == "film_places":
            source_pool[key] = FilmPlaceSource(spec, manifest, device)
        elif grp == "made_figures":
            source_pool[key] = MadeFigureSource(spec["kind"], manifest, device)
        else:
            raise ValueError(f"Unknown group {grp}")
    return source_pool[key]


def _safe_file_token(text: str) -> str:
    return "".join(c if (c.isalnum() or c in "-_") else "_" for c in str(text))


def _compute_scene_offsets_for_moments(
    src: Any,
    spec: Dict[str, Any],
    moments: Sequence[Tuple[int, float]],
    device: torch.device,
) -> List[np.ndarray]:
    """Compute cumulative camera offsets at crop center for any ordered list of `(pair_k, s_frac)` moments."""
    if not moments:
        return []
    k_ref = int(moments[0][0])
    Y_ref = src.frame(k_ref)[0]
    H4, W4 = Y_ref.shape[-2:]
    box = spec.get("crop") or (0, 0, W4, H4)
    cx_4k = float(box[0] + box[2] / 2.0)
    cy_4k = float(box[1] + box[3] / 2.0)
    hc, wc = max(1, H4 // 8), max(1, W4 // 8)
    ci = int(max(0, min(hc - 1, cy_4k // 8.0)))
    cj = int(max(0, min(wc - 1, cx_4k // 8.0)))
    offs = [np.zeros(2, dtype=np.float64)]
    for idx_s in range(1, len(moments)):
        k_prev, s_prev = int(moments[idx_s - 1][0]), float(moments[idx_s - 1][1])
        k_cur, s_cur = int(moments[idx_s][0]), float(moments[idx_s][1])
        dt = (k_cur + s_cur) - (k_prev + s_prev)
        cam_p = src.camera_pair(k_prev, hc, wc, device)
        if cam_p is not None and cam_p[0] is not None:
            v_half = cam_p[0][:, ci, cj].detach().cpu().numpy().astype(np.float64)
            v_4k = 2.0 * v_half
        else:
            v_4k = np.zeros(2, dtype=np.float64)
        offs.append(offs[-1] + v_4k * dt)
    return offs


def _compute_scene_offsets_for_flicker(
    src: Any,
    spec: Dict[str, Any],
    seq: List[List[int]],
    k0: int,
    device: torch.device,
) -> List[np.ndarray]:
    """Compute cumulative camera offsets at crop center matching soft\\owner\\flicker.py:8-9."""
    sp = float(spec.get("spacing", spec.get("step", 5)))
    moments = [(k0 + int(p), float(j) / sp) for p, j in seq]
    return _compute_scene_offsets_for_moments(src, spec, moments, device)


def run_evaluation(
    configs: List[Tuple[str, str, Dict[str, Any]]],
    mode: str,
    device: torch.device,
    out_dir: str,
    run_tag: str,
    use_cache: bool = True,
    make_sheets: bool = True,
    time_limit_s: Optional[float] = None,
    rule_comparison: bool = True,
    manifest_override: Optional[Dict[str, Any]] = None,
    cases_override: Optional[List[Dict[str, Any]]] = None,
    source_builder: Optional[Callable[[Dict[str, Any], Dict[str, Any], torch.device, Dict[str, Any]], Any]] = None,
    cache_dir: Optional[str] = None,
) -> Dict[str, Any]:
    """Run one or more (label, engine, switches) configs over fixed test set and output unified table, flicker & sheets.

    Cold station compute timing guarantee:
      - Evaluates `configs` BEFORE `BEST` / `F` references (reusing matching renders cleanly).
      - Any stage hash not yet cold-timed in THIS session bypasses cache reads to measure genuine uncached
        compute time, records it in `session_compute_ms`, and populates the stage cache so ablations stay fast
        while every reported `st{i}_ms` is genuine compute ms (never cache-load ms!).
    """
    t_start = time.time()
    manifest = manifest_override if manifest_override is not None else load_manifest()
    registry = load_registry()
    if rule_comparison:
        for lbl, _eng, sw in configs:
            registry.assert_allowed_for_comparison(sw)
    eff_cache_dir = cache_dir if cache_dir is not None else os.path.join(ROOT, "cache")
    cache = StageCache(registry, cache_dir=eff_cache_dir, enable_disk=True) if use_cache else None
    pipe = DejudderPipeline(registry=registry, cache=cache, device=device)
    cases = cases_override if cases_override is not None else resolve_test_cases(mode, manifest)
    src_factory = source_builder if source_builder is not None else _build_source_for_case

    _, best_sw = registry.resolve_preset("BEST")
    ref_out_dir = os.path.join(out_dir, "renders")
    os.makedirs(ref_out_dir, exist_ok=True)

    shown_order_seq: List[List[int]] = manifest.get(
        "shown_order_seq", [[0, 0], [0, 2], [0, 4], [1, 1], [1, 3], [2, 0], [2, 2], [2, 4]]
    )
    seq_nonzero = {(int(p), int(j)) for p, j in shown_order_seq if int(j) != 0}

    rows: List[Dict[str, Any]] = []
    source_pool: Dict[str, Any] = {}
    sheet_candidates: Dict[Tuple[str, str], List[Dict[str, Any]]] = {}
    # Session-local cold compute timing table: (case_key, stage_num, stage_hash) -> genuine cold compute ms
    session_compute_ms: Dict[Tuple[str, int, str], float] = {}
    # Collect renders for flicker:
    #   flicker_buf[(lbl, grp, clip_id)] = list of records (pair_k, j, s, has_truth, cand_bgr, real_bgr, base_a_bgr)
    flicker_records: Dict[Tuple[str, str, str], List[Dict[str, Any]]] = {}
    flicker_race_slots: Dict[Tuple[str, str], Dict[Tuple[int, int], Tuple[np.ndarray, np.ndarray]]] = {}
    flicker_offsets: Dict[str, List[np.ndarray]] = {}
    clip_meta_map: Dict[Tuple[str, str], Tuple[Any, Dict[str, Any]]] = {}
    case_clip_map: Dict[Tuple[str, str], Tuple[str, str]] = {}  # (lbl, case_id) -> (grp, clip_id)

    for case in cases:
        if time_limit_s is not None and (time.time() - t_start) > time_limit_s:
            print(f"[run] Time limit {time_limit_s}s reached; stopping cleanly with {len(rows)} rows.", flush=True)
            break

        src = src_factory(case, manifest, device, source_pool)
        grp = case["group"]
        cid = case["case_id"]
        clip_id = str(case["spec"].get("id", cid))
        clip_meta_map[(grp, clip_id)] = (src, case["spec"])
        k = int(case["pair_k"])
        s = float(case["s"])
        box = tuple(case["spec"]["crop"]) if (grp == "races" and case["spec"].get("crop") is not None) else None

        # Obtain ground truth strictly for judging/scoring (NEVER passed to pipeline!)
        truth_y = truth_u = truth_labels = None
        if grp == "races":
            truth_y, truth_u = src.truth(k, int(case["j"]))
        elif grp == "film_places" and case["spec"].get("has_truth"):
            tr = src.truth(k, int(case["j"]))
            if tr is not None:
                truth_y, truth_u = tr
        elif grp == "made_figures":
            truth_y, truth_u, truth_labels = src.truth(k, s)

        ref_idx_nearest = select_judder_reference_idx(k, s, "nearest")
        base_a_fr = src.frame(ref_idx_nearest)
        base_a_y, base_a_u = base_a_fr[0], base_a_fr[1]
        hdr = getattr(src, "hdr", False)

        fl_k0 = case["spec"].get("flicker_k0") if grp == "races" else None
        fl_clip_id = clip_id if fl_k0 is not None else ""
        fl_slot = (k - int(fl_k0), int(case["j"])) if (fl_k0 is not None and case.get("j") is not None) else None
        if fl_k0 is not None and fl_clip_id not in flicker_offsets:
            flicker_offsets[fl_clip_id] = _compute_scene_offsets_for_flicker(
                src, case["spec"], shown_order_seq, int(fl_k0), device
            )

        # 1. Run target `configs` FIRST with genuine cold compute timing (never warmed by BEST beforehand!)
        cfg_results: List[Tuple[str, str, Dict[str, Any], Any, torch.Tensor, torch.Tensor, Dict[int, float], float]] = []
        ref_cache: Dict[str, Tuple[torch.Tensor, torch.Tensor]] = {}
        for lbl, eng, sw in configs:
            if cache is not None and eng == "dj_base":
                sw_val = registry.validate_switches(sw, rule_comparison=rule_comparison)
                rt_key = {
                    "source_id": str(src.source_id),
                    "pair_k": int(k),
                    "s": round(float(s), 8),
                    "film_hz": round(float(case["film_hz"]), 6),
                    "step": 1,
                    "clock_state": "direct",
                    "grid_num": 0,
                    "display_hz": 0.0,
                }
                inp_fps = fingerprint_source_inputs(src, k, 1, sw_val)
                st_hashes = {
                    st_i: cache.stage_hash(
                        cid, st_i, sw_val, engine=eng, runtime_key=rt_key, input_key=inp_fps.get(st_i)
                    )
                    for st_i in range(1, 8)
                }
                un_timed = {st_i for st_i in range(1, 8) if (cid, st_i, st_hashes[st_i]) not in session_compute_ms}
            else:
                st_hashes = {}
                un_timed = set()

            out = pipe.run(
                src,
                k,
                s,
                switches=sw,
                engine=eng,
                case_key=cid,
                film_hz=case["film_hz"],
                rule_comparison=rule_comparison,
                bypass_stages=un_timed if un_timed else None,
            )
            O_cpu, C_cpu = out.O.detach().cpu(), out.C.detach().cpu()

            # Resolve genuine cold compute ms per station (never cache-load ms!)
            cold_ms: Dict[int, float] = {}
            for st_i in range(1, 8):
                h_cur = st_hashes.get(st_i)
                if st_i in out.station_compute_ms:
                    c_ms = float(out.station_compute_ms[st_i])
                    if h_cur is not None:
                        session_compute_ms[(cid, st_i, h_cur)] = c_ms
                    cold_ms[st_i] = c_ms
                elif h_cur is not None and (cid, st_i, h_cur) in session_compute_ms:
                    cold_ms[st_i] = session_compute_ms[(cid, st_i, h_cur)]
                else:
                    cold_ms[st_i] = float(out.station_time_ms.get(st_i, 0.0))
            wall_ms = float(sum(out.station_time_ms.values()))

            # Reuse already-rendered BEST / F references cleanly (zero duplicate compute!)
            if eng == "dj_base" and "BEST" not in ref_cache:
                sw_norm = registry.validate_switches(sw, rule_comparison=rule_comparison)
                if sw_norm == best_sw:
                    ref_cache["BEST"] = (O_cpu, C_cpu)
            if eng == "frozen_plain" and "F" not in ref_cache:
                ref_cache["F"] = (O_cpu, C_cpu)

            cfg_results.append((lbl, eng, sw, out, O_cpu, C_cpu, cold_ms, wall_ms))

        # 2. Fill missing BEST and F references AFTER target configs (reusing cache cleanly for speed)
        for ref_name, ref_eng, ref_sw in (("BEST", "dj_base", best_sw), ("F", "frozen_plain", {})):
            if ref_name not in ref_cache:
                r_out = pipe.run(src, k, s, switches=ref_sw, engine=ref_eng, case_key=cid, film_hz=case["film_hz"])
                ref_cache[ref_name] = (r_out.O.detach().cpu(), r_out.C.detach().cpu())

        real_bgr_cached: Optional[np.ndarray] = None
        f_bgr_cached: Optional[np.ndarray] = None
        b_bgr_cached: Optional[np.ndarray] = None
        base_a_bgr_cached: Optional[np.ndarray] = None
        frame_k_yu = (src.frame(k)[0].detach().cpu(), src.frame(k)[1].detach().cpu())
        frame_k1_yu = (src.frame(k + 1)[0].detach().cpu(), src.frame(k + 1)[1].detach().cpu())

        # 3. Score, collect flicker, and build worst-place sheet entries
        for lbl, eng, sw, out, O_cpu, C_cpu, cold_ms, wall_ms in cfg_results:
            fb_full_pct = round(float(out.would_need_fallback_pct), 4)
            parts_pct: Dict[str, float] = {}
            if box is not None and out.unsure_mask4 is not None:
                bx, by, bcw, bch = box
                u_crop = out.unsure_mask4[by : by + bch, bx : bx + bcw]
                if out.bar4_eff is not None:
                    act_crop = ~out.bar4_eff[by : by + bch, bx : bx + bcw]
                else:
                    act_crop = torch.ones_like(u_crop, dtype=torch.bool)
                denom_crop = max(float(act_crop.float().sum()), 1.0)
                fb_pct_reported = round(100.0 * float((u_crop & act_crop).float().sum()) / denom_crop, 4)
                fb_scope = "crop"
                for pname in UNIFIED_DOUBT_PARTS:
                    pm = out.unsure_parts4.get(pname)
                    if pm is not None:
                        p_crop = pm[by : by + bch, bx : bx + bcw] & act_crop
                        parts_pct[f"fb_{pname}_pct"] = round(100.0 * float(p_crop.float().sum()) / denom_crop, 4)
                    else:
                        parts_pct[f"fb_{pname}_pct"] = round(float(out.unsure_breakdown.get(f"{pname}_pct", 0.0)), 4)
                other_union_crop = torch.zeros_like(act_crop, dtype=torch.bool)
                for pname in OTHER_DOUBT_PARTS:
                    pm = out.unsure_parts4.get(pname)
                    if pm is not None:
                        other_union_crop |= pm[by : by + bch, bx : bx + bcw] & act_crop
                parts_pct["fb_other_union_pct"] = round(100.0 * float(other_union_crop.float().sum()) / denom_crop, 4)
            else:
                fb_pct_reported = fb_full_pct
                fb_scope = "full_active"
                for pname in UNIFIED_DOUBT_PARTS:
                    parts_pct[f"fb_{pname}_pct"] = round(float(out.unsure_breakdown.get(f"{pname}_pct", 0.0)), 4)
                if out.unsure_parts4 and out.unsure_mask4 is not None:
                    act_full = (
                        ~out.bar4_eff
                        if out.bar4_eff is not None
                        else torch.ones_like(out.unsure_mask4, dtype=torch.bool)
                    )
                    denom_full = max(float(act_full.float().sum()), 1.0)
                    other_union_full = torch.zeros_like(act_full, dtype=torch.bool)
                    for pname in OTHER_DOUBT_PARTS:
                        pm = out.unsure_parts4.get(pname)
                        if pm is not None:
                            other_union_full |= pm & act_full
                    parts_pct["fb_other_union_pct"] = round(100.0 * float(other_union_full.float().sum()) / denom_full, 4)
                else:
                    parts_pct["fb_other_union_pct"] = round(
                        min(fb_full_pct, sum(float(parts_pct.get(f"fb_{p}_pct", 0.0)) for p in OTHER_DOUBT_PARTS)),
                        4,
                    )

            row: Dict[str, Any] = {
                "label": lbl,
                "group": grp,
                "case_id": cid,
                "clip_id": clip_id,
                "passthrough": out.passthrough,
                "would_need_fallback_pct": fb_pct_reported,
                "would_need_fallback_full_pct": fb_full_pct,
                "would_need_fallback_scope": fb_scope,
                **parts_pct,
                "flicker_status": "",
                "worst_crop_method": "-",
            }
            for st_i in range(1, 8):
                row[f"st{st_i}_ms"] = round(cold_ms.get(st_i, 0.0), 1)
            row["total_ms"] = round(sum(cold_ms.values()), 1)
            row["wall_ms"] = round(wall_ms, 1)

            if truth_y is not None:
                t_cpu = truth_y.detach().cpu()
                tu_cpu = truth_u.detach().cpu() if truth_u is not None else None
                if grp == "made_figures" and truth_labels is not None:
                    sc_fig = score_made_figure(O_cpu, t_cpu, truth_labels.detach().cpu(), o_uv=C_cpu, t_uv=tu_cpu)
                    row.update(sc_fig)
                    row["removed_pct"] = "-"
                    row["damaged_pct"] = "-"
                    row["colour_removed_pct"] = "-"
                    row["colour_damaged_pct"] = "-"
                else:
                    dual_sc = score_picture_dual_ref(
                        O_cpu,
                        frame_k_yu[0],
                        frame_k1_yu[0],
                        t_cpu,
                        s,
                        box=box,
                        o_uv=C_cpu,
                        frame_k_uv=frame_k_yu[1],
                        frame_k1_uv=frame_k1_yu[1],
                        t_uv=tu_cpu,
                    )
                    row.update(dual_sc["nearest"])
                    hk_sc = dual_sc["hold_k"]
                    row["hold_k_removed_pct"] = hk_sc["removed_pct"]
                    row["hold_k_damaged_pct"] = hk_sc["damaged_pct"]
                    row["hold_k_small_pct"] = hk_sc["small_pct"]
                    row["hold_k_held_pct"] = hk_sc["held_pct"]
                    if "colour_removed_pct" in hk_sc:
                        row["hold_k_colour_removed_pct"] = hk_sc["colour_removed_pct"]
                        row["hold_k_colour_damaged_pct"] = hk_sc["colour_damaged_pct"]
                    row["clearly_wrong_px"] = "-"
                    row["colour_clearly_wrong_px"] = "-"
                cmp_best = compare_area_vs_reference(
                    O_cpu, ref_cache["BEST"][0], t_cpu, box=box,
                    cand_uv=C_cpu, ref_uv=ref_cache["BEST"][1], truth_uv=tu_cpu,
                )
                cmp_f = compare_area_vs_reference(
                    O_cpu, ref_cache["F"][0], t_cpu, box=box,
                    cand_uv=C_cpu, ref_uv=ref_cache["F"][1], truth_uv=tu_cpu,
                )
                row["better_vs_BEST_pct"] = cmp_best["area_better_pct"]
                row["worse_vs_BEST_pct"] = cmp_best["area_worse_pct"]
                row["colour_better_vs_BEST_pct"] = cmp_best.get("colour_area_better_pct", "-")
                row["colour_worse_vs_BEST_pct"] = cmp_best.get("colour_area_worse_pct", "-")
                row["better_vs_F_pct"] = cmp_f["area_better_pct"]
                row["worse_vs_F_pct"] = cmp_f["area_worse_pct"]
                row["colour_better_vs_F_pct"] = cmp_f.get("colour_area_better_pct", "-")
                row["colour_worse_vs_F_pct"] = cmp_f.get("colour_area_worse_pct", "-")
            else:
                row["removed_pct"] = "N/A(24p)"
                row["damaged_pct"] = "N/A(24p)"
                row["colour_removed_pct"] = "N/A(24p)"
                row["colour_damaged_pct"] = "N/A(24p)"
                row["colour_worst_1pct"] = "N/A(24p)"
                row["clearly_wrong_px"] = "-"
                row["colour_clearly_wrong_px"] = "-"
                row["soft_tiles_pct"] = "N/A(24p)"
                row["better_vs_BEST_pct"] = "-"
                row["worse_vs_BEST_pct"] = "-"
                row["colour_better_vs_BEST_pct"] = "-"
                row["colour_worse_vs_BEST_pct"] = "-"
                row["better_vs_F_pct"] = "-"
                row["worse_vs_F_pct"] = "-"
                row["colour_better_vs_F_pct"] = "-"
                row["colour_worse_vs_F_pct"] = "-"

            rows.append(row)
            case_clip_map[(lbl, cid)] = (grp, clip_id)

            need_bgr_for_flicker = (
                (fl_slot is not None and fl_slot in seq_nonzero and truth_y is not None and truth_u is not None)
                or (grp in ("races", "film_places"))
            )
            if make_sheets or need_bgr_for_flicker:
                cand_bgr = yuv_to_bgr8(O_cpu, C_cpu, box=box, hdr=hdr)
                if real_bgr_cached is None and truth_y is not None and truth_u is not None:
                    real_bgr_cached = yuv_to_bgr8(truth_y.detach().cpu(), truth_u.detach().cpu(), box=box, hdr=hdr)
                if base_a_bgr_cached is None:
                    base_a_bgr_cached = yuv_to_bgr8(frame_k_yu[0], frame_k_yu[1], box=box, hdr=hdr)
                if fl_slot is not None and fl_slot in seq_nonzero and real_bgr_cached is not None:
                    flicker_race_slots.setdefault((lbl, fl_clip_id), {})[fl_slot] = (cand_bgr, real_bgr_cached)
                flicker_records.setdefault((lbl, grp, clip_id), []).append(
                    {
                        "pair_k": k,
                        "j": case.get("j"),
                        "s": s,
                        "has_truth": truth_y is not None,
                        "cand_bgr": cand_bgr,
                        "real_bgr": real_bgr_cached,
                        "film_a_bgr": base_a_bgr_cached,
                    }
                )

                if make_sheets:
                    if f_bgr_cached is None:
                        f_bgr_cached = yuv_to_bgr8(ref_cache["F"][0], ref_cache["F"][1], box=box, hdr=hdr)
                    if b_bgr_cached is None:
                        b_bgr_cached = yuv_to_bgr8(ref_cache["BEST"][0], ref_cache["BEST"][1], box=box, hdr=hdr)

                    # MUST-FIX #1: Without truth, compute worst place from A/B motion + F + unsure (excluding bars!)
                    a_w_bgr = b_w_bgr = a_val = b_val = uns_np = act_np = None
                    if real_bgr_cached is None:
                        A_eff_yu = frame_k1_yu if out.mirrored else frame_k_yu
                        B_eff_yu = frame_k_yu if out.mirrored else frame_k1_yu
                        s_eff_cur = (1.0 - s) if out.mirrored else s
                        a_w_bgr, a_val, b_w_bgr, b_val = warp_pair_bgr_for_worst_check(
                            A_eff_yu,
                            B_eff_yu,
                            out.motion_a_half,
                            out.motion_b_half,
                            s_eff_cur,
                            box=box,
                            hdr=hdr,
                            direct_shown_flow=out.motion_direct_shown,
                        )
                        if out.unsure_mask4 is not None:
                            u_m = out.unsure_mask4.detach().cpu().numpy().astype(bool)
                            uns_np = u_m[box[1] : box[1] + box[3], box[0] : box[0] + box[2]] if box is not None else u_m
                        if out.bar4_eff is not None:
                            a_m = (~out.bar4_eff.detach().cpu().numpy().astype(bool))
                            act_np = a_m[box[1] : box[1] + box[3], box[0] : box[0] + box[2]] if box is not None else a_m

                    x0, y0, worst_method = find_worst_crop(
                        cand_bgr,
                        real_bgr_cached,
                        a_warped_bgr=a_w_bgr,
                        b_warped_bgr=b_w_bgr,
                        a_valid_mask=a_val,
                        b_valid_mask=b_val,
                        f_bgr=f_bgr_cached,
                        unsure_mask=uns_np,
                        active_mask=act_np,
                        return_reason=True,
                    )
                    row["worst_crop_method"] = worst_method
                    row["worst_crop_xy"] = [int(x0), int(y0)]
                    worst_rank = (
                        float(row.get("worst_1pct", 0.0))
                        if isinstance(row.get("worst_1pct"), (int, float))
                        else float(row["clearly_wrong_px"])
                        if isinstance(row.get("clearly_wrong_px"), (int, float))
                        else float(row.get("would_need_fallback_pct", 0.0))
                    )
                    sheet_candidates.setdefault((lbl, grp), []).append(
                        {
                            "rank": worst_rank,
                            "title": f"{cid} | {lbl} | rem={row['removed_pct']} dmg={row['damaged_pct']} soft={row['soft_tiles_pct']} fb={row['would_need_fallback_pct']}% | {worst_method}",
                            "worst_crop_method": worst_method,
                            "crop_xy": (x0, y0),
                            "real": real_bgr_cached,
                            "F": f_bgr_cached,
                            "BEST": b_bgr_cached,
                            "cand": cand_bgr,
                            "cand_label": lbl,
                            "cand_sub": f"Y vs BEST +{row['better_vs_BEST_pct']}/-{row['worse_vs_BEST_pct']}% | C +{row['colour_better_vs_BEST_pct']}/-{row['colour_worse_vs_BEST_pct']}%",
                        }
                    )

            print(
                f"[{lbl:<22s}] {cid:<24s} rem={row['removed_pct']} dmg={row['damaged_pct']} "
                f"c_dmg={row['colour_damaged_pct']} cw={row['clearly_wrong_px']} soft={row['soft_tiles_pct']} "
                f"need_fb={row['would_need_fallback_pct']}%({fb_scope}) cold={row['total_ms']}ms wall={row['wall_ms']}ms",
                flush=True,
            )

    # Compute shown-order flicker for EVERY (label, group, clip_id) — NEVER silently blank/missing!
    flicker_summary: Dict[str, Dict[str, Any]] = {}
    clip_flicker_status: Dict[Tuple[str, str, str], str] = {}

    for (lbl, grp, clip_id), recs in sorted(flicker_records.items()):
        # 1. Full shown_order_seq with truth (exact flicker.py)
        slot_map = flicker_race_slots.get((lbl, clip_id), {})
        if grp == "races" and slot_map and all(slot in slot_map for slot in seq_nonzero):
            rend_seq: List[Optional[np.ndarray]] = []
            real_seq: List[Optional[np.ndarray]] = []
            n_untouched = 0
            for p_rel, j_rel in shown_order_seq:
                if int(j_rel) == 0:
                    rend_seq.append(None)
                    real_seq.append(None)
                    n_untouched += 1
                else:
                    c_im, r_im = slot_map[(int(p_rel), int(j_rel))]
                    rend_seq.append(c_im)
                    real_seq.append(r_im)
            fl_res = compute_shown_order_flicker(
                rend_seq, real_seq, scene_offsets=flicker_offsets.get(clip_id)
            )
            fl_res["untouched_frames"] = n_untouched
            fl_res["total_refreshes"] = len(shown_order_seq)
            fl_res["status"] = "computed_full"
            flicker_summary.setdefault(lbl, {})[clip_id] = fl_res
            status_str = (
                f"fixed={fl_res['fixed']['worst_1pct_jump_255']} "
                f"cg={fl_res['fixed']['comes_and_goes_tiles']} "
                f"scene={fl_res['scene']['worst_1pct_jump_255']} "
                f"(untouched={n_untouched}/{len(shown_order_seq)})"
            )
            clip_flicker_status[(lbl, grp, clip_id)] = status_str
            print(f"[flicker:{lbl}][{clip_id}] {status_str}", flush=True)
            continue

        # 2. Partial multi-moment sequence (>= 2 rendered moments)
        recs_sorted = sorted(recs, key=lambda d: (int(d["pair_k"]), float(d["s"])))
        if len(recs_sorted) >= 2:
            if all(r["has_truth"] and r["real_bgr"] is not None for r in recs_sorted):
                rend_p: List[Optional[np.ndarray]] = [None]  # leading untouched film frame
                real_p: List[Optional[np.ndarray]] = [None]
                moments_p: List[Tuple[int, float]] = [(int(recs_sorted[0]["pair_k"]), 0.0)]
                n_unt = 1
                prev_k = recs_sorted[0]["pair_k"]
                for r_i in recs_sorted:
                    if r_i["pair_k"] != prev_k:
                        rend_p.append(None)
                        real_p.append(None)
                        moments_p.append((int(r_i["pair_k"]), 0.0))
                        n_unt += 1
                        prev_k = r_i["pair_k"]
                    rend_p.append(r_i["cand_bgr"])
                    real_p.append(r_i["real_bgr"])
                    moments_p.append((int(r_i["pair_k"]), float(r_i["s"])))
                offs_p = flicker_offsets.get(clip_id)
                if offs_p is None or len(offs_p) != len(rend_p):
                    if (grp, clip_id) in clip_meta_map:
                        offs_p = _compute_scene_offsets_for_moments(
                            clip_meta_map[(grp, clip_id)][0],
                            clip_meta_map[(grp, clip_id)][1],
                            moments_p,
                            device,
                        )
                    else:
                        offs_p = None
                fl_res = compute_shown_order_flicker(rend_p, real_p, scene_offsets=offs_p)
                fl_res["untouched_frames"] = n_unt
                fl_res["total_refreshes"] = len(rend_p)
                fl_res["status"] = "computed_partial"
                flicker_summary.setdefault(lbl, {})[clip_id] = fl_res
                status_str = (
                    f"fixed={fl_res['fixed']['worst_1pct_jump_255']} "
                    f"cg={fl_res['fixed']['comes_and_goes_tiles']} "
                    f"(partial {len(recs_sorted)}m, untouched={n_unt}/{len(rend_p)})"
                )
            else:
                # Multi-moment 24p sequence without truth: include untouched film frames + rendered frames
                shown_nt: List[np.ndarray] = [recs_sorted[0]["film_a_bgr"]]
                moments_nt: List[Tuple[int, float]] = [(int(recs_sorted[0]["pair_k"]), 0.0)]
                n_unt = 1
                prev_k = recs_sorted[0]["pair_k"]
                for r_i in recs_sorted:
                    if r_i["pair_k"] != prev_k:
                        shown_nt.append(r_i["film_a_bgr"])
                        moments_nt.append((int(r_i["pair_k"]), 0.0))
                        n_unt += 1
                        prev_k = r_i["pair_k"]
                    shown_nt.append(r_i["cand_bgr"])
                    moments_nt.append((int(r_i["pair_k"]), float(r_i["s"])))
                offs_nt = flicker_offsets.get(clip_id)
                if offs_nt is None or len(offs_nt) != len(shown_nt):
                    if (grp, clip_id) in clip_meta_map:
                        offs_nt = _compute_scene_offsets_for_moments(
                            clip_meta_map[(grp, clip_id)][0],
                            clip_meta_map[(grp, clip_id)][1],
                            moments_nt,
                            device,
                        )
                    else:
                        offs_nt = None
                fl_nt = compute_shown_order_flicker_notruth(shown_nt, scene_offsets=offs_nt)
                fl_nt["untouched_frames"] = n_unt
                fl_nt["total_refreshes"] = len(shown_nt)
                fl_nt["status"] = "computed_notruth_24p"
                flicker_summary.setdefault(lbl, {})[clip_id] = fl_nt
                status_str = (
                    f"notruth_jump={fl_nt['fixed']['worst_1pct_jump_255']} "
                    f"spike={fl_nt['fixed']['worst_1pct_spike_255']} "
                    f"(untouched={n_unt}/{len(shown_nt)})"
                )
            clip_flicker_status[(lbl, grp, clip_id)] = status_str
            print(f"[flicker:{lbl}][{clip_id}] {status_str}", flush=True)
            continue

        # 3. Single-frame place / quick-set single moment -> explicit honest reason (NEVER blank!)
        has_tr = bool(recs_sorted[0]["has_truth"]) if recs_sorted else False
        reason_na = "n/a (single-frame place)" if has_tr else "n/a (single-frame place, no truth 24p)"
        clip_flicker_status[(lbl, grp, clip_id)] = reason_na
        flicker_summary.setdefault(lbl, {})[clip_id] = {"status": reason_na, "group": grp, "moments": len(recs_sorted)}

    for r in rows:
        key_c = (str(r["label"]), str(r["group"]), str(r.get("clip_id", r["case_id"])))
        if key_c in clip_flicker_status:
            r["flicker_status"] = clip_flicker_status[key_c]
        else:
            r["flicker_status"] = "n/a (single-frame place)"

    # Generate <= 1800 px wide worst-places sheet per (config, group)
    sheet_paths: Dict[str, str] = {}
    if make_sheets:
        sheets_dir = os.path.join(out_dir, "sheets")
        multi_cfg = len(configs) > 1
        for (lbl, grp), items in sorted(sheet_candidates.items()):
            if not items:
                continue
            items_sorted = sorted(items, key=lambda d: d["rank"], reverse=True)[:6]
            if multi_cfg:
                s_key = f"{lbl}:{grp}"
                s_fname = f"{run_tag}_{_safe_file_token(lbl)}_{grp}_worst.png"
            else:
                s_key = grp
                s_fname = f"{run_tag}_{grp}_worst.png"
            sp_path, sp_shape = build_worst_places_sheet(
                items_sorted,
                os.path.join(sheets_dir, s_fname),
                f"dj-base {run_tag} [{lbl}] ({mode}) — WORST {grp} places (<=1800px)",
            )
            sheet_paths[s_key] = sp_path
            print(f"[sheet] {s_key}: {sp_path} shape={sp_shape}", flush=True)

    paths = write_unified_report(rows, out_dir, run_tag, flicker_summary=flicker_summary)
    grp_summary = summarize_by_group(rows)
    for lbl_s, grps in grp_summary.items():
        for grp_name in ("races", "film_places", "made_figures"):
            if grp_name in grps:
                gs = grps[grp_name]
                print(
                    f"[summary:{lbl_s}][{grp_name}] n={gs['count']} "
                    f"mean_need_fb={gs['mean_would_need_fallback_pct']}% "
                    f"worst_need_fb={gs['worst_would_need_fallback_pct']}% ({gs['worst_would_need_fallback_case']})",
                    flush=True,
                )
    print(f"[report] Wrote {paths['md']}", flush=True)
    return {
        "rows": rows,
        "group_summary": grp_summary,
        "flicker_summary": flicker_summary,
        "report_paths": paths,
        "sheet_paths": sheet_paths,
    }


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="dj-base unified 7-station de-judder runner")
    ap.add_argument("--preset", default="L12", help="Preset name: F, L12, or BEST")
    ap.add_argument("--set", action="append", default=[], help="Switch override key=value (repeatable)")
    ap.add_argument("--mode", choices=("quick", "full"), default="quick", help="Fixed test set mode")
    ap.add_argument("--ablate-best", action="store_true", help="Turn every active BEST switch off once; one unified table")
    ap.add_argument("--verify-presets", action="store_true", help="Prove L12 == frozen_L12 (all 6 races + O15 vs place.py) and F == frozen_plain bit-for-bit")
    ap.add_argument("--device", default="auto", choices=("auto", "cpu", "cuda"), help="Execution device")
    ap.add_argument("--out-dir", default=os.path.join(ROOT, "results"), help="Output directory for tables & sheets")
    ap.add_argument("--tag", default="", help="Run tag for output filenames")
    ap.add_argument("--no-cache", action="store_true", help="Disable stage cache")
    ap.add_argument("--no-sheets", action="store_true", help="Skip PNG contact sheets")
    ap.add_argument("--time-limit", type=float, default=None, help="Optional soft wall-clock time limit in seconds")
    args = ap.parse_args(argv)

    dev = (
        torch.device("cuda" if torch.cuda.is_available() else "cpu")
        if args.device == "auto"
        else torch.device(args.device)
    )
    torch.set_grad_enabled(False)

    if args.verify_presets:
        verify_presets_bitexact(dev)
        return 0

    registry = load_registry()
    if args.ablate_best:
        eng_b, sw_b = registry.resolve_preset("BEST", rule_comparison=True)
        configs: List[Tuple[str, str, Dict[str, Any]]] = [("BEST", eng_b, sw_b)]
        for abl_lbl, _st_k, abl_sw in registry.ablation_configs_for_best():
            registry.assert_allowed_for_comparison(abl_sw)
            configs.append((abl_lbl, "dj_base", abl_sw))
        run_tag = args.tag or f"ablate_BEST_{args.mode}"
    else:
        overrides = parse_set_args(args.set)
        eng, sw = registry.resolve_preset(args.preset, overrides=overrides, rule_comparison=True)
        suffix = ("_" + "_".join(f"{k}_{v}" for k, v in sorted(overrides.items()))) if overrides else ""
        lbl = f"{args.preset}{suffix}"
        configs = [(lbl, eng, sw)]
        run_tag = args.tag or f"{lbl}_{args.mode}"

    run_evaluation(
        configs=configs,
        mode=args.mode,
        device=dev,
        out_dir=args.out_dir,
        run_tag=run_tag,
        use_cache=not args.no_cache,
        make_sheets=not args.no_sheets,
        time_limit_s=args.time_limit,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
