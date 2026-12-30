// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line non-template CPU bodies of VpUnit::CutFadeJudge (see CutFadeJudge.h).
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>
#include <VP-V/modules/motion/estimation/P2PairRecord.h>
#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>

namespace VpUnit
{
namespace CutFadeJudge
{

void ComputeInteriorCurStats(const double cur[kGridH][kGridW], InteriorCurStats* out)
{
    constexpr int R = kLocalRadius;
    constexpr double kN = double((kGridH - 2 * R) * (kGridW - 2 * R));
    double sy = 0.0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x)
            sy += cur[y][x];
    const double my = sy / kN;
    double syy = 0.0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            const double dy = cur[y][x] - my;
            out->curCentered[y][x] = dy;
            syy += dy * dy;
        }
    out->my = my;
    out->syy = syy;
}

void EvalIntShiftCorr(const double ref[kGridH][kGridW], const InteriorCurStats& cs,
                      int sy, int sx, double* outA, double* outC, double* outSxx, double* outCorr)
{
    constexpr int R = kLocalRadius;
    constexpr double kN = double((kGridH - 2 * R) * (kGridW - 2 * R));
    double sxSum = 0.0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x)
            sxSum += ref[y + sy][x + sx];
    const double mx = sxSum / kN;
    double sxx = 0.0, sxy = 0.0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            const double dx = ref[y + sy][x + sx] - mx;
            sxx += dx * dx;
            sxy += dx * cs.curCentered[y][x];
        }
    const double a = sxx > 1e-6 ? sxy / sxx : 0.0;
    const double c = cs.my - a * mx;
    const double den = std::sqrt((sxx > 0.0 ? sxx : 0.0) * (cs.syy > 0.0 ? cs.syy : 0.0));
    *outA = a;
    *outC = c;
    *outSxx = sxx;
    *outCorr = den > 1e-12 ? sxy / den : 0.0;
}

double EvalIntShiftEFade(const double ref[kGridH][kGridW], const double cur[kGridH][kGridW],
                         int sy, int sx, double a, double c)
{
    constexpr int R = kLocalRadius;
    constexpr double kN = double((kGridH - 2 * R) * (kGridW - 2 * R));
    double ef = 0.0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x)
            ef += std::fabs(cur[y][x] - (a * ref[y + sy][x + sx] + c));
    return ef / kN;
}

HoistedBilinear MakeHoistedBilinear(double shiftY, double shiftX)
{
    HoistedBilinear hb;
    const int iy0 = int(std::floor(shiftY));
    const int ix0 = int(std::floor(shiftX));
    const double fy = shiftY - double(iy0);
    const double fx = shiftX - double(ix0);
    hb.oy0 = iy0;
    hb.oy1 = fy > 0.0 ? iy0 + 1 : iy0;
    hb.ox0 = ix0;
    hb.ox1 = fx > 0.0 ? ix0 + 1 : ix0;
    hb.exactInt = (fy == 0.0 && fx == 0.0);
    hb.w00 = (1.0 - fy) * (1.0 - fx);
    hb.w01 = (1.0 - fy) * fx;
    hb.w10 = fy * (1.0 - fx);
    hb.w11 = fy * fx;
    return hb;
}

double SampleHoisted(const double g[kGridH][kGridW], int y, int x, const HoistedBilinear& hb)
{
    if (hb.exactInt)
        return g[y + hb.oy0][x + hb.ox0];
    return hb.w00 * g[y + hb.oy0][x + hb.ox0] + hb.w01 * g[y + hb.oy0][x + hb.ox1]
         + hb.w10 * g[y + hb.oy1][x + hb.ox0] + hb.w11 * g[y + hb.oy1][x + hb.ox1];
}

double SampleHoistedClamped(const double g[kGridH][kGridW], int y, int x, const HoistedBilinear& hb)
{
    const int y0 = (std::min)(kGridH - 1, (std::max)(0, y + hb.oy0));
    const int x0 = (std::min)(kGridW - 1, (std::max)(0, x + hb.ox0));
    if (hb.exactInt)
        return g[y0][x0];
    const int y1 = (std::min)(kGridH - 1, (std::max)(0, y + hb.oy1));
    const int x1 = (std::min)(kGridW - 1, (std::max)(0, x + hb.ox1));
    return hb.w00 * g[y0][x0] + hb.w01 * g[y0][x1]
         + hb.w10 * g[y1][x0] + hb.w11 * g[y1][x1];
}

void EvalInteriorAffine(const double aligned[kGridH][kGridW], const double cur[kGridH][kGridW],
                        double* outA, double* outC, double* outSxx, double* outCorr, double* outEFade)
{
    constexpr int R = kLocalRadius;
    constexpr double kN = double((kGridH - 2 * R) * (kGridW - 2 * R));
    double sx = 0.0, sy = 0.0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            sx += aligned[y][x];
            sy += cur[y][x];
        }
    const double mx = sx / kN;
    const double my = sy / kN;
    double sxx = 0.0, syy = 0.0, sxy = 0.0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            const double dx = aligned[y][x] - mx;
            const double dy = cur[y][x] - my;
            sxx += dx * dx;
            syy += dy * dy;
            sxy += dx * dy;
        }
    const double a = sxx > 1e-6 ? sxy / sxx : 0.0;
    const double c = my - a * mx;
    const double den = std::sqrt((sxx > 0.0 ? sxx : 0.0) * (syy > 0.0 ? syy : 0.0));
    const double corr = den > 1e-12 ? sxy / den : 0.0;
    double ef = 0.0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x)
            ef += std::fabs(cur[y][x] - (a * aligned[y][x] + c));
    *outA = a;
    *outC = c;
    *outSxx = sxx;
    *outCorr = corr;
    *outEFade = ef / kN;
}

void SampleInteriorPairShifted(const double ref[kGridH][kGridW], const double cur[kGridH][kGridW],
                               int iy, int ix, double fy, double fx,
                               double refS[kGridH][kGridW], double curS[kGridH][kGridW])
{
    constexpr int R = kLocalRadius;
    const double hfy = 0.5 * fy;
    const double hfx = 0.5 * fx;
    const HoistedBilinear hbRef = MakeHoistedBilinear(double(iy) + hfy, double(ix) + hfx);
    const HoistedBilinear hbCur = MakeHoistedBilinear(-hfy, -hfx);
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            refS[y][x] = SampleHoisted(ref, y, x, hbRef);
            curS[y][x] = SampleHoisted(cur, y, x, hbCur);
        }
}

void AlignGrid(const double ref[kGridH][kGridW], const double cur[kGridH][kGridW], int searchRadius,
               double refAligned[kGridH][kGridW], double curAligned[kGridH][kGridW],
               double* outVx, double* outVy)
{
    constexpr int R = kLocalRadius;
    constexpr double kN = double((kGridH - 2 * R) * (kGridW - 2 * R));
    const int rad = (std::min)(searchRadius, R);

    // Step 1a: precompute cur centering once, evaluate (0, 0) baseline, then search integer shifts [-rad .. +rad]^2
    // by Pearson correlation with direct integer indexing and lazy L1 eFade evaluation.
    InteriorCurStats curStats;
    ComputeInteriorCurStats(cur, &curStats);
    double a0 = 0.0, c0 = 0.0, sxx0 = 0.0, corr0 = 0.0;
    EvalIntShiftCorr(ref, curStats, 0, 0, &a0, &c0, &sxx0, &corr0);
    const double eFade0 = EvalIntShiftEFade(ref, cur, 0, 0, a0, c0);

    int bestSy = 0, bestSx = 0;
    double bestA = a0, bestC = c0, bestSxx = sxx0;
    double bestCorr = corr0;
    double bestEFade = eFade0;

    if (sxx0 > 1e-6) {
        for (int sy = -rad; sy <= rad; ++sy) {
            for (int sx = -rad; sx <= rad; ++sx) {
                if (sy == 0 && sx == 0)
                    continue;
                double a = 0.0, c = 0.0, sxx = 0.0, corr = 0.0;
                EvalIntShiftCorr(ref, curStats, sy, sx, &a, &c, &sxx, &corr);
                if (!(sxx > 1e-6) || !(corr > bestCorr))
                    continue;
                const double eFade = EvalIntShiftEFade(ref, cur, sy, sx, a, c);
                // Only depart from stationary (0, 0) if the shift genuinely improves the affine fit
                // (prevents noise from choosing an arbitrary shift along a degenerate 1D linear ramp;
                // 1 - corr check is scale-invariant for sparse bright regions on black backgrounds).
                if (eFade < eFade0 - kFadeCellStepEps || eFade < kFadeResidualReduction * eFade0 ||
                    (1.0 - corr) < kFadeResidualReduction * (1.0 - corr0)) {
                    bestCorr = corr;
                    bestSy = sy;
                    bestSx = sx;
                    bestA = a;
                    bestC = c;
                    bestSxx = sxx;
                    bestEFade = eFade;
                }
            }
        }
    }

    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            refAligned[y][x] = ref[y + bestSy][x + bestSx];
            curAligned[y][x] = cur[y][x];
        }

    double fx = 0.0;
    double fy = 0.0;
    double curA = bestA;
    double curC = bestC;
    double curSxx = bestSxx;
    double curEFade = bestEFade;
    double curCorr = bestCorr;
    double candRef[kGridH][kGridW], candCur[kGridH][kGridW];

    // Step 1b: sub-cell Gauss-Newton / Lucas-Kanade refinement clamped to [-0.5, +0.5]^2 around (bestSx, bestSy).
    // Uses exact 1-cell centered bilinear differences (+-0.5) with hoisted stencil weights so sharp edges do not suffer 2x overshoot.
    constexpr int kAlignMaxIters = 4;
    for (int iter = 0; iter < kAlignMaxIters; ++iter) {
        const double a = curA;
        const double c = curC;
        if (!(curSxx > 1e-6) || !(a > 1e-6))
            break;

        const double hfy = 0.5 * fy;
        const double hfx = 0.5 * fx;
        const HoistedBilinear hbRefXp = MakeHoistedBilinear(double(bestSy) + hfy, double(bestSx) + hfx + 0.5);
        const HoistedBilinear hbRefXm = MakeHoistedBilinear(double(bestSy) + hfy, double(bestSx) + hfx - 0.5);
        const HoistedBilinear hbRefYp = MakeHoistedBilinear(double(bestSy) + hfy + 0.5, double(bestSx) + hfx);
        const HoistedBilinear hbRefYm = MakeHoistedBilinear(double(bestSy) + hfy - 0.5, double(bestSx) + hfx);
        const HoistedBilinear hbCurXp = MakeHoistedBilinear(-hfy, -hfx + 0.5);
        const HoistedBilinear hbCurXm = MakeHoistedBilinear(-hfy, -hfx - 0.5);
        const HoistedBilinear hbCurYp = MakeHoistedBilinear(-hfy + 0.5, -hfx);
        const HoistedBilinear hbCurYm = MakeHoistedBilinear(-hfy - 0.5, -hfx);

        double jxArr[kGridH][kGridW], jyArr[kGridH][kGridW];
        double sumJx = 0.0, sumJy = 0.0;
        for (int y = R; y < kGridH - R; ++y) {
            for (int x = R; x < kGridW - R; ++x) {
                const double rgx = SampleHoistedClamped(ref, y, x, hbRefXp) - SampleHoistedClamped(ref, y, x, hbRefXm);
                const double rgy = SampleHoistedClamped(ref, y, x, hbRefYp) - SampleHoistedClamped(ref, y, x, hbRefYm);
                const double cgx = SampleHoisted(cur, y, x, hbCurXp) - SampleHoisted(cur, y, x, hbCurXm);
                const double cgy = SampleHoisted(cur, y, x, hbCurYp) - SampleHoisted(cur, y, x, hbCurYm);
                const double jx = 0.5 * (a * rgx + cgx);
                const double jy = 0.5 * (a * rgy + cgy);
                jxArr[y][x] = jx;
                jyArr[y][x] = jy;
                sumJx += jx;
                sumJy += jy;
            }
        }
        const double meanJx = sumJx / kN;
        const double meanJy = sumJy / kN;

        double h11 = 0.0, h12 = 0.0, h22 = 0.0, b1 = 0.0, b2 = 0.0;
        for (int y = R; y < kGridH - R; ++y) {
            for (int x = R; x < kGridW - R; ++x) {
                const double jx = jxArr[y][x] - meanJx;
                const double jy = jyArr[y][x] - meanJy;
                const double res = curAligned[y][x] - (a * refAligned[y][x] + c);
                h11 += jx * jx;
                h12 += jx * jy;
                h22 += jy * jy;
                b1 += jx * res;
                b2 += jy * res;
            }
        }

        double du = 0.0, dv = 0.0;
        const double trace = h11 + h22;
        const double det = h11 * h22 - h12 * h12;
        if (det > 1e-6 * trace * trace && trace > 1e-6) {
            du = (h22 * b1 - h12 * b2) / det;
            dv = (h11 * b2 - h12 * b1) / det;
        } else if (h11 > 1e-6 && h11 >= h22) {
            du = b1 / h11;
        } else if (h22 > 1e-6) {
            dv = b2 / h22;
        } else {
            break;
        }

        const double minFx = (std::max)(-double(R) - double(bestSx), -0.5);
        const double maxFx = (std::min)(double(R) - double(bestSx), 0.5);
        const double minFy = (std::max)(-double(R) - double(bestSy), -0.5);
        const double maxFy = (std::min)(double(R) - double(bestSy), 0.5);
        const double nfx = (std::min)(maxFx, (std::max)(minFx, fx + du));
        const double nfy = (std::min)(maxFy, (std::max)(minFy, fy + dv));
        if (std::fabs(nfx - fx) < 1e-4 && std::fabs(nfy - fy) < 1e-4)
            break;

        SampleInteriorPairShifted(ref, cur, bestSy, bestSx, nfy, nfx, candRef, candCur);
        double na = 0.0, nc = 0.0, nsxx = 0.0, ncorr = 0.0, newEFade = 0.0;
        EvalInteriorAffine(candRef, candCur, &na, &nc, &nsxx, &ncorr, &newEFade);

        const bool improved = (curEFade > kFadeCellStepEps)
            ? (newEFade < curEFade)
            : (newEFade < kFadeResidualReduction * curEFade ||
               (newEFade < curEFade && (1.0 - ncorr) < kFadeResidualReduction * (1.0 - curCorr)));
        if (!improved)
            break;

        fx = nfx;
        fy = nfy;
        curA = na;
        curC = nc;
        curSxx = nsxx;
        curEFade = newEFade;
        curCorr = ncorr;
        for (int y = R; y < kGridH - R; ++y)
            for (int x = R; x < kGridW - R; ++x) {
                refAligned[y][x] = candRef[y][x];
                curAligned[y][x] = candCur[y][x];
            }
    }

    if (outVx)
        *outVx = double(bestSx) + fx;
    if (outVy)
        *outVy = double(bestSy) + fy;
}

GridFadeFit FitGridFadeAligned(const double refAligned[kGridH][kGridW], const double curAligned[kGridH][kGridW],
                               double vx, double vy)
{
    constexpr int R = kLocalRadius;
    constexpr double kN = double((kGridH - 2 * R) * (kGridW - 2 * R));
    GridFadeFit fit;
    fit.vx = vx;
    fit.vy = vy;

    // Step 2: Global OLS affine fit curAligned ~= A * refAligned + c over interior cells.
    double sx = 0.0, sy = 0.0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            sx += refAligned[y][x];
            sy += curAligned[y][x];
        }
    const double mx = sx / kN;
    const double my = sy / kN;
    double sxx = 0.0, sxy = 0.0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            const double dx = refAligned[y][x] - mx;
            sxx += dx * dx;
            sxy += dx * (curAligned[y][x] - my);
        }
    if (!(sxx > 1e-6))
        return fit;

    const double A = sxy / sxx;
    const double c = my - A * mx;
    fit.gain = A;
    if (!(A > 0.0) || std::fabs(1.0 - A) <= kFadeRunMinGain)
        return fit;

    const double b = c / (1.0 - A);
    fit.black = b;
    if (!(b > double(kFadeMinBlack) && b < double(kFadeMaxBlack)) || !(mx > b && my > b))
        return fit;

    // Step 3 & 4: Evaluate exact OLS L2 variance explained (> 50%: V_fade < 0.5 * V_id),
    // spatial consensus (>= 75%), and whole-picture coverage (>= 50%) over litCells
    // (invariant to letterbox bars and black backgrounds).
    // Floor lit-cell classification by the frame's own minimum interior code so tiny OLS black-level noise
    // below a constant black background (e.g. b=14 vs black=16) never pulls pure-black cells into litCells.
    double minCell = double(kFadeNoBlack);
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            const double m = (std::min)(refAligned[y][x], curAligned[y][x]);
            if (m < minCell)
                minCell = m;
        }
    const double litFloor = (std::max)(b, minCell);
    const int dir = A > 1.0 ? 1 : -1;
    fit.dir = dir;
    double sumIdSq = 0.0, sumFadeSq = 0.0;
    int litCells = 0, sameSign = 0, oppSign = 0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            if ((std::max)(refAligned[y][x], curAligned[y][x]) > litFloor + double(kFadeMinSpread)) {
                ++litCells;
                const double delta = curAligned[y][x] - refAligned[y][x];
                const double res = curAligned[y][x] - (A * refAligned[y][x] + c);
                sumIdSq += delta * delta;
                sumFadeSq += res * res;
                if (double(dir) * delta > kFadeCellStepEps)
                    ++sameSign;
                else if (-double(dir) * delta > kFadeCellStepEps)
                    ++oppSign;
            }
        }
    fit.litCells = litCells;
    fit.sameSign = sameSign;
    fit.oppSign = oppSign;
    if (litCells <= 0)
        return fit;

    const double vId = sumIdSq / double(litCells);
    const double vFade = sumFadeSq / double(litCells);
    fit.eId = std::sqrt(vId);
    fit.eFade = std::sqrt(vFade);
    if (!(fit.eId > kFadeCellStepEps && vFade < kFadeResidualReduction * vId))
        return fit;
    if (double(sameSign) < kFadeSpatialConsensus * double(sameSign + oppSign))
        return fit;
    if (double(sameSign) < kFadeSpatialCoverage * double(litCells))
        return fit;

    fit.valid = true;
    return fit;
}

