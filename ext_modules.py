"""ext_modules.py: Read-only lazy loaders for frozen external references and completed option modules.

Strictly read-only access to:
  - D:\\codex\\reviews-scratch\\soft\\behind\\frozen_plain   (preset F and opt3 base F)
  - D:\\codex\\reviews-scratch\\soft\\repair\\frozen_M       (motion_source='repaired')
  - D:\\codex\\reviews-scratch\\layers-options\\setL_v5c     (opt1_checks, opt2_bar, opt3_water, opt4_unsure, opt5_rim, opt6_fold)

FORBIDDEN IMPORTS (enforced):
  - NEVER imports opt6_pieces.py (OUT per 2026-12-29_claude-answer-option-6.md — code removed).
"""
from __future__ import annotations

import contextlib
import importlib.util
import os
import sys
import types
from typing import Any, Dict, Optional, Tuple
import torch

FROZEN_PLAIN_DIR = r"D:\codex\reviews-scratch\soft\behind\frozen_plain"
FROZEN_L12_SETL_DIR = r"D:\codex\reviews-scratch\soft\owner\frozen_L12\setL"
FROZEN_M_DIR = r"D:\codex\reviews-scratch\soft\repair\frozen_M"
SETL_V5C_DIR = r"D:\codex\reviews-scratch\layers-options\setL_v5c"

FORBIDDEN_MODULE_NAMES = ("opt6_pieces",)

F_KEPT_OPTS: Dict[str, Any] = dict(
    label=1,
    crack=0,
    plate=2,
    median=(3, 2, 1),
    twin=1,
    firm=12,
    order=2,
    own=60,
    far=2,
    seam=1,
    beside=1,
)

_LOADED: Dict[str, Any] = {}
_FP_BUNDLE_CACHE: Dict[Tuple[int, int, str], Tuple[Any, Any, Any, Any]] = {}


def _load_file_module(cache_key: str, file_path: str) -> Any:
    base = os.path.splitext(os.path.basename(file_path))[0]
    if base in FORBIDDEN_MODULE_NAMES:
        raise RuntimeError(f"Refusing to load forbidden module {base!r}")
    if cache_key in _LOADED:
        return _LOADED[cache_key]
    if not os.path.isfile(file_path):
        raise FileNotFoundError(f"Expected read-only reference module not found: {file_path}")
    spec = importlib.util.spec_from_file_location(cache_key, file_path)
    if spec is None or spec.loader is None:
        raise ImportError(f"Could not create spec for {file_path}")
    mod = importlib.util.module_from_spec(spec)
    prev_mod = sys.modules.get(cache_key)
    sys.modules[cache_key] = mod
    try:
        spec.loader.exec_module(mod)
    except BaseException:
        if prev_mod is None:
            sys.modules.pop(cache_key, None)
        else:
            sys.modules[cache_key] = prev_mod
        raise
    _LOADED[cache_key] = mod
    return mod


