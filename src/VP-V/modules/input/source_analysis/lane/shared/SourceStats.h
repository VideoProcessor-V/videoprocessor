// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Shared unit U6 "histograms / APL / percentiles" (doc 62 section 1.2): the one law of the P4 source-stats record.
// Moved unchanged from the lane (LaneCpuProducts.h StatsAccumulator and record) so the lane producer, the live fill and
// the VP-only consumers (HdrInference veto grid, VpFrameAnalysis Reducer percentiles) call ONE implementation.
//
// Law:
//   histogram  1024 bins, one per whole axis code: the totals of the full-resolution Q6 histogram (65536 values, one per
//              16-bit half-plane sample value), 64 Q6 values per bin (Histogram10 for 10-bit codes: bin = code)
//   percentile (unit v2, 2026-11-21 precision fix) the exact Q6 sample value: the smallest half-plane value whose
//              cumulative count reaches the target (FirstBinReaching over the full-resolution histogram). v1 returned the
//              centre of the 10-bit bin, up to half an axis code (32 Q6) off and above maxCode for a flat frame.
//   rect       evidence rect: rows/cols whose mean exceeds p1 + (p99 - p1) / 16 (NOT Bill's active picture; see U8); its p1 / p99
//              are the record-bin centres (the v1 rule, unchanged in v2)
//   grain      median over 8x8 blocks of the RMS second difference
//   distance   half the L1 distance of two normalised histograms (HalfL1Distance), the input of U7
//   coarse     the matcher's 16-bin luma histogram of the 1/32 level (CoarseBin / CoarseL1 and its GLSL, the M3 cut input)
//   grid       (v2) the mean of each of 32 x 18 cells of the half plane, cell (gx, gy) = rows [gy*hh/18, (gy+1)*hh/18) and
//              columns [gx*hw/32, (gx+1)*hw/32), integer floor of sum / count (16-bit codes); gridFound = 0 when a cell is
//              empty (a plane under 32 x 18): the structure input of U7's cut law (CutFadeJudge::ScorePair)
// Determinism: integer sums in a fixed row order; a finished record never depends on how the rows were chunked.
//
// Pure C++14, no Windows or GPU headers. Out-of-line NormalisedMean lives in SourceStats.cpp (VideoProcessor-Lib).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
#if defined(_M_X64) || defined(_M_IX86) || defined(__SSE4_1__)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#endif

#include "../../../../../core/RobustStats.h"   // C6-2 U24: grain = the Upper rule of the owner
#include "../../AnalysisAxis10.h" // S-2a: the Q6 axis (kAxisFractionBits, kAxisBins): one decode law, rule 20

