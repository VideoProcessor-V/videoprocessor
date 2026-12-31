"""ops.py: Pure, device- and size-agnostic PyTorch primitives reproducing frozen_L12 math bit-for-bit.

ZERO clip names, ZERO place IDs, ZERO hardcoded image resolutions, and ZERO global CUDA state.
Every coordinate grid is derived strictly from input tensor shapes `(H, W)` and tensor `.device`.
At UHD half-grid (`2H x 2W` full frame, `H x W` half-grid, `H/4 x W/4` quarter-grid) every arithmetic
expression, rounding mode, and FP16 cast matches `frozen_L12/setL/` bit-for-bit (0.0 ULP).
"""
from __future__ import annotations

import math

from dataclasses import dataclass
from typing import Any, Dict, List, Optional, Sequence, Tuple
import torch
import torch.nn.functional as Fn

N8: List[Tuple[int, int]] = [(j, i) for j in (-1, 0, 1) for i in (-1, 0, 1) if i or j]
N9: List[Tuple[int, int]] = [(0, 0)] + N8
CROSS: List[Tuple[int, int]] = [(0, 0), (0, 1), (1, 0), (0, -1), (-1, 0)]

# Exact frozen_L12 default parameter contracts (from owner.py P0, own_plain.py D0, plain.py D0)
OWNER_P0: Dict[str, Any] = dict(
    nc=4, wall=1, reach=(1, 2, 3, 5), lb=1.5, lr=0.04, floor=6.0, k=2.0,
    cap=3.0, tone=4.0, passes=(1, 2, 4, 8), bt=1, sup=1.0, mean=1, sure=0.5,
    hid=0.6, against=0.5, fixed=0.2, link=2, grad=0.0, edge=1, cover=1, look=1.0,
)
OWN_PLAIN_D0: Dict[str, Any] = dict(
    carry=1, twin=0, known=1, both=0, near=(1, 2, 4), join=1, lev=0.3,
    beside=1, again=1, mixed=0, fine=1, four=1, over=1,
)
PLAIN_D0: Dict[str, Any] = dict(
    zone=2, far=6, small=64, sig=8.0, join=6.0, apart=2.0, fine=2.5, shut=0.5,
    most=0.6, grow=1, soft=1, tol=3.0, maskfile="", rounds=1, least=0.02,
    share=1, smooth=1, keep=1, pull=3, agree=1, lone=0.0, slip=4, hang=1,
    even=2.0, back=0.5,
)

# Field search constants (field.py)
FIELD_WT = (1.0, 0.7, 0.7)
FIELD_PLAIN = 10.0
FIELD_UNPROVEN = 8.0
FIELD_WEAK = 65.0


@dataclass
class Grid:
    """Device- and resolution-specific coordinate grids derived strictly from tensor shapes."""

    H: int
    W: int
    HC: int
    WC: int
    device: torch.device
    Y: torch.Tensor
    X: torch.Tensor
    Y4: torch.Tensor
    X4: torch.Tensor
    Xh: torch.Tensor
    Yh: torch.Tensor
    WT: torch.Tensor


_GRID_CACHE: Dict[Tuple[int, int, str], Grid] = {}