def _ensure_compat_shims(H: int, W: int, device: torch.device) -> Dict[str, Any]:
    """Provide device- and resolution-safe field/cam/wall/owner shims in sys.modules for opt3/opt4."""
    import ops as dj_ops

    dev_str = str(device)
    grid = dj_ops.get_grid(H, W, device)

    # Lightweight field shim matching frozen_L12/setL/field.py API
    if "field" not in sys.modules:
        fd_mod = types.ModuleType("field")
        fd_mod.dev = dev_str
        fd_mod.N8 = dj_ops.N8
        fd_mod.N9 = dj_ops.N9
        fd_mod.CROSS = dj_ops.CROSS
        fd_mod.WT = dj_ops.FIELD_WT
        fd_mod.PLAIN = dj_ops.FIELD_PLAIN
        fd_mod.UNPROVEN = dj_ops.FIELD_UNPROVEN
        fd_mod.WEAK = dj_ops.FIELD_WEAK
        fd_mod.shift = dj_ops.shift
        fd_mod.bil = dj_ops.bil
        fd_mod.near = dj_ops.near
        fd_mod.soft3 = dj_ops.soft3
        fd_mod.lean = dj_ops.field_lean
        fd_mod.seen = dj_ops.field_seen
        fd_mod.Level = dj_ops._FieldLevel
        sys.modules["field"] = fd_mod
    else:
        sys.modules["field"].dev = dev_str

    if "cam" not in sys.modules:
        cm_mod = types.ModuleType("cam")
        cm_mod.dev = dev_str
        cm_mod.grid = lambda h, w, p=4: dj_ops.cam_grid(h, w, torch.device(cm_mod.dev), p)
        cm_mod.plane = dj_ops.cam_plane
        cm_mod.local = dj_ops.cam_local
        sys.modules["cam"] = cm_mod
    else:
        sys.modules["cam"].dev = dev_str

    if "wall" not in sys.modules:
        wl_mod = types.ModuleType("wall")
        wl_mod.dev = dev_str

        class _CompatPair:
            def __init__(self, FG):
                self.ok, self.F, self.G = dj_ops.fit_wall_pair(FG)

        wl_mod.Pair = _CompatPair
        sys.modules["wall"] = wl_mod
    else:
        sys.modules["wall"].dev = dev_str

    if "owner" not in sys.modules:
        ow_mod = types.ModuleType("owner")
        ow_mod.P0 = dict(dj_ops.OWNER_P0)
        ow_mod.N8 = dj_ops.N8
        ow_mod.N9 = dj_ops.N9
        ow_mod.bil = dj_ops.bil
        ow_mod.shift = dj_ops.shift
        ow_mod.u2 = dj_ops.u2
        ow_mod.u4 = dj_ops.u4
        ow_mod.rdc = dj_ops.rdc
        ow_mod.like = dj_ops.like
        ow_mod.lim = dj_ops.owner_lim
        ow_mod.rel = lambda P, q, v1, v2: dj_ops.owner_rel(P, q, v1, v2, dj_ops.get_grid(ow_mod.H, ow_mod.W, torch.device(ow_mod.dev)))
        ow_mod.order = lambda P, Qn, Qp, wall=None: dj_ops.owner_order(P, Qn, Qp, dj_ops.get_grid(ow_mod.H, ow_mod.W, torch.device(ow_mod.dev)))
        ow_mod.again = lambda P, Qn, Qp: dj_ops.owner_again(P, Qn, Qp, dj_ops.get_grid(ow_mod.H, ow_mod.W, torch.device(ow_mod.dev)))
        ow_mod.finish = lambda P, Q=(), few=0.02: dj_ops.owner_finish(P, dj_ops.get_grid(ow_mod.H, ow_mod.W, torch.device(ow_mod.dev)), Q, few)
        ow_mod.fine = lambda P, own=0.0: dj_ops.owner_fine(P, dj_ops.get_grid(ow_mod.H, ow_mod.W, torch.device(ow_mod.dev)), own)
        ow_mod.join = lambda P, **kw: dj_ops.owner_join(P, dj_ops.get_grid(ow_mod.H, ow_mod.W, torch.device(ow_mod.dev)), **kw)
        sys.modules["owner"] = ow_mod

    ow_mod = sys.modules["owner"]
    if not hasattr(ow_mod, "Frame"):
        class _CompatOwnerFrame:
            """Device- and resolution-agnostic owner.Frame base class for opt4_unsure._FrameOpt4."""

            def _cur_grid(self):
                return dj_ops.get_grid(int(ow_mod.H), int(ow_mod.W), torch.device(ow_mod.dev))

            def __init__(self, V, i, o=None, wall=None):
                grid_cur = self._cur_grid()
                f_i = V.frame(i)
                nx = V.raw(i) if V.lo <= i < V.hi else None
                pv = V.raw(i - 1) if V.lo < i <= V.hi else None
                f_n = V.frame(i + 1) if nx is not None else None
                f_p = V.frame(i - 1) if pv is not None else None
                built = dj_ops.build_owner_frame(
                    i,
                    f_i[2],
                    f_i[0],
                    None if f_n is None else f_n[2],
                    None if f_n is None else f_n[0],
                    None if f_p is None else f_p[2],
                    None if f_p is None else f_p[0],
                    nx,
                    pv,
                    wall,
                    grid_cur,
                    o=o,
                )
                self.__dict__.update(built.__dict__)

            def px(self, n: int, side: str) -> torch.Tensor:
                if not hasattr(self, "_px") or self._px is None:
                    self._px = {}
                return dj_ops._owner_px(self, n, side, self._cur_grid())

            def diff(self, M: torch.Tensor, v: torch.Tensor) -> torch.Tensor:
                return dj_ops._owner_diff(self, M, v, self._cur_grid())

            def volume(self) -> None:
                grid_cur = self._cur_grid()
                dj, dk = [], []
                no = torch.full((grid_cur.H, grid_cur.W), torch.nan, device=grid_cur.device)
                for n in range(self.n):
                    on_n = dj_ops.u4(self.on[n])
                    f_diff = lambda M, v: torch.where(on_n, self.diff(M, v), torch.nan) if M is not None else no
                    dj.append(f_diff(self.J, self.px(n, "a")))
                    dk.append(f_diff(self.K, self.px(n, "b")))
                self.dj, self.dk = torch.stack(dj), torch.stack(dk)
                d = torch.fmin(self.dj, self.dk)
                self.noise = float(torch.nan_to_num(d, nan=1e4).amin(0)[::4, ::4].median())
                self.s = self.o["floor"] + self.o["k"] * self.noise
                c = (d / self.s).clamp(max=self.o["cap"])
                self.c = torch.where(torch.isnan(d) & dj_ops.u4(self.on), self.o["cap"] / 2, c)

            def smooth(self) -> None:
                dj_ops._owner_smooth(self, self._cur_grid())

            def decide(self) -> None:
                dj_ops._owner_decide(self, self._cur_grid())

        ow_mod.Frame = _CompatOwnerFrame

    ow_mod.dev = device
    ow_mod.H, ow_mod.W, ow_mod.HC, ow_mod.WC = grid.H, grid.W, grid.HC, grid.WC
    ow_mod.Y, ow_mod.X, ow_mod.Y4, ow_mod.X4, ow_mod.WT = grid.Y, grid.X, grid.Y4, grid.X4, grid.WT

    return {
        "field": sys.modules["field"],
        "cam": sys.modules["cam"],
        "wall": sys.modules["wall"],
        "owner": ow_mod,
    }


