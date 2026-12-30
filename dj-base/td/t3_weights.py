"""t3_weights.py: Station T3 — Per-donor weight solve (`mean` floor OR exact `vp-td-engine` 1d1b4463).

Exact port of `D:\\codex\\vp-td-engine` (commit `1d1b4463`, SPEC-04e):
  - `TdV2UnifiedDecision.h`:
      * `SolveCappedWeights` (FP64 active-set QP oracle, ridge `kUnifiedRidge = 1/256`)
      * `SolveCappedWeightsFp32` (FP32 KKT gradient-violation active-set solver, SPEC-04e item 4)
      * `DecideCellBand` (all 5 `AmountRule`s, non-finite/veto/dropSmallest, sumCap, 4*eps shrink)
      * `DecideHBand` (H-band blendShare / singleShare convex merge)
      * `ApplyBand` (exact zero-weight skip)
  - `TdV2BlockSums.h`:
      * `SumDifferenceBlocks` (8x8 FP32 second-moment block sums, `kBlockDonorShare = 0.5`)
  - `BandFromBase.h`:
      * Shared U2 band law (`kSigmaFine = 1.0`, `kSigmaBase = 2.5`) applied strictly to aligned
        donor DIFFERENCES (`cur_clean - donor_clean`), NEVER to separate grain from a film frame!

Proven numerically against `D:\\codex\\vp-td-engine`'s own C++ compiled output in `test_td_skeleton_cpu.py`.
"""
from __future__ import annotations

import math
import time
from dataclasses import dataclass, field
from typing import Any, Dict, List, Optional, Sequence, Tuple

import numpy as np
import torch
import torch.nn.functional as Fn

from td.contracts_td import (
    MissingSharedProductError,
    T2AlignOutput,
    T3WeightsOutput,
    TdFrameSource,
)
from td.inputs_td import assert_not_single_frame_grain_split
from td.slots_td import (
    BAND_MAX_DEFAULT,
    BandLimitMap,
    H_MODE_ORDER,
    _H_MODE_BY_RANK,
    is_band_max_default,
    validate_band_max,
)

# ==============================================================================
# Exact Constants from D:\codex\vp-td-engine (1d1b4463)
# ==============================================================================
K_UNIFIED_MAX_DONORS: int = 3
K_UNIFIED_BAND_COUNT: int = 3  # 0=L, 1=M, 2=H
K_ENGINE_CELL_PX: int = 16     # TdV2Config.h::kCanonicalBlockPx
K_ENGINE_BLOCK_PX: int = 8     # TdV2ProductTypes.h::kEngineBlockPx
K_HALF_CELL_PX: int = 8        # TdV2UnifiedEngine.cpp::kHalfCellPx
K_BLOCK_DONOR_SHARE: float = 0.5  # TdV2BlockSums.h::kBlockDonorShare
K_MOMENT_OVERLAP_PX: int = 4   # TdV2UnifiedEngine.h::momentOverlapPx (side = 4/8 = 0.5, corner = 0.25)

# BandFromBase.h exact sigmas (px)
K_SIGMA_FINE: float = 1.0
K_SIGMA_BASE: float = 2.5

# TdV2UnifiedDecision.h exact solver constants
K_UNIFIED_RIDGE: float = 1.0 / 256.0  # 2^-8 (SPEC-04e item 4)
K_UNIFIED_FEASIBILITY_SLACK: float = 1e-12
K_UNIFIED_FEASIBILITY_SLACK_FP32: np.float32 = np.float32(1e-6)
K_DOUBLE_EPS: float = float(np.finfo(np.float64).eps)

# Donor flag bits matching TdV2UnifiedDecision.h:111-121
K_DONOR_VETOED = 1 << 0
K_DONOR_NON_FINITE = 1 << 1
K_DONOR_UNC_NOT_MEASURED = 1 << 2
K_DONOR_FB_NOT_MEASURED = 1 << 3
K_DONOR_GRAIN_NOT_MEASURED = 1 << 4
K_DONOR_ZERO_AMOUNT = 1 << 5
K_DONOR_ZERO_DIFFERENCE = 1 << 6
K_DONOR_NON_FINITE_C = 1 << 7
K_DONOR_DROPPED = 1 << 8
K_DONOR_BAD_SHARE = 1 << 9
K_DONOR_ERROR_UNKNOWN = 1 << 10

AMOUNT_RULES = ("fixed", "match", "difference", "match*difference", "expected-error")


@dataclass(frozen=True)
class BandAmountParams:
    A: float
    D0: float
    taperStart: float
    taperEnd: float
    sumCap: float
    uncFullPx: float
    uncZeroPx: float
    fbFullPx: float
    fbZeroPx: float


# Exact TdV2UnifiedDecision.h::PlaceholderBandParams()
PLACEHOLDER_BAND_PARAMS: Tuple[BandAmountParams, BandAmountParams, BandAmountParams] = (
    BandAmountParams(1.0, 16.0, 64.0, 256.0, 0.8, 0.25, 1.0, 0.5, 1.0),
    BandAmountParams(1.0, 16.0, 64.0, 256.0, 0.8, 0.25, 1.0, 0.5, 1.0),
    BandAmountParams(1.0, 8.0, 32.0, 128.0, 0.5, 0.2, 0.8, 0.4, 1.0),
)


@dataclass
class UnifiedDecisionConfig:
    rule: str = "match*difference"
    strength: float = 0.6
    band: Tuple[BandAmountParams, BandAmountParams, BandAmountParams] = PLACEHOLDER_BAND_PARAMS
    tuned: bool = False
    sourceBits: int = 10
    expectedSumCap: float = 1.0
    consistencyK: float = 2.0
    consistencyFull: float = 1.0
    consistencyZero: float = 3.0
    qualityBalance: float = 1.0
    fp32Solve: bool = False


@dataclass
class DonorEvidence:
    uncertaintyPx: float = -1.0
    fbErrorPx: float = -1.0
    veto: bool = False
    knownGrainVar: float = 0.0
    amountCap: float = 1.0
    matchTighten: float = 1.0
    curError: float = -1.0
    donorError: float = -1.0
    consistencyD: float = -1.0


@dataclass
class CappedSolveResult:
    weights: List[float] = field(default_factory=lambda: [0.0, 0.0, 0.0])
    solved: bool = False


@dataclass
class UnifiedDecisionResult:
    weights: List[float] = field(default_factory=lambda: [0.0, 0.0, 0.0])
    weightSum: float = 0.0
    t: List[float] = field(default_factory=lambda: [0.0, 0.0, 0.0])
    a: List[float] = field(default_factory=lambda: [0.0, 0.0, 0.0])
    g: List[float] = field(default_factory=lambda: [0.0, 0.0, 0.0])
    balance: List[float] = field(default_factory=lambda: [0.0, 0.0, 0.0])
    consistency: List[float] = field(default_factory=lambda: [0.0, 0.0, 0.0])
    donorFlags: List[int] = field(default_factory=lambda: [0, 0, 0])
    closed: bool = True
    badShare: bool = False
    shareScaled: bool = False
    reason: str = "NoDonors"


# ==============================================================================
# Exact Scalar Helpers (Ramp.h + TdV2Config.h + TdV2UnifiedDecision.h)
# ==============================================================================
def depth_scale(source_bits: int) -> float:
    return math.ldexp(1.0, int(source_bits) - 10)


def clamp01(v: float) -> float:
    if v < 0.0:
        return 0.0
    if v > 1.0:
        return 1.0
    return v


def clamp01_nan_to_zero(x: float) -> float:
    if x > 0.0:
        return x if x < 1.0 else 1.0
    return 0.0


def smoothstep(e0: float, e1: float, x: float) -> float:
    """Exact RampMath::Smoothstep (StepWhenNotAscending default)."""
    if not (e1 > e0):
        return 1.0 if x >= e0 else 0.0
    t = clamp01((x - e0) / (e1 - e0))
    return t * t * (3.0 - 2.0 * t)


def full_to_zero_ramp(v: float, full: float, zero: float) -> float:
    if v <= full:
        return 1.0
    if v >= zero:
        return 0.0
    return 1.0 - smoothstep(full, zero, v)


def is_usable_band_params(p: BandAmountParams) -> bool:
    return (
        math.isfinite(p.A)
        and p.A >= 0.0
        and math.isfinite(p.D0)
        and p.D0 > 0.0
        and math.isfinite(p.taperStart)
        and math.isfinite(p.taperEnd)
        and math.isfinite(p.sumCap)
        and math.isfinite(p.uncFullPx)
        and math.isfinite(p.uncZeroPx)
        and math.isfinite(p.fbFullPx)
        and math.isfinite(p.fbZeroPx)
        and p.taperStart < p.taperEnd
        and p.uncFullPx < p.uncZeroPx
        and p.fbFullPx < p.fbZeroPx
    )


# ==============================================================================
# Exact Port: TdV2UnifiedDecision.h::SolveCappedWeights (FP64)
# ==============================================================================
def _solve_spd_fp64(M: List[List[float]], rhs: List[float], m: int) -> Optional[List[float]]:
    L = [[0.0] * m for _ in range(m)]
    y = [0.0] * m
    x = [0.0] * m
    for i in range(m):
        for j in range(i + 1):
            s = M[i][j]
            for p in range(j):
                s -= L[i][p] * L[j][p]
            if j < i:
                L[i][j] = s / L[j][j]
            elif math.isfinite(s) and s > 0.0:
                L[i][i] = math.sqrt(s)
            else:
                return None
    for i in range(m):
        s = rhs[i]
        for p in range(i):
            s -= L[i][p] * y[p]
        y[i] = s / L[i][i]
    for i in range(m - 1, -1, -1):
        s = y[i]
        for p in range(i + 1, m):
            s -= L[p][i] * x[p]
        x[i] = s / L[i][i]
    return x