namespace VpUnit
{
namespace SourceStats
{
// Bump on ANY change of the record layout, the bin law, the percentile law, the rect rule or the grain law
// (P4's ProductDecl expected number, core/ProductCatalog.h kExpectedStatsUnit, and every stored record carry it).
// v2 (U7-accuracy + PREC-AXISFRAC): 32 x 18 cell grid appended after the histogram + exact Q6 percentiles from the full-resolution histogram.
constexpr uint32_t kUnitVersion = 2;
constexpr uint32_t kRecordVersion = kUnitVersion;
constexpr uint32_t kHistBins = Vpv::AnalysisDomain::kAxisBins;   // 1024: one record bin per whole axis code
constexpr uint32_t kQ6Values = 65536;     // full resolution: one count per 16-bit half-plane sample value
constexpr uint32_t kQ6PerBin = 1u << Vpv::AnalysisDomain::kAxisFractionBits;   // 64 Q6 values per record bin
static_assert(kHistBins * kQ6PerBin == kQ6Values, "the record bins tile the Q6 axis exactly");
constexpr uint32_t kGridCols = 32;        // the cell grid (v2)
constexpr uint32_t kGridRows = 18;
constexpr uint32_t kGridCells = kGridCols * kGridRows;
constexpr uint32_t kRecordBytes = 8192;   // the declared fixed size of P4
constexpr uint32_t kGrainBlock = 8;       // grain: 8x8 blocks of the half plane
constexpr uint32_t kRectFractionShift = 4; // rect threshold = p1 + (p99 - p1) / 16

// ---- the small laws every histogram consumer shares -------------------------------------------------------------------

// Bin of a 10-bit code in an N-bin histogram: code / (1024 / N), clamped to the last bin (N a power of two <= 1024).
inline uint32_t HistBin10(uint32_t code10, uint32_t bins)
{
    const uint32_t c = (std::min)(code10, 1023u);
    return (std::min)(c / (1024u / bins), bins - 1u);
}

// The index of the first bin whose cumulative count reaches `target`, or -1. `Acc` is the accumulation type (uint64_t for
// integer targets, double where the consumer compares in floating point); counts and target are converted to it.
template <class Acc, class H, class T>
inline int FirstBinReaching(const H* hist, int bins, T target)
{
    Acc cumulative = Acc(0);
    const Acc goal = static_cast<Acc>(target);
    for (int i = 0; i < bins; ++i) {
        cumulative += static_cast<Acc>(hist[i]);
        if (cumulative >= goal)
            return i;
    }
    return -1;
}

// Half the L1 distance of two histograms normalised by their totals na and nb (pass 1 for histograms that already are
// fractions): 0 = identical, 1 = disjoint. Fixed bin order.
template <class Acc, class A, class B>
inline Acc HalfL1Distance(const A* a, const B* b, size_t n, Acc na, Acc nb)
{
    Acc l1 = Acc(0);
    for (size_t i = 0; i < n; ++i)
        l1 += std::fabs(static_cast<Acc>(a[i]) / na - static_cast<Acc>(b[i]) / nb);
    return l1 * Acc(0.5);
}

// The stored record (POD). Codes are on the 16-bit scale. The picture rect is on the half plane
// (end exclusive) and is an EVIDENCE rect (rows/cols brighter than the frame's own floor), NOT
// Bill's active-picture result.
struct Record {
    uint32_t version = kRecordVersion;
    uint32_t halfWidth = 0;
    uint32_t halfHeight = 0;
    uint32_t pixelCount = 0;
    uint32_t mean = 0;
    uint32_t minCode = 0;
    uint32_t maxCode = 0;
    uint32_t p01 = 0;
    uint32_t p50 = 0;
    uint32_t p99 = 0;
    uint32_t rectFound = 0;   // 0: no row/col exceeded the threshold; the rect is the whole plane
    uint32_t rectX0 = 0;
    uint32_t rectY0 = 0;
    uint32_t rectX1 = 0;
    uint32_t rectY1 = 0;
    uint32_t grain = 0;       // median over 8x8 blocks of the RMS second difference (16-bit codes)
    uint32_t gridFound = 0;   // (v2) 1: every cell of `cells` has pixels; 0: the plane is under 32 x 18, cells are zero
    uint32_t reserved = 0;
    uint32_t hist[kHistBins] = {};
    uint32_t cells[kGridCells] = {};   // (v2) row-major cell means (16-bit codes), see "grid" above
};
static_assert(sizeof(Record) <= kRecordBytes, "the stats record must fit the P4 buffer");

inline bool ReadRecord(const uint8_t* buf, size_t bytes, Record* out)
{
    if (buf == nullptr || out == nullptr || bytes < sizeof(Record))
        return false;
    std::memcpy(out, buf, sizeof(Record));
    return out->version == kRecordVersion;
}

// Normalised frame mean in [0, 1] derived directly from the Q6 analysis axis ceiling (kAxisQ6Max = 65472; O#5 M1, out-of-line in SourceStats.cpp).
double NormalisedMean(const Record& rec);

// S1 / S2 (F1 & F88) shared black-bar validator:
// P4's evidence rect finds rows/cols brighter than p01 + (p99 - p01)/16, which in dark scenes or
// title cards can shrink to a small lit island. A rect is accepted as genuine black bars ONLY when:
//   1. It crops at least one edge strictly inside the frame and leaves >= 50% of the picture area
//      (elementary 1/2 ratio: covers 2.39:1 = 74%, 1.85:1 = 96%, 4:3 = 75%, 2.76:1 = 64%, and
//      rejects small lit boxes / title cards).
//   2. Cropped opposite edges are both present and symmetric within 1/2 of the wider bar (rejecting
//      one-sided dark halves of normal scenes).
//   3. When the 32x18 grid is present (all real Accumulator records), the frame has real contrast
//      above its black floor (p99 - p01 > 8 eight-bit codes), the floor itself is dark (<= 48
//      eight-bit codes, matching U7 kFadeMaxBlack), and every grid cell wholly inside the bar
//      region is dark (<= 48 codes, <= p01 + 4 codes) and even (barMax - barMin <= 4 codes).
constexpr uint32_t kBarMaxBlackQ6 = 48u * 256u;         // matches U7 kFadeMaxBlack (48 8-bit codes)
constexpr uint32_t kBarMaxSpreadQ6 = 4u * 256u;         // 4 8-bit codes: codec ringing bound for uniform black bars
constexpr uint32_t kBarMinSceneContrastQ6 = 8u * 256u;  // 8 8-bit codes: active picture must stand above black floor

inline bool IsValidBarRect(const Record& rec, uint32_t fallbackHalfW = 0, uint32_t fallbackHalfH = 0)
{
    const uint32_t hw = rec.halfWidth > 0 ? rec.halfWidth : fallbackHalfW;
    const uint32_t hh = rec.halfHeight > 0 ? rec.halfHeight : fallbackHalfH;
    if (rec.rectFound == 0 || hw == 0 || hh == 0)
        return false;
    if (rec.rectX1 <= rec.rectX0 || rec.rectY1 <= rec.rectY0 || rec.rectX1 > hw || rec.rectY1 > hh)
        return false;
    const uint32_t leftBar = rec.rectX0;
    const uint32_t rightBar = hw - rec.rectX1;
    const uint32_t topBar = rec.rectY0;
    const uint32_t botBar = hh - rec.rectY1;
    if (leftBar == 0 && rightBar == 0 && topBar == 0 && botBar == 0)
        return false;   // full frame: no bars to mask
    // >= 50% active picture area (elementary 1/2 ratio).
    const uint64_t activeArea = uint64_t(rec.rectX1 - rec.rectX0) * uint64_t(rec.rectY1 - rec.rectY0);
    const uint64_t totalArea = uint64_t(hw) * uint64_t(hh);
    if (activeArea * 2u < totalArea)
        return false;
    // Opposite-edge bar symmetry (letterbox has both top & bottom; pillarbox has both left & right).
    auto symmetricPair = [](uint32_t a, uint32_t b) -> bool {
        if (a == 0 && b == 0)
            return true;
        if (a == 0 || b == 0)
            return false;
        const uint32_t hi = (std::max)(a, b);
        const uint32_t diff = a > b ? (a - b) : (b - a);
        const uint32_t tol = (std::max)(uint32_t(1u), hi / 2u);
        return diff <= tol;
    };
    if (!symmetricPair(topBar, botBar) || !symmetricPair(leftBar, rightBar))
        return false;
    if (rec.gridFound != 0)
    {
        if (rec.p01 > kBarMaxBlackQ6)
            return false;
        if (rec.p99 <= rec.p01 + kBarMinSceneContrastQ6)
            return false;
        const uint32_t barTopEnd = uint32_t((uint64_t(rec.rectY0) * uint64_t(kGridRows)) / hh);
        const uint32_t barBotStart = uint32_t((uint64_t(rec.rectY1) * uint64_t(kGridRows) + hh - 1u) / hh);
        const uint32_t barLeftEnd = uint32_t((uint64_t(rec.rectX0) * uint64_t(kGridCols)) / hw);
        const uint32_t barRightStart = uint32_t((uint64_t(rec.rectX1) * uint64_t(kGridCols) + hw - 1u) / hw);
        uint32_t barCount = 0;
        uint32_t barMin = 0xFFFFu;
        uint32_t barMax = 0;
        for (uint32_t gy = 0; gy < kGridRows; ++gy)
        {
            for (uint32_t gx = 0; gx < kGridCols; ++gx)
            {
                const bool inBar = (gy < barTopEnd) || (gy >= barBotStart) || (gx < barLeftEnd) || (gx >= barRightStart);
                if (!inBar)
                    continue;
                const uint32_t c = rec.cells[gy * kGridCols + gx];
                if (c > kBarMaxBlackQ6 || c > rec.p01 + kBarMaxSpreadQ6)
                    return false;
                if (c < barMin) barMin = c;
                if (c > barMax) barMax = c;
                ++barCount;
            }
        }
        if (barCount > 0 && (barMax - barMin) > kBarMaxSpreadQ6)
            return false;
    }
    return true;
}

// S1: two frames' active cell rectangles represent the same bar geometry (within +-1 cell).
inline bool BarCellRectsMatch(int ax0, int ay0, int ax1, int ay1, int bx0, int by0, int bx1, int by1)
{
    auto close = [](int u, int v) -> bool { return (u > v ? u - v : v - u) <= 1; };
    return close(ax0, bx0) && close(ay0, by0) && close(ax1, bx1) && close(ay1, by1);
}

// Audit C S1 / B4 / R3-S4: distinguish "readable frame with no black bars" from an unreadable / flat-dark
// frame OR a barred frame with a one-sided intrusion (e.g. a subtitle in the lower letterbox bar or a
// logo in one pillarbox bar). Release previously settled bars ONLY when BOTH opposite edges carry
// picture (top AND bottom for vertical/letterbox bars; left AND right for horizontal/pillarbox bars;
// all four edges when no bar rect is flagged).
inline bool IsReadableNoBarsFrame(const Record& rec, uint32_t fallbackHalfW = 0, uint32_t fallbackHalfH = 0)
{
    const uint32_t hw = rec.halfWidth > 0 ? rec.halfWidth : fallbackHalfW;
    const uint32_t hh = rec.halfHeight > 0 ? rec.halfHeight : fallbackHalfH;
    if (hw == 0 || hh == 0 || rec.pixelCount == 0)
        return false;
    if (rec.p99 <= rec.p01 + kBarMinSceneContrastQ6)
        return false;   // flat / all-black / low-contrast: unreadable, hold previous bars
    const bool validRect = rec.rectFound != 0 &&
        rec.rectX1 > rec.rectX0 && rec.rectY1 > rec.rectY0 &&
        rec.rectX1 <= hw && rec.rectY1 <= hh;
    const uint32_t leftBar = validRect ? rec.rectX0 : 0;
    const uint32_t rightBar = validRect ? (hw - rec.rectX1) : 0;
    const uint32_t topBar = validRect ? rec.rectY0 : 0;
    const uint32_t botBar = validRect ? (hh - rec.rectY1) : 0;
    if (rec.gridFound == 0)
        return validRect && leftBar == 0 && rightBar == 0 && topBar == 0 && botBar == 0;
    if (rec.p01 > kBarMaxBlackQ6)
        return true;    // floor itself is above black-bar ceiling: no dark bars can exist
    auto cellLit = [&](uint32_t gx, uint32_t gy) -> bool {
        const uint32_t c = rec.cells[gy * kGridCols + gx];
        return c > kBarMaxBlackQ6 || c > rec.p01 + kBarMaxSpreadQ6;
    };
    auto hasLitCellInRows = [&](uint32_t r0, uint32_t r1) -> bool {
        for (uint32_t gy = r0; gy < r1; ++gy)
            for (uint32_t gx = 0; gx < kGridCols; ++gx)
                if (cellLit(gx, gy))
                    return true;
        return false;
    };
    auto hasLitCellInCols = [&](uint32_t c0, uint32_t c1) -> bool {
        for (uint32_t gx = c0; gx < c1; ++gx)
            for (uint32_t gy = 0; gy < kGridRows; ++gy)
                if (cellLit(gx, gy))
                    return true;
        return false;
    };
    if (!validRect || (leftBar == 0 && rightBar == 0 && topBar == 0 && botBar == 0))
    {
        const bool topPic = hasLitCellInRows(0u, 1u);
        const bool botPic = hasLitCellInRows(kGridRows - 1u, kGridRows);
        const bool leftPic = hasLitCellInCols(0u, 1u);
        const bool rightPic = hasLitCellInCols(kGridCols - 1u, kGridCols);
        return topPic && botPic && leftPic && rightPic;
    }
    // Release ONLY when BOTH opposite edges of every barred axis carry picture.
    // A subtitle lighting only the lower letterbox bar (or a logo in one pillarbox bar) leaves the
    // opposite edge dark and therefore holds the existing bars.
    const uint32_t barTopEnd = uint32_t((uint64_t(rec.rectY0) * uint64_t(kGridRows)) / hh);
    const uint32_t barBotStart = uint32_t((uint64_t(rec.rectY1) * uint64_t(kGridRows) + hh - 1u) / hh);
    const uint32_t barLeftEnd = uint32_t((uint64_t(rec.rectX0) * uint64_t(kGridCols)) / hw);
    const uint32_t barRightStart = uint32_t((uint64_t(rec.rectX1) * uint64_t(kGridCols) + hw - 1u) / hw);
    const bool vBars = (topBar > 0 || botBar > 0);
    const bool hBars = (leftBar > 0 || rightBar > 0);
    const uint32_t topRows = barTopEnd > 0 ? barTopEnd : 1u;
    const uint32_t botRow0 = barBotStart < kGridRows ? barBotStart : (kGridRows - 1u);
    const uint32_t leftCols = barLeftEnd > 0 ? barLeftEnd : 1u;
    const uint32_t rightCol0 = barRightStart < kGridCols ? barRightStart : (kGridCols - 1u);
    const bool vCleared = !vBars || (hasLitCellInRows(0u, topRows) && hasLitCellInRows(botRow0, kGridRows));
    const bool hCleared = !hBars || (hasLitCellInCols(0u, leftCols) && hasLitCellInCols(rightCol0, kGridCols));
    return vCleared && hCleared;
}

// F172 / B16: maps a validated P4 black-bar rectangle to full raster coordinates (left, top, right, bottom).
// Audit C S1 / B4: readableNoBars distinguishes a readable full-frame picture with no bars
// (valid == false, readableNoBars == true) from an unreadable/dark frame (both false).
struct ValidatedActivePicture {
    bool valid = false;
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    bool readableNoBars = false;
};

inline ValidatedActivePicture ActivePictureFromStats(const Record& rec, int rasterW, int rasterH)
{
    ValidatedActivePicture out;
    if (rasterW <= 0 || rasterH <= 0)
        return out;
    const uint32_t fbW = uint32_t(rasterW / 2);
    const uint32_t fbH = uint32_t(rasterH / 2);
    if (!IsValidBarRect(rec, fbW, fbH))
    {
        if (IsReadableNoBarsFrame(rec, fbW, fbH))
        {
            out.readableNoBars = true;
            out.left = 0;
            out.top = 0;
            out.right = rasterW;
            out.bottom = rasterH;
        }
        return out;
    }
    const uint32_t hw = rec.halfWidth > 0 ? rec.halfWidth : fbW;
    const uint32_t hh = rec.halfHeight > 0 ? rec.halfHeight : fbH;
    const int l = int((uint64_t(rec.rectX0) * uint64_t(rasterW)) / hw);
    const int t = int((uint64_t(rec.rectY0) * uint64_t(rasterH)) / hh);
    const int r = int((uint64_t(rec.rectX1) * uint64_t(rasterW) + hw - 1u) / hw);
    const int b = int((uint64_t(rec.rectY1) * uint64_t(rasterH) + hh - 1u) / hh);
    if (l >= 0 && t >= 0 && r <= rasterW && b <= rasterH && r > l && b > t &&
        (l > 0 || t > 0 || r < rasterW || b < rasterH))
    {
        out.valid = true;
        out.left = l;
        out.top = t;
        out.right = r;
        out.bottom = b;
    }
    return out;
}

// Audit C S1: Temporal-settling tracker for active picture rectangles (steady measurement rect).
// Keeps projector light measurement steady across dark night scenes and transient single-frame
// bar-edge jitter instead of following raw per-frame brightness rects:
//   - Switching to a different valid rectangle requires kDefaultSettleFrames (3: minimum odd-majority
//     temporal window 2*1 + 1 rejecting 1..2-frame glitches) consecutive agreeing frames within
//     kDefaultEdgeTolPx (4 full-raster px = 2 half-plane samples for +/-1 sample boundary hysteresis),
//     OR an immediate confirmed scene cut (sceneCut == true).
//   - Unreadable / dark frames (candidateValid == false) hold the last settled valid rectangle for
//     the same raster dimensions without resetting or pumping the measurement region.
//   - Raster dimension changes (format / resolution changes) reset settled state immediately.
class ActiveRectSettler {
public:
    static constexpr int kDefaultSettleFrames = 3; // minimum odd-majority window (2*1 + 1)
    static constexpr int kDefaultEdgeTolPx = 4;    // 2 half-plane samples (2x2 pitch with +/-1 hysteresis)