def load_opt1() -> Any:
    return _load_file_module("dj_ext_opt1_checks", os.path.join(SETL_V5C_DIR, "opt1_checks.py"))


def load_opt2() -> Any:
    return _load_file_module("dj_ext_opt2_bar", os.path.join(SETL_V5C_DIR, "opt2_bar.py"))


def load_opt3(H: int, W: int, device: torch.device) -> Any:
    _ensure_compat_shims(H, W, device)
    return _load_file_module("dj_ext_opt3_water", os.path.join(SETL_V5C_DIR, "opt3_water.py"))


def load_opt4(H: int, W: int, device: torch.device) -> Any:
    _ensure_compat_shims(H, W, device)
    return _load_file_module("dj_ext_opt4_unsure", os.path.join(SETL_V5C_DIR, "opt4_unsure.py"))


def opt5_module_path() -> str:
    return os.path.join(os.path.dirname(os.path.abspath(__file__)), "stations", "opt5_rim.py")


def load_opt5() -> Any:
    return _load_file_module("dj_ext_opt5_rim", opt5_module_path())


def opt6b_module_path() -> str:
    return os.path.join(os.path.dirname(os.path.abspath(__file__)), "stations", "opt6b_referee.py")


def opt6_fold_module_path() -> str:
    return os.path.join(SETL_V5C_DIR, "opt6_fold.py")