GridFadeFit FitMotionTolerantFade(const double refAligned[kGridH][kGridW], const double curAligned[kGridH][kGridW],
                                  double vx, double vy, bool allowNearBlackCollapse, bool activeFade)
{
    constexpr int R = kLocalRadius;
    constexpr int kIntH = kGridH - 2 * R;
    constexpr int kIntW = kGridW - 2 * R;
    constexpr int kIntN = kIntH * kIntW;
    constexpr double kN = double(kIntN);
    static_assert(kIntH == 14 && kIntW == 28, "FitMotionTolerantFade tiles assume 28x14 interior");

    GridFadeFit fit;
    fit.vx = vx;
    fit.vy = vy;

    // Part A: Order-statistic (quantile) OLS affine fit over sorted 28x14 = 392 interior cells
    // (invariant under area-preserving non-rigid local motion; zero attenuation bias).
    double rSorted[kIntN], cSorted[kIntN];
    int idx = 0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            rSorted[idx] = refAligned[y][x];
            cSorted[idx] = curAligned[y][x];
            ++idx;
        }
    std::sort(rSorted, rSorted + kIntN);
    std::sort(cSorted, cSorted + kIntN);

    double sx = 0.0, sy = 0.0;
    for (int k = 0; k < kIntN; ++k) {
        sx += rSorted[k];
        sy += cSorted[k];
    }
    const double mx = sx / kN;
    const double my = sy / kN;
    double sxx = 0.0, sxy = 0.0;
    for (int k = 0; k < kIntN; ++k) {
        const double dx = rSorted[k] - mx;
        sxx += dx * dx;
        sxy += dx * (cSorted[k] - my);
    }
    if (!(sxx > 1e-6))
        return fit;

    const double A = sxy / sxx;
    const double c = my - A * mx;
    fit.gain = A;
    // FitMotionTolerantFade runs only when rigid 392-cell OLS failed V_fade < kFadeResidualReduction * V_id,
    // meaning non-rigid motion accounts for >= kFadeResidualReduction (50%) of variance. Matching rigid OLS's
    // implied-black b = c / (1 - A) SNR on onset therefore requires 1 / kFadeResidualReduction (2x) cumulative gain;
    // once a fade is already confirmed (activeFade), kFadeRunMinGain preserves continuity across pan leapfrogs.
    const double minMotionGain = activeFade ? kFadeRunMinGain : (kFadeRunMinGain / kFadeResidualReduction);
    if (!(A > 0.0 && std::fabs(1.0 - A) > minMotionGain))
        return fit;

    const double b = c / (1.0 - A);
    fit.black = b;
    if (!(b > double(kFadeMinBlack) && b < double(kFadeMaxBlack)) || !(mx > b && my > b))
        return fit;

    const double minCell = (std::min)(rSorted[0], cSorted[0]);
    const double litFloor = (std::max)(b, minCell);
    const int dir = A > 1.0 ? 1 : -1;
    fit.dir = dir;

    double sumIdSq = 0.0, sumFadeSq = 0.0;
    int litCells = 0, sameSign = 0, oppSign = 0;
    for (int k = 0; k < kIntN; ++k) {
        if ((std::max)(rSorted[k], cSorted[k]) > litFloor + double(kFadeMinSpread)) {
            ++litCells;
            const double delta = cSorted[k] - rSorted[k];
            const double res = cSorted[k] - (A * rSorted[k] + c);
            sumIdSq += delta * delta;
            sumFadeSq += res * res;
            if (double(dir) * delta > kFadeCellStepEps)
                ++sameSign;
            else if (-double(dir) * delta > kFadeCellStepEps)
                ++oppSign;
        }
    }
    fit.litCells = litCells;
    fit.sameSign = sameSign;
    fit.oppSign = oppSign;
    if (litCells < kFadeMinLitCells)
        return fit;

    const double vId = sumIdSq / double(litCells);
    const double vFade = sumFadeSq / double(litCells);
    fit.eId = std::sqrt(vId);
    fit.eFade = std::sqrt(vFade);
    if (!(fit.eId > kFadeCellStepEps && vFade < kFadeResidualReduction * vId))
        return fit;
    if (double(sameSign) < kFadeSpatialConsensus * double(sameSign + oppSign))
        return fit;
    if (double(sameSign) < kFadeSpatialCoverage * double(litCells))
        return fit;

    // Part B: Exact 4x2 = 8 square 7x7 macro-tile spatial uniformity & affine scaling confirmation
    // (cancels internal motion dipoles while rejecting local occlusions, non-uniform lighting drifts, partial shadows, and zooms).
    constexpr int kTileCols = 4;
    constexpr int kTileRows = 2;
    constexpr int kTileSize = 7;
    constexpr int kNumTiles = kTileCols * kTileRows;
    constexpr double kTileArea = double(kTileSize * kTileSize);
    int tileLit = 0, tileSame = 0, tileOpp = 0, tileConsistent = 0;
    double vIdTile = 0.0, vFadeTile = 0.0;
    for (int tr = 0; tr < kTileRows; ++tr) {
        for (int tc = 0; tc < kTileCols; ++tc) {
            double sumR = 0.0, sumC = 0.0;
            const int y0 = R + tr * kTileSize;
            const int x0 = R + tc * kTileSize;
            for (int dy = 0; dy < kTileSize; ++dy)
                for (int dx = 0; dx < kTileSize; ++dx) {
                    sumR += refAligned[y0 + dy][x0 + dx];
                    sumC += curAligned[y0 + dy][x0 + dx];
                }
            const double refTile = sumR / kTileArea;
            const double curTile = sumC / kTileArea;
            if ((std::max)(refTile, curTile) > litFloor + double(kFadeMinSpread)) {
                ++tileLit;
                const double dId = curTile - refTile;
                const double dFade = curTile - (A * refTile + c);
                vIdTile += dId * dId;
                vFadeTile += dFade * dFade;
                if (double(dir) * dId > double(kFadeMinSpread))
                    ++tileSame;
                else if (-double(dir) * dId > double(kFadeMinSpread))
                    ++tileOpp;
                if (dir < 0) {
                    if (refTile > b + double(kFadeMinSpread)) {
                        const double aTile = (curTile - b) / (refTile - b);
                        if (double(dir) * (aTile - 1.0) >= kFadeResidualReduction * std::fabs(1.0 - A) &&
                            std::fabs(dFade) < std::fabs(dId))
                            ++tileConsistent;
                    }
                } else {
                    if (refTile > b + double(kFadeMinSpread)) {
                        const double aTile = (curTile - b) / (refTile - b);
                        if (double(dir) * (aTile - 1.0) >= kFadeResidualReduction * std::fabs(1.0 - A) &&
                            std::fabs(dFade) < std::fabs(dId))
                            ++tileConsistent;
                    } else if (curTile > b + double(kFadeMinSpread)) {
                        if (std::fabs(dFade) < std::fabs(dId))
                            ++tileConsistent;
                    }
                }
            }
        }
    }
    if (double(tileLit) < kFadeSpatialCoverage * double(kNumTiles))
        return fit;
    if (tileSame <= 0)
        return fit;
    if (double(tileSame) < kFadeSpatialConsensus * double(tileSame + tileOpp))
        return fit;
    if (double(tileSame) < kFadeSpatialConsensus * double(tileLit))
        return fit;
    if (!(vFadeTile < kFadeResidualReduction * vIdTile))
        return fit;
    if (double(tileConsistent) < kFadeSpatialConsensus * double(tileLit))
        return fit;

    // Part C: Coarse 14x7 (2x2-pooled) scene-structure continuity >= kSameStructure (0.4).
    // 2x2 sums are scale-invariant for Pearson correlation and avoid unrelated cuts with similar histograms.
    // Skip only when an already-active fade-out has collapsed >75% into black (gain < 1/kFadeMaxDiv = 0.25),
    // where spatial correlation naturally degrades into the black floor despite Part A+B passing.
    if (!(allowNearBlackCollapse && fit.dir < 0 && fit.gain < 1.0 / double(kFadeMaxDiv))) {
        constexpr int kPoolH = kIntH / 2;
        constexpr int kPoolW = kIntW / 2;
        constexpr int kPoolN = kPoolH * kPoolW;
        double rp[kPoolN], cp[kPoolN];
        double sumRp = 0.0, sumCp = 0.0;
        int pIdx = 0;
        for (int py = 0; py < kPoolH; ++py) {
            const int y = R + 2 * py;
            for (int px = 0; px < kPoolW; ++px) {
                const int x = R + 2 * px;
                const double rv = refAligned[y][x] + refAligned[y][x + 1] + refAligned[y + 1][x] + refAligned[y + 1][x + 1];
                const double cv = curAligned[y][x] + curAligned[y][x + 1] + curAligned[y + 1][x] + curAligned[y + 1][x + 1];
                rp[pIdx] = rv;
                cp[pIdx] = cv;
                sumRp += rv;
                sumCp += cv;
                ++pIdx;
            }
        }
        const double mxP = sumRp / double(kPoolN);
        const double myP = sumCp / double(kPoolN);
        double sxxP = 0.0, syyP = 0.0, sxyP = 0.0;
        for (int k = 0; k < kPoolN; ++k) {
            const double dr = rp[k] - mxP;
            const double dc = cp[k] - myP;
            sxxP += dr * dr;
            syyP += dc * dc;
            sxyP += dr * dc;
        }
        const double denP = std::sqrt((sxxP > 0.0 ? sxxP : 0.0) * (syyP > 0.0 ? syyP : 0.0));
        const double corr2x2 = denP > 1e-12 ? sxyP / denP : 0.0;
        if (!(corr2x2 >= kSameStructure))
            return fit;
    }

    fit.valid = true;
    return fit;
}

bool HighlightScalingConsistent(uint32_t refP99P4, uint32_t curP99P4, double gain, double black, int dir,
                                double clippedMinDrop)
{
    const double rp = double(refP99P4) * kGridScale;
    const double cp = double(curP99P4) * kGridScale;
    if (!(rp > black + double(kFadeMinSpread) && cp > black + double(kFadeMinSpread)))
        return true;
    // Clipped-white linear fade-out censorship: when a verified fade-out has dropped the unclipped
    // scene by >= clippedMinDrop (default 1/kFadeMaxDiv = 25% for runs; kFadeResidualReduction/kFadeMaxDiv = 12.5%
    // for single-pair ClassifyEvents) while highlights sit at ITU-R BT.709-6 studio peak white (>= 235 - 1 code)
    // and remain non-rising within 1-code quantization jitter (cp <= rp + kFadeMinSpread), p99 may be censored
    // at studio peak white until the highlight unclips.
    if (dir < 0 && rp >= kStudioPeakWhiteCodes - double(kFadeMinSpread) &&
        cp <= rp + double(kFadeMinSpread) && (1.0 - gain) >= clippedMinDrop)
        return true;
    const double aP99 = (cp - black) / (rp - black);
    // For brightening (dir > 0), enforce exact multiplicative reciprocal [0.5, 2.0] consistency around (gain - 1)
    // to reject both pinned highlights (ambient flicker) and localized bright surges / flashes (aP99 >> gain).
    // For darkening (dir < 0), enforce lower bound on highlight drop so fast-unclipping fade-outs are preserved.
    if (dir > 0)
        return kFadeResidualReduction * (gain - 1.0) <= (aP99 - 1.0) &&
            (aP99 - 1.0) <= (1.0 / kFadeResidualReduction) * (gain - 1.0);
    return double(dir) * (aP99 - 1.0) >= kFadeResidualReduction * std::fabs(1.0 - gain);
}

// Derived stationary-background shift guard (Fix #5): when >= kFadeSpatialCoverage (50%) of lit interior cells
// are stationary at (0, 0) (|cur - ref| <= kFadeCellStepEps), reject a nonzero AlignGrid shift so a moving dark
// occluder crossing a static gradient cannot pull global alignment off (0, 0) into a synthetic uniform darkening.
static bool BackgroundIsStationaryAtZeroShift(const double ref[kGridH][kGridW], const double cur[kGridH][kGridW])
{
    constexpr int R = kLocalRadius;
    double minCell = double(kFadeNoBlack);
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            const double m = (std::min)(ref[y][x], cur[y][x]);
            if (m < minCell)
                minCell = m;
        }
    int unshiftedLit = 0, stationaryLit = 0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            if ((std::max)(ref[y][x], cur[y][x]) > minCell + double(kFadeMinSpread)) {
                ++unshiftedLit;
                if (std::fabs(cur[y][x] - ref[y][x]) <= kFadeCellStepEps)
                    ++stationaryLit;
            }
        }
    return unshiftedLit > 0 && double(stationaryLit) >= kFadeSpatialCoverage * double(unshiftedLit);
}

static void AlignGridGuarded(const double ref[kGridH][kGridW], const double cur[kGridH][kGridW], int searchRadius,
                             double refAligned[kGridH][kGridW], double curAligned[kGridH][kGridW],
                             double* outVx, double* outVy)
{
    if (BackgroundIsStationaryAtZeroShift(ref, cur)) {
        constexpr int R = kLocalRadius;
        for (int y = R; y < kGridH - R; ++y)
            for (int x = R; x < kGridW - R; ++x) {
                refAligned[y][x] = ref[y][x];
                curAligned[y][x] = cur[y][x];
            }
        if (outVx)
            *outVx = 0.0;
        if (outVy)
            *outVy = 0.0;
        return;
    }
    AlignGrid(ref, cur, searchRadius, refAligned, curAligned, outVx, outVy);
}

// Multiplicative footprint preservation (Derived Fix A, scoped to sparse scenes < kFadeMinLitCells):
// full-picture scenes (>= kFadeMinLitCells) already pass FitGridFadeAligned's whole-picture coverage & R^2
// and may experience Rec.709 shadow-toe compression. On sparse scenes (< 25% of interior lit), any cell whose
// predicted faded value stays strictly above litFloor + 2*kFadeMinSpread cannot collapse straight to black
// (<= litFloor + kFadeMinSpread), and lit cells must explain > 75% L2 variance with >= 75% two-sided uniformity.
static bool FootprintPreserved(const double refAligned[kGridH][kGridW], const double curAligned[kGridH][kGridW],
                               const GridFadeFit& fit)
{
    if (!fit.valid || !(fit.gain > 0.0) || fit.dir == 0)
        return false;
    if (fit.litCells >= kFadeMinLitCells)
        return true;   // full-picture scenes: FitGridFadeAligned already enforces whole-picture coverage & R^2
    constexpr int R = kLocalRadius;
    const double c = fit.black * (1.0 - fit.gain);
    double minCell = double(kFadeNoBlack);
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            const double m = (std::min)(refAligned[y][x], curAligned[y][x]);
            if (m < minCell)
                minCell = m;
        }
    const double litFloor = (std::max)(fit.black, minCell);
    const double litBar = litFloor + double(kFadeMinSpread);
    const double predBar = litFloor + 2.0 * double(kFadeMinSpread);
    int collapsed = 0;
    if (fit.dir < 0) {
        for (int y = R; y < kGridH - R; ++y)
            for (int x = R; x < kGridW - R; ++x) {
                const double rv = refAligned[y][x];
                if (rv > litBar && (fit.gain * rv + c) > predBar && curAligned[y][x] <= litBar)
                    ++collapsed;
            }
    } else {
        for (int y = R; y < kGridH - R; ++y)
            for (int x = R; x < kGridW - R; ++x) {
                const double cv = curAligned[y][x];
                if (cv > litBar && ((cv - c) / fit.gain) > predBar && refAligned[y][x] <= litBar)
                    ++collapsed;
            }
    }
    if (collapsed != 0)
        return false;
    if (!(fit.eFade * fit.eFade < (1.0 - kFadeSpatialConsensus) * fit.eId * fit.eId))
        return false;
    int checkedCells = 0, uniformCells = 0;
    const double refBar = fit.black + double(kFadeMinSpread);
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            const double rv = refAligned[y][x];
            const double cv = curAligned[y][x];
            if (rv > refBar && (std::max)(rv, cv) > litBar) {
                ++checkedCells;
                const double pred = fit.gain * rv + c;
                if (std::fabs(cv - pred) <= kFadeResidualReduction * std::fabs(pred - rv))
                    ++uniformCells;
            }
        }
    return checkedCells > 0 && double(uniformCells) >= kFadeSpatialConsensus * double(checkedCells);
}

// H2: Forward declarations for active-cell (black-bar) masking helpers defined later in this TU.
static ActiveCellRect UnionActiveCells(const Grid& a, const Grid& b);
static bool IsFullGrid(const ActiveCellRect& r);
static void CountCellStepSignsInRect(const uint32_t* prevCells, const uint32_t* curCells,
                                     const ActiveCellRect& rect, int* outBrightened, int* outDarkened);
static void AlignGridInRect(const double ref[kGridH][kGridW], const double cur[kGridH][kGridW],
                            int searchRadius, const ActiveCellRect& rect,
                            double refAligned[kGridH][kGridW], double curAligned[kGridH][kGridW],
                            double* outVx, double* outVy);
static void AlignGridGuardedInRect(const double ref[kGridH][kGridW], const double cur[kGridH][kGridW],
                                   int searchRadius, const ActiveCellRect& rect,
                                   double refAligned[kGridH][kGridW], double curAligned[kGridH][kGridW],
                                   double* outVx, double* outVy);
static GridFadeFit FitGridFadeAlignedInRect(const double refAligned[kGridH][kGridW],
                                            const double curAligned[kGridH][kGridW],
                                            double vx, double vy,
                                            const ActiveCellRect& rect);

static bool FootprintPreservedInRect(const double refAligned[kGridH][kGridW],
                                     const double curAligned[kGridH][kGridW],
                                     const GridFadeFit& fit,
                                     const ActiveCellRect& rect)
{
    if (IsFullGrid(rect))
        return FootprintPreserved(refAligned, curAligned, fit);
    if (!fit.valid || !(fit.gain > 0.0) || fit.dir == 0)
        return false;
    if (fit.litCells >= kFadeMinLitCells)
        return true;
    constexpr int R = kLocalRadius;
    const int y0 = rect.y0 + R;
    const int y1 = rect.y1 - R;
    const int x0 = rect.x0 + R;
    const int x1 = rect.x1 - R;
    if (y1 <= y0 || x1 <= x0)
        return false;
    const double c = fit.black * (1.0 - fit.gain);
    double minCell = double(kFadeNoBlack);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const double m = (std::min)(refAligned[y][x], curAligned[y][x]);
            if (m < minCell)
                minCell = m;
        }
    const double litFloor = (std::max)(fit.black, minCell);
    const double litBar = litFloor + double(kFadeMinSpread);
    const double predBar = litFloor + 2.0 * double(kFadeMinSpread);
    int collapsed = 0;
    if (fit.dir < 0) {
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                const double rv = refAligned[y][x];
                if (rv > litBar && (fit.gain * rv + c) > predBar && curAligned[y][x] <= litBar)
                    ++collapsed;
            }
    } else {
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                const double cv = curAligned[y][x];
                if (cv > litBar && ((cv - c) / fit.gain) > predBar && refAligned[y][x] <= litBar)
                    ++collapsed;
            }
    }
    if (collapsed != 0)
        return false;
    if (!(fit.eFade * fit.eFade < (1.0 - kFadeSpatialConsensus) * fit.eId * fit.eId))
        return false;
    int checkedCells = 0, uniformCells = 0;
    const double refBar = fit.black + double(kFadeMinSpread);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const double rv = refAligned[y][x];
            const double cv = curAligned[y][x];
            if (rv > refBar && (std::max)(rv, cv) > litBar) {
                ++checkedCells;
                const double pred = fit.gain * rv + c;
                if (std::fabs(cv - pred) <= kFadeResidualReduction * std::fabs(pred - rv))
                    ++uniformCells;
            }
        }
    return checkedCells > 0 && double(uniformCells) >= kFadeSpatialConsensus * double(checkedCells);
}

GridFadeFit FitGridFadeGrid(const double ref[kGridH][kGridW], const double cur[kGridH][kGridW], int searchRadius)
{
    double refAligned[kGridH][kGridW], curAligned[kGridH][kGridW];
    double vx = 0.0, vy = 0.0;
    AlignGrid(ref, cur, searchRadius, refAligned, curAligned, &vx, &vy);
    return FitGridFadeAligned(refAligned, curAligned, vx, vy);
}