def get_grid(H: int, W: int, device: torch.device) -> Grid:
    dev = torch.device(device)
    key = (int(H), int(W), str(dev))
    g = _GRID_CACHE.get(key)
    if g is None:
        if len(_GRID_CACHE) >= 8:
            _GRID_CACHE.pop(next(iter(_GRID_CACHE)))
        Y, X = torch.meshgrid(
            torch.arange(H, device=dev) + 0.5,
            torch.arange(W, device=dev) + 0.5,
            indexing="ij",
        )
        Y4, X4 = torch.meshgrid(
            torch.arange(2 * H, device=dev),
            torch.arange(2 * W, device=dev),
            indexing="ij",
        )
        Xh, Yh = (X4 + 0.5) / 2, (Y4 + 0.5) / 2
        WT = torch.tensor([1.0, 0.7, 0.7], device=dev)[:, None, None]
        g = Grid(H=H, W=W, HC=H // 4, WC=W // 4, device=dev, Y=Y, X=X, Y4=Y4, X4=X4, Xh=Xh, Yh=Yh, WT=WT)
        _GRID_CACHE[key] = g
    return g


def clear_grid_cache() -> None:
    _GRID_CACHE.clear()


def u2(q: torch.Tensor) -> torch.Tensor:
    return q.repeat_interleave(2, -2).repeat_interleave(2, -1)


def u4(q: torch.Tensor) -> torch.Tensor:
    return q.repeat_interleave(4, -2).repeat_interleave(4, -1)


def mx(m: torch.Tensor, r: int) -> torch.Tensor:
    return Fn.max_pool2d(m[None, None].float(), 2 * r + 1, 1, r)[0, 0] > 0


def shift(z: torch.Tensor, j: int, i: int) -> torch.Tensor:
    m = max(abs(j), abs(i))
    if m == 0:
        return z
    return Fn.pad(z[None], (m,) * 4, mode="replicate")[0][
        :, m + j : m + j + z.shape[1], m + i : m + i + z.shape[2]
    ]


def sh(z: torch.Tensor, j: int, i: int) -> torch.Tensor:
    return shift(z[None], j, i)[0]


def bil(M: torch.Tensor, x: torch.Tensor, y: torch.Tensor, mode: str = "bilinear") -> torch.Tensor:
    H, W = M.shape[-2:]
    return Fn.grid_sample(
        M[None],
        torch.stack([x * 2 / W - 1, y * 2 / H - 1], -1)[None],
        mode=mode,
        padding_mode="border",
        align_corners=False,
    )[0]


def near(Z: torch.Tensor, x: torch.Tensor, y: torch.Tensor) -> torch.Tensor:
    h, w = Z.shape[-2:]
    return Z[:, (y / 4).floor().long().clamp(0, h - 1), (x / 4).floor().long().clamp(0, w - 1)]


def soft3(P: torch.Tensor) -> torch.Tensor:
    return Fn.avg_pool2d(Fn.pad(P[None], (1,) * 4, mode="replicate"), 3, 1)[0]


def rdc(M: torch.Tensor, x: torch.Tensor, y: torch.Tensor) -> torch.Tensor:
    H, W = M.shape[-2:]
    return M[..., y.floor().long().clamp(0, H - 1), x.floor().long().clamp(0, W - 1)]


def rd4(M: torch.Tensor, x: torch.Tensor, y: torch.Tensor) -> torch.Tensor:
    H4, W4 = M.shape[-2:]
    return M[..., y.clamp(0, H4 - 1), x.clamp(0, W4 - 1)]


def like(a: torch.Tensor, b: torch.Tensor, k: float = 1.0) -> torch.Tensor:
    return (a - b).norm(dim=-3) < k * (2.0 + 0.04 * torch.minimum(a.norm(dim=-3), b.norm(dim=-3)))


def half_frame(Y: torch.Tensor, UV: torch.Tensor) -> torch.Tensor:
    return torch.cat([Fn.avg_pool2d(Y[None, None], 2)[0], UV])


def fill(v: torch.Tensor, w: torch.Tensor, least: float = 1.0) -> torch.Tensor:
    """v (c, h, w) known where w > 0, carried on smoothly everywhere (pyramid)."""
    if v.numel() == 0 or w.numel() == 0:
        return torch.zeros_like(v)
    w_valid = torch.isfinite(w) & (w > 0) & torch.isfinite(v).all(dim=0)
    if not bool(w_valid.any()):
        return torch.zeros_like(v)
    w_c = torch.where(w_valid, w, torch.zeros_like(w))
    vw = torch.where(w_valid[None], v * w_c, torch.zeros_like(v))
    least_eff = max(float(least), 1e-6) if float(least) <= 0.0 else least
    L = [(vw[None], w_c[None, None])]
    while min(L[-1][1].shape[-2:]) > 4:
        L.append(
            tuple(
                Fn.avg_pool2d(Fn.pad(q, (0, q.shape[-1] % 2, 0, q.shape[-2] % 2)), 2) * 4
                for q in L[-1]
            )
        )
    f = L[-1][0] / L[-1][1].clamp(min=1e-3)
    for a, n in L[::-1][1:]:
        f = Fn.interpolate(f, size=n.shape[-2:], mode="bilinear", align_corners=False)
        f = (a + f * least_eff) / (n + least_eff)
    return f[0]


def blur(v: torch.Tensor, w: torch.Tensor, sig: float) -> torch.Tensor:
    if v.numel() == 0 or w.numel() == 0:
        return torch.zeros_like(v)
    w_valid = torch.isfinite(w) & (w > 0) & torch.isfinite(v).all(dim=0)
    if not bool(w_valid.any()):
        return torch.zeros_like(v)
    dtype = v.dtype if v.is_floating_point() else torch.float32
    v_f = v if v.dtype == dtype else v.to(dtype)
    w_f = w if w.dtype == dtype else w.to(dtype)
    w_c = torch.where(w_valid, w_f, torch.zeros_like(w_f))
    vw = torch.where(w_valid[None], v_f * w_c, torch.zeros_like(v_f))
    if not math.isfinite(float(sig)) or float(sig) <= 0.0:
        raise ValueError(f"blur sigma must be positive and finite, got {sig!r}")
    dev = v.device
    r = int(2.5 * sig)
    k = torch.exp(-((torch.arange(-r, r + 1, device=dev, dtype=dtype) / sig) ** 2) / 2)
    k = k / k.sum()
    g = lambda z: Fn.conv2d(
        Fn.conv2d(Fn.pad(z[:, None], (r, r, r, r), mode="replicate"), k[None, None, None]),
        k[None, None, :, None],
    )[:, 0]
    return g(vw) / g(w_c[None]).clamp(min=1e-3)


def calm(r: torch.Tensor, w: torch.Tensor, o: Dict[str, Any]) -> torch.Tensor:
    """Background motion residual: remove local outliers, lightly smooth, and fill."""
    if o["even"]:
        for _ in range(2):
            n = blur(r, w + 1e-6, 4.0)
            w = w * ((r - n).norm(dim=0) < o["apart"])
        r = blur(r, w + 1e-6, o["even"])
        w = (blur(w[None], torch.ones_like(w), o["even"])[0] > 0.05).float()
    return fill(r, w, o["least"])


def back(m: torch.Tensor, t: float, grid: Grid, n: int = 5) -> Tuple[torch.Tensor, torch.Tensor]:
    """Fixed-point lookback: find p such that p + t * m(p) = x (exact frozen_L12 plain.py:back)."""
    Xh, Yh = grid.Xh, grid.Yh
    x, y = Xh, Yh
    for _ in range(n):
        v = bil(m, x, y)
        x, y = x * 0.3 + 0.7 * (Xh - t * v[0]), y * 0.3 + 0.7 * (Yh - t * v[1])
    v = bil(m, x, y)
    return Xh - t * v[0], Yh - t * v[1]


def along(a: torch.Tensor, G: torch.Tensor, steps: Sequence[int], wd: float = 0.12) -> torch.Tensor:
    """Mean along the outline: only points that lie equally deep (same G)."""
    for r in steps:
        n = torch.ones_like(a)
        z = a.clone()
        for j, i in N8:
            w = torch.exp(-(((sh(G, j * r, i * r) - G) / wd) ** 2))
            z += w * sh(a, j * r, i * r)
            n += w
        a = z / n
    return a


def cub(M: torch.Tensor, dx: torch.Tensor, dy: torch.Tensor, grid: Grid) -> torch.Tensor:
    """Colour moved by whole or half steps: whole = copy, half = cubic (-1, 9, 9, -1)/16."""
    H, W = grid.H, grid.W
    bx_ = torch.div(dx, 2, rounding_mode="floor").long()
    by_ = torch.div(dy, 2, rounding_mode="floor").long()
    fx, fy = (dx % 2) > 0, (dy % 2) > 0
    xi, yi = (grid.X - 0.5).long() + bx_, (grid.Y - 0.5).long() + by_
    O = 0.0
    k = (-1 / 16, 9 / 16, 9 / 16, -1 / 16)
    for a_ in range(4):
        wy = torch.where(fy, k[a_], 1.0 if a_ == 1 else 0.0)
        R = 0.0
        for b_ in range(4):
            R = R + M[:, (yi + a_ - 1).clamp(0, H - 1), (xi + b_ - 1).clamp(0, W - 1)] * torch.where(
                fx, k[b_], 1.0 if b_ == 1 else 0.0
            )
        O = O + R * wy
    return O


def fetch(F4: Sequence[Optional[Tuple[torch.Tensor, ...]]], fr: torch.Tensor, idx: torch.Tensor, grid: Grid) -> Tuple[torch.Tensor, torch.Tensor]:
    """Fetch 4K luma and half-res cubic chroma from up to 4 film frames."""
    H, W = grid.H, grid.W
    dev = grid.device
    O = torch.zeros(2 * H, 2 * W, device=dev)
    C = torch.zeros(2, H, W, device=dev)
    lo = lambda q: q[..., ::2, ::2]
    dx, dy = lo(idx % (2 * W) - grid.X4), lo(idx // (2 * W) - grid.Y4)
    for n, F in enumerate(F4):
        if F is None or F[0].numel() == 0:
            continue
        m = fr == n
        idx_safe = idx.clamp(0, F[0].numel() - 1)
        O = torch.where(m, F[0].reshape(-1)[idx_safe.reshape(-1)].reshape(2 * H, 2 * W), O)
        C = torch.where(lo(m)[None], cub(F[1], dx, dy, grid), C)
    return O, C


# ==============================================================================
# Field Matcher & Seen (exact frozen_L12/setL/field.py lean + seen)
# ==============================================================================
class _FieldLevel:
    def __init__(self, I: torch.Tensor, J: torch.Tensor, P: int, win: int, st: int):
        dev = I.device
        self.I, self.J, self.P = I, J, P
        H, W = I.shape[-2:]
        self.H, self.W = H, W
        self.h, self.w = -(-H // P), -(-W // P)
        self.cy, self.cx = torch.meshgrid(
            torch.arange(self.h, device=dev) * P + P / 2.0,
            torch.arange(self.w, device=dev) * P + P / 2.0,
            indexing="ij",
        )
        o = torch.arange(-win / 2 + st / 2, win / 2, st, device=dev)
        self.n = len(o)
        self.X = (self.cx[:, None, :, None] + o[None, None, None, :]).expand(
            self.h, self.n, self.w, self.n
        ).reshape(self.h * self.n, -1)
        self.Y = (self.cy[:, None, :, None] + o[None, :, None, None]).expand(
            self.h, self.n, self.w, self.n
        ).reshape(self.h * self.n, -1)
        self.k = torch.tensor(FIELD_WT, device=dev)[:, None, None]
        self.a = bil(I, self.X, self.Y)
        q = self.a[0].reshape(self.h, self.n, self.w, self.n)
        self.flat = torch.exp(-(((q.amax((1, 3)) - q.amin((1, 3))) / FIELD_PLAIN) ** 2)) * FIELD_UNPROVEN

    def sad(self, v: torch.Tensor) -> torch.Tensor:
        u = v.repeat_interleave(self.n, -2).repeat_interleave(self.n, -1)
        x, y = self.X + u[0], self.Y + u[1]
        d = ((self.a - bil(self.J, x, y)).abs() * self.k).sum(0).clamp(max=200)
        ins = ((x > 0) & (x < self.W) & (y > 0) & (y < self.H)).float()
        f = lambda q: q.reshape(self.h, self.n, self.w, self.n).mean((1, 3))
        n = f(ins)
        return f(d * ins) / n.clamp(min=0.2) + (1 - n) * 70 + self.flat * ((v.norm(dim=0) - 24) / 32).clamp(0, 1)

    def at(self, Z: torch.Tensor, P: int, dy: float = 0, dx: float = 0) -> torch.Tensor:
        return Z[
            :2,
            ((self.cy + dy) / P).floor().long().clamp(0, Z.shape[1] - 1),
            ((self.cx + dx) / P).floor().long().clamp(0, Z.shape[2] - 1),
        ]


def _field_settle(
    L: _FieldLevel,
    cands: List[torch.Tensor],
    lam: float,
    pnew: float,
    rounds: int,
    small: Tuple[float, ...],
) -> Tuple[torch.Tensor, torch.Tensor]:
    dev = L.I.device
    C = torch.stack([L.sad(v) for v in cands])
    V = torch.stack(cands)
    J, I = torch.meshgrid(torch.arange(L.h, device=dev), torch.arange(L.w, device=dev), indexing="ij")
    k = C.argmin(0)
    cur, best = V[k, :, J, I].permute(2, 0, 1), C.gather(0, k[None])[0]
    for _ in range(rounds):
        nb = torch.stack([shift(cur, j, i) for j, i in N8])
        w = 1 / (torch.stack([shift(best[None], j, i)[0] for j, i in N8]) + 8)
        ws = w.sum(0)
        ll = lam * 20 / (20 + best)
        bc, bv, bs = None, None, None
        for q in range(len(cands) + 8):
            v = V[q] if q < len(cands) else nb[q - len(cands)]
            c = C[q] if q < len(cands) else L.sad(v)
            t = c * (1 + pnew * (q < len(cands))) + ll * (((v - nb).norm(dim=1).clamp(max=12) * w).sum(0) / ws)
            if bc is None:
                bc, bv, bs = t, v.clone(), c.clone()
            else:
                g = t < bc
                bc = torch.where(g, t, bc)
                bv = torch.where(g[None], v, bv)
                bs = torch.where(g, c, bs)
        cur, best = bv, bs
    for st in small:
        D = [(0, 0), (st, 0), (-st, 0), (0, st), (0, -st)]
        c = torch.stack(
            [
                L.sad(cur + torch.tensor(d, dtype=torch.float32, device=dev)[:, None, None])
                * (1 + (pnew if any(d) else 0))
                for d in D
            ]
        )
        k = c.argmin(0)
        cur = cur + torch.tensor(D, dtype=torch.float32, device=dev)[k].permute(2, 0, 1)
        best = c.gather(0, k[None])[0]
    return cur, best


def field_lean(
    I: torch.Tensor,
    J: torch.Tensor,
    F: torch.Tensor,
    G: torch.Tensor,
    F2: Optional[torch.Tensor] = None,
    G2: Optional[torch.Tensor] = None,
    lam: float = 5.0,
    pnew: float = 0.15,
    wide: Tuple[int, ...] = (8, 13, 22, 36),
) -> torch.Tensor:
    """Exact frozen_L12 field.lean() search on any device and resolution."""
    soft = lambda P, k: Fn.avg_pool2d(
        Fn.pad(P[None], (k // 2,) * 4, mode="replicate"), k, 1, count_include_pad=False
    )[0][:, : P.shape[1], : P.shape[2]]
    I3, J3 = soft(I, 3), soft(J, 3)
    I5, J5 = soft(I, 5), soft(J, 5)
    L = _FieldLevel(I5, J5, 16, 16, 4)
    c = (
        [L.at(F, 8)]
        + [L.at(F, 8, 8 * j * r, 8 * i * r) for r in (1, 2, 4) + tuple(wide) for j, i in N8]
        + [-L.at(G, 8, 12 * j, 12 * i) for j, i in CROSS]
    )
    if F2 is not None and G2 is not None:
        c += [L.at(F2, 8)] + [L.at(F2, 8, 8 * j * r, 8 * i * r) for r in (1, 3) for j, i in N8] + [-L.at(G2, 8)]
    v, _ = _field_settle(L, c, lam, pnew, 1, ())
    L = _FieldLevel(I3, J3, 8, 12, 3)
    c = [L.at(v, 16, 16 * j, 16 * i) for j, i in N9] + [L.at(F, 8, 8 * j, 8 * i) for j, i in CROSS]
    v2, _ = _field_settle(L, c, lam, pnew, 1, (1.0,))
    L = _FieldLevel(I3, J3, 4, 8, 2)
    c = [L.at(v2, 8, 8 * j, 8 * i) for j, i in N9]
    v3, b = _field_settle(L, c, lam, pnew, 1, (0.5, 0.25))
    return torch.cat([v3, b[None]])


def field_seen(F: torch.Tensor, G: torch.Tensor) -> torch.Tensor:
    """Forward-backward consistency visibility score in [0, 1] per 4x4 cell (field.py:seen)."""
    dev = F.device
    h, w = F.shape[-2:]
    y, x = torch.meshgrid(
        torch.arange(h, device=dev) * 4 + 2.0,
        torch.arange(w, device=dev) * 4 + 2.0,
        indexing="ij",
    )
    x2, y2 = x + F[0], y + F[1]
    ins = ((x2 > 0) & (x2 < w * 4) & (y2 > 0) & (y2 < h * 4)).float()
    tol = 1.0 + 0.06 * F[:2].norm(dim=0)
    e = torch.stack(
        [
            (F[:2] + near(G, x2 + 4 * i, y2 + 4 * j)[:2]).norm(dim=0)
            for j, i in ((0, 0), (0, 1), (0, -1), (1, 0), (-1, 0))
        ]
    ).amin(0)
    return (
        torch.exp(-((e / tol) ** 2))
        * torch.maximum(torch.exp(-((F[2] / 45) ** 2)), 0.5 * (F[2] < FIELD_WEAK))
        * ins
    )


# ==============================================================================
# Stand-in Camera Fit (exact frozen_L12/setL/cam.py + wall.py:Pair, size-agnostic)
# ==============================================================================
def cam_grid(h: int, w: int, device: torch.device, p: int = 4) -> Tuple[torch.Tensor, torch.Tensor]:
    return torch.meshgrid(
        torch.arange(h, device=device) * p + p / 2.0,
        torch.arange(w, device=device) * p + p / 2.0,
        indexing="ij",
    )


def cam_basis(x: torch.Tensor, y: torch.Tensor, H: int, W: int) -> torch.Tensor:
    half_w = W / 2.0
    half_h = H / 2.0
    X = (x - half_w) / half_w
    Y = (y - half_h) / half_w
    o, z = torch.ones_like(X), torch.zeros_like(X)
    return torch.stack(
        [
            torch.stack([o, X, Y, z, z, z, X * X, X * Y], -1),
            torch.stack([z, z, z, o, X, Y, X * Y, Y * Y], -1),
        ],
        -2,
    )


def cam_fit(x: torch.Tensor, y: torch.Tensor, v: torch.Tensor, w: torch.Tensor, H: int, W: int, n: int = 8, reg: float = 1e-3) -> torch.Tensor:
    dev = x.device
    B = cam_basis(x, y, H, W)[..., :n] if n == 8 else cam_basis(x, y, H, W)[..., :6]
    Bw = B * w[:, None, None]
    A = torch.einsum("kij,kil->jl", Bw, B)
    b = torch.einsum("kij,ki->j", Bw, v)
    R = torch.eye(B.shape[-1], device=dev) * reg * A.diagonal().mean()
    R[0, 0] = R[3, 3] = 0
    try:
        c = torch.linalg.solve(A + R, b)
    except RuntimeError as exc:
        raise ValueError("cam_fit: singular or degenerate normal matrix") from exc
    return torch.cat([c, torch.zeros(8 - len(c), device=dev)])


def cam_at(c: torch.Tensor, x: torch.Tensor, y: torch.Tensor, H: int, W: int) -> torch.Tensor:
    return (cam_basis(x, y, H, W) @ c).movedim(-1, 0)


def cam_plane(F: torch.Tensor, s: torch.Tensor, tries: int = 192) -> Tuple[Optional[torch.Tensor], float]:
    dev = s.device
    h, w = s.shape
    H, W = h * 4, w * 4
    y, x = cam_grid(h, w, dev)
    k = torch.nonzero(s.flatten() > 0.5)[:, 0]
    X, Y, V = x.flatten()[k], y.flatten()[k], F[:2].reshape(2, -1).T[k]
    min_pts = min(200, max(12, (h * w) // 4))
    if len(k) < min_pts:
        return None, 0.0
    cell_step = max(1, W // 16)
    n_cols = max(1, (W + cell_step - 1) // cell_step)
    n_rows = max(1, (H + cell_step - 1) // cell_step)
    cell = (Y // cell_step).long() * n_cols + (X // cell_step).long()
    n = torch.zeros(n_rows * n_cols + n_cols, device=dev).index_add_(0, cell, torch.ones_like(X))
    min_cell_wt = max(1.0, (cell_step / 4.0) * (cell_step / 4.0) / 15.0)
    wt = 1 / n[cell].clamp(min=min_cell_wt)
    min_span = max(4.0, W / 32.0)
    g = torch.Generator(device="cpu").manual_seed(1)
    best: Tuple[float, Optional[torch.Tensor]] = (-1.0, None)
    for _ in range(tries):
        i = torch.randint(0, len(k), (3,), generator=g).to(dev)
        d = torch.stack([X[i], Y[i]], 1)
        if (d[0] - d[1]).norm() < min_span or (V[i] - V[i].mean(0)).norm(dim=1).max() > 30:
            continue
        c = cam_fit(X[i], Y[i], V[i], torch.ones(3, device=dev), H, W, 6, 0.05)
        r = (cam_at(c, X, Y, H, W).T - V).norm(dim=1)
        q = float((wt * (1 - (r / 4).clamp(max=1))).sum())
        if q > best[0]:
            best = (q, c)
    c = best[1]
    if c is None:
        return None, 0.0
    for t in (4.0, 3.0, 2.0, 2.0, 2.0):
        r = (cam_at(c, X, Y, H, W).T - V).norm(dim=1)
        w_ir = wt * (1 - (r / t) ** 2).clamp(min=0)
        if float(w_ir.sum()) <= 1e-6:
            break
        c = cam_fit(X, Y, V, w_ir, H, W, 8)
    r = (cam_at(c, X, Y, H, W).T - V).norm(dim=1)
    return c, float((wt * (r < 2.5)).sum() / wt.sum())


def cam_local(F: torch.Tensor, s: torch.Tensor, c: torch.Tensor, par: float = 0.12) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    h, w = s.shape
    H, W = h * 4, w * 4
    y, x = cam_grid(h, w, s.device)
    P = cam_at(c, x, y, H, W)
    d = F[:2] - P
    m = ((s > 0.5) & (d.norm(dim=0) < 2 + par * P.norm(dim=0))).float()
    a, n = (d * m)[None], m[None, None]
    L = [(a, n)]
    while min(L[-1][1].shape[-2:]) > 8:
        a, n = [Fn.avg_pool2d(Fn.pad(q, (0, q.shape[-1] % 2, 0, q.shape[-2] % 2)), 2) * 4 for q in L[-1]]
        L.append((a, n))
    f = L[-1][0] * 0
    for a, n in L[::-1]:
        f = Fn.interpolate(f, size=n.shape[-2:], mode="bilinear", align_corners=False)
        f = (a + f * 2.0) / (n + 2.0)
    return P + f[0], m, P


def fit_wall_pair(FG: Tuple[torch.Tensor, torch.Tensor]) -> Tuple[bool, Optional[torch.Tensor], Optional[torch.Tensor]]:
    """Stand-in camera fit (wall.Pair) when no stored NEW camera exists for a pair."""
    F, G = FG
    a, b = field_seen(F, G), field_seen(G, F)
    cf, qf = cam_plane(F, a)
    cg, qg = cam_plane(G, b)
    ok = cf is not None and cg is not None and min(qf, qg) > 0.15
    if not ok:
        return False, None, None
    return True, cam_local(F, a, cf)[0], cam_local(G, b, cg)[0]


# ==============================================================================
# Stiff 4-DOF Similarity Models (exact frozen_L12/setL/stiff.py, size-agnostic)
# ==============================================================================
def stiff_basis(x: torch.Tensor, y: torch.Tensor, H: int, W: int) -> torch.Tensor:
    half_w = W / 2.0
    half_h = H / 2.0
    X_, Y_ = (x - half_w) / half_w, (y - half_h) / half_w
    o, z = torch.ones_like(X_), torch.zeros_like(X_)
    return torch.stack([torch.stack([o, z, X_, -Y_], -1), torch.stack([z, o, Y_, X_], -1)], -2)


def stiff_solve(x: torch.Tensor, y: torch.Tensor, v: torch.Tensor, w: torch.Tensor, H: int, W: int) -> torch.Tensor:
    dev = x.device
    B = stiff_basis(x, y, H, W)
    Bw = B * w[:, None, None]
    A_ = torch.einsum("kij,kil->jl", Bw, B)
    b = torch.einsum("kij,ki->j", Bw, v)
    R = torch.eye(4, device=dev) * 1e-6 * A_.diagonal().max()
    R[2, 2] = R[3, 3] = A_[0, 0] * 3e-3
    try:
        return torch.linalg.solve(A_ + R, b)
    except RuntimeError as exc:
        raise ValueError("stiff_solve: singular or degenerate normal matrix") from exc


def stiff_at(c: torch.Tensor, x: torch.Tensor, y: torch.Tensor, H: int, W: int) -> torch.Tensor:
    return (stiff_basis(x, y, H, W) @ c).movedim(-1, 0)


def stiff_models(
    v: torch.Tensor,
    w: torch.Tensor,
    H: int,
    W: int,
    most: int = 4,
    tol: float = 2.0,
    least: float = 0.04,
    tries: int = 96,
) -> List[torch.Tensor]:
    """Fit up to `most` 4-DOF shift+turn+zoom models from sure interior cells (exact stiff.py)."""
    dev = v.device
    HC, WC = v.shape[-2:]
    y, x = torch.meshgrid(
        torch.arange(HC, device=dev) * 4 + 2.0,
        torch.arange(WC, device=dev) * 4 + 2.0,
        indexing="ij",
    )
    k = torch.nonzero(w.flatten() > 0)[:, 0]
    L: List[torch.Tensor] = []
    n0 = w.sum()
    X_, Y_, V_, W_ = (
        x.flatten()[k],
        y.flatten()[k],
        v.reshape(2, -1).T[k],
        w.flatten()[k].clone(),
    )
    g = torch.Generator().manual_seed(1)
    half_w = W / 2.0
    ref_span = (W * 5) / 24.0  # scales linearly with half-grid width W (bit-exact at UHD half-grid)
    min_pair_sep = min(24.0, max(4.0, W / 80.0))
    for _ in range(most):
        if len(k) < 30 or W_.sum() < max(least * n0, 20):
            break
        P_ = (
            torch.multinomial((W_ / W_.sum()).cpu(), tries * 2, replacement=True, generator=g)
            .to(dev)
            .reshape(tries, 2)
        )
        P_ = P_[((X_[P_[:, 0]] - X_[P_[:, 1]]).abs() + (Y_[P_[:, 0]] - Y_[P_[:, 1]]).abs()) >= min_pair_sep]
        if len(P_) == 0:
            break
        B2 = stiff_basis(X_[P_], Y_[P_], H, W).reshape(len(P_), 4, 4)
        v2 = V_[P_].reshape(len(P_), 4)
        A2 = B2.transpose(1, 2) @ B2
        R2 = torch.eye(4, device=dev) * 1e-5
        R2[2, 2] = R2[3, 3] = 6e-3
        cs = torch.linalg.solve(A2 + R2, (B2.transpose(1, 2) @ v2[..., None]))[..., 0]
        cs = cs[cs[:, 2:].abs().amax(1) / half_w * ref_span <= 25]
        if len(cs) == 0:
            break
        z = torch.arange(0, len(k), max(1, len(k) // 20000), device=dev)
        Bz = stiff_basis(X_[z], Y_[z], H, W)
        r = (torch.einsum("kij,tj->tki", Bz, cs) - V_[z][None]).norm(dim=2)
        q = (W_[z][None] * (1 - r / tol).clamp(min=0)).sum(1)
        c = cs[q.argmax()]
        for t in (2 * tol, 1.5 * tol, tol, tol):
            r = (stiff_at(c, X_, Y_, H, W).T - V_).norm(dim=1)
            u = W_ * (1 - (r / t) ** 2).clamp(min=0)
            c = stiff_solve(X_, Y_, V_, u, H, W) if u.sum() > 5 else c
        r = (stiff_at(c, X_, Y_, H, W).T - V_).norm(dim=1)
        if (W_ * (r < tol)).sum() < max(least * n0, 20):
            break
        L.append(c)
        W_ = torch.where(r < 1.5 * tol, 0.0, W_)
    return L


# ==============================================================================
# Owner Map Core (exact frozen_L12/setL/owner.py, device- and size-agnostic)
# ==============================================================================
class OwnerData:
    """Container matching frozen_L12 Stored/Frame/Flip attributes on any device and resolution."""

    def __init__(self, **kwargs: Any):
        for k, v in kwargs.items():
            setattr(self, k, v)


def flip_owner(P: OwnerData) -> OwnerData:
    """Time-reversed view of an OwnerData map (exact own_plain.py:Flip semantics)."""
    out = OwnerData(
        P=P,
        a=P.b,
        b=P.a,
        va=P.vb,
        vb=P.va,
        S4=P.S4,
        D=P.D,
        n=P.n,
        bad4=getattr(P, "bad4", None),
        q=P.q,
        wa=P.wb,
        wb=P.wa,
    )
    if hasattr(P, "unconfirmed"):
        out.unconfirmed = P.unconfirmed
    if hasattr(P, "conf_mask"):
        out.conf_mask = P.conf_mask
    return out


def owner_from_stored(z: Dict[str, Any], device: torch.device) -> OwnerData:
    data = {k: (v.to(device) if torch.is_tensor(v) else v) for k, v in z.items()}
    data["va"] = data["va"].float()
    data["vb"] = data["vb"].float()
    data["D"] = data["D"].float()
    return OwnerData(**data)


def owner_lim(v: torch.Tensor, o: Dict[str, Any]) -> torch.Tensor:
    return o["lb"] + o["lr"] * v.norm(dim=-3)


def owner_rel(P: OwnerData, q: torch.Tensor, v1: torch.Tensor, v2: torch.Tensor, grid: Grid) -> torch.Tensor:
    """Pairwise front/behind relation at half-px indices q (>0 means v1 before v2; nan if not meeting)."""
    H, W = grid.H, grid.W
    hc, wc = P.a.shape[-2], P.a.shape[-1]
    q_cl = q.long().clamp(0, H * W - 1)
    cy = torch.div(torch.div(q_cl, W, rounding_mode="floor"), 4, rounding_mode="floor").clamp(0, hc - 1)
    cx = torch.div(q_cl % W, 4, rounding_mode="floor").clamp(0, wc - 1)
    c = cy * wc + cx
    M = P.a.reshape(P.n, 2, -1)[:, :, c]
    d1, d2 = (M - v1).norm(dim=1), (M - v2).norm(dim=1)
    n, m = d1.argmin(0), d2.argmin(0)
    lm = lambda v: 2.5 + 0.05 * v.norm(dim=0)
    ok = (d1.gather(0, n[None])[0] < lm(v1)) & (d2.gather(0, m[None])[0] < lm(v2)) & (n != m)
    r = torch.where(ok, P.D.reshape(P.n * P.n, -1)[n * P.n + m, c], torch.nan)
    if P.q is not None and P.wa is not None:
        wq = P.wa.reshape(2, -1)[:, c]
        w1 = (v1 - wq).norm(dim=0) < 3 + 0.05 * wq.norm(dim=0)
        w2 = (v2 - wq).norm(dim=0) < 3 + 0.05 * wq.norm(dim=0)
        qq = P.q.reshape(-1)[c]
        r = torch.where(torch.isnan(r) & (w1 ^ w2), torch.where(w2, qq, -qq), r)
    return r


def owner_join(
    P: OwnerData,
    grid: Grid,
    passes: Tuple[int, ...] = (1, 2, 4, 8, 16, 8, 4, 2),
    tol: float = 6.0,
    part: float = 0.03,
    lev: float = 0.4,
    calm_tr: float = 1.0,
    loose: float = 16.0,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Exact frozen_L12 owner.py:join()."""
    if hasattr(P, "P"):
        # Flipped map: join base map once and reverse (exact own_plain.py:joined)
        if not hasattr(P, "JN"):
            a, b = owner_join(P.P, grid, passes, tol, part, lev, calm_tr, loose)
            P.JN = (b, a)
        return P.JN
    if hasattr(P, "JN"):
        return P.JN
    H, W, dev = grid.H, grid.W, grid.device
    va, vb = P.va, P.vb
    q0 = torch.arange(H * W, device=dev)
    own = P.va
    T = P.trust.float()
    g = T.clamp(max=2) ** 2 + 0.02
    for r in passes:
        n = g.clone()
        a, b = va * g, vb * g
        l = tol + part * va.norm(dim=0)
        for j, i in N8:
            y = ((grid.Y - 0.5).long() + j * r).clamp(0, H - 1)
            x = ((grid.X - 0.5).long() + i * r).clamp(0, W - 1)
            c, o_ = va[:, y, x], own[:, y, x]
            both = torch.minimum(T, T[y, x]) > calm_tr
            w = (c - va).norm(dim=0) < torch.where(both, l, l + loose - tol)
            w &= ~((owner_rel(P, q0, own.reshape(2, -1), o_.reshape(2, -1), grid).reshape(H, W).abs() > lev) & both)
            w = w * g[y, x]
            n += w
            a += w * c
            b += w * vb[:, y, x]
        va, vb = a / n, b / n
    P.JN = (va, vb)
    return P.JN


def _owner_px(P: OwnerData, n: int, side: str, grid: Grid) -> torch.Tensor:
    if (n, side) not in P._px:
        H, W, HC, WC, dev = grid.H, grid.W, grid.HC, grid.WC, grid.device
        c = P.a[n]
        M = P.a if side == "a" else P.b
        acc = torch.zeros(3, H, W, device=dev)
        fy, fx = ((grid.Y - 2) / 4) % 1, ((grid.X - 2) / 4) % 1
        dy = torch.where((grid.Y % 4) < 2, -1, 0)
        dx = torch.where((grid.X % 4) < 2, -1, 0)
        L = P.o["lb"] + P.o["lr"] * c.norm(dim=0)
        T_tab = {}
        for j in (-1, 0, 1):
            for i in (-1, 0, 1):
                d = (shift(P.a.flatten(0, 1), j, i).reshape(P.n, 2, HC, WC) - c).norm(dim=1)
                k = d.argmin(0)[None]
                ok = (d.gather(0, k)[0] < L).float()
                v = shift(M.flatten(0, 1), j, i).reshape(P.n, 2, HC, WC).gather(
                    0, k[:, None].expand(1, 2, HC, WC)
                )[0]
                T_tab[j, i] = torch.cat([v * ok, ok[None]])
        for j in (0, 1):
            for i in (0, 1):
                w = (fy if j else 1 - fy) * (fx if i else 1 - fx)
                for jj in (-1, 0):
                    for ii in (-1, 0):
                        m = (dy == jj) & (dx == ii)
                        acc += u4(T_tab[jj + j, ii + i]) * (w * m)
        P._px[n, side] = torch.where(acc[2:] > 1e-3, acc[:2] / acc[2:].clamp(min=1e-3), u4(M[n]))
    return P._px[n, side]


def _owner_diff(P: OwnerData, M: torch.Tensor, v: torch.Tensor, grid: Grid) -> torch.Tensor:
    H, W = grid.H, grid.W
    x, y = grid.X + v[0], grid.Y + v[1]
    ins = (x > 0) & (x < W) & (y > 0) & (y < H)
    q = bil(M, x, y)
    d = (P.I - q).abs()
    if P.o["bt"]:
        for e in ((0.5, 0), (-0.5, 0), (0, 0.5), (0, -0.5)):
            r = bil(M, x + e[0], y + e[1])
            lo, hi = torch.minimum(q, r), torch.maximum(q, r)
            d = torch.minimum(
                d,
                torch.where((P.I >= lo) & (P.I <= hi), 0.0, torch.minimum((P.I - lo).abs(), (P.I - hi).abs())),
            )
    d = (d * grid.WT).sum(0)
    if P.o["grad"]:
        gx = lambda f: f(1, 0) - f(-1, 0)
        gy = lambda f: f(0, 1) - f(0, -1)
        fi = lambda i, j: shift(P.I[:1], j, i)[0]
        fm = lambda i, j: bil(M[:1], x + i, y + j)[0]
        d = d + P.o["grad"] * ((gx(fi) - gx(fm)).abs() + (gy(fi) - gy(fm)).abs())
    return torch.where(ins, d, torch.nan)


def _owner_smooth(P: OwnerData, grid: Grid) -> None:
    o = P.o
    H, W, HC, WC, dev = grid.H, grid.W, grid.HC, grid.WC, grid.device
    I = P.I
    C = P.c
    P.levels = [torch.nan_to_num(C, nan=o["cap"])]
    tab: Dict[Tuple[int, int], torch.Tensor] = {}
    L = o["lb"] + o["lr"] * P.a.norm(dim=1).clamp(max=200)

    def table(j: int, i: int) -> torch.Tensor:
        if (j, i) not in tab:
            q = shift(P.a.flatten(0, 1), j, i).reshape(P.n, 2, HC, WC)
            T_list = []
            for n in range(P.n):
                d = (q - P.a[n]).norm(dim=1)
                d = torch.where(q[:, 0] > 9e3, 1e5, d)
                k = d.argmin(0)
                T_list.append(torch.where((d.gather(0, k[None])[0] < L[n]) & P.on[n], k, -1))
            tab[j, i] = torch.stack(T_list)
        return tab[j, i]

    yc, xc = (grid.Y - 0.5).long(), (grid.X - 0.5).long()
    cy, cx = yc // 4, xc // 4
    G = soft3(I)
    for r in o["passes"]:
        num, den = torch.nan_to_num(C, nan=0.0), torch.ones_like(C)
        for j, i in N8:
            yq, xq = (yc + j * r).clamp(0, H - 1), (xc + i * r).clamp(0, W - 1)
            w = torch.exp(-((G - G[:, yq, xq]).abs() * grid.WT).sum(0) / (o["tone"] * P.s))
            oy, ox = yq // 4 - cy, xq // 4 - cx
            K = torch.full((P.n, H, W), -1, device=dev)
            for a in oy.unique().tolist():
                for b in ox.unique().tolist():
                    K = torch.where((oy == a) & (ox == b), u4(table(a, b)), K)
            q = C[:, yq, xq].gather(0, K.clamp(min=0))
            q = torch.where((K < 0) | torch.isnan(q), o["cap"] / 2, q)
            num += w * q
            den += w
        C = torch.where(torch.isnan(P.c), torch.nan, num / den)
        P.levels.append(torch.nan_to_num(C, nan=o["cap"]))


def _owner_decide(P: OwnerData, grid: Grid) -> None:
    o = P.o
    tot = P.w.sum(0, keepdim=True)
    w_ = torch.where(like(P.a, P.wa[None]), torch.maximum(P.w, o["fixed"] * tot), P.w) if P.wa is not None else P.w
    share = w_ / w_.sum(0, keepdim=True).clamp(min=1e-6)
    S = (sum(P.levels[1:]) / len(o["passes"]) if o["mean"] else P.levels[-1]) - o["sup"] * u4(torch.log(share + 0.01))
    S = torch.where(u4(P.on), S, 1e3)
    t = S.sort(dim=0)
    P.lab = t.indices[0]
    if P.n > 1:
        P.trust = (t.values[1] - t.values[0]).clamp(max=9)
    else:
        P.trust = (torch.full_like(t.values[0], 1e3) - t.values[0]).clamp(min=0.0, max=9.0)
    P.S = S
    g = lambda side: sum(_owner_px(P, n, side, grid) * (P.lab == n) for n in range(P.n))
    P.va, P.vb = g("a"), g("b")
    G = lambda D: D.gather(0, P.lab[None])[0]
    P.ej, P.ek = G(P.dj), G(P.dk)
    P.nl = 1
    P._px = {}
    P.levels = P.c = P.S = None
    P.dj, P.dk = P.dj.half(), P.dk.half()


def build_owner_frame(
    i: int,
    I_half: torch.Tensor,
    Y4: torch.Tensor,
    J_half: Optional[torch.Tensor],
    J4: Optional[torch.Tensor],
    K_half: Optional[torch.Tensor],
    K4: Optional[torch.Tensor],
    nx: Optional[Tuple[torch.Tensor, torch.Tensor]],
    pv: Optional[Tuple[torch.Tensor, torch.Tensor]],
    wall: Optional[Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]],
    grid: Grid,
    o: Optional[Dict[str, Any]] = None,
) -> OwnerData:
    """Exact frozen_L12 owner.Frame(V, i, o, wall) on any device and resolution."""
    opts = {**OWNER_P0, **({k: v for k, v in (o or {}).items() if k in OWNER_P0})}
    H, W, HC, WC, dev = grid.H, grid.W, grid.HC, grid.WC, grid.device
    P = OwnerData(o=opts, i=i, I=I_half, Y4=Y4, nx=nx, pv=pv, J=J_half, K=K_half, J4=J4, K4=K4, _px={})

    # candidates()
    z = torch.zeros(2, HC, WC, device=dev)
    n0 = torch.zeros(HC, WC, device=dev)
    a, sa = (nx[0][:2], field_seen(*nx)) if nx is not None else (z, n0)
    b, sb = (pv[1][:2], field_seen(pv[1], pv[0])) if pv is not None else (z, n0)
    if nx is None:
        a = -b
    if pv is None:
        b = -a
    same = (a + b).norm(dim=0) < torch.maximum(owner_lim(a, opts), owner_lim(b, opts)) * 1.5
    same |= (sa > 0.3) & (sb > 0.3) & ((a + b).norm(dim=0) < 6 + 0.35 * torch.maximum(a.norm(dim=0), b.norm(dim=0)))
    S_seeds = [(a, torch.where(same[None], b, -a), sa + sb * same), (torch.where(same[None], a, -b), b, sb * ~same)]
    P_list = []
    off = [(0, 0, 1.0)] + [(j * r, i_ * r, 1 / (1 + r)) for r in opts["reach"] for j, i_ in N8]
    for a_, b_, w_ in S_seeds:
        for j, i_, p in off:
            P_list.append((shift(a_, j, i_), shift(b_, j, i_), (shift(w_[None], j, i_)[0] + 0.03) * p))
    A_t = torch.stack([p[0] for p in P_list])
    B_t = torch.stack([p[1] for p in P_list])
    left = torch.stack([p[2] for p in P_list])
    L_lim = opts["lb"] + opts["lr"] * A_t.norm(dim=1)
    P.a, P.b, P.w = [], [], []
    d2 = torch.tensor([p for _ in S_seeds for j, i_, p in off], device=dev)[:, None, None]
    true_ = torch.cat([torch.stack([shift(w_[None], j, i_)[0] for j, i_, _ in off]) for *_, w_ in S_seeds]) > 0.3
    near_fn = lambda q: (A_t - A_t[q]).norm(dim=1) < L_lim[q]
    for _ in range(opts["nc"]):
        sc = torch.zeros_like(left)
        for q in range(len(P_list)):
            sc[q] = (left * near_fn(q)).sum(0) * (left[q] > 0)
        k = sc.argmax(0)[None]
        ca = A_t.gather(0, k[:, None].expand(1, 2, HC, WC))[0]
        l = L_lim.gather(0, k)[0]
        m = ((A_t - ca).norm(dim=1) < l) & (left > 0)
        on = left.amax(0) > 0
        for _ in range(opts["link"]):
            m2 = m.clone()
            c_m = m & true_
            for q in range(len(P_list)):
                m2 |= near_fn(q) & c_m[q] & (left > 0)
            m = m2
        w = m * left
        t = w.sum(0)
        w2 = w * (d2 ** 2)
        t2 = w2.sum(0).clamp(min=1e-9)
        P.a.append(torch.where(on[None], (A_t * w2[:, None]).sum(0) / t2, 1e4))
        P.b.append(torch.where(on[None], (B_t * w2[:, None]).sum(0) / t2, 1e4))
        P.w.append(t * on)
        left = torch.where(m, 0.0, left)
    P.wb = None if wall is None or (wall[0] is None and wall[1] is None) else (wall[1] if wall[1] is not None else -wall[0])
    P.wa = None if wall is None or (wall[0] is None and wall[1] is None) else (wall[0] if wall[0] is not None else -wall[1])
    if opts["wall"] and wall is not None and (wall[0] is not None or wall[1] is not None):
        wa = wall[0] if wall[0] is not None else -wall[1]
        wb = wall[1] if wall[1] is not None else -wall[0]
        new = torch.stack([(q - wa).norm(dim=0) > owner_lim(wa, opts) for q in P.a]).all(0)
        P.a.append(torch.where(new[None], wa, 1e4))
        P.b.append(torch.where(new[None], wb, 1e4))
        P.w.append(0.03 * new)
    P.a, P.b, P.w = torch.stack(P.a), torch.stack(P.b), torch.stack(P.w)
    P.on = P.a[:, 0] < 9e3
    P.n = len(P.a)

    # volume()
    dj, dk = [], []
    no = torch.full((H, W), torch.nan, device=dev)
    for n in range(P.n):
        on_n = u4(P.on[n])
        f_d = lambda M, v: torch.where(on_n, _owner_diff(P, M, v, grid), torch.nan) if M is not None else no
        dj.append(f_d(P.J, _owner_px(P, n, "a", grid)))
        dk.append(f_d(P.K, _owner_px(P, n, "b", grid)))
    P.dj, P.dk = torch.stack(dj), torch.stack(dk)
    d_min = torch.fmin(P.dj, P.dk)
    P.noise = float(torch.nan_to_num(d_min, nan=1e4).amin(0)[::4, ::4].median())
    P.s = opts["floor"] + opts["k"] * P.noise
    c_vol = (d_min / P.s).clamp(max=opts["cap"])
    P.c = torch.where(torch.isnan(d_min) & u4(P.on), opts["cap"] / 2, c_vol)

    _owner_smooth(P, grid)
    _owner_decide(P, grid)
    return P


def owner_edges(P: OwnerData, Qn: Optional[OwnerData], Qp: Optional[OwnerData], grid: Grid) -> List[Tuple[torch.Tensor, torch.Tensor, torch.Tensor]]:
    H, W, dev = grid.H, grid.W, grid.device
    gr = lambda Z: torch.stack([shift(Z[None], 0, 1)[0] - shift(Z[None], 0, -1)[0], shift(Z[None], 1, 0)[0] - shift(Z[None], -1, 0)[0]])
    gI = gr(P.I[0])
    s_ = gI.norm(dim=0)
    strong = s_ > 2 * P.s
    oa, ob = torch.zeros_like(P.va), torch.zeros_like(P.vb)
    has = torch.zeros(H, W, dtype=torch.bool, device=dev)
    for r in (1, 2, 3):
        for j, i in N8:
            c = shift(P.va, j * r, i * r)
            g = ~has & ~like(c, P.va, 2.0)
            oa = torch.where(g[None], c, oa)
            ob = torch.where(g[None], shift(P.vb, j * r, i * r), ob)
            has |= g
    on = has & strong
    n_vec = gI / s_.clamp(min=1)
    v = torch.zeros(H, W, device=dev)
    k = torch.zeros(H, W, device=dev)
    for Q, m1, m2 in ((Qn, P.va, oa), (Qp, P.vb, ob)):
        if Q is None:
            continue
        gJ = gr(Q.I[0])
        f_g = lambda m: torch.where(
            (grid.X + m[0] > 2) & (grid.X + m[0] < W - 2) & (grid.Y + m[1] > 2) & (grid.Y + m[1] < H - 2),
            ((bil(gJ, grid.X + m[0], grid.Y + m[1]) - gI).norm(dim=0) / s_.clamp(min=1)).clamp(max=1),
            torch.nan,
        )
        d = f_g(m2) - f_g(m1)
        ac = (((m1 - m2) * n_vec).sum(0).abs() / 4).clamp(max=1)
        g = on & ~torch.isnan(d)
        v += torch.where(g, d * ac, 0.0)
        k += g
    v = v / k.clamp(min=1)
    L = []
    for w, front, back_v in ((v.clamp(min=0), P.va, oa), ((-v).clamp(min=0), oa, P.va)):
        w = torch.where(w > 0.2, w, 0.0)
        c = Fn.avg_pool2d(w[None, None], 4)[0, 0] * 16
        h_fn = lambda z: Fn.avg_pool2d((z * w)[None], 4)[0] * 16 / c.clamp(min=1e-3)
        L.append((c, h_fn(back_v), h_fn(front)))
    return L


def owner_finish(P: OwnerData, grid: Grid, Q: Sequence[Tuple[Optional[OwnerData], int]] = (), few: float = 0.02) -> None:
    if P.wa is None or not hasattr(P, "na"):
        return
    HC, WC, dev = grid.HC, grid.WC, grid.device
    n_, a_, f, c0, o_, w, net, al = P.na
    n_, a_ = n_.clone(), a_.clone()
    cy, cx = torch.meshgrid(torch.arange(HC, device=dev), torch.arange(WC, device=dev), indexing="ij")
    vb = Fn.avg_pool2d(P.vb[None], 4)[0]
    for q_, side in Q:
        if q_ is None or not hasattr(q_, "na"):
            continue
        v = c0 if side > 0 else vb
        y = (cy + (v[1] / 4).round()).long()
        x = (cx + (v[0] / 4).round()).long()
        ins = (y >= 0) & (y < HC) & (x >= 0) & (x < WC)
        y, x = y.clamp(0, HC - 1), x.clamp(0, WC - 1)
        g = ins * f * q_.na[2][y, x]
        n_ += g * q_.na[0][y, x]
        a_ += g * q_.na[1][y, x]
    q = (n_ + 0.5 * few) / (a_ + few)
    q = torch.where(f > 0, q, 0.5)
    P.few = float(((a_ < few) * f).mean())
    for r in (1, 2, 4, 8, 16):
        m = torch.zeros_like(q)
        k = torch.zeros_like(q)
        for j, i in N8:
            e = shift(f[None], j * r, i * r)[0]
            m += e * shift(q[None], j * r, i * r)[0]
            k += e
        q = torch.where((f < 1) & (k > 0), m / k.clamp(min=1), q)
        f = torch.maximum(f, (k > 0).float())
    P.q = q
    use = (o_[:, None] * w[None] + w[:, None] * o_[None]) > 0
    P.D = torch.where(use, q * (o_[:, None] * w[None] - w[:, None] * o_[None]), P.D)


def owner_order(P: OwnerData, Qn: Optional[OwnerData], Qp: Optional[OwnerData], grid: Grid) -> None:
    H, W, HC, WC, dev = grid.H, grid.W, grid.HC, grid.WC, grid.device
    m = P.va
    T = P.s
    V_list = []
    for Q, v, e, eo, sg in ((Qn, P.va, P.ej, P.ek, 1), (Qp, P.vb, P.ek, P.ej, -1)):
        if Q is None:
            continue
        x, y = grid.X + v[0], grid.Y + v[1]
        ins = (x > 0) & (x < W) & (y > 0) & (y < H)
        u = rdc(Q.vb if sg > 0 else Q.va, x, y)
        eq = rdc(Q.ek if sg > 0 else Q.ej, x, y)
        ok = ins & ~like(-u, v) & (torch.nan_to_num(e, nan=0.0) > 1.5 * T) & (torch.nan_to_num(eq, nan=1e3) < T)
        sure = lambda z: ((z - 0.3) / 0.7).clamp(0, 1)
        w = ok * torch.where(torch.isnan(eo), 0.05, (eo < T).float()) * sure(P.trust) * sure(rdc(Q.trust, x, y))
        xf, yf = x + u[0], y + u[1]
        w = w * like(rdc(P.va if sg > 0 else P.vb, xf, yf), -u)
        f = rdc(P.va, xf, yf)
        n = Fn.avg_pool2d(w[None, None], 4)[0, 0] * 16
        g_fn = lambda z: Fn.avg_pool2d((z * w)[None], 4)[0] * 16 / n.clamp(min=1e-3)
        V_list.append((n, g_fn(m), g_fn(f)))
        k = torch.nonzero(w.reshape(-1) > 0)[:, 0]
        w_ = w.reshape(-1)[k]
        xf_k, yf_k = xf.reshape(-1)[k], yf.reshape(-1)[k]
        c = (yf_k / 4).long().clamp(0, HC - 1) * WC + (xf_k / 4).long().clamp(0, WC - 1)
        add = lambda z: torch.zeros(HC * WC, device=dev).index_add_(0, c, z * w_).reshape(HC, WC)
        n2 = add(torch.ones_like(w_))
        mean = lambda z: torch.stack([add(z[a].reshape(-1)[k]) for a in (0, 1)]) / n2.clamp(min=1e-3)
        V_list.append((n2, mean(m), mean(f)))
    if not P.o["cover"]:
        V_list = []
    if P.o["edge"]:
        V_list += owner_edges(P, Qn, Qp, grid)
    M = P.a
    N = P.n
    R = torch.zeros(N, N, HC, WC, device=dev)
    for r in (0, 1, 2, 3, 5, 8, 12, 18, 26):
        for j, i in (N8 if r else [(0, 0)]):
            jj, ii = (j * r, i * r) if i == 0 or j == 0 or r < 3 else (round(j * r * 0.7), round(i * r * 0.7))
            for n_v, b_v, f_v in V_list:
                w_s = shift(n_v[None], jj, ii)[0]
                b_s, f_s = shift(b_v, jj, ii), shift(f_v, jj, ii)
                q1, q2 = like(M, f_s[None]).float(), like(M, b_s[None]).float()
                R += (w_s * q1)[:, None] * q2[None]
    same = torch.zeros(N, HC, WC, device=dev)
    c0 = Fn.avg_pool2d(P.va[None], 4)[0]
    cnt = 0
    for r in (2, 4, 7, 12, 20, 40, 70):
        for j, i in N8:
            same += like(M, shift(c0, j * r, i * r)[None])
            cnt += 1
    pr = 1 - same / cnt
    for r in (1, 2, 4, 8, 16, 32, 16, 4, 1):
        A_, k_acc = R.clone(), torch.ones_like(R)
        for j, i in N8:
            q = shift(M.flatten(0, 1), j * r, i * r).reshape(M.shape)
            sr = shift(R.flatten(0, 1), j * r, i * r).reshape(R.shape)
            L_m = torch.stack([like(M, q[a][None]) & (q[a][0] < 9e3) for a in range(N)]).float()
            for a in range(N):
                for b in range(N):
                    if a != b:
                        l = L_m[a][:, None] * L_m[b][None]
                        A_ += l * sr[a, b]
                        k_acc += l
        R = A_ / k_acc
    net = R - R.transpose(0, 1)
    al = R + R.transpose(0, 1)
    P.D = net / (al + 1e-3) + 0.002 * (pr[:, None] - pr[None])
    P.q = None
    if P.wa is not None:
        w = like(M, P.wa[None]).float()
        w = torch.where(M[:, 0] > 9e3, 0.0, w)
        o_ = (M[:, 0] < 9e3) * (1 - w)
        f = (~like(c0, P.wa)).float()
        n_ = (net * w[None] * o_[:, None]).sum((0, 1)) * f
        a_ = (al * w[None] * o_[:, None]).sum((0, 1)) * f
        g = f.clone()
        for r in (1, 2, 4, 8, 16, 32, 64, 32, 16, 8, 4, 2, 1):
            n2, a2, g2 = n_.clone(), a_.clone(), g.clone()
            for j, i in N8:
                s_ = f * shift(f[None], j * r, i * r)[0]
                n2 += s_ * shift(n_[None], j * r, i * r)[0]
                a2 += s_ * shift(a_[None], j * r, i * r)[0]
                g2 += s_
            k = g2.clamp(min=1)
            n_, a_ = n2 / k, a2 / k
        P.na = (n_, a_, (~like(c0, P.wa)).float(), c0, o_, w, net, al)
    P.V = V_list
    owner_finish(P, grid)


def owner_again(P: OwnerData, Qn: Optional[OwnerData], Qp: Optional[OwnerData], grid: Grid) -> None:
    o = P.o
    H, W, dev = grid.H, grid.W, grid.device
    dj, dk = P.dj.float(), P.dk.float()
    cap = o["cap"]
    q0 = torch.arange(H * W, device=dev)
    C_list = []
    for n in range(P.n):
        a = _owner_px(P, n, "a", grid)
        F_l, Z_l = [], []
        for Q, d, v, sg in ((Qn, dj[n], a, 1), (Qp, dk[n], _owner_px(P, n, "b", grid), -1)):
            if Q is None:
                continue
            x, y = grid.X + v[0], grid.Y + v[1]
            u = rdc(Q.vb if sg > 0 else Q.va, x, y)
            sure = rdc(Q.trust, x, y) > o["sure"]
            f = (d / P.s).clamp(max=cap)
            sm = like(-u, v)
            f = torch.where(sm & sure, f.clamp(max=o["look"] * cap), f)
            ok = sm | (~sure & (f < 1))
            xf, yf = x + u[0], y + u[1]
            w = rdc(P.va, xf, yf)
            r = torch.nan_to_num(owner_rel(P, q0, w.reshape(2, -1), a.reshape(2, -1), grid), nan=0.0).reshape(H, W)
            F_l.append(torch.where(ok, f, torch.nan))
            Z_l.append(
                torch.where(
                    torch.isnan(d),
                    0.0,
                    torch.where(ok, f, torch.where(r > 0.3, 0.0, torch.where(sure, cap, cap / 2))),
                )
            )
        on_n = u4(P.on[n])
        best = F_l[0] if len(F_l) == 1 else torch.fmin(*F_l)
        worst = Z_l[0] if len(Z_l) == 1 else torch.maximum(*Z_l)
        c = torch.where(
            torch.isnan(best),
            torch.maximum(worst, torch.full_like(worst, o["hid"] * cap * (2 if len(F_l) == 1 else 1))),
            best + o["against"] * (worst - best).clamp(min=0),
        )
        out = torch.stack([torch.isnan(q[n]) for q, Q in ((dj, Qn), (dk, Qp)) if Q is not None]).any(0)
        if P.wa is not None:
            c = torch.where(torch.isnan(best) & (worst <= 0) & out & u4(like(P.a[n], P.wa)), 0.0, c)
        C_list.append(torch.where(on_n, c.clamp(max=cap), torch.nan))
    P.c = torch.stack(C_list)
    P.c0 = P.c.half()
    if hasattr(P, "smooth") and callable(P.smooth):
        P.smooth()
    else:
        _owner_smooth(P, grid)
    if hasattr(P, "decide") and callable(P.decide):
        P.decide()
    else:
        _owner_decide(P, grid)


def owner_fine(P: OwnerData, grid: Grid, own: float = 0.0) -> torch.Tensor:
    H, W, dev = grid.H, grid.W, grid.device
    v, vb = P.va, P.vb
    ln = lambda j, i: ~like(shift(v, j, i), v)
    E = sum(ln(j, i) for j, i in N8) > 0
    iy, ix = torch.nonzero(u2(E), as_tuple=True)
    I = P.Y4
    T = P.s
    a0 = I[iy, ix]
    hy, hx = iy // 2, ix // 2
    cap = 3 * T

    def cost(va_: torch.Tensor, vb_: torch.Tensor) -> torch.Tensor:
        num = den = 0.0
        for j in (-1, 0, 1):
            for i in (-1, 0, 1):
                y = (iy + j).clamp(0, 2 * H - 1)
                x = (ix + i).clamp(0, 2 * W - 1)
                a = I[y, x]
                w = torch.exp(-(a - a0).abs() / (1.5 * T)) * (1 if i or j else 1.5)
                e = torch.full_like(a, torch.nan)
                for M, q in ((P.J4, va_), (P.K4, vb_)):
                    if M is None:
                        continue
                    fx, fy = x + 2 * q[0], y + 2 * q[1]
                    ins = (fx >= 0) & (fx <= 2 * W - 1) & (fy >= 0) & (fy <= 2 * H - 1)
                    d = (a - bil(M[None], fx[None] + 0.5, fy[None] + 0.5)[0, 0]).abs()
                    e = torch.fmin(e, torch.where(ins, d, torch.nan))
                num = num + w * torch.nan_to_num(e, nan=cap / 2).clamp(max=cap)
                den = den + w
        return num / den

    n_off = [(0, 0)] + N8
    g_fn = lambda z, j, i: z[:, (hy + j).clamp(0, H - 1), (hx + i).clamp(0, W - 1)]
    b0 = g_fn(v, 0, 0)
    best = cost(b0, g_fn(vb, 0, 0)) - own * T
    bj = torch.zeros_like(hy)
    for k_idx, (j, i) in enumerate(n_off[1:], 1):
        c = g_fn(v, j, i)
        new = (c - b0).norm(dim=0) > 2 + 0.04 * b0.norm(dim=0)
        e = torch.where(new, cost(c, g_fn(vb, j, i)), 1e9)
        q = e < best
        best = torch.where(q, e, best)
        bj = torch.where(q, k_idx, bj)
    N_t = torch.tensor(n_off, device=dev)
    sy = (hy + N_t[bj, 0]).clamp(0, H - 1)
    sx = (hx + N_t[bj, 1]).clamp(0, W - 1)
    S = u2(torch.arange(H * W, device=dev).reshape(H, W))
    S[iy, ix] = sy * W + sx
    return S