    explicit ActiveRectSettler(int settleFrames = kDefaultSettleFrames, int edgeTolPx = kDefaultEdgeTolPx)
        : settleFrames_(settleFrames > 0 ? settleFrames : 1)
        , edgeTolPx_(edgeTolPx >= 0 ? edgeTolPx : 0)
    {}

    void Reset()
    {
        settled_ = ValidatedActivePicture{};
        settledW_ = 0;
        settledH_ = 0;
        pending_ = ValidatedActivePicture{};
        pendingCount_ = 0;
    }

    ValidatedActivePicture Update(
        bool candidateValid, int left, int top, int right, int bottom,
        int rasterW, int rasterH, bool sceneCut = false, bool forceImmediate = false,
        bool readableNoBars = false)
    {
        if (rasterW <= 0 || rasterH <= 0) {
            Reset();
            return settled_;
        }
        if ((settledW_ != 0 && settledW_ != rasterW) || (settledH_ != 0 && settledH_ != rasterH))
            Reset();
        settledW_ = rasterW;
        settledH_ = rasterH;

        const bool geomOk = candidateValid &&
            left >= 0 && top >= 0 && right <= rasterW && bottom <= rasterH &&
            right > left && bottom > top;
        if (!geomOk && !readableNoBars) {
            // Unreadable / dark frame: hold last valid settled rectangle untouched and discard any
            // half-formed candidate run so a dark frame cannot stitch unrelated rectangles together.
            pending_ = ValidatedActivePicture{};
            pendingCount_ = 0;
            return settled_;
        }

        ValidatedActivePicture cand;
        cand.valid = true;
        if (geomOk) {
            cand.left = left;
            cand.top = top;
            cand.right = right;
            cand.bottom = bottom;
        } else {
            // Readable frame with no black bars: candidate is the full raster so old bars release
            // immediately on a scene cut or after kDefaultSettleFrames steady frames.
            cand.left = 0;
            cand.top = 0;
            cand.right = rasterW;
            cand.bottom = rasterH;
            cand.readableNoBars = true;
        }

        if (sceneCut || forceImmediate) {
            settled_ = cand;
            pending_ = ValidatedActivePicture{};
            pendingCount_ = 0;
            return settled_;
        }

        if (settled_.valid && RectsAgree(settled_, cand, edgeTolPx_)) {
            pending_ = ValidatedActivePicture{};
            pendingCount_ = 0;
            return settled_;
        }

        if (pending_.valid && RectsAgree(pending_, cand, edgeTolPx_)) {
            ++pendingCount_;
            pending_ = cand;
        } else {
            pending_ = cand;
            pendingCount_ = 1;
        }

        if (pendingCount_ >= settleFrames_) {
            settled_ = pending_;
            pending_ = ValidatedActivePicture{};
            pendingCount_ = 0;
        }
        return settled_;
    }