def load_opt6b(H: int, W: int, device: torch.device) -> Any:
    _ensure_compat_shims(H, W, device)
    added_opt1 = "opt1_checks" not in sys.modules
    if added_opt1:
        sys.modules["opt1_checks"] = load_opt1()
    try:
        return _load_file_module("dj_ext_opt6b_referee", opt6b_module_path())
    finally:
        if added_opt1:
            sys.modules.pop("opt1_checks", None)


def load_opt6_fold(H: int, W: int, device: torch.device) -> Any:
    _ensure_compat_shims(H, W, device)
    added_opt1 = "opt1_checks" not in sys.modules
    if added_opt1:
        sys.modules["opt1_checks"] = load_opt1()
    try:
        return _load_file_module("dj_ext_opt6_fold", opt6_fold_module_path())
    finally:
        if added_opt1:
            sys.modules.pop("opt1_checks", None)


def load_frozen_m_plug() -> Any:
    return _load_file_module("dj_ext_frozen_m_plug", os.path.join(FROZEN_M_DIR, "plug.py"))


def load_frozen_m_rep(H: int, W: int) -> Any:
    """Load frozen_M/rep_M.py (CPU algorithm) in an isolated field namespace without clobbering global shims."""
    if "dj_ext_frozen_m_rep_M" in _LOADED:
        mod = _LOADED["dj_ext_frozen_m_rep_M"]
    else:
        import ops as dj_ops

        # Isolated CPU-only field shim strictly for rep_M's module-level import; restore previous sys.modules["field"]
        # in finally so active CUDA shims (field/cam/wall/owner) are NEVER mutated to CPU!
        cpu_fd = types.ModuleType("dj_rep_m_field_cpu")
        cpu_fd.dev = "cpu"
        cpu_fd.N8 = dj_ops.N8
        cpu_fd.N9 = dj_ops.N9
        cpu_fd.CROSS = dj_ops.CROSS
        cpu_fd.WT = dj_ops.FIELD_WT
        cpu_fd.PLAIN = dj_ops.FIELD_PLAIN
        cpu_fd.UNPROVEN = dj_ops.FIELD_UNPROVEN
        cpu_fd.WEAK = dj_ops.FIELD_WEAK
        cpu_fd.shift = dj_ops.shift
        cpu_fd.bil = dj_ops.bil
        cpu_fd.near = dj_ops.near
        cpu_fd.soft3 = dj_ops.soft3
        cpu_fd.lean = dj_ops.field_lean
        cpu_fd.seen = dj_ops.field_seen
        cpu_fd.Level = dj_ops._FieldLevel

        prev_field = sys.modules.get("field")
        try:
            sys.modules["field"] = cpu_fd
            mod = _load_file_module("dj_ext_frozen_m_rep_M", os.path.join(FROZEN_M_DIR, "rep_M.py"))
        finally:
            if prev_field is None:
                sys.modules.pop("field", None)
            else:
                sys.modules["field"] = prev_field

    hc, wc = H // 4, W // 4
    if mod.H != H or mod.W != W:
        mod.H, mod.W, mod.HC, mod.WC = H, W, hc, wc
        mod.Y, mod.X = torch.meshgrid(torch.arange(H) + 0.5, torch.arange(W) + 0.5, indexing="ij")
        mod.yc, mod.xc = torch.meshgrid(torch.arange(hc) * 4 + 2.0, torch.arange(wc) * 4 + 2.0, indexing="ij")
    return mod