def solve_capped_weights_fp64(
    C: Sequence[Sequence[float]],
    g: Sequence[float],
    n: int,
    sum_cap: float,
) -> CappedSolveResult:
    """Exact 1:1 port of `TdV2::SolveCappedWeights` (TdV2UnifiedDecision.h:183-402)."""
    res = CappedSolveResult()
    if n < 1 or n > K_UNIFIED_MAX_DONORS or not math.isfinite(sum_cap) or not (sum_cap >= 0.0):
        return res

    root = [0.0] * K_UNIFIED_MAX_DONORS
    sigma = [0.0] * K_UNIFIED_MAX_DONORS
    largest = 0.0
    for i in range(n):
        cii = float(C[i][i])
        gi = float(g[i])
        if not math.isfinite(cii) or not (cii > 0.0) or not math.isfinite(gi):
            return res
        root[i] = math.sqrt(cii)
        if root[i] > largest:
            largest = root[i]

    A = [[0.0] * K_UNIFIED_MAX_DONORS for _ in range(K_UNIFIED_MAX_DONORS)]
    b = [0.0] * K_UNIFIED_MAX_DONORS
    for i in range(n):
        sigma[i] = root[i] / largest
        if not (sigma[i] > 0.0):
            return res
        b[i] = (1.0 + K_UNIFIED_RIDGE) * float(g[i]) * sigma[i]
        A[i][i] = 1.0 + K_UNIFIED_RIDGE
        for j in range(i):
            r = (0.5 * float(C[i][j]) + 0.5 * float(C[j][i])) / (root[i] * root[j])
            if math.isnan(r):
                return res
            rc = -1.0 if r < -1.0 else (1.0 if r > 1.0 else r)
            A[i][j] = rc
            A[j][i] = rc

    if _solve_spd_fp64(A, b, n) is None:
        return res
    res.solved = True

    def consider(cand: List[float]) -> None:
        w = [0.0] * K_UNIFIED_MAX_DONORS
        s_w = 0.0
        for i in range(n):
            lim = float(g[i])
            ci = cand[i]
            if not math.isfinite(ci) or ci < -K_UNIFIED_FEASIBILITY_SLACK or ci > lim + K_UNIFIED_FEASIBILITY_SLACK:
                return
            w[i] = 0.0 if ci < 0.0 else (lim if ci > lim else ci)
            s_w += w[i]
        if s_w > sum_cap + K_UNIFIED_FEASIBILITY_SLACK:
            return
        change = 0.0
        for i in range(n):
            d = sigma[i] * (w[i] - res.weights[i])
            if d == 0.0:
                continue
            slope = -2.0 * b[i]
            for j in range(n):
                slope += A[i][j] * sigma[j] * (w[j] + res.weights[j])
            change += d * slope
        if not (change < 0.0):
            return
        for i in range(n):
            res.weights[i] = w[i]

    combos = 3 ** n
    for code in range(combos):
        w = [0.0] * K_UNIFIED_MAX_DONORS
        free_idx: List[int] = []
        fixed_sum = 0.0
        rest = code
        for i in range(n):
            state = rest % 3
            rest //= 3
            if state == 1:
                free_idx.append(i)
            elif state == 2:
                w[i] = float(g[i])
            fixed_sum += w[i]
        m = len(free_idx)
        if m == 0:
            consider(w)
            continue

        residual = [0.0] * K_UNIFIED_MAX_DONORS
        for i in range(n):
            val = b[i]
            for j in range(n):
                val -= A[i][j] * sigma[j] * w[j]
            residual[i] = val

        # Sum limit inactive
        M = [[A[free_idx[a]][free_idx[c]] for c in range(m)] for a in range(m)]
        rhs = [residual[free_idx[a]] for a in range(m)]
        v_sol = _solve_spd_fp64(M, rhs, m)
        if v_sol is not None:
            cand = [w[0], w[1], w[2]]
            for a in range(m):
                cand[free_idx[a]] = v_sol[a] / sigma[free_idx[a]]
            consider(cand)

        # Sum limit active
        pivot = 0
        for a in range(1, m):
            if sigma[free_idx[a]] > sigma[free_idx[pivot]]:
                pivot = a
        p = free_idx[pivot]
        target = sum_cap - fixed_sum
        other = [free_idx[a] for a in range(m) if a != pivot]
        q = len(other)

        Z = [[0.0] * K_UNIFIED_MAX_DONORS for _ in range(K_UNIFIED_MAX_DONORS)]
        for c in range(q):
            Z[other[c]][c] = sigma[other[c]]
            Z[p][c] = -sigma[p]
        reduced = [residual[i] - A[i][p] * sigma[p] * target for i in range(n)]
        H = [[0.0] * q for _ in range(q)]
        rhs_q = [0.0] * q
        for c in range(q):
            for a in range(m):
                ii = free_idx[a]
                rhs_q[c] += Z[ii][c] * reduced[ii]
                for d_i in range(q):
                    for e_i in range(m):
                        H[c][d_i] += Z[ii][c] * A[ii][free_idx[e_i]] * Z[free_idx[e_i]][d_i]
        z_sol: Optional[List[float]] = []
        if q > 0:
            z_sol = _solve_spd_fp64(H, rhs_q, q)
            if z_sol is None:
                continue
        cand = [w[0], w[1], w[2]]
        left = target
        for c in range(q):
            cand[other[c]] = z_sol[c]
            left -= z_sol[c]
        cand[p] = left
        consider(cand)

    return res


# ==============================================================================
# Exact Port: TdV2UnifiedDecision.h::SolveCappedWeightsFp32 (FP32)
# ==============================================================================
def _f32(v: Any) -> np.float32:
    return np.float32(v)


def _solve_spd_fp32(M: List[List[np.float32]], rhs: List[np.float32], m: int) -> Optional[List[np.float32]]:
    L = [[_f32(0.0)] * m for _ in range(m)]
    y = [_f32(0.0)] * m
    x = [_f32(0.0)] * m
    for i in range(m):
        for j in range(i + 1):
            s = M[i][j]
            for p in range(j):
                s = _f32(s - _f32(L[i][p] * L[j][p]))
            if j < i:
                L[i][j] = _f32(s / L[j][j])
            elif np.isfinite(s) and s > _f32(0.0):
                L[i][i] = _f32(np.sqrt(s))
            else:
                return None
    for i in range(m):
        s = rhs[i]
        for p in range(i):
            s = _f32(s - _f32(L[i][p] * y[p]))
        y[i] = _f32(s / L[i][i])
    for i in range(m - 1, -1, -1):
        s = y[i]
        for p in range(i + 1, m):
            s = _f32(s - _f32(L[p][i] * x[p]))
        x[i] = _f32(s / L[i][i])
    return x