    const ValidatedActivePicture& Settled() const { return settled_; }

    static bool RectsAgree(const ValidatedActivePicture& a, const ValidatedActivePicture& b, int tolPx)
    {
        if (!a.valid || !b.valid)
            return false;
        auto close = [tolPx](int u, int v) -> bool { return (u > v ? u - v : v - u) <= tolPx; };
        return close(a.left, b.left) && close(a.top, b.top) &&
               close(a.right, b.right) && close(a.bottom, b.bottom);
    }

private:
    int settleFrames_ = kDefaultSettleFrames;
    int edgeTolPx_ = kDefaultEdgeTolPx;
    ValidatedActivePicture settled_{};
    int settledW_ = 0;
    int settledH_ = 0;
    ValidatedActivePicture pending_{};
    int pendingCount_ = 0;
};

inline uint32_t Isqrt64(uint64_t v)
{
    uint64_t r = 0;
    uint64_t bit = uint64_t(1) << 62;
    while (bit > v)
        bit >>= 2;
    while (bit != 0) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return uint32_t(r);
}

// Partial sums over half-plane rows. Everything is integer sums, so the reduction does not depend
// on the chunking; rows are still fed in ascending order.
class Accumulator {
public:
    void Reset(uint32_t hw, uint32_t hh)
    {
        hw_ = hw;
        hh_ = hh;
        q6Hist_.assign(kQ6Values, 0u);
        sum_ = 0;
        min_ = 0xFFFFu;
        max_ = 0;
        rowSum_.assign(hh, 0);
        colSum_.assign(hw, 0);
        colSum32_.assign(hw, 0u);
        colSum32Rows_ = 0u;
        bw_ = (hw + kGrainBlock - 1u) / kGrainBlock;
        bh_ = (hh + kGrainBlock - 1u) / kGrainBlock;
        blockSq_.assign(size_t(bw_) * bh_, 0);
        blockN_.assign(size_t(bw_) * bh_, 0);
        // The cell grid (v2): row y -> cell row gy with gy*hh/18 <= y < (gy+1)*hh/18 (columns likewise with 32).
        std::memset(cellSum_, 0, sizeof(cellSum_));
        std::memset(cellN_, 0, sizeof(cellN_));
        rowCell_.assign(hh, 0);
        colCell_.assign(hw, 0);
        for (uint32_t gy = 0; gy < kGridRows; ++gy)
            for (uint32_t y = uint32_t(uint64_t(gy) * hh / kGridRows); y < uint32_t(uint64_t(gy + 1u) * hh / kGridRows); ++y)
                rowCell_[y] = gy;
        for (uint32_t gx = 0; gx < kGridCols; ++gx) {
            cellColStart_[gx] = uint32_t(uint64_t(gx) * hw / kGridCols);
            cellColEnd_[gx] = uint32_t(uint64_t(gx + 1u) * hw / kGridCols);
            for (uint32_t x = cellColStart_[gx]; x < cellColEnd_[gx]; ++x)
                colCell_[x] = gx;
        }
    }