EventSignals ClassifyEvents(const SourceStats::Record& prev, const SourceStats::Record& cur, bool fullBetween,
                            bool continuityBetween, AlignedPairCache* outCache, uint64_t nonContiguousSpan)
{
    VPV_COMPUTE_ONCE("U7", ::ComputeOnce::Variant(fullBetween ? 1 : 0, continuityBetween ? 1 : 0, static_cast<int64_t>(nonContiguousSpan)));
    if (outCache) {
        outCache->valid = false;
        outCache->adjFitValid = false;
    }
    EventSignals e;
    e.histDistance = HistDistance(prev, cur);
    const double frac = double(e.histDistance) / 65535.0;
    if (fullBetween) {
        e.cut = true;
        e.cutPossible = true;
        return e;
    }
    if (continuityBetween)
        e.cutPossible = true;
    if (frac > kCutPossibleHistFrac)
        e.cutPossible = true;

    const uint32_t spreadPrev = prev.p99 > prev.p01 ? prev.p99 - prev.p01 : 0u;
    const uint32_t spreadCur = cur.p99 > cur.p01 ? cur.p99 - cur.p01 : 0u;
    const int64_t spread = int64_t((std::max<uint32_t>)(1u, (std::max)(spreadPrev, spreadCur)));
    const int64_t dMean = int64_t(cur.mean) - int64_t(prev.mean);
    const int64_t aMean = dMean < 0 ? -dMean : dMean;
    const int64_t dSpread = int64_t(spreadCur) - int64_t(spreadPrev);
    const int64_t aSpread = dSpread < 0 ? -dSpread : dSpread;
    const bool sameSign = (dMean > 0 && dSpread > 0) || (dMean < 0 && dSpread < 0);

    if (frac > kCutHistFrac) {
        // A shifted histogram of unchanged spread is a flash (or a cut between look-alike
        // scenes: reported as a flash with cutPossible); any other jump is a cut.
        if (aMean * kFlashMeanDiv >= spread && aSpread * 4 <= spread) {
            e.flash = true;
            e.cutPossible = true;
        } else {
            e.cut = true;
            e.cutPossible = true;
        }
        return e;
    }

    if (prev.gridFound && cur.gridFound) {
        if (spreadPrev > kBlackSpreadP4 && spreadCur > kBlackSpreadP4 &&
            aMean * kFadeMaxDiv < spread && aSpread * kFadeMaxDiv < spread) {
            Grid gp, gc;
            GridOf(prev, &gp);
            GridOf(cur, &gc);
            if (Flatness(gp) >= kFlatF && Flatness(gc) >= kFlatF) {
                const ActiveCellRect activeRect = UnionActiveCells(gp, gc);
                const int ry0 = activeRect.y0 + kLocalRadius;
                const int ry1 = activeRect.y1 - kLocalRadius;
                const int rx0 = activeRect.x0 + kLocalRadius;
                const int rx1 = activeRect.x1 - kLocalRadius;
                const bool rectValid = (ry1 > ry0 && rx1 > rx0);
                const int nInt = rectValid ? ((ry1 - ry0) * (rx1 - rx0)) : 0;
                auto AlignedMeanStep = [&](const double a[kGridH][kGridW], const double b[kGridH][kGridW]) -> double {
                    if (nInt <= 0)
                        return 0.0;
                    double s = 0.0;
                    for (int y = ry0; y < ry1; ++y)
                        for (int x = rx0; x < rx1; ++x)
                            s += b[y][x] - a[y][x];
                    return s / double(nInt);
                };
                if (outCache) {
                    AlignGridGuardedInRect(gp.g, gc.g, kShiftRadius, activeRect, outCache->prevAligned, outCache->curAligned,
                                           &outCache->vx, &outCache->vy);
                    outCache->adjFit = FitGridFadeAlignedInRect(outCache->prevAligned, outCache->curAligned,
                                                                outCache->vx, outCache->vy, activeRect);
                    outCache->valid = true;
                    outCache->adjFitValid = true;
                    const double stepMean = AlignedMeanStep(outCache->prevAligned, outCache->curAligned);
                    e.fade = outCache->adjFit.valid &&
                        stepMean * double(outCache->adjFit.dir) > 0.0 &&
                        FootprintPreservedInRect(outCache->prevAligned, outCache->curAligned, outCache->adjFit, activeRect) &&
                        std::fabs(1.0 - outCache->adjFit.gain) < 1.0 / double(kFadeMaxDiv) &&
                        HighlightScalingConsistent(prev.p99, cur.p99, outCache->adjFit.gain, outCache->adjFit.black,
                                                   outCache->adjFit.dir, kFadeResidualReduction / double(kFadeMaxDiv));
                } else {
                    double prevA[kGridH][kGridW], curA[kGridH][kGridW];
                    double vx = 0.0, vy = 0.0;
                    AlignGridGuardedInRect(gp.g, gc.g, kShiftRadius, activeRect, prevA, curA, &vx, &vy);
                    const GridFadeFit fit = FitGridFadeAlignedInRect(prevA, curA, vx, vy, activeRect);
                    const double stepMean = AlignedMeanStep(prevA, curA);
                    e.fade = fit.valid && stepMean * double(fit.dir) > 0.0 &&
                        FootprintPreservedInRect(prevA, curA, fit, activeRect) &&
                        std::fabs(1.0 - fit.gain) < 1.0 / double(kFadeMaxDiv) &&
                        HighlightScalingConsistent(prev.p99, cur.p99, fit.gain, fit.black, fit.dir,
                                                   kFadeResidualReduction / double(kFadeMaxDiv));
                }
            }
        }
        return e;
    }

    // Gridless fallback (tiny planes < 32x18 or synthetic gridless records): M4 (mean, spread) pair law.
    if (sameSign && spreadPrev > kBlackSpreadP4 && spreadCur > kBlackSpreadP4 &&
        aMean * kFadeMaxDiv < spread && aSpread * kFadeMaxDiv < spread && aSpread * kFadeMinDiv >= spread) {
        const double g = double(spreadCur) / double(spreadPrev);
        if (std::fabs(1.0 - g) > kFadeRunMinGain) {
            const double black = (double(cur.mean) - g * double(prev.mean)) / (1.0 - g);
            if (black > kBlackMinP4 && black < kBlackMaxP4)
                e.fade = true;
        }
    }
    return e;
}