def _load_frozen_plain_bundle(H: int, W: int, device: torch.device) -> Tuple[Any, Any, Any, Any]:
    """Load authentic frozen_plain (field, cam, wall, plain) bound strictly to (H, W, device)."""
    dev_str = str(device)
    key = (int(H), int(W), dev_str)
    if key in _FP_BUNDLE_CACHE:
        return _FP_BUNDLE_CACHE[key]

    saved_prev: Dict[str, Any] = {}

    def _compile_patched(name: str, rel_file: str, replacements: Tuple[Tuple[str, str], ...] = ()):
        path = os.path.join(FROZEN_PLAIN_DIR, rel_file)
        with open(path, "r", encoding="utf-8") as fh:
            src = fh.read()
        src = src.replace('dev="cuda"', f'dev="{dev_str}"')
        for old, new in replacements:
            if old not in src:
                raise RuntimeError(f"Patch pattern {old!r} missing in {rel_file}")
            src = src.replace(old, new)
        mod = types.ModuleType(name)
        mod.__file__ = path
        if name not in saved_prev:
            saved_prev[name] = sys.modules.get(name)
        sys.modules[name] = mod
        exec(compile(src, path, "exec"), mod.__dict__)
        return mod

    tag = f"dj_fp_{H}_{W}_{dev_str.replace(':', '_')}"
    try:
        fd_m = _compile_patched(f"{tag}_field", "field.py")
        cm_m = _compile_patched(
            f"{tag}_cam",
            "cam.py",
            (
                ("import torch, field as FD", f"import torch, {tag}_field as FD"),
                ("(x-960)/960,(y-540)/960", f"(x-{W/2.0})/{W/2.0},(y-{H/2.0})/{W/2.0}"),
                ("if len(k)<200:", f"if len(k)<{min(200, max(12, (H*W)//64))}:"),
                ("cell=(Y//120).long()*16+(X//120).long(); n=torch.zeros(9*16+16", f"cell=(Y//{max(1, W//16)}).long()*{(W-1)//max(1, W//16)+1}+(X//{max(1, W//16)}).long(); n=torch.zeros({((H-1)//max(1, W//16)+2)*((W-1)//max(1, W//16)+1)}"),
                (".clamp(min=60)", f".clamp(min={max(1.0, (max(1, W//16)/4.0)**2 / 15.0)})"),
                ("<60 or", f"<{max(4.0, W/32.0)} or"),
            ),
        )
        wl_m = _compile_patched(
            f"{tag}_wall",
            "wall.py",
            (
                ("import torch, field as FD, cam as CM; from field import", f"import torch, {tag}_field as FD, {tag}_cam as CM; from {tag}_field import"),
                ("W=1920,H=1080", f"W={W},H={H}"),
                ("clamp(0,1079)", f"clamp(0,{H-1})"),
                ("clamp(0,1919)", f"clamp(0,{W-1})"),
                ("(1080,1920)", f"({H},{W})"),
                ("arange(1080,", f"arange({H},"),
                ("arange(1920,", f"arange({W},"),
            ),
        )
        pl_m = _compile_patched(
            f"{tag}_plain",
            "plain.py",
            (
                ("from field import", f"from {tag}_field import"),
                ("import wall as WL", f"import {tag}_wall as WL"),
                ("H,W=1080,1920", f"H,W={H},{W}"),
                # Read-only diagnostic recording of exact 4K source idx, frame slot {0:A,1:B,2:K,3:N}, & beside mask (0.0 ULP on O, C)
                (
                    "pl=torch.zeros(H,W,device=dev)",
                    "pl=torch.zeros(H,W,device=dev); _dj_idx=yi*(2*W)+xi; _dj_fr=u2(src.long()); _dj_beside=torch.zeros(H,W,dtype=torch.bool,device=dev)",
                ),
                (
                    'if o["beside"]: none=left&(q==-99); q,xs,ys,_=Wl.beside(s,q,xs,ys,none); left=left|none',
                    'if o["beside"]: none=left&(q==-99); _dj_beside=none; q,xs,ys,_=Wl.beside(s,q,xs,ys,none); left=left|none',
                ),
                (
                    "for n in Wl.use: h=m&(q==n); fr=Wl.R.frame(n); O=torch.where(u2(h),fr[0][yi,xi],O); C=torch.where(h[None],bil(fr[1],X+ddx/2,Y+ddy/2),C)",
                    "for n in Wl.use: h=m&(q==n); fr=Wl.R.frame(n); O=torch.where(u2(h),fr[0][yi,xi],O); C=torch.where(h[None],bil(fr[1],X+ddx/2,Y+ddy/2),C); _dj_fr=torch.where(u2(h),{Wl.k:0,Wl.k+1:1,Wl.k-1:2,Wl.k+2:3}.get(n,-1),_dj_fr)",
                ),
                (
                    "pl=m.float()",
                    "pl=m.float(); _dj_idx=torch.where(u2(m),yi*(2*W)+xi,_dj_idx)",
                ),
                (
                    "if info is not None: info.update(v=v,z=z,kind=kind,src=src,plate=pl)",
                    "if info is not None: info.update(v=v,z=z,kind=kind,src=src,plate=pl,idx=_dj_idx,fr=_dj_fr,beside_unseen=_dj_beside)",
                ),
            ),
        )
    except BaseException:
        for mod_name, prev in saved_prev.items():
            if prev is None:
                sys.modules.pop(mod_name, None)
            else:
                sys.modules[mod_name] = prev
        raise
    _FP_BUNDLE_CACHE[key] = (fd_m, cm_m, wl_m, pl_m)
    return _FP_BUNDLE_CACHE[key]