    // Scalar reference & fallback (exact integer arithmetic; identical to AddRows bit for bit).
    void AddRowsScalar(const uint16_t* half, uint32_t rowBegin, uint32_t rowEnd)
    {
        if (rowEnd > hh_)
            rowEnd = hh_;
        for (uint32_t y = rowBegin; y < rowEnd; ++y) {
            const uint16_t* r = half + size_t(y) * hw_;
            const bool vInterior = y >= 1u && y + 1u < hh_;
            uint64_t rs = 0;
            uint64_t* cellRow = cellSum_ + size_t(rowCell_[y]) * kGridCols;
            uint32_t* cellRowN = cellN_ + size_t(rowCell_[y]) * kGridCols;
            for (uint32_t x = 0; x < hw_; ++x) {
                const uint32_t s = r[x];
                ++q6Hist_[s];   // the whole sample value: nothing is narrowed (s < kQ6Values: a uint16_t)
                rs += s;
                colSum_[x] += s;
                cellRow[colCell_[x]] += s;
                ++cellRowN[colCell_[x]];
                if (s < min_)
                    min_ = s;
                if (s > max_)
                    max_ = s;
                int64_t sq = 0;
                uint32_t n = 0;
                if (x >= 1u && x + 1u < hw_) {
                    const int64_t d = int64_t(r[x - 1]) - 2 * int64_t(s) + int64_t(r[x + 1]);
                    sq += d * d;
                    ++n;
                }
                if (vInterior) {
                    const int64_t d = int64_t(half[size_t(y - 1) * hw_ + x]) - 2 * int64_t(s)
                                      + int64_t(half[size_t(y + 1) * hw_ + x]);
                    sq += d * d;
                    ++n;
                }
                if (n != 0) {
                    const size_t b = size_t(y / kGrainBlock) * bw_ + (x / kGrainBlock);
                    blockSq_[b] += uint64_t(sq);
                    blockN_[b] += n;
                }
            }
            rowSum_[y] = rs;
            sum_ += rs;
        }
    }

    static bool HasSse41() noexcept
    {
        static const bool supported = []() noexcept -> bool {
#if defined(__SSE4_1__)
            return true;
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
            int regs[4] = {};
            __cpuid(regs, 0);
            if (regs[0] < 1)
                return false;
            __cpuid(regs, 1);
            constexpr int kReq = (1 << 9) | (1 << 19);   // SSSE3 (pabsd) + SSE4.1 (pminuw/pmaxuw/phminposuw)
            return (regs[2] & kReq) == kReq;
#else
            return false;
#endif
        }();
        return supported;
    }