bool FoldFadeRun(const SourceStats::Record& prev, const SourceStats::Record& cur, const EventSignals& e, FadeRun& run,
                 double* frameKeep, const AlignedPairCache* preAligned)
{
    if (frameKeep)
        *frameKeep = 1.0;
    if (!FadeRunEndsAt(run, prev))
        run = FadeRun();

    const int64_t dMean = int64_t(cur.mean) - int64_t(prev.mean);
    const int64_t dP99 = int64_t(cur.p99) - int64_t(prev.p99);
    const uint32_t spreadPrev = prev.p99 > prev.p01 ? prev.p99 - prev.p01 : 0u;
    const uint32_t spreadCur = cur.p99 > cur.p01 ? cur.p99 - cur.p01 : 0u;
    const uint32_t spread = (std::max)(1u, (std::max)(spreadPrev, spreadCur));
    const int64_t dSpread = int64_t(spreadCur) - int64_t(spreadPrev);
    const int64_t aSpread = dSpread < 0 ? -dSpread : dSpread;
    const int64_t aMean = dMean < 0 ? -dMean : dMean;
    const int32_t dirP99 = dP99 > 0 ? 1 : dP99 < 0 ? -1 : 0;
    const bool hasGrid = prev.gridFound != 0 && cur.gridFound != 0;
    const bool activeFade = run.keep < 1.0 || run.fadePairs >= kFadeRunMinPairs;
    const int64_t contRef = int64_t((std::max)(run.refSpread, spread));

    // Hard-cut / flash protection: flash always resets.
    if (e.flash) {
        run = FadeRun();
        FadeRunEndAt(run, cur);
        return false;
    }

    // H2: compute validated matching black-bar active cell rect once per pair (full grid when absent/mismatched).
    Grid foldGp, foldGc;
    ActiveCellRect activeRect;
    if (hasGrid) {
        GridOf(prev, &foldGp);
        GridOf(cur, &foldGc);
        activeRect = UnionActiveCells(foldGp, foldGc);
    }
    const int ry0 = activeRect.y0 + kLocalRadius;
    const int ry1 = activeRect.y1 - kLocalRadius;
    const int rx0 = activeRect.x0 + kLocalRadius;
    const int rx1 = activeRect.x1 - kLocalRadius;

    // Helper: check spatial brightening consensus from flat-black origin cells -> cur cells.
    auto BlackOriginBrightening = [&]() -> bool {
        if (!hasGrid)
            return dirP99 > 0 && dSpread > 0;
        const double b0 = double(run.blackBaseMean) * kGridScale;
        int litCells = 0, sameSign = 0, oppSign = 0;
        for (int y = ry0; y < ry1; ++y)
            for (int x = rx0; x < rx1; ++x) {
                const double r0 = double(run.blackBaseCells[y * kGridW + x]) * kGridScale;
                const double c0 = double(cur.cells[y * kGridW + x]) * kGridScale;
                if ((std::max)(r0, c0) > b0 + double(kFadeMinSpread)) {
                    ++litCells;
                    const double delta = c0 - r0;
                    if (delta > kFadeCellStepEps)
                        ++sameSign;
                    else if (delta < -kFadeCellStepEps)
                        ++oppSign;
                }
            }
        return litCells > 0 &&
            double(sameSign) >= kFadeSpatialConsensus * double(sameSign + oppSign) &&
            double(sameSign) >= kFadeSpatialCoverage * double(litCells);
    };

    // Helper: check that prev -> cur is genuinely brightening across lit cells (rejects static 50/50 noise on dim shots
    // after a black->dim hard cut while still accepting sub-0.5-code fade-in steps from black).
    auto StepBrightening = [&](const double prevA[kGridH][kGridW], const double curA[kGridH][kGridW]) -> bool {
        double minC = double(kFadeNoBlack);
        for (int y = ry0; y < ry1; ++y)
            for (int x = rx0; x < rx1; ++x) {
                const double m = (std::min)(prevA[y][x], curA[y][x]);
                if (m < minC)
                    minC = m;
            }
        const double floor = (std::max)(double(run.blackBaseMean) * kGridScale, minC);
        int brightEps = 0, darkEps = 0, brightZero = 0, darkZero = 0;
        for (int y = ry0; y < ry1; ++y)
            for (int x = rx0; x < rx1; ++x) {
                if ((std::max)(prevA[y][x], curA[y][x]) > floor + double(kFadeMinSpread)) {
                    const double delta = curA[y][x] - prevA[y][x];
                    if (delta > kFadeCellStepEps)
                        ++brightEps;
                    else if (delta < -kFadeCellStepEps)
                        ++darkEps;
                    if (delta > 0.0)
                        ++brightZero;
                    else if (delta < 0.0)
                        ++darkZero;
                }
            }
        if (brightEps + darkEps > 0)
            return darkEps == 0 || double(brightEps) >= kFadeSpatialConsensus * double(brightEps + darkEps);
        return brightZero > 0 && double(brightZero) >= kFadeSpatialConsensus * double(brightZero + darkZero);
    };

    // Helper: check that lit cells of prev are darkening toward flat/near-flat black cur with zero brightening.
    // Requires litPrev > 0 so two consecutive flat-black frames (black hold) never trigger a collapse fade.
    auto CollapseToBlackOk = [&]() -> bool {
        if (!hasGrid)
            return spreadPrev > kBlackSpreadP4;
        const double bCur = double(cur.mean) * kGridScale;
        int litPrev = 0, darkZero = 0, brightEps = 0;
        for (int y = ry0; y < ry1; ++y)
            for (int x = rx0; x < rx1; ++x) {
                const double p0 = double(prev.cells[y * kGridW + x]) * kGridScale;
                const double c0 = double(cur.cells[y * kGridW + x]) * kGridScale;
                const double delta = c0 - p0;
                if (delta > kFadeCellStepEps)
                    ++brightEps;
                if (p0 > bCur + double(kFadeMinSpread)) {
                    ++litPrev;
                    if (delta < 0.0)
                        ++darkZero;
                }
            }
        return brightEps == 0 && litPrev > 0 && darkZero > 0;
    };

    if (e.cut) {
        int brightened = 0, darkened = 0;
        if (hasGrid)
            CountCellStepSignsInRect(prev.cells, cur.cells, activeRect, &brightened, &darkened);

        // (1) Active fade-out collapsing into flat/near-flat black, or continuing across near-black histogram quantization
        // (time-reversal symmetry with black-origin fade-in below; never triggers on a hard cut to a different dark shot).
        if (run.direction < 0 && activeFade && dMean < 0 && cur.mean < kBlackMeanMaxP4 &&
            aMean < kMaxFadeStepP4 && aMean * kFadeMaxDiv < contRef) {
            bool curFlatBlack = spreadCur <= kBlackSpreadP4;
            if (!curFlatBlack && hasGrid) {
                Grid gc;
                GridOf(cur, &gc);
                curFlatBlack = Flatness(gc) < kFlatF;
            }
            if (curFlatBlack && CollapseToBlackOk()) {
                ++run.pairs;
                run.refSpread = (std::max)(run.refSpread, spread);
                FadeRunEndAt(run, cur);
                const double fk = PairFadeKeep(prev, cur);
                if (frameKeep)
                    *frameKeep = fk;
                run.keep *= fk;
                ++run.fadePairs;
                return true;
            }
            if (hasGrid && aSpread < kMaxFadeStepP4) {
                GridFadeFit fadeOutFit;
                bool fromBase = false;
                if (run.baseGridValid) {
        const ActiveCellRect baseFitRect = [&]() -> ActiveCellRect {
            if (!run.baseBarRectValid)
                return activeRect;
            ActiveCellRect r;
            r.x0 = (std::max)(activeRect.x0, run.baseBarX0);
            r.y0 = (std::max)(activeRect.y0, run.baseBarY0);
            r.x1 = (std::min)(activeRect.x1, run.baseBarX1);
            r.y1 = (std::min)(activeRect.y1, run.baseBarY1);
            if (r.x1 - r.x0 < 2 * kLocalRadius + 2 || r.y1 - r.y0 < 2 * kLocalRadius + 2)
                return activeRect;
            return r;
        }();
                    if (IsFullGrid(baseFitRect)) {
                        fadeOutFit = FitGridFade(run.baseCells, cur.cells, kLocalRadius);
                    } else {
                        double baseG[kGridH][kGridW], curG[kGridH][kGridW], bA[kGridH][kGridW], cA[kGridH][kGridW];
                        double bvx = 0.0, bvy = 0.0;
                        LoadGridCodes(run.baseCells, baseG);
                        LoadGridCodes(cur.cells, curG);
                        AlignGridInRect(baseG, curG, kLocalRadius, baseFitRect, bA, cA, &bvx, &bvy);
                        fadeOutFit = FitGridFadeAlignedInRect(bA, cA, bvx, bvy, baseFitRect);
                    }
                    if (fadeOutFit.valid && fadeOutFit.dir < 0 &&
                        HighlightScalingConsistent(run.baseP99, cur.p99, fadeOutFit.gain, fadeOutFit.black, fadeOutFit.dir))
                        fromBase = true;
                    else
                        fadeOutFit = GridFadeFit();
                }
                if (!fadeOutFit.valid) {
                    double prevABuf[kGridH][kGridW], curABuf[kGridH][kGridW];
                    double svx = 0.0, svy = 0.0;
                    const double (*prevA)[kGridW] = prevABuf;
                    const double (*curA)[kGridW] = curABuf;
                    if (preAligned != nullptr && preAligned->valid) {
                        prevA = preAligned->prevAligned;
                        curA = preAligned->curAligned;
                        svx = preAligned->vx;
                        svy = preAligned->vy;
                    } else {
                        double prevG[kGridH][kGridW], curG[kGridH][kGridW];
                        LoadGridCodes(prev.cells, prevG);
                        LoadGridCodes(cur.cells, curG);
                        AlignGridInRect(prevG, curG, kShiftRadius, activeRect, prevABuf, curABuf, &svx, &svy);
                    }
                    const GridFadeFit adjOut = (preAligned != nullptr && preAligned->adjFitValid)
                        ? preAligned->adjFit
                        : FitGridFadeAlignedInRect(prevA, curA, svx, svy, activeRect);
                    if (adjOut.valid && adjOut.dir < 0 &&
                        HighlightScalingConsistent(prev.p99, cur.p99, adjOut.gain, adjOut.black, adjOut.dir))
                        fadeOutFit = adjOut;
                }
                if (fadeOutFit.valid) {
                    const double k = (fromBase ? run.anchorKeep : run.keep) * (std::min)(fadeOutFit.gain, 1.0 / fadeOutFit.gain);
                    if (k < run.keep) {
                        ++run.pairs;
                        run.refSpread = (std::max)(run.refSpread, spread);
                        FadeRunEndAt(run, cur);
                        if (frameKeep)
                            *frameKeep = run.keep > 0.0 ? k / run.keep : 0.0;
                        run.keep = k;
                        ++run.fadePairs;
                        return true;
                    }
                }
            }
        }

        // (2) Black-origin fade-in continuation across near-black histogram bin quantization.
        bool blackOriginContinue = false;
        GridFadeFit blackFit;
        if (run.blackOrigin && run.direction > 0 && run.pairs >= 1u && dMean > 0 &&
            aMean < kMaxFadeStepP4 && aSpread < kMaxFadeStepP4) {
            if (hasGrid) {
                double prevABuf[kGridH][kGridW], curABuf[kGridH][kGridW];
                double svx = 0.0, svy = 0.0;
                const double (*prevA)[kGridW] = prevABuf;
                const double (*curA)[kGridW] = curABuf;
                if (preAligned != nullptr && preAligned->valid) {
                    prevA = preAligned->prevAligned;
                    curA = preAligned->curAligned;
                    svx = preAligned->vx;
                    svy = preAligned->vy;
                } else {
                    double prevG[kGridH][kGridW], curG[kGridH][kGridW];
                    LoadGridCodes(prev.cells, prevG);
                    LoadGridCodes(cur.cells, curG);
                    AlignGridInRect(prevG, curG, kShiftRadius, activeRect, prevABuf, curABuf, &svx, &svy);
                }
                const bool stepUp = StepBrightening(prevA, curA);
                if (!run.baseGridValid && spreadPrev > kBlackSpreadP4) {
                    CopyCellsTo16(prev.cells, run.baseCells);
                    run.baseMean = prev.mean;
                    run.baseP99 = prev.p99;
                    run.baseGridValid = true;
                    run.baseBarRectValid = true;
                    run.baseBarX0 = activeRect.x0; run.baseBarY0 = activeRect.y0; run.baseBarX1 = activeRect.x1; run.baseBarY1 = activeRect.y1;
                    run.midGridValid = false;
                    run.cumVx = 0.0;
                    run.cumVy = 0.0;
                    run.anchorKeep = run.keep;
                }
                if (run.baseGridValid) {
        const ActiveCellRect baseFitRect = [&]() -> ActiveCellRect {
            if (!run.baseBarRectValid)
                return activeRect;
            ActiveCellRect r;
            r.x0 = (std::max)(activeRect.x0, run.baseBarX0);
            r.y0 = (std::max)(activeRect.y0, run.baseBarY0);
            r.x1 = (std::min)(activeRect.x1, run.baseBarX1);
            r.y1 = (std::min)(activeRect.y1, run.baseBarY1);
            if (r.x1 - r.x0 < 2 * kLocalRadius + 2 || r.y1 - r.y0 < 2 * kLocalRadius + 2)
                return activeRect;
            return r;
        }();
                    if (IsFullGrid(baseFitRect)) {
                        blackFit = FitGridFade(run.baseCells, cur.cells, kLocalRadius);
                    } else {
                        double baseG[kGridH][kGridW], curG[kGridH][kGridW], bA[kGridH][kGridW], cA[kGridH][kGridW];
                        double bvx = 0.0, bvy = 0.0;
                        LoadGridCodes(run.baseCells, baseG);
                        LoadGridCodes(cur.cells, curG);
                        AlignGridInRect(baseG, curG, kLocalRadius, baseFitRect, bA, cA, &bvx, &bvy);
                        blackFit = FitGridFadeAlignedInRect(bA, cA, bvx, bvy, baseFitRect);
                    }
                }
                if (!blackFit.valid && spreadPrev > kBlackSpreadP4) {
                    blackFit = (preAligned != nullptr && preAligned->adjFitValid)
                        ? preAligned->adjFit
                        : FitGridFadeAlignedInRect(prevA, curA, svx, svy, activeRect);
                }

                Grid gp, gc;
                GridOf(prev, &gp);
                GridOf(cur, &gc);
                const bool prevNearBlack = spreadPrev <= kBlackSpreadP4 || Flatness(gp) < kFlatF;
                const bool curNearBlack = spreadCur <= kBlackSpreadP4 && Flatness(gc) < kFlatF;
                if (blackFit.valid && blackFit.dir > 0 && stepUp) {
                    blackOriginContinue = true;
                } else if (prevNearBlack && curNearBlack && stepUp && cur.mean > prev.mean &&
                           prev.mean >= run.blackBaseMean && cur.p99 > run.blackBaseP99 &&
                           BlackOriginBrightening()) {
                    blackOriginContinue = true;
                }
            } else {
                blackOriginContinue = (dirP99 > 0 && dSpread > 0);
            }
        }
        if (blackOriginContinue) {
            ++run.pairs;
            run.refSpread = (std::max)(run.refSpread, spread);
            FadeRunEndAt(run, cur);
            double fk = PairFadeKeep(prev, cur);
            if (hasGrid && blackFit.valid) {
                const double k = run.anchorKeep * (std::min)(blackFit.gain, 1.0 / blackFit.gain);
                if (k < run.keep) {
                    fk = run.keep > 0.0 ? k / run.keep : 0.0;
                    run.keep = k;
                } else {
                    fk = 1.0;
                }
            } else {
                run.keep *= fk;
            }
            if (frameKeep)
                *frameKeep = fk;
            ++run.fadePairs;
            return true;
        }

        // Any other cut resets the run; optionally seed black-origin fade-in pair 1 (ALWAYS returns false on pair 1).
        const bool failedBlackOrigin = run.blackOrigin && run.direction > 0;
        run = FadeRun();
        if (!failedBlackOrigin && spreadPrev <= kBlackSpreadP4 && prev.mean < kBlackMeanMaxP4 && dMean > 0 && dP99 > 0 &&
            aMean < kMaxFadeStepP4 && aSpread < kMaxFadeStepP4 && (!hasGrid || darkened == 0)) {
            run.direction = 1;
            run.pairs = 1u;
            run.blackOrigin = true;
            run.baseMean = prev.mean;
            run.baseP99 = prev.p99;
            run.blackBaseMean = prev.mean;
            run.blackBaseP99 = prev.p99;
            run.refSpread = spread;
            if (hasGrid) {
                CopyCellsTo16(prev.cells, run.blackBaseCells);
                run.baseGridValid = false;
                run.baseBarRectValid = false;
            }
        }
        FadeRunEndAt(run, cur);
        return false;
    }

    if (dMean == 0 && dP99 == 0 && e.histDistance == 0) {
        FadeRunEndAt(run, cur);   // repeated record: hold run unchanged
        return false;
    }

    // ---- Grid path: 576-cell spatial affine fade law ----------------------------------------------------------------------
    if (hasGrid) {
        const int nInt = (ry1 - ry0) * (rx1 - rx0);
        const double kN = nInt > 0 ? double(nInt) : 1.0;

        // Motion-compensated adjacent step (prev -> cur) for run tracking and post-fade plateau detection.
        double prevAlignedBuf[kGridH][kGridW], curAlignedBuf[kGridH][kGridW];
        double stepVx = 0.0, stepVy = 0.0;
        const double (*prevAligned)[kGridW] = prevAlignedBuf;
        const double (*curAligned)[kGridW] = curAlignedBuf;
        if (preAligned != nullptr && preAligned->valid) {
            prevAligned = preAligned->prevAligned;
            curAligned = preAligned->curAligned;
            stepVx = preAligned->vx;
            stepVy = preAligned->vy;
        } else {
            double prevG[kGridH][kGridW], curG[kGridH][kGridW];
            LoadGridCodes(prev.cells, prevG);
            LoadGridCodes(cur.cells, curG);
            AlignGridGuardedInRect(prevG, curG, kShiftRadius, activeRect, prevAlignedBuf, curAlignedBuf, &stepVx, &stepVy);
        }
        double stepSum = 0.0;
        for (int y = ry0; y < ry1; ++y)
            for (int x = rx0; x < rx1; ++x)
                stepSum += curAligned[y][x] - prevAligned[y][x];
        const double stepMean = stepSum / kN;
        const int32_t stepDir = stepMean > 0.0 ? 1 : (stepMean < 0.0 ? -1 : (dMean > 0 ? 1 : (dMean < 0 ? -1 : 0)));

        // Whole-frame order-statistic step gain (prev -> cur): immune to single-tail clipped-p99 unclipping while
        // catching true abrupt whole-picture dips (>= 1/kFadeMaxDiv = 25%) and verifying step slope in StepStillMoving.
        constexpr int kIntN = (kGridH - 2 * kLocalRadius) * (kGridW - 2 * kLocalRadius);
        double pSorted[kIntN], cSorted[kIntN];
        int sIdx = 0;
        for (int y = ry0; y < ry1; ++y)
            for (int x = rx0; x < rx1; ++x) {
                pSorted[sIdx] = prevAligned[y][x];
                cSorted[sIdx] = curAligned[y][x];
                ++sIdx;
            }
        std::sort(pSorted, pSorted + sIdx);
        std::sort(cSorted, cSorted + sIdx);
        // Exclude a pinned ITU-R BT.709-6 studio-peak-white ceiling plateau (>= 235 - 1 code, prev & cur max
        // within kFadeCellStepEps) from stepAQ: when midtones darken while hard-clipped peak white stays pinned
        // at ceiling, the ceiling lever arm can otherwise force Cov(p, c) > Var(p) -> stepAQ > 1.0 despite every
        // unclipped pixel darkening. Unclipped flat-top scenes (< 234 codes) are never stripped.
        const bool topPinned = sIdx > 0 &&
            pSorted[sIdx - 1] >= kStudioPeakWhiteCodes - double(kFadeMinSpread) &&
            cSorted[sIdx - 1] >= kStudioPeakWhiteCodes - double(kFadeMinSpread) &&
            std::fabs(pSorted[sIdx - 1] - cSorted[sIdx - 1]) <= kFadeCellStepEps;
        int kEnd = sIdx;
        if (topPinned) {
            const double pCeil = pSorted[sIdx - 1] - double(kFadeMinSpread);
            const double cCeil = cSorted[sIdx - 1] - double(kFadeMinSpread);
            while (kEnd > 2 && pSorted[kEnd - 1] >= pCeil && cSorted[kEnd - 1] >= cCeil)
                --kEnd;
        }
        double sxQ = 0.0, syQ = 0.0;
        for (int k = 0; k < kEnd; ++k) {
            sxQ += pSorted[k];
            syQ += cSorted[k];
        }
        const double invEnd = 1.0 / double(kEnd);
        const double mxQ = sxQ * invEnd;
        const double myQ = syQ * invEnd;
        double stepSxxQ = 0.0, stepSxyQ = 0.0;
        for (int k = 0; k < kEnd; ++k) {
            const double dx = pSorted[k] - mxQ;
            stepSxxQ += dx * dx;
            stepSxyQ += dx * (cSorted[k] - myQ);
        }
        const double stepAQ = stepSxxQ > 1e-6 ? stepSxyQ / stepSxxQ : 1.0;
        const double stepGainDelta = std::fabs(1.0 - stepAQ);
        const bool seedGainJump = stepSxxQ > 1e-6 && stepGainDelta >= 1.0 / double(kFadeMaxDiv);
        // On an active fade-out (run.direction < 0), scale by run.keep (prev's level relative to run start) so
        // linear fade-out tails approaching black (e.g. 2/N -> 1/N -> 0) stay proportional to 1/N instead of
        // jumping relative to prev's tiny remaining contrast.
        const double contGainStep = run.direction < 0 ? (run.keep * stepGainDelta) : stepGainDelta;
        const bool contGainJump = stepSxxQ > 1e-6 && contGainStep >= 1.0 / double(kFadeMaxDiv);
        // Require BOTH raw spread jump AND whole-frame quantile contrast jump to flag an abrupt contrast dip:
        // 1% specular unclipping jumps only aSpread (not stepAQ), while fast clipped-white fade-outs jump only
        // stepAQ (while aSpread stays near zero), whereas true abrupt dips jump both.
        const bool contSpreadJump = (aSpread * kFadeMaxDiv >= contRef) && contGainJump;
        const bool seedSpreadJump = (aSpread * kFadeMaxDiv >= int64_t(spread)) && seedGainJump;

        const bool fromBlack = spreadPrev <= kBlackSpreadP4 && prev.mean < kBlackMeanMaxP4 &&
            dMean > 0 && dP99 > 0 && aMean < kMaxFadeStepP4 && aSpread < kMaxFadeStepP4;
        // Bounded near-black fade-in rise (e.g. frames k = 1..3 of a linear ramp after a failed black-origin reset,
        // where spreadPrev > 1 code yet aSpread / spread = 1/(k+1) >= 1/kFadeMaxDiv): exempt from relative jump guard.
        const bool nearBlackRise = prev.mean < kBlackMeanMaxP4 && dMean > 0 && dP99 > 0 && dSpread > 0 &&
            aMean < kMaxFadeStepP4 && aSpread < kMaxFadeStepP4;
        // Time-reversal dual for an active near-black fade-out collapsing into dark/black: exempt from contSpreadJump.
        const bool nearBlackFall = run.direction < 0 && run.fadePairs >= 1u &&
            prev.mean < kBlackMeanMaxP4 && cur.mean < kBlackMeanMaxP4 &&
            dMean < 0 && aMean < kMaxFadeStepP4 && aMean * kFadeMaxDiv < contRef;
        const bool jump = (aMean * kFadeMaxDiv >= contRef || (contSpreadJump && !nearBlackFall)) &&
            !(run.blackOrigin && dMean > 0 && aMean < kMaxFadeStepP4 && aSpread < kMaxFadeStepP4) && !nearBlackRise;
        const bool continues = run.direction != 0 && !jump && (stepDir == run.direction || stepDir == 0);

        if (!continues) {
            run = FadeRun();
            if (stepDir == 0 || (!(fromBlack || nearBlackRise) &&
                                 (aMean * kFadeMaxDiv >= int64_t(spread) || seedSpreadJump))) {
                FadeRunEndAt(run, cur);
                return false;
            }
            run.direction = stepDir;
            run.blackOrigin = fromBlack;
            run.baseMean = prev.mean;
            run.baseP99 = prev.p99;
            run.refSpread = spread;
            if (fromBlack) {
                run.blackBaseMean = prev.mean;
                run.blackBaseP99 = prev.p99;
                CopyCellsTo16(prev.cells, run.blackBaseCells);
                run.baseGridValid = false;
                run.baseBarRectValid = false;
            } else {
                CopyCellsTo16(prev.cells, run.baseCells);
                run.baseGridValid = true;
                run.baseBarRectValid = true;
                run.baseBarX0 = activeRect.x0; run.baseBarY0 = activeRect.y0; run.baseBarX1 = activeRect.x1; run.baseBarY1 = activeRect.y1;
            }
            run.cumVx = 0.0;
            run.cumVy = 0.0;
            run.anchorKeep = 1.0;
        }

        // If blackOrigin has emerged to non-flat prev, snapshot the first lit spatial anchor for OLS regression.
        if (run.blackOrigin && !run.baseGridValid && spreadPrev > kBlackSpreadP4) {
            CopyCellsTo16(prev.cells, run.baseCells);
            run.baseMean = prev.mean;
            run.baseP99 = prev.p99;
            run.baseGridValid = true;
            run.baseBarRectValid = true;
            run.baseBarX0 = activeRect.x0; run.baseBarY0 = activeRect.y0; run.baseBarX1 = activeRect.x1; run.baseBarY1 = activeRect.y1;
            run.midGridValid = false;
            run.cumVx = 0.0;
            run.cumVy = 0.0;
            run.anchorKeep = run.keep;
        }

        // Integrate per-frame camera displacement so baseCells stays inside the +-kLocalRadius alignment window during pans.
        bool midCapturedThisFrame = false;
        if (run.baseGridValid) {
            run.cumVx += stepVx;
            run.cumVy += stepVy;
            if (run.midGridValid) {
                run.midCumVx += stepVx;
                run.midCumVy += stepVy;
            }
            if ((std::max)(std::fabs(run.cumVx), std::fabs(run.cumVy)) > double(kLocalRadius)) {
                if (run.midGridValid) {
                    for (int i = 0; i < kGridW * kGridH; ++i)
                        run.baseCells[i] = run.midCells[i];
                    run.baseP99 = run.midP99; // baseMean is unused on the grid path (gridless fallback only)
                    run.anchorKeep = run.midAnchorKeep;
                    run.cumVx = run.midCumVx;
                    run.cumVy = run.midCumVy;
                    run.midGridValid = false;
                } else {
                    CopyCellsTo16(prev.cells, run.baseCells);
                    run.baseMean = prev.mean;
                    run.baseP99 = prev.p99;
                    run.anchorKeep = run.keep;
                    run.cumVx = stepVx;
                    run.cumVy = stepVy;
                }
            }
            if (!run.midGridValid && (std::max)(std::fabs(run.cumVx), std::fabs(run.cumVy)) >= double(kShiftRadius)) {
                CopyCellsTo16(cur.cells, run.midCells);
                run.midP99 = cur.p99;
                run.midGridValid = true;
                run.midAnchorKeep = run.keep;
                run.midCumVx = 0.0;
                run.midCumVy = 0.0;
                midCapturedThisFrame = true;
            }
        }

        ++run.pairs;
        run.refSpread = (std::max)(run.refSpread, spread);
        FadeRunEndAt(run, cur);

        if (run.pairs < kFadeRunMinPairs || stepDir != run.direction) {
            if (e.fade && stepDir == run.direction)
                ++run.fadePairs;
            return false;
        }

        // Helper: verify that the current motion-aligned step (prev -> cur) is still moving in run.direction
        // (D4: symmetric-noise Bayes likelihood-ratio strict majority on above-LSB cells + all-lit majority;
        //  D8: hoisted order-statistic OLS step slope must scale in run.direction).
        const bool stepSlopeOk = !(stepSxxQ > 1e-6) || (double(run.direction) * (stepAQ - 1.0) > 0.0);
        auto StepStillMoving = [&](double black) -> bool {
            const bool stationary = (stepVx == 0.0 && stepVy == 0.0);
            if (stationary) {
                if (dMean * int64_t(run.direction) <= 0)
                    return false;
            } else {
                if (!(stepMean * double(run.direction) > 0.0))
                    return false;
            }
            if (!stepSlopeOk)
                return false;

            double minC = double(kFadeNoBlack);
            for (int y = ry0; y < ry1; ++y)
                for (int x = rx0; x < rx1; ++x) {
                    const double m = (std::min)(prevAligned[y][x], curAligned[y][x]);
                    if (m < minC)
                        minC = m;
                }
            const double floor = (std::max)(black, minC);
            int sSameEps = 0, sOppEps = 0;
            int sSameZero = 0, sOppZero = 0;
            for (int y = ry0; y < ry1; ++y)
                for (int x = rx0; x < rx1; ++x) {
                    if ((std::max)(prevAligned[y][x], curAligned[y][x]) > floor + double(kFadeMinSpread)) {
                        const double delta = curAligned[y][x] - prevAligned[y][x];
                        if (double(run.direction) * delta > kFadeCellStepEps)
                            ++sSameEps;
                        else if (-double(run.direction) * delta > kFadeCellStepEps)
                            ++sOppEps;
                        if (double(run.direction) * delta > 0.0)
                            ++sSameZero;
                        else if (-double(run.direction) * delta > 0.0)
                            ++sOppZero;
                    }
                }
            // Guard sub-half-LSB plateaus against noise outliers without letting sub-LSB bilinear rounding noise
            // outvote genuine above-LSB cells when the aligned picture mean moved by > kFadeCellStepEps (0.5 code).
            if ((std::fabs(stepMean) <= kFadeCellStepEps || sSameEps + sOppEps == 0) && !(sSameZero > sOppZero))
                return false;

            // Fix #4: Exact 4x2 (7x7) macro-tile step consensus scoped to near-stationary full-grid holds
            // (|stepMean| <= kFadeCellStepEps AND |stepAQ - 1| <= kFadeScaleEps): cancels internal motion dipoles
            // during constant-gain holds while never blocking genuine multi-percent scaling steps.
            if (IsFullGrid(activeRect) && std::fabs(stepMean) <= kFadeCellStepEps && std::fabs(stepAQ - 1.0) <= double(kFadeScaleEps)) {
                constexpr int kTileCols = 4;
                constexpr int kTileRows = 2;
                constexpr int kTileSize = 7;
                constexpr int kNumTiles = kTileCols * kTileRows;
                constexpr double kTileArea = double(kTileSize * kTileSize);
                int tileSameZero = 0, tileOppZero = 0;
                for (int tr = 0; tr < kTileRows; ++tr) {
                    for (int tc = 0; tc < kTileCols; ++tc) {
                        double sumP = 0.0, sumC = 0.0;
                        const int y0 = kLocalRadius + tr * kTileSize;
                        const int x0 = kLocalRadius + tc * kTileSize;
                        for (int dy = 0; dy < kTileSize; ++dy)
                            for (int dx = 0; dx < kTileSize; ++dx) {
                                sumP += prevAligned[y0 + dy][x0 + dx];
                                sumC += curAligned[y0 + dy][x0 + dx];
                            }
                        const double prevTile = sumP / kTileArea;
                        const double curTile = sumC / kTileArea;
                        if ((std::max)(prevTile, curTile) > floor + double(kFadeMinSpread)) {
                            const double delta = curTile - prevTile;
                            if (double(run.direction) * delta > 0.0)
                                ++tileSameZero;
                            else if (-double(run.direction) * delta > 0.0)
                                ++tileOppZero;
                        }
                    }
                }
                if (tileSameZero + tileOppZero >= int(kFadeSpatialCoverage * double(kNumTiles)) &&
                    double(tileSameZero) < kFadeSpatialConsensus * double(tileSameZero + tileOppZero))
                    return false;
            }

            if (sSameEps + sOppEps > 0)
                return sSameEps > sOppEps;
            return double(sSameZero) >= kFadeSpatialConsensus * double(sSameZero + sOppZero);
        };

        // 1. Cumulative spatial affine fit: baseCells -> cur.cells (searchRadius = kLocalRadius = 2).
        // Align once (guarded against shifting off a stationary background), try rigid FitGridFadeAligned
        // with multiplicative footprint preservation. If the rigid fit fails or stalls from non-rigid OLS
        // attenuation bias (without an explicit FootprintPreserved rejection), fall back to FitMotionTolerantFade.
        bool cumFootprintRejected = false;
        if (run.baseGridValid) {
            double baseG[kGridH][kGridW], curG[kGridH][kGridW];
            double baseAligned[kGridH][kGridW], curBaseAligned[kGridH][kGridW];
            LoadGridCodes(run.baseCells, baseG);
            LoadGridCodes(cur.cells, curG);
            double cumFitVx = 0.0, cumFitVy = 0.0;
            AlignGridGuardedInRect(baseG, curG, kLocalRadius, activeRect, baseAligned, curBaseAligned, &cumFitVx, &cumFitVy);
            const GridFadeFit rigidFit = FitGridFadeAlignedInRect(baseAligned, curBaseAligned, cumFitVx, cumFitVy, activeRect);
            const bool rigidValidDir = rigidFit.valid && rigidFit.dir == run.direction;
            const bool rigidFootprintOk = rigidValidDir && FootprintPreservedInRect(baseAligned, curBaseAligned, rigidFit, activeRect);
            cumFootprintRejected = rigidValidDir && !rigidFootprintOk;

            auto TryAcceptCumFit = [&](const GridFadeFit& candidate) -> bool {
                if (!(candidate.valid && candidate.dir == run.direction))
                    return false;
                if (!HighlightScalingConsistent(run.baseP99, cur.p99, candidate.gain, candidate.black, candidate.dir))
                    return false;
                const double k = run.anchorKeep * (std::min)(candidate.gain, 1.0 / candidate.gain);
                if (!(k < run.keep))
                    return false;
                if (!StepStillMoving(candidate.black))
                    return false;
                if (frameKeep)
                    *frameKeep = run.keep > 0.0 ? k / run.keep : 0.0;
                run.keep = k;
                ++run.fadePairs;
                if (midCapturedThisFrame)
                    run.midAnchorKeep = run.keep;
                return true;
            };

            if (rigidFootprintOk && TryAcceptCumFit(rigidFit))
                return true;
            if (!cumFootprintRejected && IsFullGrid(activeRect)) {
                const GridFadeFit mtFit = FitMotionTolerantFade(baseAligned, curBaseAligned, cumFitVx, cumFitVy,
                                                                nearBlackFall, run.fadePairs >= 1u);
                if (TryAcceptCumFit(mtFit))
                    return true;
            }
        }

        // 2. Rolling adjacent re-anchor for fast pan + fade (prev.cells -> cur.cells, searchRadius = kShiftRadius = 1).
        // Do not allow an adjacent pair to bypass an explicit cumulative footprint-collapse veto.
        if (!cumFootprintRejected) {
            const GridFadeFit rigidAdj = (preAligned != nullptr && preAligned->adjFitValid)
                ? preAligned->adjFit
                : FitGridFadeAlignedInRect(prevAligned, curAligned, stepVx, stepVy, activeRect);
            const bool adjValidDir = rigidAdj.valid && rigidAdj.dir == run.direction;
            const bool adjFootprintOk = adjValidDir && FootprintPreservedInRect(prevAligned, curAligned, rigidAdj, activeRect);
            const bool adjFootprintRejected = adjValidDir && !adjFootprintOk;
            GridFadeFit adjFit = rigidAdj;
            bool adjOk = adjFootprintOk;
            if (!adjOk && !adjFootprintRejected && IsFullGrid(activeRect)) {
                adjFit = FitMotionTolerantFade(prevAligned, curAligned, stepVx, stepVy,
                                               nearBlackFall, run.fadePairs >= 1u);
                adjOk = adjFit.valid && adjFit.dir == run.direction;
            }
            if (adjOk && HighlightScalingConsistent(prev.p99, cur.p99, adjFit.gain, adjFit.black, adjFit.dir) &&
                StepStillMoving(adjFit.black)) {
                const double k = run.keep * (std::min)(adjFit.gain, 1.0 / adjFit.gain);
                if (k < run.keep) {
                    CopyCellsTo16(prev.cells, run.baseCells);
                    run.baseMean = prev.mean;
                    run.baseP99 = prev.p99;
                    run.baseGridValid = true;
                    run.baseBarRectValid = true;
                    run.baseBarX0 = activeRect.x0; run.baseBarY0 = activeRect.y0; run.baseBarX1 = activeRect.x1; run.baseBarY1 = activeRect.y1;
                    run.midGridValid = false;
                    run.cumVx = stepVx;
                    run.cumVy = stepVy;
                    run.anchorKeep = run.keep;
                    if (frameKeep)
                        *frameKeep = run.keep > 0.0 ? k / run.keep : 0.0;
                    run.keep = k;
                    ++run.fadePairs;
                    return true;
                }
            }
        }

        // 3. Black-origin near-black fade-in continuation while prev is near-flat and cur is still flat black (<= 1 code & < kFlatF).
        if (run.blackOrigin && run.direction > 0 && dMean > 0 && aMean < kMaxFadeStepP4 && aSpread < kMaxFadeStepP4) {
            Grid gp, gc;
            GridOf(prev, &gp);
            GridOf(cur, &gc);
            if ((spreadPrev <= kBlackSpreadP4 || Flatness(gp) < kFlatF) &&
                (spreadCur <= kBlackSpreadP4 && Flatness(gc) < kFlatF) &&
                cur.mean > prev.mean && prev.mean >= run.blackBaseMean && cur.p99 > run.blackBaseP99 &&
                StepBrightening(prevAligned, curAligned) && BlackOriginBrightening()) {
                const double fk = PairFadeKeep(prev, cur);
                if (frameKeep)
                    *frameKeep = fk;
                run.keep *= fk;
                ++run.fadePairs;
                return true;
            }
        }

        // 4. Active fade-out collapsing into flat/near-flat black without triggering e.cut (e.g. sparse title card on black).
        if (run.direction < 0 && activeFade && dMean < 0 && cur.mean < kBlackMeanMaxP4 &&
            aMean < kMaxFadeStepP4 && aMean * kFadeMaxDiv < contRef) {
            Grid gc;
            GridOf(cur, &gc);
            if ((spreadCur <= kBlackSpreadP4 || Flatness(gc) < kFlatF) && CollapseToBlackOk()) {
                const double fk = PairFadeKeep(prev, cur);
                if (frameKeep)
                    *frameKeep = fk;
                run.keep *= fk;
                ++run.fadePairs;
                return true;
            }
        }

        if (e.fade)
            ++run.fadePairs;
        return false;
    }

    // ---- Gridless fallback (planes < 32x18 or synthetic gridless records): v3 M4 linear fade-run law ----------------------
    const bool continues = run.direction != 0 && (dirP99 == run.direction || dirP99 == 0) &&
        aMean * kFadeMaxDiv < contRef;
    if (!continues) {
        run = FadeRun();
        if (dirP99 == 0 || aMean * kFadeMaxDiv >= int64_t(spread)) {
            FadeRunEndAt(run, cur);
            return false;
        }
        run.direction = dirP99;
        run.baseMean = prev.mean;
        run.baseP99 = prev.p99;
        run.refSpread = spread;
    }
    ++run.pairs;
    run.refSpread = (std::max)(run.refSpread, spread);
    FadeRunEndAt(run, cur);
    if (run.pairs < kFadeRunMinPairs || dirP99 != run.direction || dMean * run.direction <= 0)
        return false;
    const double m0 = double(run.baseMean), p0 = double(run.baseP99), m1 = double(cur.mean), p1 = double(cur.p99);
    const double den = (p0 - p1) - (m0 - m1);
    if (den == 0.0)
        return false;
    const double black = (m1 * p0 - m0 * p1) / den;
    if (!(black > kBlackMinP4 && black < kBlackMaxP4) || p0 <= black || m0 <= black)
        return false;
    const double gain = (p1 - black) / (p0 - black);
    const bool fade = std::fabs(1.0 - gain) > kFadeRunMinGain && (gain - 1.0) * double(run.direction) > 0.0 &&
        (m1 - m0) * double(run.direction) > 0.0;
    if (fade) {
        const double k = gain <= 0.0 ? 0.0 : (std::min)(gain, 1.0 / gain);
        if (k < run.keep) {
            if (frameKeep)
                *frameKeep = run.keep > 0.0 ? k / run.keep : 0.0;
            run.keep = k;
        }
        ++run.fadePairs;
    }
    return fade;
}