def solve_capped_weights_fp32(
    C: Sequence[Sequence[float]],
    g: Sequence[float],
    n: int,
    sum_cap: float,
) -> CappedSolveResult:
    """Exact 1:1 port of `TdV2::SolveCappedWeightsFp32` (TdV2UnifiedDecision.h:409-648)."""
    res = CappedSolveResult()
    if n < 1 or n > K_UNIFIED_MAX_DONORS or not math.isfinite(sum_cap) or not (sum_cap >= 0.0):
        return res

    root = [_f32(0.0)] * K_UNIFIED_MAX_DONORS
    sigma = [_f32(0.0)] * K_UNIFIED_MAX_DONORS
    limit = [_f32(0.0)] * K_UNIFIED_MAX_DONORS
    largest = _f32(0.0)
    for i in range(n):
        cii = float(C[i][i])
        gi = float(g[i])
        if not math.isfinite(cii) or not (cii > 0.0) or not math.isfinite(gi):
            return res
        root[i] = _f32(np.sqrt(_f32(cii)))
        limit[i] = _f32(gi)
        if root[i] > largest:
            largest = root[i]

    cap = _f32(sum_cap)
    ridge = _f32(K_UNIFIED_RIDGE)
    one_plus_ridge = _f32(_f32(1.0) + ridge)
    A = [[_f32(0.0)] * K_UNIFIED_MAX_DONORS for _ in range(K_UNIFIED_MAX_DONORS)]
    b = [_f32(0.0)] * K_UNIFIED_MAX_DONORS
    for i in range(n):
        sigma[i] = _f32(root[i] / largest)
        if not (sigma[i] > _f32(0.0)):
            return res
        b[i] = _f32(_f32(one_plus_ridge * limit[i]) * sigma[i])
        A[i][i] = one_plus_ridge
        for j in range(i):
            r = _f32(_f32(0.5 * float(C[i][j]) + 0.5 * float(C[j][i])) / _f32(root[i] * root[j]))
            if np.isnan(r):
                return res
            rc = _f32(-1.0) if r < _f32(-1.0) else (_f32(1.0) if r > _f32(1.0) else r)
            A[i][j] = rc
            A[j][i] = rc

    if _solve_spd_fp32(A, b, n) is None:
        return res
    res.solved = True

    best = _f32(np.inf)
    slack = K_UNIFIED_FEASIBILITY_SLACK_FP32

    def consider(cand: List[np.float32]) -> None:
        nonlocal best
        w = [_f32(0.0)] * K_UNIFIED_MAX_DONORS
        s_w = _f32(0.0)
        for i in range(n):
            ci = cand[i]
            if not np.isfinite(ci) or ci < _f32(-slack) or ci > _f32(limit[i] + slack):
                return
            w[i] = _f32(0.0) if ci < _f32(0.0) else (limit[i] if ci > limit[i] else ci)
            s_w = _f32(s_w + w[i])
        if s_w > _f32(cap + slack):
            return

        slope = [_f32(0.0)] * K_UNIFIED_MAX_DONORS
        low = [False] * K_UNIFIED_MAX_DONORS
        high = [False] * K_UNIFIED_MAX_DONORS
        for i in range(n):
            sl = _f32(-b[i])
            for j in range(n):
                sl = _f32(sl + _f32(_f32(A[i][j] * sigma[j]) * w[j]))
            slope[i] = sl
            low[i] = bool(w[i] <= slack)
            high[i] = bool(w[i] >= _f32(limit[i] - slack))

        def violation(lam: np.float32) -> np.float32:
            v = _f32(0.0)
            for i in range(n):
                s = _f32(slope[i] + _f32(lam / sigma[i]))
                if not low[i] and s > v:
                    v = s
                if not high[i] and _f32(-s) > v:
                    v = _f32(-s)
            return v

        err = violation(_f32(0.0))
        if s_w >= _f32(cap - slack):
            for i in range(n):
                lam = _f32(_f32(-slope[i]) * sigma[i])
                if lam > _f32(0.0):
                    cand_err = violation(lam)
                    if cand_err < err:
                        err = cand_err
        if err < best:
            best = err
            for i in range(n):
                res.weights[i] = float(w[i])

    combos = 3 ** n
    for code in range(combos):
        w = [_f32(0.0)] * K_UNIFIED_MAX_DONORS
        free_idx: List[int] = []
        fixed_sum = _f32(0.0)
        rest = code
        for i in range(n):
            state = rest % 3
            rest //= 3
            if state == 1:
                free_idx.append(i)
            elif state == 2:
                w[i] = limit[i]
            fixed_sum = _f32(fixed_sum + w[i])
        m = len(free_idx)
        if m == 0:
            consider(w)
            continue

        residual = [_f32(0.0)] * K_UNIFIED_MAX_DONORS
        for i in range(n):
            val = b[i]
            for j in range(n):
                val = _f32(val - _f32(_f32(A[i][j] * sigma[j]) * w[j]))
            residual[i] = val

        # Sum limit inactive
        M = [[A[free_idx[a]][free_idx[c]] for c in range(m)] for a in range(m)]
        rhs = [residual[free_idx[a]] for a in range(m)]
        v_sol = _solve_spd_fp32(M, rhs, m)
        if v_sol is not None:
            cand = [w[0], w[1], w[2]]
            for a in range(m):
                cand[free_idx[a]] = _f32(v_sol[a] / sigma[free_idx[a]])
            consider(cand)

        # Sum limit active
        pivot = 0
        for a in range(1, m):
            if sigma[free_idx[a]] > sigma[free_idx[pivot]]:
                pivot = a
        p = free_idx[pivot]
        target = _f32(cap - fixed_sum)
        other = [free_idx[a] for a in range(m) if a != pivot]
        q = len(other)

        Z = [[_f32(0.0)] * K_UNIFIED_MAX_DONORS for _ in range(K_UNIFIED_MAX_DONORS)]
        for c in range(q):
            Z[other[c]][c] = sigma[other[c]]
            Z[p][c] = _f32(-sigma[p])
        reduced = [_f32(residual[i] - _f32(_f32(A[i][p] * sigma[p]) * target)) for i in range(n)]
        H = [[_f32(0.0)] * q for _ in range(q)]
        rhs_q = [_f32(0.0)] * q
        for c in range(q):
            for a in range(m):
                ii = free_idx[a]
                rhs_q[c] = _f32(rhs_q[c] + _f32(Z[ii][c] * reduced[ii]))
                for d_i in range(q):
                    for e_i in range(m):
                        H[c][d_i] = _f32(
                            H[c][d_i] + _f32(_f32(Z[ii][c] * A[ii][free_idx[e_i]]) * Z[free_idx[e_i]][d_i])
                        )
        z_sol: Optional[List[np.float32]] = []
        if q > 0:
            z_sol = _solve_spd_fp32(H, rhs_q, q)
            if z_sol is None:
                continue
        cand = [w[0], w[1], w[2]]
        left = target
        for c in range(q):
            cand[other[c]] = z_sol[c]
            left = _f32(left - z_sol[c])
        cand[p] = left
        consider(cand)

    return res


# ==============================================================================
# Exact Port: TdV2UnifiedDecision.h::DecideCellBand & DecideHBand & ApplyBand
# ==============================================================================
def decide_cell_band(
    C: Sequence[Sequence[float]],
    evidence: Sequence[DonorEvidence],
    donor_count: int,
    band: int,
    config: UnifiedDecisionConfig,
) -> UnifiedDecisionResult:
    """Exact 1:1 port of `TdV2::DecideCellBand` (TdV2UnifiedDecision.h:650-899)."""
    res = UnifiedDecisionResult()
    if donor_count == 0:
        return res
    if donor_count < 0 or donor_count > K_UNIFIED_MAX_DONORS or band < 0 or band >= K_UNIFIED_BAND_COUNT:
        res.reason = "BadArguments"
        return res

    p = config.band[band]
    rule_ok = config.rule in AMOUNT_RULES
    expected = config.rule == "expected-error"
    if expected and not (
        math.isfinite(config.expectedSumCap)
        and math.isfinite(config.consistencyK)
        and config.consistencyK > 0.0
        and math.isfinite(config.consistencyFull)
        and math.isfinite(config.consistencyZero)
        and config.consistencyZero >= config.consistencyFull
        and math.isfinite(config.qualityBalance)
    ):
        res.reason = "BadConfig"
        return res

    all_known = expected
    if (
        not rule_ok
        or not math.isfinite(config.strength)
        or not is_usable_band_params(p)
        or config.sourceBits < 8
        or config.sourceBits > 16
    ):
        res.reason = "BadConfig"
        return res

    ds = depth_scale(config.sourceBits)
    energy_scale = ds * ds
    active: List[int] = []
    any_non_finite = False
    any_non_finite_c = False
    all_zero_diff = True

    for k in range(donor_count):
        e = evidence[k]
        flags = 0
        finite = (
            math.isfinite(e.uncertaintyPx)
            and math.isfinite(e.fbErrorPx)
            and math.isfinite(e.knownGrainVar)
            and math.isfinite(e.amountCap)
        )
        tighten_finite = math.isfinite(e.matchTighten)
        tighten = clamp01(e.matchTighten) if tighten_finite else 0.0
        if e.veto:
            flags |= K_DONOR_VETOED
        if not finite:
            flags |= K_DONOR_NON_FINITE
            any_non_finite = True
        else:
            if e.uncertaintyPx < 0.0:
                flags |= K_DONOR_UNC_NOT_MEASURED
            if e.fbErrorPx < 0.0:
                flags |= K_DONOR_FB_NOT_MEASURED
            if e.knownGrainVar < 0.0:
                flags |= K_DONOR_GRAIN_NOT_MEASURED
        if not tighten_finite:
            flags |= K_DONOR_NON_FINITE
            any_non_finite = True

        ckk = float(C[k][k])
        finite_c = math.isfinite(ckk)
        if not e.veto and not finite_c:
            flags |= K_DONOR_NON_FINITE_C
            any_non_finite_c = True
        is_open = finite and finite_c and (not e.veto)

        t = 0.0
        if is_open and tighten > 0.0 and e.uncertaintyPx >= 0.0:
            fb = 1.0 if e.fbErrorPx < 0.0 else full_to_zero_ramp(e.fbErrorPx / tighten, p.fbFullPx, p.fbZeroPx)
            t = full_to_zero_ramp(e.uncertaintyPx / tighten, p.uncFullPx, p.uncZeroPx) * fb

        grain = e.knownGrainVar if (finite and e.knownGrainVar > 0.0) else 0.0
        excess = (ckk - grain) if finite_c else 0.0
        D = excess if excess > 0.0 else 0.0
        taper = full_to_zero_ramp(D, p.taperStart * energy_scale, p.taperEnd * energy_scale)
        a_val = (p.A / (1.0 + D / (p.D0 * energy_scale)) * taper) if finite_c else 0.0

        amount = 0.0
        if is_open:
            if config.rule == "fixed":
                amount = config.strength * p.A
            elif config.rule == "match":
                amount = config.strength * p.A * t
            elif config.rule == "difference":
                amount = config.strength * a_val
            elif config.rule == "match*difference":
                amount = config.strength * a_val * t
            elif config.rule == "expected-error":
                known = (
                    math.isfinite(e.curError)
                    and math.isfinite(e.donorError)
                    and e.curError >= 0.0
                    and e.donorError >= 0.0
                )
                if not known:
                    flags |= K_DONOR_ERROR_UNKNOWN
                    all_known = False
                    amount = config.strength * a_val * t
                else:
                    both = e.curError + e.donorError
                    share = (e.curError / both) if both > 0.0 else 0.0
                    balance = 1.0 - clamp01(config.qualityBalance) * (1.0 - share)
                    seen = e.consistencyD if (math.isfinite(e.consistencyD) and e.consistencyD >= 0.0) else D
                    scale = config.consistencyK * both
                    if scale > 0.0:
                        same = full_to_zero_ramp(seen / scale, config.consistencyFull, config.consistencyZero)
                    else:
                        same = 0.0 if seen > 0.0 else 1.0
                    res.balance[k] = balance
                    res.consistency[k] = same
                    amount = config.strength * p.A * balance * same * t

        reach = min(1.0, config.strength * p.A)
        ceiling = (clamp01(e.amountCap) * reach) if finite else 0.0
        if amount > ceiling:
            amount = ceiling
        g_val = clamp01_nan_to_zero(amount) if math.isfinite(amount) else 0.0
        res.t[k] = t
        res.a[k] = a_val
        res.g[k] = g_val
        if not (g_val > 0.0):
            flags |= K_DONOR_ZERO_AMOUNT
        if finite_c and not (ckk > 0.0):
            flags |= K_DONOR_ZERO_DIFFERENCE
        else:
            all_zero_diff = False
        res.donorFlags[k] = flags
        if g_val > 0.0 and ckk > 0.0:
            active.append(k)

    def drop_smallest(eligible: List[bool], flag: int) -> None:
        worst = -1
        for i in range(len(active)):
            if eligible[i] and (worst < 0 or res.g[active[i]] <= res.g[active[worst]]):
                worst = i
        if worst < 0:
            return
        res.donorFlags[active[worst]] |= flag
        active.pop(worst)

    dropped = False
    while True:
        n_act = len(active)
        bad = [False] * n_act
        any_bad = False
        for i in range(n_act):
            for j in range(n_act):
                if not math.isfinite(float(C[active[i]][active[j]])):
                    bad[i] = True
                    bad[j] = True
                    any_bad = True
        if not any_bad:
            break
        drop_smallest(bad, K_DONOR_NON_FINITE_C | K_DONOR_DROPPED)
        dropped = True

    if len(active) == 0:
        if any_non_finite:
            res.reason = "NonFiniteEvidence"
        elif any_non_finite_c:
            res.reason = "NonFiniteC"
        else:
            res.reason = "ZeroDifference" if all_zero_diff else "NoUsableDonor"
        return res

    S = p.sumCap if p.sumCap < 1.0 else 1.0
    if all_known and len(active) > 0:
        open_cap = config.expectedSumCap if config.expectedSumCap < 1.0 else 1.0
        if band == 2:
            S = open_cap if open_cap < S else S
        else:
            S = open_cap if p.sumCap > 0.0 else S
    if not (S > 0.0):
        res.reason = "ZeroSumCap"
        return res

    while len(active) > 0:
        n_act = len(active)
        M = [[float(C[active[i]][active[j]]) for j in range(n_act)] for i in range(n_act)]
        lim = [res.g[active[i]] for i in range(n_act)]
        solve = (
            solve_capped_weights_fp32(M, lim, n_act, S)
            if config.fp32Solve
            else solve_capped_weights_fp64(M, lim, n_act, S)
        )
        if solve.solved:
            for i in range(n_act):
                res.weights[active[i]] = solve.weights[i]
            break
        drop_smallest([True] * n_act, K_DONOR_DROPPED)
        dropped = True

    w_sum = res.weights[0] + res.weights[1] + res.weights[2]
    if w_sum > S:
        shrink = (S / w_sum) * (1.0 - 4.0 * K_DOUBLE_EPS)
        res.weights = [w * shrink for w in res.weights]
        w_sum = res.weights[0] + res.weights[1] + res.weights[2]

    res.weightSum = w_sum
    res.closed = not (w_sum > 0.0)
    res.reason = "ZeroWeights" if res.closed else ("DonorDropped" if dropped else "Ok")
    return res