    void AddRows(const uint16_t* half, uint32_t rowBegin, uint32_t rowEnd)
    {
#if defined(_M_X64) || defined(_M_IX86) || defined(__SSE4_1__)
        if (!HasSse41()) {
            AddRowsScalar(half, rowBegin, rowEnd);
            return;
        }
        if (rowEnd > hh_)
            rowEnd = hh_;
        if (rowBegin >= rowEnd || hw_ == 0u)
            return;
        const __m128i zero = _mm_setzero_si128();
        const __m128i allOnes = _mm_set1_epi16(static_cast<short>(0xFFFFu));
        auto sumSqSecondDiff8Vec = [&zero](__m128i vA, __m128i vC, __m128i vB) -> __m128i {
            const __m128i aLo = _mm_unpacklo_epi16(vA, zero);
            const __m128i aHi = _mm_unpackhi_epi16(vA, zero);
            const __m128i cLo = _mm_unpacklo_epi16(vC, zero);
            const __m128i cHi = _mm_unpackhi_epi16(vC, zero);
            const __m128i bLo = _mm_unpacklo_epi16(vB, zero);
            const __m128i bHi = _mm_unpackhi_epi16(vB, zero);
            const __m128i dLo = _mm_sub_epi32(_mm_add_epi32(aLo, bLo), _mm_slli_epi32(cLo, 1));
            const __m128i dHi = _mm_sub_epi32(_mm_add_epi32(aHi, bHi), _mm_slli_epi32(cHi, 1));
            const __m128i absLo = _mm_abs_epi32(dLo);
            const __m128i absHi = _mm_abs_epi32(dHi);
            const __m128i absLoS = _mm_srli_epi64(absLo, 32);
            const __m128i absHiS = _mm_srli_epi64(absHi, 32);
            const __m128i sqLo0 = _mm_mul_epu32(absLo, absLo);
            const __m128i sqLo1 = _mm_mul_epu32(absLoS, absLoS);
            const __m128i sqHi0 = _mm_mul_epu32(absHi, absHi);
            const __m128i sqHi1 = _mm_mul_epu32(absHiS, absHiS);
            return _mm_add_epi64(_mm_add_epi64(sqLo0, sqLo1), _mm_add_epi64(sqHi0, sqHi1));
        };
        auto hsum64 = [](__m128i v) -> uint64_t {
#if defined(_M_X64) || defined(__x86_64__)
            return static_cast<uint64_t>(_mm_cvtsi128_si64(v))
                 + static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(v, 8)));
#else
            alignas(16) uint64_t lanes[2];
            _mm_store_si128(reinterpret_cast<__m128i*>(lanes), v);
            return lanes[0] + lanes[1];
#endif
        };
        uint32_t* const hist = q6Hist_.data();
        uint32_t* const col32 = colSum32_.data();
        for (uint32_t y = rowBegin; y < rowEnd; ++y) {
            const uint16_t* const r = half + size_t(y) * hw_;
            const bool vInterior = y >= 1u && y + 1u < hh_;
            uint64_t rs = 0;
            uint64_t* const cellRow = cellSum_ + size_t(rowCell_[y]) * kGridCols;
            uint32_t* const cellRowN = cellN_ + size_t(rowCell_[y]) * kGridCols;
            __m128i vmin = allOnes;
            __m128i vmax = zero;
            bool ranVec = false;
            for (uint32_t gx = 0; gx < kGridCols; ++gx) {
                const uint32_t x0 = cellColStart_[gx];
                const uint32_t x1 = cellColEnd_[gx];
                if (x0 >= x1)
                    continue;
                uint64_t csum = 0;
                uint32_t x = x0;
                if (x + 8u <= x1) {
                    ranVec = true;
                    __m128i vsum32 = zero;
                    uint32_t vecIter = 0;
                    for (; x + 8u <= x1; x += 8u) {
                        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r + x));
                        vmin = _mm_min_epu16(vmin, v);
                        vmax = _mm_max_epu16(vmax, v);
                        const __m128i vlo = _mm_unpacklo_epi16(v, zero);
                        const __m128i vhi = _mm_unpackhi_epi16(v, zero);
                        vsum32 = _mm_add_epi32(vsum32, _mm_add_epi32(vlo, vhi));
                        const __m128i c0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(col32 + x));
                        const __m128i c1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(col32 + x + 4u));
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(col32 + x), _mm_add_epi32(c0, vlo));
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(col32 + x + 4u), _mm_add_epi32(c1, vhi));
                        if (++vecIter == 16384u) {
                            alignas(16) uint32_t lanes[4];
                            _mm_store_si128(reinterpret_cast<__m128i*>(lanes), vsum32);
                            csum += uint64_t(lanes[0]) + lanes[1] + lanes[2] + lanes[3];
                            vsum32 = zero;
                            vecIter = 0;
                        }
                    }
                    alignas(16) uint32_t lanes[4];
                    _mm_store_si128(reinterpret_cast<__m128i*>(lanes), vsum32);
                    csum += uint64_t(lanes[0]) + lanes[1] + lanes[2] + lanes[3];
                }
                for (; x < x1; ++x) {
                    const uint32_t s = r[x];
                    csum += s;
                    col32[x] += s;
                    if (s < min_)
                        min_ = s;
                    if (s > max_)
                        max_ = s;
                }
                cellRow[gx] += csum;
                cellRowN[gx] += (x1 - x0);
                rs += csum;
            }
            if (ranVec) {
                const uint32_t rowMin = static_cast<uint32_t>(_mm_extract_epi16(_mm_minpos_epu16(vmin), 0));
                const uint32_t invMax = static_cast<uint32_t>(_mm_extract_epi16(_mm_minpos_epu16(_mm_xor_si128(vmax, allOnes)), 0));
                const uint32_t rowMax = 0xFFFFu - invMax;
                if (rowMin < min_)
                    min_ = rowMin;
                if (rowMax > max_)
                    max_ = rowMax;
            }
            rowSum_[y] = rs;
            sum_ += rs;
            if (++colSum32Rows_ >= 32768u)
                FlushColSum32();

            // 4-way unrolled full-resolution Q6 histogram (exact uint16 sample value).
            uint32_t xh = 0;
            for (; xh + 4u <= hw_; xh += 4u) {
                ++hist[r[xh]];
                ++hist[r[xh + 1u]];
                ++hist[r[xh + 2u]];
                ++hist[r[xh + 3u]];
            }
            for (; xh < hw_; ++xh)
                ++hist[r[xh]];

            // 8-pixel block grain (exact 64-bit squared second differences).
            const uint16_t* const rUp = vInterior ? (half + size_t(y - 1u) * hw_) : nullptr;
            const uint16_t* const rDn = vInterior ? (half + size_t(y + 1u) * hw_) : nullptr;
            const size_t rowBlockBase = size_t(y / kGrainBlock) * bw_;
            auto addGrainScalar = [&](uint32_t x) {
                const int64_t s = int64_t(r[x]);
                int64_t sq = 0;
                uint32_t n = 0;
                if (x >= 1u && x + 1u < hw_) {
                    const int64_t d = int64_t(r[x - 1u]) - 2 * s + int64_t(r[x + 1u]);
                    sq += d * d;
                    ++n;
                }
                if (vInterior) {
                    const int64_t d = int64_t(rUp[x]) - 2 * s + int64_t(rDn[x]);
                    sq += d * d;
                    ++n;
                }
                if (n != 0) {
                    const size_t b = rowBlockBase + (x / kGrainBlock);
                    blockSq_[b] += uint64_t(sq);
                    blockN_[b] += n;
                }
            };
            const uint32_t firstEnd = (std::min)(uint32_t(kGrainBlock), hw_);
            for (uint32_t x = 0; x < firstEnd; ++x)
                addGrainScalar(x);
            uint32_t x = kGrainBlock;
            for (uint32_t bx = 1u; x + kGrainBlock < hw_; ++bx, x += kGrainBlock) {
                const __m128i vL = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r + x - 1u));
                const __m128i vC = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r + x));
                const __m128i vR = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r + x + 1u));
                __m128i bsqVec = sumSqSecondDiff8Vec(vL, vC, vR);
                uint32_t bn = kGrainBlock;
                if (vInterior) {
                    const __m128i vU = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rUp + x));
                    const __m128i vD = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rDn + x));
                    bsqVec = _mm_add_epi64(bsqVec, sumSqSecondDiff8Vec(vU, vC, vD));
                    bn += kGrainBlock;
                }
                blockSq_[rowBlockBase + bx] += hsum64(bsqVec);
                blockN_[rowBlockBase + bx] += bn;
            }
            for (; x < hw_; ++x)
                addGrainScalar(x);
        }
        FlushColSum32();