BlankVerdict BlankOf(const SourceStats::Record& rec)
{
    BlankVerdict out;
    if (rec.pixelCount == 0)
        return out;
    const uint32_t spread = rec.p99 > rec.p01 ? rec.p99 - rec.p01 : 0u;
    bool flat = spread <= kBlackSpreadP4;
    if (!flat && rec.gridFound != 0) {
        Grid g;
        GridOf(rec, &g);
        flat = Flatness(g) < kFlatF;
    }
    const bool black = flat && rec.mean <= kBlackMeanMaxP4;
    out.flat = flat;
    out.black = black;
    out.blank = flat;
    return out;
}

const double kVectorVetoMinTrust = kCutHistFrac;

bool ShouldVetoCut(const VectorVeto& v)
{
    return v.enabled && v.trusted && (v.trust < 0.0 || v.trust >= kVectorVetoMinTrust);
}

bool ApplyVectorVeto(bool cut, const VectorVeto& v)
{
    return ApplyVectorVeto(cut, v, nullptr);
}

bool ApplyVectorVeto(bool cut, const VectorVeto& v, bool* vetoedOut)
{
    const bool veto = cut && ShouldVetoCut(v);
    if (vetoedOut)
        *vetoedOut = veto;
    return veto ? false : cut;
}

bool ReadMemoVectorTrust(VpSkeleton::SkeletonMemo* memo, uint64_t seq)
{
    return ReadMemoVectorTrust(memo, seq, nullptr);
}

bool ReadMemoVectorTrust(VpSkeleton::SkeletonMemo* memo, uint64_t seq, double* trustOut)
{
    if (trustOut)
        *trustOut = 0.0;
    if (memo == nullptr || seq == 0u)
        return false;

    // 1. Prefer P7 camera fit (kP7CameraFit, CPU POD): validate complete CRD1/CRD2 wire payload
    // (derived from CameraRecordPool.h EncodeRecordPod field layout; CameraLinkCore.cpp is not in VideoProcessor-Lib).
    const VpSkeleton::AcquireResult p7 = memo->HasOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu)
        ? memo->Acquire(VpSkeleton::kP7CameraFit, seq, VpSkeleton::AcquireForm::Cpu)
        : memo->TryReadPublishedCpu(VpSkeleton::kP7CameraFit, seq);
    if (p7.Ok() && p7.cpu != nullptr && p7.cpuBytes >= sizeof(uint32_t))
    {
        CameraLink::detail::Reader r(p7.cpu, p7.cpuBytes);
        const uint32_t magic = r.Get<uint32_t>();
        const bool knownMagic = (magic == CameraLink::kRecordPodMagic || magic == CameraLink::kRecordPodMagicV3
            || magic == CameraLink::kRecordPodMagicV2 || magic == CameraLink::kRecordPodMagicV1);
        const size_t minTotal = (magic == CameraLink::kRecordPodMagic) ? 645u
            : (magic == CameraLink::kRecordPodMagicV3) ? 611u
            : (magic == CameraLink::kRecordPodMagicV2) ? 603u
            : 366u;
        if (r.ok && knownMagic && p7.cpuBytes >= minTotal)
        {
            const uint64_t recSeq = r.Get<uint64_t>();
            (void)r.Get<uint64_t>();
            const uint64_t recPairTo = r.Get<uint64_t>();
            (void)r.Get<double>();
            (void)r.Get<uint64_t>(); (void)r.Get<uint64_t>();
            const bool valid = r.Get<uint8_t>() != 0;
            const uint8_t mtype = r.Get<uint8_t>();
            const uint8_t reasonByte = r.Get<uint8_t>();
            (void)r.Get<uint8_t>();
            for (int i = 0; i < 9; ++i) (void)r.Get<double>();
            const uint8_t smoothedType = r.Get<uint8_t>();
            for (int i = 0; i < 9; ++i) (void)r.Get<double>();
            for (int i = 0; i < 4; ++i) (void)r.Get<double>();
            const double confidence = r.Get<double>();
            // Remaining CRD1 fields (CameraRecordPool.h:76-82 -> full 366 B CRD1 layout).
            for (int i = 0; i < 9; ++i) (void)r.Get<double>();
            (void)r.Get<uint8_t>();
            (void)r.Get<double>(); (void)r.Get<double>();
            (void)r.Get<uint32_t>(); (void)r.Get<uint32_t>(); (void)r.Get<int64_t>();
            for (int i = 0; i < 4; ++i) (void)r.Get<int32_t>();
            (void)r.Get<uint32_t>();
            bool enumsOk = mtype <= CameraLink::kRecordPodLastModelType
                && reasonByte <= CameraLink::kRecordPodLastReason
                && smoothedType <= CameraLink::kRecordPodLastModelType;
            // Full CRD2 tail (CameraRecordPool.h:84-103 -> full 603 B CRD2 layout).
            if (magic == CameraLink::kRecordPodMagic || magic == CameraLink::kRecordPodMagicV3 || magic == CameraLink::kRecordPodMagicV2)
            {
                (void)r.Get<uint8_t>(); (void)r.Get<uint8_t>(); (void)r.Get<uint32_t>();
                for (int i = 0; i < 10; ++i) (void)r.Get<double>();
                (void)r.Get<uint8_t>(); (void)r.Get<uint8_t>();
                const uint8_t objType = r.Get<uint8_t>();
                enumsOk = enumsOk && (objType <= CameraLink::kRecordPodLastModelType);
                for (int i = 0; i < 9; ++i) (void)r.Get<double>();
                (void)r.Get<uint32_t>();
                (void)r.Get<double>(); (void)r.Get<double>();
                for (int i = 0; i < 6; ++i) (void)r.Get<double>();
                (void)r.Get<double>();   // absThresholdPx
            }
            const bool seqMatch = (recPairTo == seq) || (recPairTo == 0u && recSeq == seq);
            if (r.ok && enumsOk && seqMatch)
            {
                const CameraModel::Reason reason = static_cast<CameraModel::Reason>(reasonByte);
                const bool ok = valid && CameraModel::ReasonUsable(reason)
                    && std::isfinite(confidence) && confidence >= kVectorVetoMinTrust;
                if (trustOut)
                    *trustOut = ok ? confidence : 0.0;
                return ok;
            }
        }
    }

    // 2. Fallback when P7 is absent: P2 vector-engine pair CPU form (kP2VectorPair, P2PairRecord).
    // Fast-path published CPU read (epoch-checked, non-mutating); only invoke Acquire for an
    // active, unreleased, non-ahead frame when an owner fill or lane source exists.
    VpSkeleton::AcquireResult p2 = memo->TryReadPublishedCpu(VpSkeleton::kP2VectorPair, seq);
    if (!p2.Ok() &&
        !memo->Released(seq) &&
        !memo->AheadOfSeal(seq) &&
        (memo->HasOwnerFill(VpSkeleton::kP2VectorPair, VpSkeleton::AcquireForm::Cpu) || memo->HasLaneSource()))
    {
        p2 = memo->Acquire(VpSkeleton::kP2VectorPair, seq, VpSkeleton::AcquireForm::Cpu);
    }
    if (p2.Ok() && p2.cpu != nullptr && p2.cpuBytes == VpMotion::kP2PairRecordBytes)
    {
        VpMotion::P2PairRecord rec;
        if (VpMotion::DecodeP2PairRecord(p2.cpu, p2.cpuBytes, rec) && rec.GlobalSet()
            && OpticalFlowTrust::GlobalUsable(rec.global[0]))
        {
            const bool bwdOk = OpticalFlowTrust::GlobalUsable(rec.global[1]);
            if (bwdOk)
            {
                const auto shareOf = [](float sigma) {
                    const double s = (1.05 - static_cast<double>(sigma)) / 1.5;
                    return (std::max)(0.0, (std::min)(1.0, s));
                };
                const double w = (std::min)(shareOf(rec.global[0][2]), shareOf(rec.global[1][2]));
                if (w >= kVectorVetoMinTrust)
                {
                    if (trustOut)
                        *trustOut = w;
                    return true;
                }
            }
        }
    }
    return false;
}

bool ResolveSceneVectorVeto(uint64_t seq, bool cut, bool (*trustReader)(uint64_t, double*),
                            VpSkeleton::SkeletonMemo* memo, bool* vetoedOut)
{
    if (vetoedOut)
        *vetoedOut = false;
    if (!cut)
        return false;
    double trust = -1.0;
    bool trusted = false;
    if (trustReader != nullptr)
        trusted = trustReader(seq, &trust);
    else if (memo != nullptr)
        trusted = ReadMemoVectorTrust(memo, seq, &trust);
    VectorVeto vv;
    vv.enabled = true;
    vv.trusted = trusted;
    vv.trust = trust;
    return ApplyVectorVeto(cut, vv, vetoedOut);
}

static ActiveCellRect UnionActiveCells(const Grid& a, const Grid& b)
{
    ActiveCellRect r;
    // S1 (F1): only mask bars on a pair when BOTH frames carry validated black bars with matching edges
    // (leaving >= 50% of the grid). Format changes (e.g. 2.39 -> 1.78 or 2.39 -> 4:3) and single-frame
    // dark scenes fall back to the full grid so bars against picture still count as change.
    if (!a.rectFound || !b.rectFound)
        return r;
    if (!SourceStats::BarCellRectsMatch(a.cellX0, a.cellY0, a.cellX1, a.cellY1,
                                        b.cellX0, b.cellY0, b.cellX1, b.cellY1))
        return r;
    const int x0 = (std::min)(a.cellX0, b.cellX0);
    const int y0 = (std::min)(a.cellY0, b.cellY0);
    const int x1 = (std::max)(a.cellX1, b.cellX1);
    const int y1 = (std::max)(a.cellY1, b.cellY1);
    const int unionCells = (x1 - x0) * (y1 - y0);
    if (x0 >= 0 && y0 >= 0 && x1 <= kGridW && y1 <= kGridH &&
        (x1 - x0) >= (2 * kLocalRadius + 2) && (y1 - y0) >= (2 * kLocalRadius + 2) &&
        unionCells * 2 >= kGridW * kGridH)
    {
        r.x0 = x0;
        r.y0 = y0;
        r.x1 = x1;
        r.y1 = y1;
    }
    return r;
}