def decide_h_band(
    C: Sequence[Sequence[float]],
    evidence: Sequence[DonorEvidence],
    donor_count: int,
    single_share: Sequence[float],
    blend_share: float,
    config: UnifiedDecisionConfig,
) -> UnifiedDecisionResult:
    """Exact 1:1 port of `TdV2::DecideHBand` (TdV2UnifiedDecision.h:903-1020)."""
    k_h = 2
    res = UnifiedDecisionResult()
    if donor_count == 0:
        return res
    if donor_count < 0 or donor_count > K_UNIFIED_MAX_DONORS:
        res.reason = "BadArguments"
        return res

    def checked(v: float, has_donor: bool) -> Tuple[float, bool]:
        bad = (not math.isfinite(v)) or v < 0.0 or ((not has_donor) and v > 0.0)
        if not bad:
            return v, False
        res.badShare = True
        return 0.0, True

    blend, _ = checked(float(blend_share), True)
    single = [0.0, 0.0, 0.0]
    for k in range(K_UNIFIED_MAX_DONORS):
        sv, bad = checked(float(single_share[k]) if k < len(single_share) else 0.0, k < donor_count)
        single[k] = sv
        if bad:
            res.donorFlags[k] |= K_DONOR_BAD_SHARE

    total = blend + single[0] + single[1] + single[2]
    if total > 1.0 + 1e-9:
        blend /= total
        single = [v / total for v in single]
        res.shareScaled = True

    solved = False
    dropped = False
    why = "ZeroWeights"

    def rank_of(r: str) -> int:
        if r == "NonFiniteEvidence":
            return 2
        if r == "NonFiniteC":
            return 1
        return 0

    def merge(part: UnifiedDecisionResult, idx_map: Sequence[int], share: float) -> bool:
        nonlocal solved, dropped, why
        if part.reason in ("BadArguments", "BadConfig"):
            res.reason = part.reason
            res.weights = [0.0, 0.0, 0.0]
            return False
        for i, to in enumerate(idx_map):
            res.weights[to] += share * part.weights[i]
            res.donorFlags[to] |= part.donorFlags[i]
            res.t[to] = part.t[i]
            res.a[to] = part.a[i]
            res.g[to] = part.g[i]
            res.balance[to] = part.balance[i]
            res.consistency[to] = part.consistency[i]
        dropped = dropped or (part.reason == "DonorDropped")
        if (not solved) or (rank_of(part.reason) > rank_of(why)):
            why = part.reason
        solved = True
        return True

    if blend > 0.0:
        if not merge(decide_cell_band(C, evidence, donor_count, k_h, config), list(range(donor_count)), blend):
            return res

    for k in range(donor_count):
        if not (single[k] > 0.0):
            continue
        alone = [[float(C[k][k])]]
        if not merge(decide_cell_band(alone, [evidence[k]], 1, k_h, config), [k], single[k]):
            return res

    w_sum = res.weights[0] + res.weights[1] + res.weights[2]
    cap = config.band[k_h].sumCap
    S = cap if cap < 1.0 else 1.0
    if w_sum > S and S > 0.0:
        shrink = (S / w_sum) * (1.0 - 4.0 * K_DOUBLE_EPS)
        res.weights = [w * shrink for w in res.weights]
        w_sum = res.weights[0] + res.weights[1] + res.weights[2]

    res.weightSum = w_sum
    res.closed = not (w_sum > 0.0)
    if not res.closed:
        res.reason = "DonorDropped" if dropped else "Ok"
    else:
        res.reason = why if (solved and why not in ("Ok", "DonorDropped")) else "ZeroWeights"
    return res


def apply_band_scalar(x: float, y: Sequence[float], weights: Sequence[float]) -> float:
    """Exact port of `TdV2::ApplyBand` (TdV2UnifiedDecision.h:1024-1046)."""
    delta = 0.0
    any_nz = False
    for yk, wk in zip(y, weights):
        if wk == 0.0:
            continue
        delta += wk * (yk - x)
        any_nz = True
    if not any_nz:
        return x
    out = x + delta
    return out if math.isfinite(out) else x


# ==============================================================================
# Shared U2 Band Law on Aligned Donor DIFFERENCES (SPEC-04e item 1)
# NOTE: Applied strictly to `(cur_clean - donor_clean)` differences, NEVER to
#       separate film grain from a picture!
# ==============================================================================
def band_from_base_taps(sigma: float) -> List[float]:
    """Exact `VpUnit::BandFromBase::Taps<double>(sigma, 3.0, true, 0.0)` in IEEE-754 float64."""
    s_f64 = float(sigma)
    r = max(1, int(math.ceil(3.0 * s_f64)))
    raw = [math.exp(-0.5 * (float(k * k)) / (s_f64 * s_f64)) for k in range(-r, r + 1)]
    s = float(sum(raw))
    return [float(v / s) for v in raw]


def _clamp_h_band_top_sigma(h_top_sigma: float) -> float:
    if not math.isfinite(h_top_sigma) or h_top_sigma <= 0.0:
        return 0.0
    return float(min(h_top_sigma, K_SIGMA_FINE * 0.5))


def band_noise_gains(h_top_sigma: float = 0.0, fx: float = 0.0, fy: float = 0.0) -> Tuple[float, float, float]:
    """Exact 1:1 float64 port of `TdV2::BandNoiseGains` (`TdV2BandLaw.h:17-59`).

    Computes the analytical white-noise energy gain `[L, M, H]` of the U2 `BandFromBase`
    band filters after optional Catmull-Rom bicubic resampling at fractional phase `(fx, fy)`.
    """
    fine = band_from_base_taps(K_SIGMA_FINE)
    base = band_from_base_taps(K_SIGMA_BASE)
    eff = _clamp_h_band_top_sigma(float(h_top_sigma))
    top = band_from_base_taps(eff) if eff > 0.0 else [1.0]

    def _dot(a: List[float], b: List[float]) -> float:
        ra = len(a) // 2
        rb = len(b) // 2
        rm = min(ra, rb)
        acc = 0.0
        for i in range(-rm, rm + 1):
            acc += a[i + ra] * b[i + rb]
        return acc

    def _resampled(t: List[float], f_raw: float) -> List[float]:
        f = float(f_raw) - math.floor(float(f_raw))
        if not (f > 1e-6 and f < 1.0 - 1e-6):
            return list(t)
        w = (
            f * (-0.5 + f * (1.0 - 0.5 * f)),
            1.0 + f * f * (-2.5 + 1.5 * f),
            f * (0.5 + f * (2.0 - 1.5 * f)),
            f * f * (-0.5 + 0.5 * f),
            0.0,
        )
        out = [0.0] * (len(t) + 4)
        for i, tv in enumerate(t):
            for k in range(5):
                out[i + k] += tv * w[k]
        return out

    ax = _resampled(fine, fx)
    ay = _resampled(fine, fy)
    bx = _resampled(base, fx)
    by = _resampled(base, fy)
    tx = _resampled(top, fx)
    ty = _resampled(top, fy)

    def _diff(xa: List[float], ya: List[float], xb: List[float], yb: List[float]) -> float:
        return _dot(xa, xa) * _dot(ya, ya) + _dot(xb, xb) * _dot(yb, yb) - 2.0 * _dot(xa, xb) * _dot(ya, yb)

    return (
        float(_dot(bx, bx) * _dot(by, by)),
        float(_diff(ax, ay, bx, by)),
        float(_diff(tx, ty, ax, ay)),
    )