#else
        AddRowsScalar(half, rowBegin, rowEnd);
#endif
    }

    void Finish(Record* rec) const
    {
        *rec = Record();
        rec->halfWidth = hw_;
        rec->halfHeight = hh_;
        const uint64_t n = uint64_t(hw_) * hh_;
        rec->pixelCount = uint32_t(n);
        // The record histogram: each axis-code bin is the total of its 64 Q6 values (the declared 1024-bin layout).
        if (q6Hist_.size() == kQ6Values)
            for (uint32_t bin = 0; bin < kHistBins; ++bin) {
                uint32_t total = 0;
                const uint32_t* q = q6Hist_.data() + size_t(bin) * kQ6PerBin;
                for (uint32_t f = 0; f < kQ6PerBin; ++f)
                    total += q[f];
                rec->hist[bin] = total;
            }
        if (n == 0)
            return;
        rec->mean = uint32_t(sum_ / n);
        rec->minCode = min_;
        rec->maxCode = max_;
        rec->p01 = Percentile((n + 99u) / 100u);
        rec->p50 = Percentile((n + 1u) / 2u);
        rec->p99 = Percentile((n * 99u + 99u) / 100u);
        // Evidence rect: rows/cols whose mean exceeds p1 + (p99 - p1) / 16. The rect keeps its v1 rule bit for bit for every
        // input (gate cb-chk r1 MUST 1): its p1 / p99 are the centres of the record bins that hold them (RectPercentile), not
        // the exact record percentiles. The half plane is a 2x2 mean (multiples of 16 for ten-bit input), so "exact p1 + 32"
        // would not reproduce v1.
        const uint32_t rect01 = RectPercentile(rec->hist, (n + 99u) / 100u);
        const uint32_t rect99 = RectPercentile(rec->hist, (n * 99u + 99u) / 100u);
        const uint32_t span = rect99 > rect01 ? rect99 - rect01 : 0u;
        const uint64_t thr = uint64_t(rect01) + (span >> kRectFractionShift);
        bool found = false;
        uint32_t y0 = 0, y1 = 0, x0 = 0, x1 = 0;
        for (uint32_t y = 0; y < hh_; ++y)
            if (rowSum_[y] / hw_ > thr) {
                if (!found)
                    y0 = y;
                y1 = y + 1u;
                found = true;
            }
        bool foundX = false;
        for (uint32_t x = 0; x < hw_; ++x)
            if (colSum_[x] / hh_ > thr) {
                if (!foundX)
                    x0 = x;
                x1 = x + 1u;
                foundX = true;
            }
        if (found && foundX) {
            rec->rectFound = 1;
            rec->rectX0 = x0;
            rec->rectX1 = x1;
            rec->rectY0 = y0;
            rec->rectY1 = y1;
        } else {
            rec->rectX1 = hw_;
            rec->rectY1 = hh_;
        }
        // Grain: median over blocks of sqrt(mean of the squared second differences).
        std::vector<uint32_t> rms;
        rms.reserve(blockSq_.size());
        for (size_t b = 0; b < blockSq_.size(); ++b)
            if (blockN_[b] != 0)
                rms.push_back(Isqrt64(blockSq_[b] / blockN_[b]));
        if (!rms.empty()) {
            rec->grain = static_cast<uint32_t>(RobustStats::MedianInPlace(rms, RobustStats::MedianRule::Upper));   // = sorted[n / 2], exact
        }
        // The cell grid (v2): found only when every cell has pixels (a plane of at least 32 x 18).
        bool allCells = true;
        for (uint32_t c = 0; c < kGridCells; ++c)
            if (cellN_[c] == 0)
                allCells = false;
        if (allCells) {
            rec->gridFound = 1;
            for (uint32_t c = 0; c < kGridCells; ++c)
                rec->cells[c] = uint32_t(cellSum_[c] / cellN_[c]);
        }
    }

private:
    // The exact sample value (Q6, the 16-bit half-plane scale) of the smallest value whose cumulative count reaches `target`.
    uint32_t Percentile(uint64_t target) const
    {
        const int i = FirstBinReaching<uint64_t>(q6Hist_.data(), static_cast<int>(kQ6Values), target);
        return i >= 0 ? static_cast<uint32_t>(i) : kQ6Values - 1u;
    }

    // The rect rule's p1 / p99 (unchanged from v1): the Q6 centre of the smallest RECORD bin (1024 whole-code bins) whose
    // cumulative count reaches `target`. It reads the summed record bins, so no sample is narrowed here.
    static uint32_t RectPercentile(const uint32_t* recordBins, uint64_t target)
    {
        const int i = FirstBinReaching<uint64_t>(recordBins, static_cast<int>(kHistBins), target);
        return Vpv::AnalysisDomain::BinCenterQ6(i >= 0 ? static_cast<uint32_t>(i) : kHistBins - 1u);
    }

    void FlushColSum32()
    {
        if (colSum32Rows_ == 0u)
            return;
        for (uint32_t x = 0; x < hw_; ++x) {
            colSum_[x] += colSum32_[x];
            colSum32_[x] = 0u;
        }
        colSum32Rows_ = 0u;
    }

    uint32_t hw_ = 0, hh_ = 0, bw_ = 0, bh_ = 0;
    std::vector<uint32_t> q6Hist_;   // kQ6Values counts after Reset: one per 16-bit half-plane sample value
    uint64_t sum_ = 0;
    uint32_t min_ = 0xFFFFu;
    uint32_t max_ = 0;
    std::vector<uint64_t> rowSum_, colSum_, blockSq_;
    std::vector<uint32_t> colSum32_;
    uint32_t colSum32Rows_ = 0;
    std::vector<uint32_t> blockN_;
    uint64_t cellSum_[kGridCells] = {};
    uint32_t cellN_[kGridCells] = {};
    uint32_t cellColStart_[kGridCols] = {};
    uint32_t cellColEnd_[kGridCols] = {};
    std::vector<uint32_t> rowCell_, colCell_;
};