def _fp_products(
    fd_m: Any,
    P: Any,
    M: Any,
    N: Any,
    Kp: Any,
    I: Any,
    J: Any,
    Kn: Any,
    device: torch.device,
    *,
    doubt: Optional[str] = None,
    lab: Optional[str] = None,
    lcp: Optional[str] = None,
):
    """Exact frozen_plain/pair.py:products() using frozen_plain's field module."""
    import torch.nn.functional as Fn

    eff_doubt = os.environ.get("DOUBT", "1") if doubt is None else str(doubt)
    eff_lab = os.environ.get("LAB", "1") if lab is None else str(lab)
    eff_lcp = os.environ.get("LCP", "2") if lcp is None else str(lcp)

    F, G = M
    sF, sG = fd_m.seen(F, G), fd_m.seen(G, F)
    L = []
    if eff_doubt == "1":
        d = [torch.zeros_like(sF, dtype=torch.bool)] * 2
        F0, G0 = F, G
        if P:
            F, d[0] = fd_m.doubt(F0, sF, P[1], fd_m.seen(P[1], P[0]))
        if N:
            G, d[1] = fd_m.doubt(G0, sG, N[0], fd_m.seen(N[0], N[1]))
        sF, sG = fd_m.seen(F, G) * ~d[0], fd_m.seen(G, F) * ~d[1]
    for X, sX, Q, I_ in ((F, sF, P and (P[1], P[0]), I), (G, sG, N and (N[0], N[1]), J)):
        a = (Q[0], fd_m.seen(*Q)) if Q else (None, None)
        L.append(fd_m.fill(X, sX, *a, I_))
    (sF, hF, _), (sG, hG, _) = fd_m.again(I, J, L[0][0], L[1][0], L[0][1], L[1][1], sF, sG)
    out = []
    for (v, _, kn, want, ok), sX, hid, O, sO, Q, I_, K_ in (
        (L[0], sF, hF, L[1][0], sG, P, I, Kp),
        (L[1], sG, hG, L[0][0], sF, N, J, Kn),
    ):
        sure = torch.zeros_like(sX)
        if Q:
            Hh, Wh = I_.shape[-2:]
            Y_, X_ = torch.meshgrid(
                torch.arange(Hh, device=device) + 0.5,
                torch.arange(Wh, device=device) + 0.5,
                indexing="ij",
            )
            w = fd_m.near(want, X_, Y_)
            x, y = X_ - w[0], Y_ - w[1]
            ins = (x > 0) & (x < Wh) & (y > 0) & (y < Hh)
            diff = ((I_ - fd_m.bil(K_, x, y)).abs() * torch.tensor([1.0, 0.5, 0.5], device=device)[:, None, None]).sum(0)
            diff = Fn.avg_pool2d(diff[None, None], 3, 1, 1)[0, 0]
            sure = Fn.avg_pool2d((torch.exp(-((diff / 25) ** 2)) * ins)[None, None], 4)[0, 0] * ok
        Z, sf = fd_m.votes(v, hid.float(), sure, O, sO)
        out.append([v, sX, hid, kn, Z, sf])
    (Za, Zb), (va, vb) = (out[0][4], out[1][4]), (out[0][0], out[1][0])
    za, zb = fd_m.other(va, vb, Za, Zb), fd_m.other(vb, va, Zb, Za)
    out[0][4] = fd_m.spread(va, za, out[0][5])
    out[1][4] = fd_m.spread(vb, zb, out[1][5])
    R_out = []
    for o_i, l_i, I_, J_, K_, Q in ((out[0], L[0], I, J, Kp, P), (out[1], L[1], J, I, Kn, N)):
        v, u = fd_m.refill(o_i[0], o_i[2], l_i[4], o_i[4], o_i[1], I_)
        z = torch.where(u, o_i[4].clamp(max=-0.3), o_i[4])
        L1 = eff_lab
        lb, e = (fd_m.labels if L1 == "5" else fd_m.labels1)(
            I_, J_, K_ if Q else None, v, l_i[3], l_i[4], **(dict(cross=True) if L1 == "x" else {})
        )
        R_out.append(
            [
                v,
                o_i[1],
                o_i[2],
                o_i[3],
                z,
                None,
                (fd_m.clean(lb, I_, tuple(map(int, eff_lcp.split(",")))), e),
            ]
        )
    return R_out