void GridOf(const SourceStats::Record& r, Grid* out)
{
    out->valid = r.gridFound != 0;
    out->rectFound = false;
    out->cellX0 = 0;
    out->cellY0 = 0;
    out->cellX1 = kGridW;
    out->cellY1 = kGridH;
    out->activeAreaShare = 1.0;
    if (SourceStats::IsValidBarRect(r))
    {
        // S1 (F1): map validated P4 black-bar active rectangle onto the 32x18 grid, excluding any cell
        // wholly or partially inside a bar, and requiring >= 50% of the 32x18 grid cells to remain active.
        const int cx0 = int((uint64_t(r.rectX0) * uint64_t(kGridW) + r.halfWidth - 1u) / r.halfWidth);
        const int cy0 = int((uint64_t(r.rectY0) * uint64_t(kGridH) + r.halfHeight - 1u) / r.halfHeight);
        const int cx1 = int((uint64_t(r.rectX1) * uint64_t(kGridW)) / r.halfWidth);
        const int cy1 = int((uint64_t(r.rectY1) * uint64_t(kGridH)) / r.halfHeight);
        const int activeCells = (cx1 > cx0 && cy1 > cy0) ? ((cx1 - cx0) * (cy1 - cy0)) : 0;
        if (cx0 >= 0 && cy0 >= 0 && cx1 <= kGridW && cy1 <= kGridH &&
            (cx1 - cx0) >= (2 * kLocalRadius + 2) && (cy1 - cy0) >= (2 * kLocalRadius + 2) &&
            activeCells * 2 >= kGridW * kGridH)
        {
            out->rectFound = true;
            out->cellX0 = cx0;
            out->cellY0 = cy0;
            out->cellX1 = cx1;
            out->cellY1 = cy1;
            const double totalArea = double(uint64_t(r.halfWidth) * uint64_t(r.halfHeight));
            const double activeArea = double(uint64_t(r.rectX1 - r.rectX0) * uint64_t(r.rectY1 - r.rectY0));
            out->activeAreaShare = totalArea > 0.0 ? (std::max)(0.5, (std::min)(1.0, activeArea / totalArea)) : 1.0;
        }
    }
    for (int y = 0; y < kGridH; ++y)
        for (int x = 0; x < kGridW; ++x)
            out->g[y][x] = double(r.cells[y * kGridW + x]) * kGridScale;
    double total = 0.0;
    for (uint32_t i = 0; i < SourceStats::kHistBins; ++i)
        total += double(r.hist[i]);
    const double inv = total > 0.0 ? 1.0 / total : 0.0;
    for (uint32_t i = 0; i < SourceStats::kHistBins; ++i)
        out->hn[i] = double(r.hist[i]) * inv;
}

double MeanCellDifference(const Grid& a, const Grid& b)
{
    const ActiveCellRect r = UnionActiveCells(a, b);
    double s = 0.0;
    int n = 0;
    for (int y = r.y0; y < r.y1; ++y)
        for (int x = r.x0; x < r.x1; ++x) {
            s += std::fabs(a.g[y][x] - b.g[y][x]);
            ++n;
        }
    return n > 0 ? s / double(n) : 0.0;
}

double HistHalfL1(const Grid& a, const Grid& b)
{
    double s = 0.0;
    for (uint32_t i = 0; i < SourceStats::kHistBins; ++i)
        s += std::fabs(a.hn[i] - b.hn[i]);
    const double raw = 0.5 * s;
    // S1 (F1): static identical black bars cancel out in |a.hn - b.hn|, diluting full-frame HalfL1
    // by the active picture share p (in [0.5, 1.0]). Rescale by 1/p when matching bars are validated.
    const ActiveCellRect r = UnionActiveCells(a, b);
    if (r.x0 > 0 || r.y0 > 0 || r.x1 < kGridW || r.y1 < kGridH)
    {
        const double share = (std::max)(0.5, (std::min)(1.0, (std::max)(a.activeAreaShare, b.activeAreaShare)));
        return (std::min)(1.0, raw / share);
    }
    return raw;
}

void LocalResidual(const Grid& prev, const Grid& cur, double* residual, double* gain)
{
    const ActiveCellRect r = UnionActiveCells(prev, cur);
    const double n = double((r.y1 - r.y0) * (r.x1 - r.x0));
    double sx = 0.0, sy = 0.0;
    for (int y = r.y0; y < r.y1; ++y)
        for (int x = r.x0; x < r.x1; ++x) {
            sx += prev.g[y][x];
            sy += cur.g[y][x];
        }
    const double mx = n > 0.0 ? sx / n : 0.0, my = n > 0.0 ? sy / n : 0.0;
    double sxx = 0.0, sxy = 0.0;
    for (int y = r.y0; y < r.y1; ++y)
        for (int x = r.x0; x < r.x1; ++x) {
            const double dx = prev.g[y][x] - mx;
            sxx += dx * dx;
            sxy += dx * (cur.g[y][x] - my);
        }
    const double a = sxx > 1e-12 ? sxy / sxx : 0.0;
    const double c = my - a * mx;
    double s = 0.0;
    int innerCount = 0;
    for (int y = r.y0 + kLocalRadius; y < r.y1 - kLocalRadius; ++y)
        for (int x = r.x0 + kLocalRadius; x < r.x1 - kLocalRadius; ++x) {
            double best = 1e9;
            for (int dy = -kLocalRadius; dy <= kLocalRadius; ++dy)
                for (int dx = -kLocalRadius; dx <= kLocalRadius; ++dx) {
                    const double d = std::fabs(cur.g[y][x] - (a * prev.g[y + dy][x + dx] + c));
                    if (d < best)
                        best = d;
                }
            s += best;
            ++innerCount;
        }
    *residual = innerCount > 0 ? s / double(innerCount) : 0.0;
    *gain = sxx > 1e-12 ? a : 1.0;
}

void GradientsOf(const Grid& a, Gradients* out)
{
    double lg[kGridH][kGridW];
    for (int y = 0; y < kGridH; ++y)
        for (int x = 0; x < kGridW; ++x)
            lg[y][x] = std::log(a.g[y][x] + kLogOffset);
    for (int y = 0; y < kGridH; ++y)
        for (int x = 0; x + 1 < kGridW; ++x)
            out->h[y][x] = lg[y][x + 1] - lg[y][x];
    for (int y = 0; y + 1 < kGridH; ++y)
        for (int x = 0; x < kGridW; ++x)
            out->v[y][x] = lg[y + 1][x] - lg[y][x];
}

double Flatness(const Grid& a)
{
    Gradients d;
    GradientsOf(a, &d);
    const int x0 = a.rectFound ? a.cellX0 : 0;
    const int y0 = a.rectFound ? a.cellY0 : 0;
    const int x1 = a.rectFound ? a.cellX1 : kGridW;
    const int y1 = a.rectFound ? a.cellY1 : kGridH;
    double s = 0.0;
    int count = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x + 1 < x1; ++x) {
            s += d.h[y][x] * d.h[y][x];
            ++count;
        }
    for (int y = y0; y + 1 < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            s += d.v[y][x] * d.v[y][x];
            ++count;
        }
    return count > 0 ? std::sqrt(s / double(count)) : 0.0;
}

double BilinearGrid(const double g[kGridH][kGridW], double y, double x)
{
    const double cy = (std::min)(double(kGridH - 1), (std::max)(0.0, y));
    const double cx = (std::min)(double(kGridW - 1), (std::max)(0.0, x));
    const int y0 = int(std::floor(cy));
    const int x0 = int(std::floor(cx));
    const int y1 = (std::min)(y0 + 1, kGridH - 1);
    const int x1 = (std::min)(x0 + 1, kGridW - 1);
    const double fy = cy - double(y0);
    const double fx = cx - double(x0);
    const double top = g[y0][x0] * (1.0 - fx) + g[y0][x1] * fx;
    const double bot = g[y1][x0] * (1.0 - fx) + g[y1][x1] * fx;
    return top * (1.0 - fy) + bot * fy;
}

static void CountCellStepSignsInRect(const uint32_t* prevCells, const uint32_t* curCells,
                                     const ActiveCellRect& rect, int* outBrightened, int* outDarkened)
{
    if (IsFullGrid(rect)) {
        CountCellStepSigns(prevCells, curCells, outBrightened, outDarkened);
        return;
    }
    constexpr int R = kLocalRadius;
    const int y0 = rect.y0 + R;
    const int y1 = rect.y1 - R;
    const int x0 = rect.x0 + R;
    const int x1 = rect.x1 - R;
    int brightened = 0, darkened = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const double delta = (double(curCells[y * kGridW + x]) - double(prevCells[y * kGridW + x])) * kGridScale;
            if (delta > kFadeCellStepEps)
                ++brightened;
            else if (delta < -kFadeCellStepEps)
                ++darkened;
        }
    *outBrightened = brightened;
    *outDarkened = darkened;
}

void CountCellStepSigns(const uint32_t* prevCells, const uint32_t* curCells, int* outBrightened, int* outDarkened)
{
    constexpr int R = kLocalRadius;
    int brightened = 0, darkened = 0;
    for (int y = R; y < kGridH - R; ++y)
        for (int x = R; x < kGridW - R; ++x) {
            const double delta = (double(curCells[y * kGridW + x]) - double(prevCells[y * kGridW + x])) * kGridScale;
            if (delta > kFadeCellStepEps)
                ++brightened;
            else if (delta < -kFadeCellStepEps)
                ++darkened;
        }
    *outBrightened = brightened;
    *outDarkened = darkened;
}

uint32_t HistDistance(const SourceStats::Record& a, const SourceStats::Record& b)
{
    const double na = a.pixelCount > 0 ? double(a.pixelCount) : 1.0;
    const double nb = b.pixelCount > 0 ? double(b.pixelCount) : 1.0;
    const double frac = SourceStats::HalfL1Distance<double>(a.hist, b.hist, SourceStats::kHistBins, na, nb);   // 0..1
    const double v = frac * 65535.0 + 0.5;
    return v >= 65535.0 ? 65535u : uint32_t(v);
}

static double ShiftedCorrelationMasked(const Gradients& p, const Gradients& c, int sy, int sx, const ActiveCellRect& rect)
{
    struct Sums {
        double sa = 0.0, sb = 0.0, saa = 0.0, sbb = 0.0, sab = 0.0, n = 0.0;
        void Add(double va, double vb)
        {
            sa += va;
            sb += vb;
            saa += va * va;
            sbb += vb * vb;
            sab += va * vb;
            n += 1.0;
        }
    };
    Sums hs, vs;
    const int py0 = sy > 0 ? sy : 0, cy0 = sy < 0 ? -sy : 0;
    const int px0 = sx > 0 ? sx : 0, cx0 = sx < 0 ? -sx : 0;
    const int ay = sy < 0 ? -sy : sy, ax = sx < 0 ? -sx : sx;
    for (int y = 0; y < kGridH - ay; ++y) {
        const int py = py0 + y, cy = cy0 + y;
        if (py < rect.y0 || py >= rect.y1 || cy < rect.y0 || cy >= rect.y1)
            continue;
        for (int x = 0; x < kGridW - 1 - ax; ++x) {
            const int px = px0 + x, cx = cx0 + x;
            if (px < rect.x0 || px + 1 >= rect.x1 || cx < rect.x0 || cx + 1 >= rect.x1)
                continue;
            hs.Add(p.h[py][px], c.h[cy][cx]);
        }
    }
    for (int y = 0; y < kGridH - 1 - ay; ++y) {
        const int py = py0 + y, cy = cy0 + y;
        if (py < rect.y0 || py + 1 >= rect.y1 || cy < rect.y0 || cy + 1 >= rect.y1)
            continue;
        for (int x = 0; x < kGridW - ax; ++x) {
            const int px = px0 + x, cx = cx0 + x;
            if (px < rect.x0 || px >= rect.x1 || cx < rect.x0 || cx >= rect.x1)
                continue;
            vs.Add(p.v[py][px], c.v[cy][cx]);
        }
    }
    double va = 0.0, vb = 0.0, cov = 0.0;
    const Sums* parts[2] = { &hs, &vs };
    for (const Sums* s : parts) {
        if (s->n <= 0.0)
            continue;
        va += s->saa - s->sa * s->sa / s->n;
        vb += s->sbb - s->sb * s->sb / s->n;
        cov += s->sab - s->sa * s->sb / s->n;
    }
    const double d = std::sqrt((va > 0.0 ? va : 0.0) * (vb > 0.0 ? vb : 0.0));
    return d > 1e-12 ? cov / d : 0.0;
}

double ShiftedCorrelation(const Gradients& p, const Gradients& c, int sy, int sx)
{
    return ShiftedCorrelationMasked(p, c, sy, sx, ActiveCellRect{ 0, 0, kGridW, kGridH });
}

double StructureCorrelation(const Grid& prev, const Grid& cur)
{
    Gradients p, c;
    GradientsOf(prev, &p);
    GradientsOf(cur, &c);
    const ActiveCellRect rect = UnionActiveCells(prev, cur);
    double best = -1.0;
    for (int sy = -kShiftRadius; sy <= kShiftRadius; ++sy)
        for (int sx = -kShiftRadius; sx <= kShiftRadius; ++sx) {
            const double r = ShiftedCorrelationMasked(p, c, sy, sx, rect);
            if (r > best)
                best = r;
        }
    return best;
}

PairScore ScorePair(const Grid& prev, const Grid& cur)
{
    PairScore s;
    LocalResidual(prev, cur, &s.L, &s.A);
    s.G = MeanCellDifference(prev, cur);
    s.H = HistHalfL1(prev, cur);
    s.S = StructureCorrelation(prev, cur);
    return s;
}

void CutTracker::Reset()
{
    count_ = 0;
    hasPending_ = false;
    preFadeAnchor_ = Entry();
    hasPreFadeAnchor_ = false;
    inFadeOrBlack_ = false;
    fadeBoundariesCompleted_ = 0;
}

bool CutTracker::IsBlankOrFlat(const Entry& e)
{
    return e.flat || e.blank.blank || e.blank.black || e.blank.flat;
}

EventSignals CutTracker::PairEventsOf(const Entry& prev, const Entry& cur,
    PairEventsResolver resolver, void* resolverCtx)
{
    if (cur.hasPairEvents && cur.pairEventsPrevSeq == prev.seq)
        return cur.pairEvents;
    const uint64_t span = (cur.seq > prev.seq && cur.seq != prev.seq + 1u) ? (cur.seq - prev.seq) : 0u;
    const EventSignals e = resolver != nullptr
        ? resolver(resolverCtx, prev.seq, prev.rec, cur.seq, cur.rec)
        : ClassifyEvents(prev.rec, cur.rec, false, false, nullptr, span);
    cur.pairEvents = e;
    cur.pairEventsPrevSeq = prev.seq;
    cur.hasPairEvents = true;
    return e;
}

static bool IsFullGrid(const ActiveCellRect& r)
{
    return r.x0 == 0 && r.y0 == 0 && r.x1 == kGridW && r.y1 == kGridH;
}

static double SampleHoistedClampedInRect(const double g[kGridH][kGridW], int y, int x,
                                         const HoistedBilinear& hb, const ActiveCellRect& rect)
{
    const int y0 = (std::min)(rect.y1 - 1, (std::max)(rect.y0, y + hb.oy0));
    const int x0 = (std::min)(rect.x1 - 1, (std::max)(rect.x0, x + hb.ox0));
    if (hb.exactInt)
        return g[y0][x0];
    const int y1 = (std::min)(rect.y1 - 1, (std::max)(rect.y0, y + hb.oy1));
    const int x1 = (std::min)(rect.x1 - 1, (std::max)(rect.x0, x + hb.ox1));
    return hb.w00 * g[y0][x0] + hb.w01 * g[y0][x1]
         + hb.w10 * g[y1][x0] + hb.w11 * g[y1][x1];
}

static bool BackgroundIsStationaryAtZeroShiftInRect(const double ref[kGridH][kGridW],
                                                    const double cur[kGridH][kGridW],
                                                    const ActiveCellRect& rect)
{
    const int y0 = rect.y0 + kLocalRadius;
    const int y1 = rect.y1 - kLocalRadius;
    const int x0 = rect.x0 + kLocalRadius;
    const int x1 = rect.x1 - kLocalRadius;
    if (y1 <= y0 || x1 <= x0)
        return false;
    double minCell = double(kFadeNoBlack);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const double m = (std::min)(ref[y][x], cur[y][x]);
            if (m < minCell)
                minCell = m;
        }
    int unshiftedLit = 0, stationaryLit = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            if ((std::max)(ref[y][x], cur[y][x]) > minCell + double(kFadeMinSpread)) {
                ++unshiftedLit;
                if (std::fabs(cur[y][x] - ref[y][x]) <= kFadeCellStepEps)
                    ++stationaryLit;
            }
        }
    return unshiftedLit > 0 && double(stationaryLit) >= kFadeSpatialCoverage * double(unshiftedLit);
}