// The one-shot form over a half plane (hw x hh uint16, tightly packed): the record, rest of `out` zero. False on bad input.
inline bool ComputeRecord(const uint16_t* half, uint32_t hw, uint32_t hh, uint8_t* out, size_t outBytes)
{
    if (half == nullptr || out == nullptr || outBytes < sizeof(Record) || hw == 0 || hh == 0)
        return false;
    Accumulator acc;
    acc.Reset(hw, hh);
    acc.AddRows(half, 0, hh);
    Record rec;
    acc.Finish(&rec);
    std::memset(out, 0, outBytes);
    std::memcpy(out, &rec, sizeof(rec));
    return true;
}

// counts[i] / total as `Acc` (the veto signature's normalised histogram); the division is in Acc, as the veto always did.
template <class Acc, class C, class T>
inline void Fractions(const C* counts, size_t n, T total, Acc* out)
{
    for (size_t i = 0; i < n; ++i)
        out[i] = static_cast<Acc>(counts[i]) / total;
}

// A 1024-bin histogram of 10-bit codes (the veto grid's active-rows histogram, per-frame percentile reads).
struct Histogram10 {
    uint32_t bins[kHistBins] = {};
    void Clear() { std::memset(bins, 0, sizeof(bins)); }
    void Add(uint32_t code10) { ++bins[(std::min)(code10, kHistBins - 1u)]; }
    uint64_t CountAtOrAbove(int code) const
    {
        uint64_t n = 0;
        for (int c = (std::max)(code, 0); c < static_cast<int>(kHistBins); ++c)
            n += bins[c];
        return n;
    }
    // First code whose cumulative count reaches `target` (double compare, as the veto's p99.9), or -1.
    int CodeReaching(double target) const { return FirstBinReaching<double>(bins, static_cast<int>(kHistBins), target); }
};

// ---- the matcher's coarse luma histogram (M3) --------------------------------------------------------------------------------
// The matcher's 1/32 luma (8-bit-like codes) counted in 16 bins of 16 codes over the texels whose centres are inside the active
// picture (the picture's own rect, U8); the distance of two frames is the L1 of the INTEGER counts over the picture's texel
// count, 0..2 (a cut changes it, a hard pan does not). It is the histogram input of U7's matcher cut rule
// (CutFadeJudge::TrustCut). CoarseBin / CoarseL1 are the CPU twin; CoarseHistHeader / CoarseHistBody are the matcher's GPU
// text, moved byte-for-byte from motion/estimation/matcher/DejudderWarp.cpp (FRAME_TRUST_HEADER / FRAME_TRUST_BODY, M3 block): one work
// group of 256, the kernel provides `i` (local index), samplers hist_a / hist_b (the 1/32 luma of A and B), the helpers
// in_picture_(centre) and picture_texels_(size, 32.0), and consumes the result as `hist_d`.
constexpr int kCoarseBins = 16;
constexpr float kCoarseBinCodes = 16.0f;   // codes per bin

inline int CoarseBin(float code)
{
    const int b = static_cast<int>(code / kCoarseBinCodes);   // truncates towards zero, like GLSL int()
    return (std::min)((std::max)(b, 0), kCoarseBins - 1);
}

// L1 of two kCoarseBins-bin integer-count histograms over the picture's texel count (floor 1), float arithmetic in bin order.
inline float CoarseL1(const uint32_t* a, const uint32_t* b, float pictureTexels)
{
    float d = 0.0f;
    for (int j = 0; j < kCoarseBins; ++j)
        d += std::fabs(static_cast<float>(a[j]) - static_cast<float>(b[j]));
    return d / (std::max)(pictureTexels, 1.0f);
}

// The shared-memory declaration (the kernel guards it with its own `#ifdef REGIONAL`; no leading newline).
inline const char* CoarseHistHeader()
{
    return R"GLSL(shared uint hist_bins_[32];   // M3: A's 16 bins, then B's (integer counts)
)GLSL";
}

// The histogram sweep and the distance `hist_d` (no leading newline; the kernel guards it with `#ifdef REGIONAL`).
inline const char* CoarseHistBody()
{
    return R"GLSL(// M3: the change of the 1/32 luma histograms (16 bins of 16 codes), L1 of
// the normalised histograms (0..2): a cut changes it, a hard pan does not.
float hist_d = 0.0;
ivec2 ls_ = textureSize(hist_a, 0);
int lc_ = ls_.x * ls_.y;
float hist_n = picture_texels_(ls_, 32.0);   // 1/32 texels inside the picture
// One sweep into shared integer bins (efficiency, owner 2026-10-14: was 16
// sweeps with a reduction each); the counts and so the result are the same.
if (i < 32u)
    hist_bins_[i] = 0u;
barrier();
for (int k = int(i); k < lc_; k += 256) {
    ivec2 p = ivec2(k % ls_.x, k / ls_.x);
    if (!in_picture_((vec2(p) + vec2(0.5)) * 32.0))
        continue;
    atomicAdd(hist_bins_[clamp(int(texelFetch(hist_a, p, 0).r / 16.0), 0, 15)], 1u);
    atomicAdd(hist_bins_[16 + clamp(int(texelFetch(hist_b, p, 0).r / 16.0), 0, 15)], 1u);
}
barrier();
if (i == 0u) {
    for (int j = 0; j < 16; j++)
        hist_d += abs(float(hist_bins_[j]) - float(hist_bins_[16 + j]));
    hist_d /= max(hist_n, 1.0);
}
)GLSL";
}

} // namespace SourceStats
} // namespace VpUnit