def _separable_blur_replicate(plane: torch.Tensor, sigma: float) -> torch.Tensor:
    """Separable 2D Gaussian using exact U2 float64 `BandFromBase` taps & replicate border."""
    taps = band_from_base_taps(sigma)
    r = len(taps) // 2
    k1 = torch.tensor(taps, dtype=torch.float64, device=plane.device)
    x = plane.to(dtype=torch.float64)[None, None]
    x = Fn.conv2d(Fn.pad(x, (r, r, 0, 0), mode="replicate"), k1[None, None, None, :])
    x = Fn.conv2d(Fn.pad(x, (0, 0, r, r), mode="replicate"), k1[None, None, :, None])
    return x[0, 0].to(dtype=plane.dtype)


def decompose_difference_bands(diff_plane: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Split a donor DIFFERENCE plane (`cur_clean - donor_clean`) into exact U2 `(L, M, H)` bands.

    Guarantees `L + M + H == diff_plane` identically.
    """
    g_base = _separable_blur_replicate(diff_plane, K_SIGMA_BASE)
    g_fine = _separable_blur_replicate(diff_plane, K_SIGMA_FINE)
    L = g_base
    M = g_fine - g_base
    H = diff_plane - g_fine
    return L, M, H


# ==============================================================================
# Exact 8x8 Block Sums + 16x16 Cell Second-Moment Pooling (TdV2BlockSums.h)
# ==============================================================================
def _compute_cell_second_moments(
    diff_bands: torch.Tensor,      # (3, K, H4, W4) float32
    vis_masks: torch.Tensor,       # (K, H4, W4) bool
) -> Tuple[np.ndarray, np.ndarray]:
    """Exact `SumDifferenceBlocks` (8x8 FP32) + 16x16 cell ring pooling (`side=0.5`, `corner=0.25`).

    Returns:
      - `C_cells`: `(CH, CW, 3, K, K)` float64 second-moment matrices per cell and band
      - `valid_weight`: `(CH, CW, K)` float64 accumulated sample weight per cell and donor
    """
    _, K, H4, W4 = diff_bands.shape
    bw = (W4 + K_ENGINE_BLOCK_PX - 1) // K_ENGINE_BLOCK_PX
    bh = (H4 + K_ENGINE_BLOCK_PX - 1) // K_ENGINE_BLOCK_PX
    cw = (W4 + K_ENGINE_CELL_PX - 1) // K_ENGINE_CELL_PX
    ch = (H4 + K_ENGINE_CELL_PX - 1) // K_ENGINE_CELL_PX

    pad_h = bh * K_ENGINE_BLOCK_PX - H4
    pad_w = bw * K_ENGINE_BLOCK_PX - W4

    # Track pixels inside active raster (excluding right/bottom padding)
    active = torch.ones((H4, W4), dtype=torch.bool, device=diff_bands.device)
    if pad_h > 0 or pad_w > 0:
        d_pad = Fn.pad(diff_bands, (0, pad_w, 0, pad_h), value=0.0)
        v_pad = Fn.pad(vis_masks.float(), (0, pad_w, 0, pad_h), value=0.0) > 0.5
        a_pad = Fn.pad(active.float(), (0, pad_w, 0, pad_h), value=0.0) > 0.5
    else:
        d_pad = diff_bands
        v_pad = vis_masks
        a_pad = active

    # Reshape into 8x8 blocks: (..., bh, 8, bw, 8) -> (..., bh, bw, 64)
    def _to_blocks(t: torch.Tensor) -> torch.Tensor:
        lead = t.shape[:-2]
        return t.reshape(*lead, bh, K_ENGINE_BLOCK_PX, bw, K_ENGINE_BLOCK_PX).permute(*range(len(lead)), -4, -2, -3, -1).reshape(*lead, bh, bw, 64)

    a_blk = _to_blocks(a_pad)         # (bh, bw, 64)
    v_blk = _to_blocks(v_pad)         # (K, bh, bw, 64)
    d_blk = _to_blocks(d_pad).float() # (3, K, bh, bw, 64)

    offered = a_blk.sum(dim=-1)                              # (bh, bw)
    usable = (v_blk & a_blk[None]).sum(dim=-1)               # (K, bh, bw)
    donor_in = (offered[None] > 0) & (usable.float() >= K_BLOCK_DONOR_SHARE * offered[None].float())  # (K, bh, bw)
    any_in = donor_in.any(dim=0)                             # (bh, bw)

    # Pixel summed iff every donor marked `in` for that block is valid at that pixel
    req_ok = (~donor_in[..., None]) | v_blk                  # (K, bh, bw, 64)
    pix_ok = a_blk & any_in[..., None] & req_ok.all(dim=0)   # (bh, bw, 64)
    blk_n = pix_ok.sum(dim=-1).to(torch.float32)             # (bh, bw)

    # Compute FP32 block products [3, K, K, bh, bw]
    blk_prod = torch.zeros((3, K, K, bh, bw), dtype=torch.float32, device=diff_bands.device)
    d_masked = d_blk * pix_ok[None, None].float() * donor_in[None, :, :, :, None].float()
    for j in range(K):
        for k in range(j, K):
            pr = (d_masked[:, j] * d_masked[:, k]).sum(dim=-1)  # (3, bh, bw)
            blk_prod[:, j, k] = pr
            blk_prod[:, k, j] = pr

    blk_n_np = blk_n.detach().cpu().numpy().astype(np.float64)
    donor_in_np = donor_in.detach().cpu().numpy()
    blk_prod_np = blk_prod.detach().cpu().numpy().astype(np.float64)

    side = float(K_MOMENT_OVERLAP_PX) / float(K_ENGINE_BLOCK_PX)  # 0.5
    C_cells = np.zeros((ch, cw, 3, K, K), dtype=np.float64)
    valid_weight = np.zeros((ch, cw, K), dtype=np.float64)

    for cy in range(ch):
        by0 = max(0, 2 * cy - 1)
        by1 = min(bh - 1, 2 * cy + 2)
        for cx in range(cw):
            bx0 = max(0, 2 * cx - 1)
            bx1 = min(bw - 1, 2 * cx + 2)
            w_mat = np.zeros((K, K), dtype=np.float64)
            c_acc = np.zeros((3, K, K), dtype=np.float64)
            for by in range(by0, by1 + 1):
                own_y = (by == 2 * cy) or (by == 2 * cy + 1)
                wy = 1.0 if own_y else side
                for bx in range(bx0, bx1 + 1):
                    bn = blk_n_np[by, bx]
                    if bn <= 0.0:
                        continue
                    own_x = (bx == 2 * cx) or (bx == 2 * cx + 1)
                    w = (1.0 if own_x else side) * wy
                    for j in range(K):
                        if not donor_in_np[j, by, bx]:
                            continue
                        for k in range(j, K):
                            if not donor_in_np[k, by, bx]:
                                continue
                            w_mat[j, k] += w * bn
                            c_acc[:, j, k] += w * blk_prod_np[:, j, k, by, bx]
            for j in range(K):
                valid_weight[cy, cx, j] = w_mat[j, j]
                for k in range(j, K):
                    if w_mat[j, k] > 0.0:
                        val = c_acc[:, j, k] / w_mat[j, k]
                        C_cells[cy, cx, :, j, k] = val
                        C_cells[cy, cx, :, k, j] = val

    return C_cells, valid_weight


def _upsample_weights_half_cell(
    cell_weights: torch.Tensor,   # (3, K, CH, CW) float32
    cell_amounts: torch.Tensor,   # (3, K, CH, CW) float32
    H4: int,
    W4: int,
    *,
    cell_total_limit: Optional[torch.Tensor] = None,  # (3, CH, CW) float32 optional sumCap / totalLimit
) -> torch.Tensor:
    """Exact half-cell corner-node spatial weight interpolation (TdV2UnifiedEngine.cpp:1624-1686).

    Ensures a zero/vetoed cell's zero holds strictly on every one of its pixels (no bleed across cells),
    and enforces cross-donor `totalLimit` / `sumCap` renormalization at every half-cell node (M2).
    """
    dev = cell_weights.device
    B, K, ch, cw = cell_weights.shape
    nw = 2 * cw + 1
    nh = 2 * ch + 1

    # Coordinates of half-cell nodes in cell-center space: (i * 8 - 0.5 + 0.5) / 16 - 0.5 = i/2 - 0.5
    ii = torch.arange(nw, device=dev, dtype=torch.float32)
    jj = torch.arange(nh, device=dev, dtype=torch.float32)
    gx = ((ii * K_HALF_CELL_PX - 0.5 + 0.5) / K_ENGINE_CELL_PX - 0.5).clamp(0.0, max(0.0, float(cw - 1)))
    gy = ((jj * K_HALF_CELL_PX - 0.5 + 0.5) / K_ENGINE_CELL_PX - 0.5).clamp(0.0, max(0.0, float(ch - 1)))

    # Bilinear interpolation of cell_weights at half-cell node coordinates
    grid_y, grid_x = torch.meshgrid(gy, gx, indexing="ij")
    if cw > 1:
        nx = (grid_x / float(cw - 1)) * 2.0 - 1.0
    else:
        nx = torch.zeros_like(grid_x)
    if ch > 1:
        ny = (grid_y / float(ch - 1)) * 2.0 - 1.0
    else:
        ny = torch.zeros_like(grid_y)
    samp_grid = torch.stack([nx, ny], dim=-1)[None]  # (1, nh, nw, 2)

    cw_flat = cell_weights.reshape(1, B * K, ch, cw)
    nodes = Fn.grid_sample(cw_flat, samp_grid, mode="bilinear", padding_mode="border", align_corners=True)[0]
    nodes = nodes.reshape(B, K, nh, nw)

    # NodeMinimum over touching cells: x0 = clamp((i-1)>>1, 0, cw-1), x1 = clamp(i>>1, 0, cw-1)
    i_int = torch.arange(nw, device=dev, dtype=torch.long)
    j_int = torch.arange(nh, device=dev, dtype=torch.long)
    x0 = ((i_int - 1) >> 1).clamp(0, cw - 1)
    x1 = (i_int >> 1).clamp(0, cw - 1)
    y0 = ((j_int - 1) >> 1).clamp(0, ch - 1)
    y1 = (j_int >> 1).clamp(0, ch - 1)

    a00 = cell_amounts[:, :, y0[:, None], x0[None, :]]
    a10 = cell_amounts[:, :, y0[:, None], x1[None, :]]
    a01 = cell_amounts[:, :, y1[:, None], x0[None, :]]
    a11 = cell_amounts[:, :, y1[:, None], x1[None, :]]
    node_min = torch.minimum(torch.minimum(a00, a10), torch.minimum(a01, a11))
    nodes = torch.where(node_min > 0.0, torch.minimum(nodes, node_min), torch.zeros_like(nodes))

    # Cross-donor totalLimit renormalization (TdV2UnifiedEngine.cpp:1645-1650 / M2)
    if cell_total_limit is not None:
        tl = cell_total_limit.to(device=dev, dtype=torch.float32)
        t00 = tl[:, y0[:, None], x0[None, :]]
        t10 = tl[:, y0[:, None], x1[None, :]]
        t01 = tl[:, y1[:, None], x0[None, :]]
        t11 = tl[:, y1[:, None], x1[None, :]]
        node_allowed = torch.minimum(torch.minimum(t00, t10), torch.minimum(t01, t11)).clamp(min=0.0)
        node_sum = nodes.sum(dim=1, keepdim=True)
        need_scale = node_sum > node_allowed[:, None, :, :]
        scale = torch.where(
            need_scale,
            node_allowed[:, None, :, :] / node_sum.clamp(min=1e-12),
            torch.ones_like(node_sum),
        )
        nodes = nodes * scale

    # Per-pixel bilinear lookup inside the half-cell node lattice (TdV2UnifiedEngine.cpp:1670-1684)
    px = torch.arange(W4, device=dev, dtype=torch.float32)
    py = torch.arange(H4, device=dev, dtype=torch.float32)
    i0 = torch.div(2 * px.long() + 1, 2 * K_HALF_CELL_PX, rounding_mode="floor").clamp(0, nw - 2)
    j0 = torch.div(2 * py.long() + 1, 2 * K_HALF_CELL_PX, rounding_mode="floor").clamp(0, nh - 2)
    tx = ((px + 0.5) / float(K_HALF_CELL_PX) - i0.float())[None, None, None, :]  # (1, 1, 1, W4)
    ty = ((py + 0.5) / float(K_HALF_CELL_PX) - j0.float())[None, None, :, None]  # (1, 1, H4, 1)

    n00 = nodes[:, :, j0[:, None], i0[None, :]]
    n10 = nodes[:, :, j0[:, None], (i0 + 1)[None, :]]
    n01 = nodes[:, :, (j0 + 1)[:, None], i0[None, :]]
    n11 = nodes[:, :, (j0 + 1)[:, None], (i0 + 1)[None, :]]

    top = n00 * (1.0 - tx) + n10 * tx
    bot = n01 * (1.0 - tx) + n11 * tx
    return top * (1.0 - ty) + bot * ty


def _apply_band_max_slot(
    weights_band: torch.Tensor,
    cell_weights: torch.Tensor,
    chroma_weights: torch.Tensor,
    bmax: Dict[str, float],
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, float]:
    """Entry #20 Slot 3 (`band_max`, filled): plain [0.0, 1.0] scale limit per band (H, M, L).

    0.0 ULP invariant: when band_max == 1/1/1, returns input tensors completely untouched;
    any individual band with limit == 1.0 stays 0.0 ULP untouched.
    Canonical band index layout: [0=L, 1=M, 2=H].
    """
    t0 = time.perf_counter()
    if is_band_max_default(bmax):
        return weights_band, cell_weights, chroma_weights, (time.perf_counter() - t0) * 1000.0

    wb = weights_band.clone()
    cw = cell_weights.clone()
    chw = chroma_weights.clone()

    b_l = float(bmax["L"])
    if b_l == 0.0:
        wb[0].zero_()
        cw[0].zero_()
        chw.zero_()
    elif b_l != 1.0:
        wb[0].mul_(b_l)
        cw[0].mul_(b_l)
        chw.mul_(b_l)

    b_m = float(bmax["M"])
    if b_m == 0.0:
        wb[1].zero_()
        cw[1].zero_()
    elif b_m != 1.0:
        wb[1].mul_(b_m)
        cw[1].mul_(b_m)

    b_h = float(bmax["H"])
    if b_h == 0.0:
        wb[2].zero_()
        cw[2].zero_()
    elif b_h != 1.0:
        wb[2].mul_(b_h)
        cw[2].mul_(b_h)

    return wb, cw, chw, (time.perf_counter() - t0) * 1000.0


def _pool_spatial_to_cells(t: torch.Tensor, ch: int, cw: int) -> np.ndarray:
    """M10: Exact in-bounds per-16x16-cell MIN pooling for BandLimitMap cap (3, H4, W4) or match_tighten (H4, W4).

    A single 0.0 veto pixel inside a 16x16 cell drives the entire cell cap/tighten to 0.0 (zero leakage).
    Out-of-bounds right/bottom padding uses 1.0 so raster padding never creates fake 0.0 vetoes.
    """
    is_2d = t.ndim == 2
    x = t[None] if is_2d else t  # (C, H4, W4)
    H4, W4 = int(x.shape[-2]), int(x.shape[-1])
    pad_h = ch * K_ENGINE_CELL_PX - H4
    pad_w = cw * K_ENGINE_CELL_PX - W4
    if pad_h == 0 and pad_w == 0:
        x_pad = x[None]
    else:
        x_pad = Fn.pad(x[None], (0, pad_w, 0, pad_h), value=1.0)
    pooled = -Fn.max_pool2d(-x_pad, K_ENGINE_CELL_PX, stride=K_ENGINE_CELL_PX)[0]
    pooled = pooled.clamp(0.0, 1.0)
    arr = pooled.detach().cpu().numpy().astype(np.float32, copy=False)
    return arr[0] if is_2d else arr


# ==============================================================================
# Station T3 Entry Point
# ==============================================================================
def run_station_t3_weights(
    source: TdFrameSource,
    t2_out: T2AlignOutput,
    switches: Dict[str, Any],
    device: torch.device,
    *,
    band_limit: Optional[BandLimitMap] = None,
) -> T3WeightsOutput:
    """Station T3: compute per-band donor weights (`mean` floor or exact `vp-td-engine` solve) + Slot 3 (`band_max`)
    + optional `BandLimitMap` (`cap`, `match_tighten`, `h_mode`) from `motion_dial`/`protect_*`."""
    cur_idx = int(t2_out.cur_idx)
    weight_mode = str(switches.get("weight_mode", "engine"))
    bmax = validate_band_max(switches.get("band_max", BAND_MAX_DEFAULT))
    cur_split = source.grain_split(cur_idx)
    if cur_split is None or cur_split.clean_y is None:
        raise MissingSharedProductError(
            f"Station T3 requires pre-separated clean picture for current frame {cur_idx}."
        )
    assert_not_single_frame_grain_split(cur_split, frame_idx=cur_idx)

    cur_clean_y = cur_split.clean_y.to(device=device, dtype=torch.float32)
    H4, W4 = cur_clean_y.shape[-2:]
    H, W = (H4 + 1) // 2, (W4 + 1) // 2
    ch = (H4 + K_ENGINE_CELL_PX - 1) // K_ENGINE_CELL_PX
    cw = (W4 + K_ENGINE_CELL_PX - 1) // K_ENGINE_CELL_PX

    if band_limit is not None:
        band_limit.validate(expected_hw=(H4, W4))

    donors = t2_out.donors
    K = len(donors)
    donor_indices = tuple(d.donor_idx for d in donors)

    if K == 0:
        wb0 = torch.zeros((3, 0, H4, W4), dtype=torch.float32, device=device)
        cw0 = torch.zeros((3, 0, ch, cw), dtype=torch.float32, device=device)
        chw0 = torch.zeros((0, H, W), dtype=torch.float32, device=device)
        wb0, cw0, chw0, bm_ms = _apply_band_max_slot(wb0, cw0, chw0, bmax)
        return T3WeightsOutput(
            cur_idx=cur_idx,
            weight_mode=weight_mode,
            donor_indices=(),
            weights_band=wb0,
            cell_weights=cw0,
            diff_bands=torch.zeros((3, 0, H4, W4), dtype=torch.float32, device=device),
            chroma_weights=chw0,
            diagnostics={
                "donor_count": 0,
                "reason": "no_aligned_donors",
                "band_max": dict(bmax),
                "carried_donors_used": 0,
                "band_limit_applied": band_limit is not None,
            },
            band_max_applied=dict(bmax),
            slot_time_ms={"band_max": bm_ms},
        )

    vis_stack = torch.stack([d.visible_mask.to(device=device, dtype=torch.bool) for d in donors], dim=0)  # (K, H4, W4)

    # Compute aligned donor differences (cur_clean - donor_clean), zeroed outside visible mask,
    # and split the DIFFERENCES (SPEC-04e item 1) into U2 (L, M, H) bands.
    diff_bands = torch.zeros((3, K, H4, W4), dtype=torch.float32, device=device)
    for k, d in enumerate(donors):
        d_clean = d.luma_clean.to(device=device, dtype=torch.float32)
        diff_k = torch.where(vis_stack[k], cur_clean_y - d_clean, torch.zeros_like(cur_clean_y))
        L_k, M_k, H_k = decompose_difference_bands(diff_k)
        diff_bands[0, k] = L_k
        diff_bands[1, k] = M_k
        diff_bands[2, k] = H_k

    # ---- Mode 1: `mean` (equal-weight floor over visible aligned donors) ----
    if weight_mode == "mean":
        vis_f = vis_stack.float()  # (K, H4, W4)
        denom = 1.0 + vis_f.sum(dim=0, keepdim=True)  # current + visible donors
        w_pix = vis_f / denom  # (K, H4, W4), sum_k w_k <= K/(K+1) < 1
        weights_band = w_pix[None].expand(3, K, H4, W4).contiguous()

        # L3: In-bounds masked cell summary for diagnostics (zero replicate-padding border bias)
        pad_h = ch * K_ENGINE_CELL_PX - H4
        pad_w = cw * K_ENGINE_CELL_PX - W4
        if pad_h or pad_w:
            w_pad = Fn.pad(w_pix[None], (0, pad_w, 0, pad_h), value=0.0)[0]
            m_pad = Fn.pad(torch.ones((1, 1, H4, W4), dtype=w_pix.dtype, device=device), (0, pad_w, 0, pad_h), value=0.0)
            num_w = Fn.avg_pool2d(w_pad[None], K_ENGINE_CELL_PX, stride=K_ENGINE_CELL_PX)[0]
            den_w = Fn.avg_pool2d(m_pad, K_ENGINE_CELL_PX, stride=K_ENGINE_CELL_PX)[0].clamp(min=1e-6)
            cell_w_k = num_w / den_w
        else:
            cell_w_k = Fn.avg_pool2d(w_pix[None], K_ENGINE_CELL_PX, stride=K_ENGINE_CELL_PX)[0]
        cell_weights = cell_w_k[None].expand(3, K, ch, cw).contiguous()

        vis_h = vis_stack[:, ::2, ::2][:, :H, :W].float()
        chroma_weights = vis_h / (1.0 + vis_h.sum(dim=0, keepdim=True))

        if band_limit is not None:
            bl_cap = band_limit.cap.to(device=device, dtype=torch.float32).clamp(0.0, 1.0)
            weights_band = weights_band * bl_cap[:, None, :, :]
            cell_cap_t = torch.from_numpy(_pool_spatial_to_cells(bl_cap, ch, cw)).to(device=device)
            cell_weights = cell_weights * cell_cap_t[:, None, :, :]
            chroma_weights = chroma_weights * bl_cap[0, ::2, ::2][None, :H, :W]
            if band_limit.h_mode == "none":
                weights_band[2].zero_()
                cell_weights[2].zero_()

        carried_used_mean = sum(
            1
            for k_i, d_i in enumerate(donors)
            if getattr(d_i, "donor_kind", "neighbour") == "carried" and bool(vis_stack[k_i].any())
        )
        weights_band, cell_weights, chroma_weights, bm_ms = _apply_band_max_slot(
            weights_band, cell_weights, chroma_weights, bmax
        )
        return T3WeightsOutput(
            cur_idx=cur_idx,
            weight_mode="mean",
            donor_indices=donor_indices,
            weights_band=weights_band,
            cell_weights=cell_weights,
            diff_bands=diff_bands,
            chroma_weights=chroma_weights,
            diagnostics={
                "donor_count": K,
                "carried_donors_used": int(carried_used_mean),
                "band_limit_applied": band_limit is not None,
                "effective_h_mode": band_limit.h_mode if band_limit is not None else "blend",
                "mean_total_weight": float(weights_band.mean(dim=0).sum(dim=0).mean()),
                "solver": "equal_mean_floor",
                "band_max": dict(bmax),
            },
            band_max_applied=dict(bmax),
            slot_time_ms={"band_max": bm_ms},
        )

    # ---- Mode 2: `engine` (exact D:\codex\vp-td-engine 1d1b4463 weight solve) ----
    if weight_mode != "engine":
        raise ValueError(f"Unknown T3 weight_mode {weight_mode!r}; expected 'mean' or 'engine'")

    cfg = UnifiedDecisionConfig(
        rule=str(switches.get("engine_amount_rule", "match*difference")),
        strength=float(switches.get("engine_strength", 0.6)),
        sourceBits=int(getattr(source, "source_bits", 10)),
        fp32Solve=bool(switches.get("engine_fp32_solver", True)),
    )
    h_mode = str(switches.get("engine_h_mode", "blend"))

    C_cells, valid_weight = _compute_cell_second_moments(diff_bands, vis_stack)

    # Optional expected coding error (when rule == "expected-error")
    cur_err_t = source.expected_coding_error(cur_idx)
    cur_err_np = cur_err_t.detach().cpu().numpy() if cur_err_t is not None else None
    donor_err_np = [
        (e.detach().cpu().numpy() if e is not None else None)
        for e in (source.expected_coding_error(d.donor_idx) for d in donors)
    ]

    # Optional residual grain-in-base variance from shared kP10gGrainLevel product (Should-Fix #5):
    # If `grain_var_band` (CH, CW, 3) is supplied on `cur_split` (or per-donor), pass it into `knownGrainVar`;
    # otherwise when pre-separated clean pictures carry zero residual grain map, `knownGrainVar = 0.0`.
    cur_gv_band = cur_split.grain_var_band.detach().cpu().numpy() if cur_split.grain_var_band is not None else None
    cur_gv_luma = cur_split.grain_var_luma.detach().cpu().numpy() if cur_split.grain_var_luma is not None else None
    donor_gv_band = []
    donor_gv_luma = []
    for d in donors:
        ds_p = source.grain_split(d.donor_idx)
        if ds_p is not None:
            assert_not_single_frame_grain_split(ds_p, frame_idx=d.donor_idx)
        donor_gv_band.append(
            ds_p.grain_var_band.detach().cpu().numpy() if (ds_p is not None and ds_p.grain_var_band is not None) else None
        )
        donor_gv_luma.append(
            ds_p.grain_var_luma.detach().cpu().numpy() if (ds_p is not None and ds_p.grain_var_luma is not None) else None
        )
    has_grain_var_input = (cur_gv_band is not None) or (cur_gv_luma is not None)
    noise_gain = band_noise_gains(0.0, 0.0, 0.0)

    # Precompute per-donor light_gain from source.brightness_change(cur_idx, donor.donor_idx)
    # matching TdV2UnifiedEngine.cpp:1447-1448: kept = (donorGain / noiseGain) * light_gain^2
    donor_light_gain: List[float] = []
    bc_fn = getattr(source, "brightness_change", None)
    for d_obj in donors:
        lg = 1.0
        if callable(bc_fn):
            bc_info = bc_fn(cur_idx, d_obj.donor_idx)
            if isinstance(bc_info, dict) and bc_info.get("valid", True) is not False:
                raw_lg = bc_info.get("gain", bc_info.get("light_gain"))
                if raw_lg is not None:
                    v_lg = float(raw_lg)
                    if math.isfinite(v_lg) and v_lg > 0.0:
                        lg = v_lg
        donor_light_gain.append(lg)

    # Precompute donor fractional phase white-noise gains (TdV2UnifiedEngine.cpp:1170-1189 / M1)
    by_phase: Dict[Tuple[int, int], Tuple[float, float, float]] = {(0, 0): noise_gain}
    phase_gain_np = np.empty((K, ch, cw, 3), dtype=np.float64)
    for k_d, d_obj in enumerate(donors):
        px4_np = d_obj.position_x4.detach().cpu().numpy() if torch.is_tensor(d_obj.position_x4) else None
        py4_np = d_obj.position_y4.detach().cpu().numpy() if torch.is_tensor(d_obj.position_y4) else None
        for cy_i in range(ch):
            py_c = min(H4 - 1, cy_i * K_ENGINE_CELL_PX + K_HALF_CELL_PX)
            for cx_i in range(cw):
                px_c = min(W4 - 1, cx_i * K_ENGINE_CELL_PX + K_HALF_CELL_PX)
                if px4_np is not None and py4_np is not None and py_c < px4_np.shape[-2] and px_c < px4_np.shape[-1]:
                    vx = float(px4_np[py_c, px_c]) - (float(px_c) + 0.5)
                    vy = float(py4_np[py_c, px_c]) - (float(py_c) + 0.5)
                    if math.isfinite(vx) and math.isfinite(vy):
                        qx = int(math.floor((vx - math.floor(vx)) * 16.0 + 0.5)) % 16
                        qy = int(math.floor((vy - math.floor(vy)) * 16.0 + 0.5)) % 16
                        key = (qx, qy)
                        pg = by_phase.get(key)
                        if pg is None:
                            pg = band_noise_gains(0.0, qx / 16.0, qy / 16.0)
                            by_phase[key] = pg
                        phase_gain_np[k_d, cy_i, cx_i, :] = pg
                        continue
                phase_gain_np[k_d, cy_i, cx_i, :] = noise_gain

    unc_np = [d.uncertainty_px.detach().cpu().numpy() for d in donors]
    fb_np = [d.fb_error_px.detach().cpu().numpy() for d in donors]

    # Pool optional BandLimitMap (cap, match_tighten, h_mode) onto the 16x16 TD cell grid (P1-1 / B4 / M10 min-pool)
    cell_cap_np: Optional[np.ndarray] = None
    cell_tighten_np: Optional[np.ndarray] = None
    eff_h_mode = h_mode
    if band_limit is not None:
        bl_cap = band_limit.cap.to(device=device, dtype=torch.float32).clamp(0.0, 1.0)
        cell_cap_np = _pool_spatial_to_cells(bl_cap, ch, cw)  # (3, ch, cw)
        if band_limit.match_tighten is not None:
            bl_t = band_limit.match_tighten.to(device=device, dtype=torch.float32).clamp(0.0, 1.0)
            cell_tighten_np = _pool_spatial_to_cells(bl_t, ch, cw)  # (ch, cw)
        eff_h_rank = min(H_MODE_ORDER.get(h_mode, 2), H_MODE_ORDER[band_limit.h_mode])
        eff_h_mode = _H_MODE_BY_RANK[eff_h_rank]

    cell_weights_np = np.zeros((3, K, ch, cw), dtype=np.float32)
    cell_amounts_np = np.zeros((3, K, ch, cw), dtype=np.float32)
    cell_total_limit_np = np.empty((3, ch, cw), dtype=np.float32)
    for b_tl in range(3):
        cell_total_limit_np[b_tl, :, :] = min(1.0, float(cfg.band[b_tl].sumCap))
    reason_counts: Dict[str, int] = {}
    donors_truncated_by_cap = max(0, K - K_UNIFIED_MAX_DONORS)
    cells_with_donor_truncation = 0
    carried_slots_used: set = set()

    for cy in range(ch):
        for cx in range(cw):
            # vp-td-engine solver handles up to kUnifiedMaxDonors = 3 slots per cell.
            # When T1 provides > 3 visible donors, ALWAYS preserve carried donors (`donor_kind == "carried"`)
            # inside the active 3 slots and fill remaining slots with closest/earliest regular donors (P2-1 / B9).
            cand_slots = [k for k in range(K) if valid_weight[cy, cx, k] > 0.0]
            if len(cand_slots) > K_UNIFIED_MAX_DONORS:
                cells_with_donor_truncation += 1
                carried_cands = [k for k in cand_slots if getattr(donors[k], "donor_kind", "neighbour") == "carried"]
                regular_cands = [k for k in cand_slots if getattr(donors[k], "donor_kind", "neighbour") != "carried"]
                picked = carried_cands[:K_UNIFIED_MAX_DONORS]
                rem_slots = K_UNIFIED_MAX_DONORS - len(picked)
                if rem_slots > 0:
                    picked = picked + regular_cands[:rem_slots]
                picked_set = set(picked)
                active_slots = [k for k in cand_slots if k in picked_set]
            else:
                active_slots = cand_slots
            n_act = len(active_slots)
            if n_act == 0:
                continue
            for sl in active_slots:
                if getattr(donors[sl], "donor_kind", "neighbour") == "carried":
                    carried_slots_used.add(sl)

            m_tight = float(cell_tighten_np[cy, cx]) if cell_tighten_np is not None else 1.0

            for b in range(3):
                if b == 2 and eff_h_mode == "none":
                    reason_counts["BandLimitHNone"] = reason_counts.get("BandLimitHNone", 0) + 1
                    continue

                amt_cap = float(cell_cap_np[b, cy, cx]) if cell_cap_np is not None else 1.0
                C_sub = [
                    [float(C_cells[cy, cx, b, active_slots[i], active_slots[j]]) for j in range(n_act)]
                    for i in range(n_act)
                ]
                ev_sub: List[DonorEvidence] = []
                for slot in active_slots:
                    c_err = float(cur_err_np[cy, cx, b]) if cur_err_np is not None else -1.0
                    d_err = float(donor_err_np[slot][cy, cx, b]) if donor_err_np[slot] is not None else -1.0
                    if has_grain_var_input:
                        # H3 / M1 / M9: match TdV2UnifiedEngine.cpp:1374-1458 verbatim!
                        #   - Validate finite && >= 0.0 BEFORE clamping (NaN -> -1.0 unknown sentinel).
                        #   - Scale broadband grain_var_luma by BandNoiseGains[b].
                        #   - Scale donor grain variance by kept = (phaseGain[b] / noiseGain[b]) * light_gain^2.
                        cur_g_b = -1.0
                        if cur_gv_band is not None and cy < cur_gv_band.shape[0] and cx < cur_gv_band.shape[1]:
                            v_cb = float(cur_gv_band[cy, cx, b])
                            if math.isfinite(v_cb) and v_cb >= 0.0:
                                cur_g_b = v_cb
                        if cur_g_b < 0.0 and cur_gv_luma is not None and cy < cur_gv_luma.shape[0] and cx < cur_gv_luma.shape[1]:
                            v_cl = float(cur_gv_luma[cy, cx])
                            if math.isfinite(v_cl) and v_cl >= 0.0:
                                cur_g_b = v_cl * noise_gain[b]
                        if cur_g_b >= 0.0:
                            dg = -1.0
                            if (
                                donor_gv_band[slot] is not None
                                and cy < donor_gv_band[slot].shape[0]
                                and cx < donor_gv_band[slot].shape[1]
                            ):
                                v_db = float(donor_gv_band[slot][cy, cx, b])
                                if math.isfinite(v_db) and v_db >= 0.0:
                                    dg = v_db
                            if (
                                dg < 0.0
                                and donor_gv_luma[slot] is not None
                                and cy < donor_gv_luma[slot].shape[0]
                                and cx < donor_gv_luma[slot].shape[1]
                            ):
                                v_dl = float(donor_gv_luma[slot][cy, cx])
                                if math.isfinite(v_dl) and v_dl >= 0.0:
                                    dg = v_dl * noise_gain[b]
                            if dg < 0.0:
                                dg = cur_g_b
                            pg_b = float(phase_gain_np[slot, cy, cx, b])
                            lg_s = donor_light_gain[slot]
                            light2 = lg_s * lg_s
                            kept_b = ((pg_b / noise_gain[b]) * light2) if noise_gain[b] > 0.0 else light2
                            g_known = cur_g_b + dg * kept_b
                        else:
                            g_known = -1.0
                    else:
                        g_known = 0.0
                    ev_sub.append(
                        DonorEvidence(
                            uncertaintyPx=float(unc_np[slot][cy, cx]),
                            fbErrorPx=float(fb_np[slot][cy, cx]),
                            veto=False,
                            knownGrainVar=g_known,
                            amountCap=amt_cap,
                            matchTighten=m_tight,
                            curError=c_err,
                            donorError=d_err,
                            consistencyD=-1.0,
                        )
                    )

                if b == 2 and eff_h_mode == "one":
                    # M2: Probe all active donors, filter strictly to usable (not vetoed & probe.g > 0.0),
                    # and only invoke DecideHBand with non-zero single_share when at least one valid donor exists.
                    probe = decide_cell_band(C_sub, ev_sub, n_act, 2, cfg)
                    valid_i = [idx for idx in range(n_act) if (not ev_sub[idx].veto) and probe.g[idx] > 0.0]
                    if not valid_i:
                        dec = UnifiedDecisionResult(
                            donorFlags=list(probe.donorFlags),
                            t=list(probe.t),
                            a=list(probe.a),
                            g=list(probe.g),
                            closed=True,
                            reason="NoUsableDonor",
                        )
                    else:
                        best_i = max(valid_i, key=lambda idx: (probe.g[idx], -abs(donors[active_slots[idx]].span)))
                        single = [1.0 if idx == best_i else 0.0 for idx in range(K_UNIFIED_MAX_DONORS)]
                        dec = decide_h_band(C_sub, ev_sub, n_act, single, 0.0, cfg)
                else:
                    dec = decide_cell_band(C_sub, ev_sub, n_act, b, cfg)

                reason_counts[dec.reason] = reason_counts.get(dec.reason, 0) + 1
                for i, slot in enumerate(active_slots):
                    cell_weights_np[b, slot, cy, cx] = np.float32(dec.weights[i])
                    cell_amounts_np[b, slot, cy, cx] = np.float32(dec.g[i])

    cell_weights = torch.from_numpy(cell_weights_np).to(device=device)
    cell_amounts = torch.from_numpy(cell_amounts_np).to(device=device)
    cell_total_limit = torch.from_numpy(cell_total_limit_np).to(device=device)
    weights_band = _upsample_weights_half_cell(
        cell_weights, cell_amounts, H4, W4, cell_total_limit=cell_total_limit
    )
    # Zero weight strictly outside visible pixels (matches masked pixel handling in UnifiedEngine)
    weights_band = torch.where(vis_stack[None], weights_band, torch.zeros_like(weights_band))

    # Chroma reuses luma L-band weights at half-res (matching SC-12 / TdV2 chromaReuseLumaWeights)
    vis_h = vis_stack[:, ::2, ::2][:, :H, :W]
    chroma_weights = torch.where(
        vis_h, weights_band[0, :, ::2, ::2][:, :H, :W], torch.zeros_like(weights_band[0, :, ::2, ::2][:, :H, :W])
    )

    weights_band, cell_weights, chroma_weights, bm_ms = _apply_band_max_slot(
        weights_band, cell_weights, chroma_weights, bmax
    )

    return T3WeightsOutput(
        cur_idx=cur_idx,
        weight_mode="engine",
        donor_indices=donor_indices,
        weights_band=weights_band,
        cell_weights=cell_weights,
        diff_bands=diff_bands,
        chroma_weights=chroma_weights,
        diagnostics={
            "donor_count": K,
            "carried_donors_used": len(carried_slots_used),
            "band_limit_applied": band_limit is not None,
            "engine_donor_cap": K_UNIFIED_MAX_DONORS,
            "donors_truncated_by_cap": donors_truncated_by_cap,
            "cells_with_donor_truncation": cells_with_donor_truncation,
            "engine_rule": cfg.rule,
            "engine_strength": cfg.strength,
            "engine_fp32_solver": cfg.fp32Solve,
            "engine_h_mode": h_mode,
            "effective_h_mode": eff_h_mode,
            "engine_h_mode_note": (
                "disabled_by_band_limit_h_mode_none"
                if eff_h_mode == "none"
                else (
                    "single_strongest_donor_per_cell_via_DecideHBand"
                    if eff_h_mode == "one"
                    else "joint_blend_via_DecideCellBand"
                )
            ),
            "known_grain_var_wired": has_grain_var_input,
            "engine_source": "D:\\codex\\vp-td-engine@1d1b4463 (TdV2UnifiedDecision.h)",
            "reason_counts": reason_counts,
            "band_max": dict(bmax),
            "mean_weight_sum_L": float(weights_band[0].sum(dim=0).mean()),
            "mean_weight_sum_M": float(weights_band[1].sum(dim=0).mean()),
            "mean_weight_sum_H": float(weights_band[2].sum(dim=0).mean()),
        },
        band_max_applied=dict(bmax),
        slot_time_ms={"band_max": bm_ms},
    )