static void AlignGridInRect(const double ref[kGridH][kGridW], const double cur[kGridH][kGridW],
                            int searchRadius, const ActiveCellRect& rect,
                            double refAligned[kGridH][kGridW], double curAligned[kGridH][kGridW],
                            double* outVx, double* outVy)
{
    if (IsFullGrid(rect)) {
        AlignGrid(ref, cur, searchRadius, refAligned, curAligned, outVx, outVy);
        return;
    }
    constexpr int R = kLocalRadius;
    const int y0 = rect.y0 + R;
    const int y1 = rect.y1 - R;
    const int x0 = rect.x0 + R;
    const int x1 = rect.x1 - R;
    if (y1 <= y0 || x1 <= x0) {
        if (outVx) *outVx = 0.0;
        if (outVy) *outVy = 0.0;
        return;
    }
    const int nInt = (y1 - y0) * (x1 - x0);
    const double kN = double(nInt);
    const int rad = (std::min)(searchRadius, R);

    double sySum = 0.0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x)
            sySum += cur[y][x];
    const double my = sySum / kN;
    double curCentered[kGridH][kGridW];
    double syy = 0.0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const double dy = cur[y][x] - my;
            curCentered[y][x] = dy;
            syy += dy * dy;
        }

    constexpr double kAlignCorrDenomEps = 1e-12;
    auto evalShift = [&](int sy, int sx, double* outA, double* outC, double* outSxx, double* outCorr) {
        double sxSum = 0.0;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
                sxSum += ref[y + sy][x + sx];
        const double mx = sxSum / kN;
        double sxx = 0.0, sxy = 0.0;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                const double dx = ref[y + sy][x + sx] - mx;
                sxx += dx * dx;
                sxy += dx * curCentered[y][x];
            }
        const double a = sxx > 1e-6 ? sxy / sxx : 0.0;
        const double c = my - a * mx;
        const double den = std::sqrt((sxx > 0.0 ? sxx : 0.0) * (syy > 0.0 ? syy : 0.0));
        *outA = a;
        *outC = c;
        *outSxx = sxx;
        *outCorr = den > kAlignCorrDenomEps ? sxy / den : 0.0;
    };

    auto evalEFade = [&](int sy, int sx, double a, double c) -> double {
        double ef = 0.0;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
                ef += std::fabs(cur[y][x] - (a * ref[y + sy][x + sx] + c));
        return ef / kN;
    };

    double a0 = 0.0, c0 = 0.0, sxx0 = 0.0, corr0 = 0.0;
    evalShift(0, 0, &a0, &c0, &sxx0, &corr0);
    const double eFade0 = evalEFade(0, 0, a0, c0);

    int bestSy = 0, bestSx = 0;
    double bestA = a0, bestC = c0, bestSxx = sxx0, bestCorr = corr0, bestEFade = eFade0;
    if (sxx0 > 1e-6) {
        for (int sy = -rad; sy <= rad; ++sy)
            for (int sx = -rad; sx <= rad; ++sx) {
                if (sy == 0 && sx == 0)
                    continue;
                double a = 0.0, c = 0.0, sxx = 0.0, corr = 0.0;
                evalShift(sy, sx, &a, &c, &sxx, &corr);
                if (!(sxx > 1e-6) || !(corr > bestCorr))
                    continue;
                const double eFade = evalEFade(sy, sx, a, c);
                if (eFade < eFade0 - kFadeCellStepEps || eFade < kFadeResidualReduction * eFade0 ||
                    (1.0 - corr) < kFadeResidualReduction * (1.0 - corr0)) {
                    bestCorr = corr;
                    bestSy = sy;
                    bestSx = sx;
                    bestA = a;
                    bestC = c;
                    bestSxx = sxx;
                    bestEFade = eFade;
                }
            }
    }

    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            refAligned[y][x] = ref[y + bestSy][x + bestSx];
            curAligned[y][x] = cur[y][x];
        }

    double fx = 0.0, fy = 0.0;
    double curA = bestA, curC = bestC, curSxx = bestSxx, curEFade = bestEFade, curCorr = bestCorr;
    double candRef[kGridH][kGridW], candCur[kGridH][kGridW];
    constexpr int kAlignMaxIters = 4;
    for (int iter = 0; iter < kAlignMaxIters; ++iter) {
        const double a = curA;
        const double c = curC;
        if (!(curSxx > 1e-6) || !(a > 1e-6))
            break;
        const double hfy = 0.5 * fy;
        const double hfx = 0.5 * fx;
        const HoistedBilinear hbRefXp = MakeHoistedBilinear(double(bestSy) + hfy, double(bestSx) + hfx + 0.5);
        const HoistedBilinear hbRefXm = MakeHoistedBilinear(double(bestSy) + hfy, double(bestSx) + hfx - 0.5);
        const HoistedBilinear hbRefYp = MakeHoistedBilinear(double(bestSy) + hfy + 0.5, double(bestSx) + hfx);
        const HoistedBilinear hbRefYm = MakeHoistedBilinear(double(bestSy) + hfy - 0.5, double(bestSx) + hfx);
        const HoistedBilinear hbCurXp = MakeHoistedBilinear(-hfy, -hfx + 0.5);
        const HoistedBilinear hbCurXm = MakeHoistedBilinear(-hfy, -hfx - 0.5);
        const HoistedBilinear hbCurYp = MakeHoistedBilinear(-hfy + 0.5, -hfx);
        const HoistedBilinear hbCurYm = MakeHoistedBilinear(-hfy - 0.5, -hfx);

        double jxArr[kGridH][kGridW], jyArr[kGridH][kGridW];
        double sumJx = 0.0, sumJy = 0.0;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                const double rgx = SampleHoistedClampedInRect(ref, y, x, hbRefXp, rect) - SampleHoistedClampedInRect(ref, y, x, hbRefXm, rect);
                const double rgy = SampleHoistedClampedInRect(ref, y, x, hbRefYp, rect) - SampleHoistedClampedInRect(ref, y, x, hbRefYm, rect);
                const double cgx = SampleHoistedClampedInRect(cur, y, x, hbCurXp, rect) - SampleHoistedClampedInRect(cur, y, x, hbCurXm, rect);
                const double cgy = SampleHoistedClampedInRect(cur, y, x, hbCurYp, rect) - SampleHoistedClampedInRect(cur, y, x, hbCurYm, rect);
                const double jx = 0.5 * (a * rgx + cgx);
                const double jy = 0.5 * (a * rgy + cgy);
                jxArr[y][x] = jx;
                jyArr[y][x] = jy;
                sumJx += jx;
                sumJy += jy;
            }
        const double meanJx = sumJx / kN;
        const double meanJy = sumJy / kN;

        double h11 = 0.0, h12 = 0.0, h22 = 0.0, b1 = 0.0, b2 = 0.0;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                const double jx = jxArr[y][x] - meanJx;
                const double jy = jyArr[y][x] - meanJy;
                const double res = curAligned[y][x] - (a * refAligned[y][x] + c);
                h11 += jx * jx;
                h12 += jx * jy;
                h22 += jy * jy;
                b1 += jx * res;
                b2 += jy * res;
            }

        double du = 0.0, dv = 0.0;
        const double trace = h11 + h22;
        const double det = h11 * h22 - h12 * h12;
        if (det > 1e-6 * trace * trace && trace > 1e-6) {
            du = (h22 * b1 - h12 * b2) / det;
            dv = (h11 * b2 - h12 * b1) / det;
        } else if (h11 > 1e-6 && h11 >= h22) {
            du = b1 / h11;
        } else if (h22 > 1e-6) {
            dv = b2 / h22;
        } else {
            break;
        }

        const double minFx = (std::max)(-double(R) - double(bestSx), -0.5);
        const double maxFx = (std::min)(double(R) - double(bestSx), 0.5);
        const double minFy = (std::max)(-double(R) - double(bestSy), -0.5);
        const double maxFy = (std::min)(double(R) - double(bestSy), 0.5);
        const double nfx = (std::min)(maxFx, (std::max)(minFx, fx + du));
        const double nfy = (std::min)(maxFy, (std::max)(minFy, fy + dv));
        constexpr double kAlignSubpixelConvergeEps = 1e-4;
        if (std::fabs(nfx - fx) < kAlignSubpixelConvergeEps && std::fabs(nfy - fy) < kAlignSubpixelConvergeEps)
            break;

        const double nhfy = 0.5 * nfy;
        const double nhfx = 0.5 * nfx;
        const HoistedBilinear hbRef = MakeHoistedBilinear(double(bestSy) + nhfy, double(bestSx) + nhfx);
        const HoistedBilinear hbCur = MakeHoistedBilinear(-nhfy, -nhfx);
        double sxSum = 0.0, sySum2 = 0.0;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                const double rv = SampleHoistedClampedInRect(ref, y, x, hbRef, rect);
                const double cv = SampleHoistedClampedInRect(cur, y, x, hbCur, rect);
                candRef[y][x] = rv;
                candCur[y][x] = cv;
                sxSum += rv;
                sySum2 += cv;
            }
        const double nmx = sxSum / kN;
        const double nmy = sySum2 / kN;
        double nsxx = 0.0, nsyy = 0.0, nsxy = 0.0;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                const double dx = candRef[y][x] - nmx;
                const double dy = candCur[y][x] - nmy;
                nsxx += dx * dx;
                nsyy += dy * dy;
                nsxy += dx * dy;
            }
        const double na = nsxx > 1e-6 ? nsxy / nsxx : 0.0;
        const double nc = nmy - na * nmx;
        const double nden = std::sqrt((nsxx > 0.0 ? nsxx : 0.0) * (nsyy > 0.0 ? nsyy : 0.0));
        const double ncorr = nden > kAlignCorrDenomEps ? nsxy / nden : 0.0;
        double nef = 0.0;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
                nef += std::fabs(candCur[y][x] - (na * candRef[y][x] + nc));
        const double newEFade = nef / kN;

        const bool improved = (curEFade > kFadeCellStepEps)
            ? (newEFade < curEFade)
            : (newEFade < kFadeResidualReduction * curEFade ||
               (newEFade < curEFade && (1.0 - ncorr) < kFadeResidualReduction * (1.0 - curCorr)));
        if (!improved)
            break;

        fx = nfx;
        fy = nfy;
        curA = na;
        curC = nc;
        curSxx = nsxx;
        curEFade = newEFade;
        curCorr = ncorr;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                refAligned[y][x] = candRef[y][x];
                curAligned[y][x] = candCur[y][x];
            }
    }

    if (outVx) *outVx = double(bestSx) + fx;
    if (outVy) *outVy = double(bestSy) + fy;
}

static void AlignGridGuardedInRect(const double ref[kGridH][kGridW], const double cur[kGridH][kGridW],
                                   int searchRadius, const ActiveCellRect& rect,
                                   double refAligned[kGridH][kGridW], double curAligned[kGridH][kGridW],
                                   double* outVx, double* outVy)
{
    if (IsFullGrid(rect)) {
        AlignGridGuarded(ref, cur, searchRadius, refAligned, curAligned, outVx, outVy);
        return;
    }
    if (BackgroundIsStationaryAtZeroShiftInRect(ref, cur, rect)) {
        const int y0 = rect.y0 + kLocalRadius;
        const int y1 = rect.y1 - kLocalRadius;
        const int x0 = rect.x0 + kLocalRadius;
        const int x1 = rect.x1 - kLocalRadius;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                refAligned[y][x] = ref[y][x];
                curAligned[y][x] = cur[y][x];
            }
        if (outVx) *outVx = 0.0;
        if (outVy) *outVy = 0.0;
        return;
    }
    AlignGridInRect(ref, cur, searchRadius, rect, refAligned, curAligned, outVx, outVy);
}

static GridFadeFit FitGridFadeAlignedInRect(const double refAligned[kGridH][kGridW],
                                            const double curAligned[kGridH][kGridW],
                                            double vx, double vy,
                                            const ActiveCellRect& rect)
{
    if (IsFullGrid(rect))
        return FitGridFadeAligned(refAligned, curAligned, vx, vy);
    const int y0 = rect.y0 + kLocalRadius;
    const int y1 = rect.y1 - kLocalRadius;
    const int x0 = rect.x0 + kLocalRadius;
    const int x1 = rect.x1 - kLocalRadius;
    const int nInt = (y1 - y0) * (x1 - x0);
    GridFadeFit fit;
    fit.vx = vx;
    fit.vy = vy;
    if (nInt <= 0)
        return fit;
    const double kN = double(nInt);

    double sx = 0.0, sy = 0.0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            sx += refAligned[y][x];
            sy += curAligned[y][x];
        }
    const double mx = sx / kN;
    const double my = sy / kN;
    double sxx = 0.0, sxy = 0.0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const double dx = refAligned[y][x] - mx;
            sxx += dx * dx;
            sxy += dx * (curAligned[y][x] - my);
        }
    if (!(sxx > 1e-6))
        return fit;

    const double A = sxy / sxx;
    const double c = my - A * mx;
    fit.gain = A;
    if (!(A > 0.0) || std::fabs(1.0 - A) <= kFadeRunMinGain)
        return fit;

    const double b = c / (1.0 - A);
    fit.black = b;
    if (!(b > double(kFadeMinBlack) && b < double(kFadeMaxBlack)) || !(mx > b && my > b))
        return fit;

    double minCell = double(kFadeNoBlack);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const double m = (std::min)(refAligned[y][x], curAligned[y][x]);
            if (m < minCell)
                minCell = m;
        }
    const double litFloor = (std::max)(b, minCell);
    const int dir = A > 1.0 ? 1 : -1;
    fit.dir = dir;
    double sumIdSq = 0.0, sumFadeSq = 0.0;
    int litCells = 0, sameSign = 0, oppSign = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            if ((std::max)(refAligned[y][x], curAligned[y][x]) > litFloor + double(kFadeMinSpread)) {
                ++litCells;
                const double delta = curAligned[y][x] - refAligned[y][x];
                const double res = curAligned[y][x] - (A * refAligned[y][x] + c);
                sumIdSq += delta * delta;
                sumFadeSq += res * res;
                if (double(dir) * delta > kFadeCellStepEps)
                    ++sameSign;
                else if (-double(dir) * delta > kFadeCellStepEps)
                    ++oppSign;
            }
        }
    fit.litCells = litCells;
    fit.sameSign = sameSign;
    fit.oppSign = oppSign;
    if (litCells <= 0)
        return fit;

    const double vId = sumIdSq / double(litCells);
    const double vFade = sumFadeSq / double(litCells);
    fit.eId = std::sqrt(vId);
    fit.eFade = std::sqrt(vFade);
    if (!(fit.eId > kFadeCellStepEps && vFade < kFadeResidualReduction * vId))
        return fit;
    if (double(sameSign) < kFadeSpatialConsensus * double(sameSign + oppSign))
        return fit;
    if (double(sameSign) < kFadeSpatialCoverage * double(litCells))
        return fit;

    fit.valid = true;
    return fit;
}

static GridFadeFit FitGridFadeGuardedMasked(const Grid& ref, const Grid& cur, int searchRadius)
{
    const ActiveCellRect rect = UnionActiveCells(ref, cur);
    double refA[kGridH][kGridW], curA[kGridH][kGridW];
    double vx = 0.0, vy = 0.0;
    AlignGridGuardedInRect(ref.g, cur.g, searchRadius, rect, refA, curA, &vx, &vy);
    GridFadeFit fit = FitGridFadeAlignedInRect(refA, curA, vx, vy, rect);
    if (!fit.valid && (vx != 0.0 || vy != 0.0))
        fit = FitGridFadeAlignedInRect(ref.g, cur.g, 0.0, 0.0, rect);
    return fit;
}

bool CutTracker::IsCollapsingFadeStep(const Entry& prev, const Entry& cur,
    PairEventsResolver resolver, void* resolverCtx)
{
    if (IsBlankOrFlat(prev) || IsBlankOrFlat(cur))
        return false;
    const uint32_t spreadPrev = prev.rec.p99 > prev.rec.p01 ? prev.rec.p99 - prev.rec.p01 : 0u;
    const uint32_t spreadCur = cur.rec.p99 > cur.rec.p01 ? cur.rec.p99 - cur.rec.p01 : 0u;
    if (!(spreadCur < spreadPrev))
        return false;
    // F39: require the strict affine fade law over active picture cells (S1/F1 bar-masked) rather than
    // accepting any contrast-losing pan with matching structure correlation and gain < 1 - kFadeScaleEps.
    if (prev.grid.valid && cur.grid.valid)
    {
        const GridFadeFit fit = FitGridFadeGuardedMasked(prev.grid, cur.grid, kShiftRadius);
        if (fit.valid && fit.dir < 0 && fit.gain < 1.0 - double(kFadeScaleEps))
            return true;
    }
    return PairEventsOf(prev, cur, resolver, resolverCtx).fade;
}

bool CutTracker::IsExpandingFadeStep(const Entry& cur, const Entry& next,
    PairEventsResolver resolver, void* resolverCtx)
{
    if (IsBlankOrFlat(cur) || IsBlankOrFlat(next))
        return false;
    const uint32_t spreadCur = cur.rec.p99 > cur.rec.p01 ? cur.rec.p99 - cur.rec.p01 : 0u;
    const uint32_t spreadNext = next.rec.p99 > next.rec.p01 ? next.rec.p99 - next.rec.p01 : 0u;
    if (!(spreadNext > spreadCur))
        return false;
    // BH1-2: mirror IsCollapsingFadeStep (F39) by removing the unmasked ScorePair shortcut so
    // expanding fade steps require the S1/F1 bar-masked affine fade law (or PairEventsOf fallback).
    if (cur.grid.valid && next.grid.valid)
    {
        const double s = StructureCorrelation(cur.grid, next.grid);
        if (s >= kSameStructure)
        {
            const GridFadeFit fit = FitGridFadeGuardedMasked(cur.grid, next.grid, kShiftRadius);
            if (fit.valid && fit.dir > 0 && fit.gain > 1.0 + double(kFadeScaleEps))
                return true;
        }
    }
    return PairEventsOf(cur, next, resolver, resolverCtx).fade;
}

bool CutTracker::DiffersFromAnchor(const Entry& anchor, const Entry& cur)
{
    const double hd = double(HistDistance(anchor.rec, cur.rec)) / 65535.0;
    if (!anchor.grid.valid || !cur.grid.valid)
        return hd > kCutPossibleHistFrac;
    const double s = StructureCorrelation(anchor.grid, cur.grid);
    if (s >= kSameStructure)
        return false;
    double lFwd = 0.0, gFwd = 1.0;
    double lRev = 0.0, gRev = 1.0;
    LocalResidual(anchor.grid, cur.grid, &lFwd, &gFwd);
    LocalResidual(cur.grid, anchor.grid, &lRev, &gRev);
    const double h = HistHalfL1(anchor.grid, cur.grid);
    return (std::max)(lFwd, lRev) >= kLowTierL || h > kCutPossibleHistFrac || hd > kCutPossibleHistFrac;
}

CutVerdict CutTracker::Push(uint64_t seq, const SourceStats::Record& rec,
    const EventSignals* precomputedPairEvents,
    PairEventsResolver pairResolver,
    void* pairResolverCtx)
{
    return PushWithLookahead(seq, rec, nullptr, 0, precomputedPairEvents, pairResolver, pairResolverCtx);
}

CutVerdict CutTracker::PushWithLookahead(uint64_t seq, const SourceStats::Record& rec,
    const SourceStats::Record* extraAhead, int extraAheadCount,
    const EventSignals* precomputedPairEvents,
    PairEventsResolver pairResolver,
    void* pairResolverCtx,
    const uint64_t* extraAheadSeqs)
{
    Entry next;
    next.seq = seq;
    GridOf(rec, &next.grid);
    next.rec = rec;
    next.blank = BlankOf(rec);
    next.fallbackRec = rec.gridFound == 0;
    next.F = next.grid.valid ? Flatness(next.grid) : 1.0;
    next.flat = next.grid.valid && next.F < kFlatF;
    CutVerdict out;
    if (hasPending_) {
        const bool contiguous = seq == pending_.seq + 1u;
        Entry extraEntries[2];
        int extraCount = 0;
        if (contiguous) {
            ScoreAgainst(pending_, &next);
            if (precomputedPairEvents != nullptr) {
                next.pairEvents = *precomputedPairEvents;
                next.pairEventsPrevSeq = pending_.seq;
                next.hasPairEvents = true;
            }
            if (extraAhead != nullptr && extraAheadCount > 0) {
                const int clamped = extraAheadCount < 2 ? extraAheadCount : 2;
                for (int m = 0; m < clamped; ++m) {
                    const uint64_t expectedSeq = seq + uint64_t(m + 1);
                    if (expectedSeq <= seq)
                        break;
                    if (extraAheadSeqs != nullptr && extraAheadSeqs[m] != expectedSeq)
                        break;
                    Entry& ex = extraEntries[extraCount];
                    ex.seq = expectedSeq;
                    GridOf(extraAhead[m], &ex.grid);
                    ex.rec = extraAhead[m];
                    ex.blank = BlankOf(extraAhead[m]);
                    ex.fallbackRec = extraAhead[m].gridFound == 0;
                    ex.F = ex.grid.valid ? Flatness(ex.grid) : 1.0;
                    ex.flat = ex.grid.valid && ex.F < kFlatF;
                    ++extraCount;
                }
            }
        }
        out = Judge(&pending_, contiguous ? &next : nullptr, pairResolver, pairResolverCtx,
            extraCount > 0 ? extraEntries : nullptr, extraCount);
        out.confirmed = true;
        pending_.verdict = out;
        Commit(pending_, pairResolver, pairResolverCtx);
        if (!contiguous) {
            count_ = 0;
            preFadeAnchor_ = Entry();
            hasPreFadeAnchor_ = false;
            inFadeOrBlack_ = false;
        }
    }
    next.partStart = count_ == 0;
    pending_ = next;
    hasPending_ = true;
    if (pending_.partStart)
        pending_.verdict = StartVerdict(pending_.seq);
    return out;
}