class _FSourceView:
    """View/Mirror adapter presenting a FrameSource to frozen_plain Walls/draw bit-for-bit."""

    def __init__(self, source: Any, k: int, mirrored: bool, device: torch.device):
        self._src = source
        self._k = k
        self._mirrored = mirrored
        self._dev = device
        base_lo = source.lo
        base_hi = min(source.hi, k + 2)
        if mirrored:
            self.lo = 2 * k + 1 - base_hi
            self.hi = 2 * k + 1 - base_lo
        else:
            self.lo = base_lo
            self.hi = base_hi

    def frame(self, i: int):
        idx = (2 * self._k + 1 - i) if self._mirrored else i
        Y, U, Ih = self._src.frame(idx)
        return Y.to(self._dev), U.to(self._dev), Ih.to(self._dev)

    def raw(self, i: int):
        if not (self.lo <= i and i + 1 <= self.hi):
            return None
        if self._mirrored:
            r = self._src.raw_motion(2 * self._k - i, opt4_unsure_no_vote=False)
            return None if r is None else (r[1].to(self._dev), r[0].to(self._dev))
        r = self._src.raw_motion(i, opt4_unsure_no_vote=False)
        return None if r is None else (r[0].to(self._dev), r[1].to(self._dev))


def run_frozen_plain(
    source: Any,
    k: int,
    s: float,
    device: torch.device,
    opts: Optional[Dict[str, Any]] = None,
) -> Tuple[torch.Tensor, torch.Tensor, Dict[str, Any]]:
    """Invoke authentic D:\\codex\\reviews-scratch\\soft\\behind\\frozen_plain with KEPT.txt options.

    Matches frozen_plain/steps.py Pic.plain(s, KEPT) bit-for-bit (0.0 ULP).
    """
    dev = torch.device(device)
    if s <= 0.0:
        Y, U, _ = source.frame(k)
        return Y.to(dev), U.to(dev), {"passthrough": True, "engine": "frozen_plain"}
    if s >= 1.0:
        Y, U, _ = source.frame(k + 1)
        return Y.to(dev), U.to(dev), {"passthrough": True, "engine": "frozen_plain"}

    # Authentic frozen_plain steps.py:through(s, most=0.5)
    raw_k = source.raw_motion(k, opt4_unsure_no_vote=False)
    if raw_k is not None:
        v_q = 2.0 * torch.quantile(raw_k[0][:2].to(dev).norm(dim=0).flatten(), 0.999)
        near_t = min(s, 1.0 - s)
        if float(v_q) * near_t < 0.5:
            q_idx = k if s < 0.5 else k + 1
            Y, U, _ = source.frame(q_idx)
            return Y.to(dev), U.to(dev), {"passthrough": True, "engine": "frozen_plain"}

    mirrored = s > 0.5
    s_eff = (1.0 - s) if mirrored else s
    V = _FSourceView(source, k, mirrored, dev)
    A = V.frame(k)
    B = V.frame(k + 1)
    H, W = A[2].shape[-2:]
    fd_m, _, wl_m, pl_m = _load_frozen_plain_bundle(H, W, dev)

    Kp = V.frame(k - 1)[2] if k - 1 >= V.lo else None
    Kn = V.frame(k + 2)[2] if k + 2 <= V.hi else None
    f_prod, g_prod = _fp_products(fd_m, V.raw(k - 1), V.raw(k), V.raw(k + 1), Kp, A[2], B[2], Kn, dev)
    Wl = wl_m.Walls(V, k)
    info: Dict[str, Any] = {}
    draw_opts = dict(F_KEPT_OPTS)
    if opts:
        draw_opts.update(opts)
    O, C = pl_m.draw(A, B, f_prod, g_prod, s_eff, draw_opts, info, None, Wl)
    # Read-only unified doubt diagnostics for preset F (0.0 ULP effect on O, C):
    # 1. Odd-frame background disagreement across >=3 frames along Wl.path(s_eff)
    odd_h = torch.zeros((H, W), dtype=torch.bool, device=dev)
    if getattr(Wl, "ok", False) and len(getattr(Wl, "use", ())) > 2:
        import torch.nn.functional as Fn

        r_path, _ = Wl.path(s_eff)
        cand_frames = []
        for fi in Wl.use:
            if fi in r_path and fi in Wl.S and fi in Wl.t:
                px_, py_ = r_path[fi]
                ins_f = wl_m.inside(px_, py_)
                ok_f = ins_f & (wl_m.rd(wl_m.mx(Wl.t[fi], 3), px_, py_) == 0)
                samp_f = fd_m.bil(Wl.S[fi], px_, py_)
                cand_frames.append((fi, ok_f, samp_f))
        if len(cand_frames) > 2:
            wt_f = wl_m.WT.to(dev)
            near_f = lambda a_, b_: Fn.avg_pool2d(((a_ - b_).abs() * wt_f).sum(0)[None, None], 5, 1, 2)[0, 0] < (Wl.T * 0.7)
            for a_i in range(len(cand_frames)):
                others = [idx_o for idx_o in range(len(cand_frames)) if idx_o != a_i]
                for u_i in range(len(others)):
                    for w_i in range(u_i + 1, len(others)):
                        c1, c2 = others[u_i], others[w_i]
                        g_m = cand_frames[a_i][1] & cand_frames[c1][1] & cand_frames[c2][1]
                        odd_h |= (
                            g_m
                            & near_f(cand_frames[c1][2], cand_frames[c2][2])
                            & (~near_f(cand_frames[a_i][2], cand_frames[c1][2]))
                            & (~near_f(cand_frames[a_i][2], cand_frames[c2][2]))
                        )
    info["odd_frame_disagree"] = odd_h

    # 2. Undecided front/behind order (|z| < LEV=0.3 at motion boundaries where two motions meet)
    undec_ord_h = torch.zeros((H, W), dtype=torch.bool, device=dev)
    v_shown = info.get("v")
    z_shown = info.get("z")
    if torch.is_tensor(v_shown) and torch.is_tensor(z_shown):
        import ops as dj_ops

        v_f = v_shown.to(dev).float()
        z_f = z_shown.to(dev).float()
        bnd = torch.zeros((H, W), dtype=torch.bool, device=dev)
        for j_o, i_o in dj_ops.N8:
            bnd |= ~dj_ops.like(dj_ops.shift(v_f, j_o, i_o), v_f)
        undec_ord_h = bnd & (z_f.abs() < float(dj_ops.OWN_PLAIN_D0["lev"]))
    info["undecided_order"] = undec_ord_h

    info["passthrough"] = False
    info["engine"] = "frozen_plain"
    info["mirrored"] = mirrored
    return O, C, info