CutVerdict CutTracker::Provisional(PairEventsResolver pairResolver, void* pairResolverCtx)
{
    if (!hasPending_)
        return CutVerdict();
    Entry copy = pending_;
    const CutVerdict out = Judge(&copy, nullptr, pairResolver, pairResolverCtx);
    if (copy.hasPairEvents && (!pending_.hasPairEvents || pending_.pairEventsPrevSeq != copy.pairEventsPrevSeq)) {
        pending_.pairEvents = copy.pairEvents;
        pending_.pairEventsPrevSeq = copy.pairEventsPrevSeq;
        pending_.hasPairEvents = true;
    }
    return out;
}

CutVerdict CutTracker::StartVerdict(uint64_t seq)
{
    CutVerdict v;
    v.seq = seq;
    v.known = true;
    v.partStart = true;
    return v;
}

const CutTracker::Entry* CutTracker::Back(int i) const
{
    return i >= 1 && i <= count_ ? &history_[(head_ + kHistory - i) % kHistory] : nullptr;
}

void CutTracker::ScoreAgainst(const Entry& prev, Entry* cur) const
{
    if (prev.grid.valid && cur->grid.valid) {
        cur->score = ScorePair(prev.grid, cur->grid);
        cur->scored = true;
    }
}

void CutTracker::Commit(const Entry& e, PairEventsResolver resolver, void* resolverCtx)
{
    const Entry* const prev = Back(1);
    head_ = (head_ + 1) % kHistory;
    history_[(head_ + kHistory - 1) % kHistory] = e;
    if (count_ < kHistory)
        ++count_;

    if (e.verdict.fadeBoundaryCompleted) {
        ++fadeBoundariesCompleted_;
        inFadeOrBlack_ = false;
        preFadeAnchor_ = e;
        hasPreFadeAnchor_ = true;
        return;
    }
    if (e.verdict.cut) {
        inFadeOrBlack_ = false;
        if (!IsBlankOrFlat(e)) {
            preFadeAnchor_ = e;
            hasPreFadeAnchor_ = true;
        } else {
            preFadeAnchor_ = Entry();
            hasPreFadeAnchor_ = false;
        }
        return;
    }
    if (e.verdict.flash)
        return;

    if (IsBlankOrFlat(e)) {
        if (hasPreFadeAnchor_)
            inFadeOrBlack_ = true;
        return;
    }

    if (prev != nullptr && IsCollapsingFadeStep(*prev, e, resolver, resolverCtx)) {
        if (!hasPreFadeAnchor_ && !IsBlankOrFlat(*prev)) {
            preFadeAnchor_ = *prev;
            hasPreFadeAnchor_ = true;
        }
        if (hasPreFadeAnchor_)
            inFadeOrBlack_ = true;
        return;
    }

    if (inFadeOrBlack_) {
        if (hasPreFadeAnchor_ && !DiffersFromAnchor(preFadeAnchor_, e) &&
            prev != nullptr && !IsBlankOrFlat(*prev) && !IsExpandingFadeStep(*prev, e, resolver, resolverCtx)) {
            inFadeOrBlack_ = false;
            const uint32_t anchorSpread = preFadeAnchor_.rec.p99 > preFadeAnchor_.rec.p01
                ? preFadeAnchor_.rec.p99 - preFadeAnchor_.rec.p01
                : 0u;
            const uint32_t curSpread = e.rec.p99 > e.rec.p01 ? e.rec.p99 - e.rec.p01 : 0u;
            if (curSpread >= anchorSpread)
                preFadeAnchor_ = e;
        }
        return;
    }

    preFadeAnchor_ = e;
    hasPreFadeAnchor_ = true;
}

bool CutTracker::Lit(const Entry& j, const Entry* before)
{
    return j.scored && j.score.S >= kSameStructure && !j.flat && before != nullptr && !before->flat;
}

CutVerdict CutTracker::Judge(Entry* k, const Entry* ahead,
    PairEventsResolver resolver, void* resolverCtx,
    const Entry* extraAhead, int extraAheadCount) const
{
    if (k->partStart) {
        k->verdict = StartVerdict(k->seq);
        k->verdict.confirmed = true;
        return k->verdict;
    }
    CutVerdict v;
    v.seq = k->seq;
    v.known = true;
    v.confirmed = ahead != nullptr;
    const Entry* prev = Back(1);
    if (!k->scored || prev == nullptr) {
        if (prev != nullptr && k->fallbackRec == prev->fallbackRec && k->fallbackRec) {
            const EventSignals e = PairEventsOf(*prev, *k, resolver, resolverCtx);
            v.cut = e.cut;
            v.flash = e.flash;
            v.candidate = e.cutPossible;
            v.strength = e.cut ? 1.0f : 0.0f;
            if (!v.cut && !v.flash && ahead != nullptr && ahead->fallbackRec &&
                hasPreFadeAnchor_ && inFadeOrBlack_ && !IsBlankOrFlat(*k) && !IsBlankOrFlat(*ahead) &&
                !IsCollapsingFadeStep(*prev, *k, resolver, resolverCtx) && !IsExpandingFadeStep(*k, *ahead, resolver, resolverCtx) &&
                HistDistance(k->rec, ahead->rec) < uint32_t(kCutPossibleHistFrac * 65535.0) &&
                DiffersFromAnchor(preFadeAnchor_, *k)) {
                v.fadeBoundaryCompleted = true;
            }
        }
        v.confirmed = true;
        k->verdict = v;
        return v;
    }
    v.gridLaw = true;
    v.score = k->score;
    const double L = k->score.L;
    double ctx = 0.0;
    bool anyCtx = false;
    for (int i = 1; i <= kBackFrames; ++i) {
        const Entry* j = Back(i);
        if (j == nullptr || j->partStart)
            break;
        if (!j->scored || j->verdict.cut || j->verdict.flash || Lit(*j, Back(i + 1)))
            continue;
        ctx = anyCtx && ctx >= j->score.L ? ctx : j->score.L;
        anyCtx = true;
    }
    PairScore aheadScore;
    bool aheadScored = false;
    if (ahead != nullptr && ahead->scored) {
        aheadScore = ahead->score;
        aheadScored = true;
        const bool aheadLit = aheadScore.S >= kSameStructure && !ahead->flat && !k->flat;
        if (!aheadLit) {
            ctx = anyCtx && ctx >= aheadScore.L ? ctx : aheadScore.L;
            anyCtx = true;
        }
    }
    const double bar = kSpikeRatio * ctx + kSpikeEps;
    v.bar = float(bar);
    bool spike = L >= kSpikeL && L >= bar;
    if (!spike && L >= kLowTierL && L >= bar && !k->flat && !prev->flat && k->score.S < kLowTierS)
        spike = true;
    const bool hard = k->score.H > kHardH && k->score.G >= kHardG;
    v.strength = L >= kSpikeL ? float(L / (bar + 1e-9) < 1.0 ? L / (bar + 1e-9) : 1.0) : 0.0f;
    const auto evalFadeBoundaryCompleted = [&]() -> bool {
        if (v.cut || v.flash || ahead == nullptr || !ahead->grid.valid)
            return false;
        if (!hasPreFadeAnchor_ || !inFadeOrBlack_)
            return false;
        if (IsBlankOrFlat(*k) || IsBlankOrFlat(*ahead))
            return false;
        if (IsCollapsingFadeStep(*prev, *k, resolver, resolverCtx) || IsExpandingFadeStep(*k, *ahead, resolver, resolverCtx))
            return false;
        const double aheadStruct = aheadScored ? aheadScore.S : StructureCorrelation(k->grid, ahead->grid);
        if (aheadStruct < kSameStructure)
            return false;
        return DiffersFromAnchor(preFadeAnchor_, *k);
    };
    if (!(spike || hard)) {
        v.fadeBoundaryCompleted = evalFadeBoundaryCompleted();
        k->verdict = v;
        return v;
    }
    // Symmetric collapse of a verified monotone darkening fade-out into flat dark/black:
    // Back(2) -> prev (or Back(3) -> Back(2) when prev already dipped below kFlatF on the penultimate dim tail step
    // while still carrying > kBlackSpreadP4 above black) is a 576-cell darkening affine fade with collapse gain
    // <= 1 / (1 + 1/kFadeMaxDiv) (0.80), and prev -> k darkens monotonically into flat dark (< kFadeMaxBlack)
    // within kFadeMaxStepCodes.
    if (k->flat) {
        const uint32_t spreadPrevP4 = prev->rec.p99 > prev->rec.p01 ? prev->rec.p99 - prev->rec.p01 : 0u;
        if (!prev->flat || spreadPrevP4 > kBlackSpreadP4) {
            const ActiveCellRect cr = UnionActiveCells(prev->grid, k->grid);
            const int cArea = (cr.y1 - cr.y0) * (cr.x1 - cr.x0);
            double prevMean = 0.0, kMean = 0.0;
            for (int y = cr.y0; y < cr.y1; ++y)
                for (int x = cr.x0; x < cr.x1; ++x) {
                    prevMean += prev->grid.g[y][x];
                    kMean += k->grid.g[y][x];
                }
            if (cArea > 0) {
                prevMean /= double(cArea);
                kMean /= double(cArea);
            }
            if (kMean < double(kFadeMaxBlack) && kMean < prevMean && (prevMean - kMean) < double(kFadeMaxStepCodes)) {
                int brightened = 0;
                for (int y = cr.y0 + kLocalRadius; y < cr.y1 - kLocalRadius; ++y)
                    for (int x = cr.x0 + kLocalRadius; x < cr.x1 - kLocalRadius; ++x)
                        if (k->grid.g[y][x] - prev->grid.g[y][x] > kFadeCellStepEps)
                            ++brightened;
                if (brightened == 0) {
                    auto HasPrecedingCollapseFit = [&](const Entry* refE, const Entry* curE) -> bool {
                        if (refE == nullptr || curE == nullptr || !refE->grid.valid || !curE->grid.valid || refE->flat)
                            return false;
                        if (curE->scored && curE->score.G == 0.0)
                            return false;
                        const GridFadeFit fit = FitGridFadeGuardedMasked(refE->grid, curE->grid, kShiftRadius);
                        return fit.valid && fit.dir < 0 &&
                            fit.gain <= 1.0 / (1.0 + 1.0 / double(kFadeMaxDiv));
                    };
                    if (HasPrecedingCollapseFit(Back(2), prev) ||
                        (prev->flat && HasPrecedingCollapseFit(Back(3), Back(2)))) {
                        k->verdict = v;
                        return v;
                    }
                }
            }
        }
    }
    // Emergence of a genuine brightening fade-in from flat dark/black: prev is flat dark (< kFadeMaxBlack),
    // prev -> k brightens monotonically within a single-frame fade step (< kFadeMaxStepCodes) with zero interior
    // cells darkening > kFadeCellStepEps, and k -> ahead is a verified affine brightening fade over active cells.
    if (prev->flat && ahead != nullptr && ahead->grid.valid) {
        const ActiveCellRect er = UnionActiveCells(prev->grid, k->grid);
        const int eArea = (er.y1 - er.y0) * (er.x1 - er.x0);
        double prevMean = 0.0, kMean = 0.0;
        for (int y = er.y0; y < er.y1; ++y)
            for (int x = er.x0; x < er.x1; ++x) {
                prevMean += prev->grid.g[y][x];
                kMean += k->grid.g[y][x];
            }
        if (eArea > 0) {
            prevMean /= double(eArea);
            kMean /= double(eArea);
        }
        if (prevMean < double(kFadeMaxBlack) && kMean > prevMean && (kMean - prevMean) < double(kFadeMaxStepCodes)) {
            int darkened = 0;
            for (int y = er.y0 + kLocalRadius; y < er.y1 - kLocalRadius; ++y)
                for (int x = er.x0 + kLocalRadius; x < er.x1 - kLocalRadius; ++x)
                    if (k->grid.g[y][x] - prev->grid.g[y][x] < -kFadeCellStepEps)
                        ++darkened;
            if (darkened == 0 && !(ahead->scored && ahead->score.G == 0.0)) {
                // BH1-3: use guarded bar-masked affine fit matching IsCollapsingFadeStep/IsExpandingFadeStep
                // and collapse-to-black so spurious motion shifts cannot corrupt emergence-from-black fits.
                const GridFadeFit aheadFit = FitGridFadeGuardedMasked(k->grid, ahead->grid, kShiftRadius);
                // Duration-invariant emergence ratio from black (linear 2.0, BT.709 1.366, half-frame phase 1.258):
                // require gain >= 1 + 1/kFadeMaxDiv (1.25) so hard cuts into dim shots with gentle +5..15% lighting rise stay cuts.
                if (aheadFit.valid && aheadFit.dir > 0 && aheadFit.gain >= 1.0 + 1.0 / double(kFadeMaxDiv)) {
                    k->verdict = v;
                    return v;
                }
            }
        }
    }
    v.candidate = true;
    int refIndex = 1;
    while (refIndex < kRefFrames) {
        const Entry* r = Back(refIndex);
        if (r == nullptr || !r->flat || r->partStart)
            break;
        ++refIndex;
    }
    const Entry* ref = Back(refIndex);
    if (ref == nullptr)
        ref = prev;
    const bool prevFlash = prev->verdict.flash;
    // S3 (F38): when 2..3 frames of look-ahead are supplied (PushWithLookahead: extraAhead[0]=k+2,
    // extraAhead[1]=k+3), check if the shot returns to `ref` within a 2-frame or 3-frame flash so
    // the flash-entry frame itself is suppressed (v.flash = true, v.cut = false). On strictly causal
    // 1-frame Push() (extraAheadCount == 0), k+2/k+3 are not yet available when judging k, so entry
    // emits cut=true and `returnedToPreFlash` below suppresses the flash-return cut on k+2/k+3.
    const auto lookaheadReturnsToRef = [&]() -> bool {
        if (extraAhead == nullptr || extraAheadCount <= 0 || ref == nullptr || !ref->grid.valid || ref->flat)
            return false;
        const int n = extraAheadCount < 2 ? extraAheadCount : 2;
        for (int m = 0; m < n; ++m) {
            const Entry& fut = extraAhead[m];
            const uint64_t expectedSeq = k->seq + uint64_t(m + 2);
            if (expectedSeq <= k->seq || fut.seq != expectedSeq)
                break;
            if (fut.grid.valid && !fut.flat && StructureCorrelation(ref->grid, fut.grid) >= kSameStructure)
                return true;
        }
        return false;
    };
    if (k->flat) {
        if ((ahead != nullptr && ahead->grid.valid && !ahead->flat && !ref->flat && ref->grid.valid
             && StructureCorrelation(ref->grid, ahead->grid) >= kSameStructure)
            || lookaheadReturnsToRef()) {
            v.flash = true;
        } else if (!prevFlash) {
            v.cut = true;
        }
    } else if (!ref->flat && ref->grid.valid
               && (ref == prev ? k->score.S : StructureCorrelation(ref->grid, k->grid)) >= kSameStructure) {
        v.flash = true;
    } else if (aheadScored && ahead->grid.valid
               && MeanCellDifference(prev->grid, ahead->grid) * kReturnFraction < k->score.G
               && HistHalfL1(prev->grid, ahead->grid) * kReturnFraction < k->score.H) {
        v.flash = true;
    } else if (lookaheadReturnsToRef()) {
        v.flash = true;
    } else {
        // S3 (F38): 2-frame and 3-frame non-flat flash return suppression.
        // If k returns to a pre-excursion shot within Back(2..kRefFrames) (1..3 intervening frames
        // after a flash/candidate excursion), classify the return as flash rather than a false cut.
        bool returnedToPreFlash = false;
        for (int i = 2; i <= kRefFrames; ++i) {
            const Entry* r = Back(i);
            if (r == nullptr)
                break;
            if (r->grid.valid && !r->flat) {
                bool hadJumpBetween = false;
                for (int j = 1; j < i; ++j) {
                    const Entry* mid = Back(j);
                    if (mid != nullptr && (mid->verdict.flash || mid->verdict.candidate || mid->verdict.cut)) {
                        hadJumpBetween = true;
                        break;
                    }
                }
                if (hadJumpBetween && StructureCorrelation(r->grid, k->grid) >= kSameStructure) {
                    returnedToPreFlash = true;
                    break;
                }
            }
            if (r->partStart)
                break;
        }
        if (returnedToPreFlash) {
            v.flash = true;
        } else if (!prevFlash || prev->flat) {
            v.cut = true;
        } else if (ahead != nullptr && ahead->grid.valid && !ahead->flat && !k->flat
                   && StructureCorrelation(k->grid, ahead->grid) >= kSameStructure
                   && (!ref->grid.valid || ref->flat || StructureCorrelation(ref->grid, ahead->grid) < kSameStructure)) {
            // F38: after a non-flat flash, still emit a cut when the picture settles into a new
            // persistent shot instead of returning to the pre-flash reference within the window.
            v.cut = true;
        }
    }
    if (v.cut)
        v.strength = 1.0f;
    else
        v.fadeBoundaryCompleted = evalFadeBoundaryCompleted();
    k->verdict = v;
    return v;
}

FadeOut FadeFit(const FadeIn& in, const FadeParams& p)
{
    FadeOut o;
    if (!p.enabled)
        return o;
    const float d = in.meanB - in.meanA;
    const float g = in.spreadB / (std::max)(in.spreadA, kFadeDivGuard);
    const float black = std::fabs(1.0f - g) > kFadeScaleEps ? (in.meanB - g * in.meanA) / (1.0f - g) : kFadeNoBlack;
    const bool scaled = std::fabs(1.0f - g) > kFadeScaleEps && black > p.minBlack && black < p.maxBlack;
    const float ad = std::fabs(d), ap = std::fabs(in.previousStep);
    const bool sameSign = (d > 0.0f) == (in.previousStep > 0.0f) && (d < 0.0f) == (in.previousStep < 0.0f);
    const bool prevOk = p.u7FadeConfirmed || (ap > p.minStepCodes && sameSign);
    o.fading = scaled && ad > p.minStepCodes && ad < p.maxStepCodes && prevOk &&
        in.spreadA > kFadeMinSpread && in.spreadB > kFadeMinSpread;
    o.gain = (std::min)((std::max)(in.spreadA / (std::max)(in.spreadB, kFadeDivGuard), kFadeGainMin), kFadeGainMax);
    o.offset = in.meanA - o.gain * in.meanB;
    o.step = d;
    return o;
}

double PairFadeKeep(const SourceStats::Record& prev, const SourceStats::Record& cur)
{
    const uint32_t sp = prev.p99 > prev.p01 ? prev.p99 - prev.p01 : 0u;
    const uint32_t sc = cur.p99 > cur.p01 ? cur.p99 - cur.p01 : 0u;
    const uint32_t lo = (std::min)(sp, sc), hi = (std::max)(sp, sc);
    return hi == 0u ? 1.0 : double(lo) / double(hi);
}

double FrameFadeKeep(const SourceStats::Record& prev, const SourceStats::Record& cur, bool pairFade, bool runFade, double runKeep)
{
    double k = 1.0;
    if (runFade)
        k = (std::min)(k, runKeep);
    if (pairFade)
        k = (std::min)(k, PairFadeKeep(prev, cur));
    return k < 0.0 ? 0.0 : k;
}

} // namespace CutFadeJudge
} // namespace VpUnit
