#include "SoakV3Stamp.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_set>

namespace Vpv::SoakV3 {

namespace {

void PackPayload(const StampPayload& p, std::array<uint8_t, 12>& out) noexcept {
    out[0] = static_cast<uint8_t>((p.frameIndex >> 24) & 0xFFu);
    out[1] = static_cast<uint8_t>((p.frameIndex >> 16) & 0xFFu);
    out[2] = static_cast<uint8_t>((p.frameIndex >> 8) & 0xFFu);
    out[3] = static_cast<uint8_t>((p.frameIndex >> 0) & 0xFFu);
    out[4] = p.cadencePhase;
    out[5] = static_cast<uint8_t>((p.sourcePtsTick24 >> 16) & 0xFFu);
    out[6] = static_cast<uint8_t>((p.sourcePtsTick24 >> 8) & 0xFFu);
    out[7] = static_cast<uint8_t>((p.sourcePtsTick24 >> 0) & 0xFFu);
    out[8] = p.sceneSegmentId;
    out[9] = static_cast<uint8_t>(((static_cast<uint8_t>(p.barGeometryTag) & 0x0Fu) << 4) |
                                  (p.reserved4 & 0x0Fu));
    const uint16_t crc = Crc16CcittFalse(out.data(), 10);
    out[10] = static_cast<uint8_t>((crc >> 8) & 0xFFu);
    out[11] = static_cast<uint8_t>(crc & 0xFFu);
}

bool UnpackAndVerify(const std::array<uint8_t, 12>& b, StampPayload& out) noexcept {
    const uint16_t got = static_cast<uint16_t>((static_cast<uint16_t>(b[10]) << 8) | b[11]);
    if (got != Crc16CcittFalse(b.data(), 10)) return false;

    out.frameIndex = (static_cast<uint32_t>(b[0]) << 24) |
                     (static_cast<uint32_t>(b[1]) << 16) |
                     (static_cast<uint32_t>(b[2]) << 8) |
                     (static_cast<uint32_t>(b[3]) << 0);
    out.cadencePhase = b[4];
    out.sourcePtsTick24 = (static_cast<uint32_t>(b[5]) << 16) |
                          (static_cast<uint32_t>(b[6]) << 8) |
                          (static_cast<uint32_t>(b[7]) << 0);
    out.sceneSegmentId = b[8];
    out.barGeometryTag = static_cast<BarGeometryTag>((b[9] >> 4) & 0x0Fu);
    out.reserved4 = b[9] & 0x0Fu;
    return true;
}

double SampleCell(const uint16_t* luma, uint32_t stridePx, uint32_t frameW, uint32_t frameH,
                  const Rect& copyRect, uint32_t uPx, uint32_t col, uint32_t row,
                  const CoordTransform& xform, bool& ok) noexcept {
    const double cellX0 = static_cast<double>(copyRect.x + (col + 1u) * uPx);
    const double cellY0 = static_cast<double>(copyRect.y + row * uPx);
    const double lo = StampLayout::kInnerLo * static_cast<double>(uPx);
    const double hi = StampLayout::kInnerHi * static_cast<double>(uPx);
    const double step = (std::max)(0.5, 0.25 * static_cast<double>(uPx));

    double sum = 0.0;
    int count = 0;
    for (double dy = lo; dy <= hi + 1e-9; dy += step) {
        for (double dx = lo; dx <= hi + 1e-9; dx += step) {
            double fx = cellX0 + dx;
            double fy = cellY0 + dy;
            xform.MapSourceToFrame(cellX0 + dx, cellY0 + dy, frameW, frameH, fx, fy);
            if (!std::isfinite(fx) || !std::isfinite(fy) ||
                fx < 0.0 || fy < 0.0 ||
                fx >= static_cast<double>(frameW) || fy >= static_cast<double>(frameH)) {
                ok = false;
                return 0.0;
            }
            const double floorX = std::floor(fx);
            const double floorY = std::floor(fy);
            if (floorX < 0.0 || floorY < 0.0 ||
                floorX >= static_cast<double>(frameW) || floorY >= static_cast<double>(frameH)) {
                ok = false;
                return 0.0;
            }
            const int64_t ix = static_cast<int64_t>(floorX);
            const int64_t iy = static_cast<int64_t>(floorY);
            if (ix < 0 || iy < 0 ||
                static_cast<uint64_t>(ix) >= frameW || static_cast<uint64_t>(iy) >= frameH) {
                ok = false;
                return 0.0;
            }
            sum += static_cast<double>(
                luma[static_cast<size_t>(iy) * stridePx + static_cast<size_t>(ix)]);
            ++count;
        }
    }
    ok = (count > 0);
    return ok ? (sum / count) : 0.0;
}

CopyDecodeResult ReadCopy(const uint16_t* luma, uint32_t stridePx, uint32_t frameW, uint32_t frameH,
                          const Rect& copyRect, uint32_t uPx,
                          const CoordTransform& xform, double minContrastAbs) noexcept {
    CopyDecodeResult res{};
    double sumHi = 0.0;
    double sumLo = 0.0;
    int cHi = 0;
    int cLo = 0;
    for (uint32_t col = 0; col < StampLayout::kDataCols; ++col) {
        bool ok = false;
        const double v = SampleCell(luma, stridePx, frameW, frameH, copyRect, uPx, col, 0u, xform, ok);
        if (!ok) return res;
        if ((col & 1u) == 0u) { sumHi += v; ++cHi; }
        else { sumLo += v; ++cLo; }
    }
    if (cHi == 0 || cLo == 0) return res;
    res.measuredHi = sumHi / cHi;
    res.measuredLow = sumLo / cLo;
    res.contrast = res.measuredHi - res.measuredLow;
    if (res.contrast < minContrastAbs) return res;

    const double margin = StampLevels::kBitBandMarginFrac * res.contrast;
    const double outerTol = StampLevels::kBitOuterTolFrac * res.contrast;
    const double loMin = res.measuredLow - outerTol;
    const double loMax = res.measuredLow + margin;
    const double hiMin = res.measuredHi - margin;
    const double hiMax = res.measuredHi + outerTol;

    std::array<uint8_t, 12> bytes{};
    for (uint32_t row = 0; row < StampLayout::kDataRows; ++row) {
        for (uint32_t col = 0; col < StampLayout::kDataCols; ++col) {
            bool ok = false;
            const double v = SampleCell(luma, stridePx, frameW, frameH, copyRect, uPx, col, row + 1u, xform, ok);
            if (!ok) return res;

            uint8_t bit = 0u;
            double dev = 0.0;
            if (v >= loMin && v <= loMax) {
                bit = 0u;
                dev = std::abs(v - res.measuredLow) / res.contrast;
            } else if (v >= hiMin && v <= hiMax) {
                bit = 1u;
                dev = std::abs(v - res.measuredHi) / res.contrast;
            } else if (v > loMax && v < hiMin) {
                // Cell sits strictly inside the inter-rail deadband -> mixed/blended frame!
                ++res.deadbandCellCount;
                res.mixed = true;
                dev = (std::min)(std::abs(v - res.measuredLow), std::abs(v - res.measuredHi)) / res.contrast;
                bit = (v >= 0.5 * (res.measuredLow + res.measuredHi)) ? 1u : 0u;
            } else {
                // Wildly outside [lo - outerTol, hi + outerTol] (clipped / corrupted).
                ++res.outOfBandCellCount;
                dev = (std::min)(std::abs(v - res.measuredLow), std::abs(v - res.measuredHi)) / res.contrast;
                bit = (v >= 0.5 * (res.measuredLow + res.measuredHi)) ? 1u : 0u;
            }
            if (dev > res.maxBitDeviationFrac) {
                res.maxBitDeviationFrac = dev;
            }

            const uint32_t bitIdx = row * StampLayout::kDataCols + col;
            bytes[bitIdx / 8u] = static_cast<uint8_t>((bytes[bitIdx / 8u] << 1) | bit);
        }
    }
    if (res.deadbandCellCount > 0u || res.outOfBandCellCount > 0u) {
        res.valid = false;
        return res;
    }
    res.valid = UnpackAndVerify(bytes, res.payload);
    return res;
}

void FillCell(uint16_t* luma, uint32_t stridePx, uint32_t x0, uint32_t y0,
              uint32_t uPx, uint16_t val) noexcept {
    for (uint32_t dy = 0; dy < uPx; ++dy) {
        uint16_t* line = luma + static_cast<size_t>(y0 + dy) * stridePx + x0;
        for (uint32_t dx = 0; dx < uPx; ++dx) line[dx] = val;
    }
}

void EncodeSingleCopyRaw(uint16_t* luma, uint32_t stridePx, const Rect& copyRect, uint32_t uPx,
                         uint16_t lowCode, uint16_t highCode, const StampPayload& payload) noexcept {
    // Paint full 18u x 7u block to quiet lowCode first.
    for (uint32_t dy = 0; dy < copyRect.h; ++dy) {
        uint16_t* row = luma + static_cast<size_t>(copyRect.y + dy) * stridePx + copyRect.x;
        for (uint32_t dx = 0; dx < copyRect.w; ++dx) row[dx] = lowCode;
    }
    // Row 0: alternating sync 1,0,1,0,...
    for (uint32_t col = 0; col < StampLayout::kDataCols; ++col) {
        if ((col & 1u) == 0u) {
            FillCell(luma, stridePx, copyRect.x + (col + 1u) * uPx, copyRect.y, uPx, highCode);
        }
    }
    // Rows 1..6: 96 data bits MSB first
    std::array<uint8_t, 12> bytes{};
    PackPayload(payload, bytes);
    for (uint32_t row = 0; row < StampLayout::kDataRows; ++row) {
        for (uint32_t col = 0; col < StampLayout::kDataCols; ++col) {
            const uint32_t bitIdx = row * StampLayout::kDataCols + col;
            const uint8_t bit = (bytes[bitIdx / 8u] >> (7u - (bitIdx % 8u))) & 1u;
            if (bit) {
                FillCell(luma, stridePx, copyRect.x + (col + 1u) * uPx,
                         copyRect.y + (row + 1u) * uPx, uPx, highCode);
            }
        }
    }
}

bool IsExcludedPixel(uint32_t x, uint32_t y, const Rect* exclA, const Rect* exclB) noexcept {
    if (exclA && exclA->ContainsPoint(x, y)) return true;
    if (exclB && exclB->ContainsPoint(x, y)) return true;
    return false;
}

// Monotone bisection inverse of NlsMap(u_out) = u_src in [0, 1].
// 40 iterations yields interval width 2^-40 (~9e-13), well tighter than 1e-6.
double InvertNlsMap(double targetSrc, double effectiveRatio, double curve,
                    int geometry, double centerProtection) noexcept {
    const double y = std::clamp(targetSrc, 0.0, 1.0);
    double lo = 0.0;
    double hi = 1.0;
    for (int iter = 0; iter < 40; ++iter) {
        const double mid = 0.5 * (lo + hi);
        const double v = NlsMap(mid, effectiveRatio, curve, geometry, centerProtection);
        if (v < y) lo = mid;
        else hi = mid;
    }
    return 0.5 * (lo + hi);
}

} // namespace

StampLevels ComputeModerateLevels(BitDepth depth, RangeMode range) noexcept {
    const int bits = static_cast<int>(depth);
    StampLevels out{};
    out.minContrastAbs = StampLevels::kMinContrast * static_cast<double>(1u << bits);
    if (range == RangeMode::Limited) {
        const double lo = static_cast<double>(16 << (bits - 8));
        const double hi = static_cast<double>(235 << (bits - 8));
        out.lowCode = static_cast<uint16_t>(std::llround(lo + StampLevels::kNormLo * (hi - lo)));
        out.highCode = static_cast<uint16_t>(std::llround(lo + StampLevels::kNormHi * (hi - lo)));
    } else {
        const double maxVal = static_cast<double>((1u << bits) - 1u);
        out.lowCode = static_cast<uint16_t>(std::llround(StampLevels::kNormLo * maxVal));
        out.highCode = static_cast<uint16_t>(std::llround(StampLevels::kNormHi * maxVal));
    }
    out.midpoint = 0.5 * (static_cast<double>(out.lowCode) + static_cast<double>(out.highCode));
    return out;
}

bool MakeStampLayout(uint32_t frameW, uint32_t frameH, StampLayout& out) noexcept {
    if (frameW < 640u || frameH < 120u) {
        return false;
    }
    // Cell size derived from 1080p baseline (4 px / 1080 = 1 / 270; yields 4 at 1080p, 8 at 4K).
    out.uPx = (std::max)(4u, (frameH + 135u) / 270u);

    // General 4:3 (Academy pillarbox) ∩ 2.39:1 (Scope letterbox) common active area.
    constexpr double kAcademy43 = 4.0 / 3.0;
    constexpr double kScope239 = 2.39;
    const double fw = static_cast<double>(frameW);
    const double fh = static_cast<double>(frameH);

    uint32_t padX = 0u;
    const double academyW = fh * kAcademy43;
    if (fw > academyW) {
        padX = static_cast<uint32_t>(std::ceil(0.5 * (fw - academyW)));
    }
    uint32_t padY = 0u;
    const double scopeH = fw / kScope239;
    if (fh > scopeH) {
        padY = static_cast<uint32_t>(std::ceil(0.5 * (fh - scopeH)));
    }
    if (2u * padX >= frameW || 2u * padY >= frameH) {
        return false;
    }

    const Rect active{ padX, padY, frameW - 2u * padX, frameH - 2u * padY };
    const uint32_t bw = StampLayout::kTotalColsU * out.uPx;
    const uint32_t bh = StampLayout::kTotalRowsU * out.uPx;
    const uint32_t inset = StampLayout::kAnchorU * out.uPx;
    if (active.w < (2u * inset + bw) || active.h < (2u * inset + bh)) {
        return false;
    }
    out.copyA = Rect{ active.x + inset, active.y + inset, bw, bh };
    out.copyB = Rect{ active.x + active.w - inset - bw, active.y + active.h - inset - bh, bw, bh };
    return !out.copyA.Overlaps(out.copyB);
}

Rect GetPayloadRect(const Rect& copyRect, uint32_t uPx) noexcept {
    return Rect{
        copyRect.x + uPx,
        copyRect.y + uPx,
        StampLayout::kDataCols * uPx,
        StampLayout::kDataRows * uPx
    };
}

void GetExcludedRois(const StampLayout& layout, uint32_t frameW, uint32_t frameH,
                     Rect& outA, Rect& outB) noexcept {
    const uint32_t guard = StampLayout::kGuardRoiU * layout.uPx;
    outA = layout.copyA.Expand(guard, frameW, frameH);
    outB = layout.copyB.Expand(guard, frameW, frameH);
}

bool IsSubstantiallyOccluded(const Rect& copyRect, uint32_t uPx,
                             const std::vector<ManifestBox>& manifest) {
    const uint64_t stampArea = copyRect.Area();
    if (stampArea == 0u || manifest.empty()) return false;
    const Rect syncRect{
        copyRect.x + uPx,
        copyRect.y,
        StampLayout::kDataCols * uPx,
        uPx
    };
    const uint64_t syncArea = syncRect.Area();
    const Rect payloadRect = GetPayloadRect(copyRect, uPx);
    const uint64_t payloadArea = payloadRect.Area();

    // Exact pixel union bitmap over copyRect so overlapping manifest boxes are never double-counted.
    std::vector<uint8_t> covered(static_cast<size_t>(stampArea), 0u);
    for (const auto& m : manifest) {
        const Rect bi = copyRect.Intersect(m.bounds);
        if (bi.Empty()) continue;
        const uint32_t rx0 = bi.x - copyRect.x;
        const uint32_t ry0 = bi.y - copyRect.y;
        for (uint32_t dy = 0; dy < bi.h; ++dy) {
            uint8_t* row = covered.data() + static_cast<size_t>(ry0 + dy) * copyRect.w + rx0;
            std::fill_n(row, bi.w, static_cast<uint8_t>(1u));
        }
    }

    uint64_t uniqueBoxOverlap = 0u;
    uint64_t uniqueSyncOverlap = 0u;
    uint64_t uniqueDataOverlap = 0u;
    for (uint32_t dy = 0; dy < copyRect.h; ++dy) {
        const uint32_t py = copyRect.y + dy;
        const bool inSyncY =
            !syncRect.Empty() && py >= syncRect.y && py < (syncRect.y + syncRect.h);
        const bool inPayloadY =
            !payloadRect.Empty() && py >= payloadRect.y && py < (payloadRect.y + payloadRect.h);
        const uint8_t* row = covered.data() + static_cast<size_t>(dy) * copyRect.w;
        for (uint32_t dx = 0; dx < copyRect.w; ++dx) {
            if (!row[dx]) continue;
            ++uniqueBoxOverlap;
            const uint32_t px = copyRect.x + dx;
            if (inSyncY && px >= syncRect.x && px < (syncRect.x + syncRect.w)) {
                ++uniqueSyncOverlap;
            } else if (inPayloadY && px >= payloadRect.x && px < (payloadRect.x + payloadRect.w)) {
                ++uniqueDataOverlap;
            }
        }
    }

    const bool boxSubstantial =
        uniqueBoxOverlap * StampLayout::kOcclusionBoxDenominator >=
        stampArea * StampLayout::kOcclusionBoxNumerator;
    const bool syncSubstantial =
        (syncArea > 0u) &&
        (uniqueSyncOverlap * StampLayout::kOcclusionDataDenominator >=
         syncArea * StampLayout::kOcclusionDataNumerator);
    const bool dataSubstantial =
        (payloadArea > 0u) &&
        (uniqueDataOverlap * StampLayout::kOcclusionDataDenominator >=
         payloadArea * StampLayout::kOcclusionDataNumerator);
    return boxSubstantial || syncSubstantial || dataSubstantial;
}

uint16_t Crc16CcittFalse(const uint8_t* data, size_t len) noexcept {
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x8000u) ? static_cast<uint16_t>((crc << 1) ^ 0x1021u)
                                  : static_cast<uint16_t>(crc << 1);
        }
    }
    return crc;
}

double NlsMap(double coordinate, double effectiveRatio, double curve,
              int geometry, double centerProtection) noexcept {
    const double centered = coordinate * 2.0 - 1.0;
    const double radius = std::abs(centered);
    double mappedRadius = 0.0;

    if (geometry == 0 || centerProtection <= 0.0) {
        mappedRadius = effectiveRatio * radius -
                       (effectiveRatio - 1.0) * (radius > 0.0 ? std::pow(radius, curve) : 0.0);
    } else if (radius <= centerProtection) {
        mappedRadius = radius * effectiveRatio;
    } else {
        const double span = 1.0 - centerProtection;
        const double t = std::clamp((radius - centerProtection) / span, 0.0, 1.0);
        const double t2 = t * t;
        const double t3 = t2 * t;
        const double t4 = t3 * t;
        const double t5 = t4 * t;
        const double startPosition = centerProtection * effectiveRatio;
        const double startSlope = effectiveRatio;
        const double edgeSlope = (std::max)(0.20, 1.0 - 0.5 * (effectiveRatio - 1.0) * curve);
        const double h00 = 1.0 - 10.0 * t3 + 15.0 * t4 - 6.0 * t5;
        const double h10 = t - 6.0 * t3 + 8.0 * t4 - 3.0 * t5;
        const double h01 = 10.0 * t3 - 15.0 * t4 + 6.0 * t5;
        const double h11 = -4.0 * t3 + 7.0 * t4 - 3.0 * t5;
        mappedRadius = h00 * startPosition + h10 * span * startSlope + h01 + h11 * span * edgeSlope;
    }
    return (centered < 0.0 ? -mappedRadius : mappedRadius) * 0.5 + 0.5;
}

bool ValidAnamorphicLens(double lens) noexcept {
    return std::isfinite(lens) && lens >= 0.5 && lens <= 2.0;
}

double AnamorphicPhysicalTarget(bool configured, double screen, double outputAspect, double lens) noexcept {
    const double aspect = configured ? screen : (outputAspect * lens);
    return (ValidAnamorphicLens(lens) && std::isfinite(aspect) && aspect > 0.0) ? aspect : 0.0;
}

void CoordTransform::MapSourceToFrame(double sx, double sy, uint32_t frameW, uint32_t frameH,
                                      double& fx, double& fy) const noexcept {
    const double fw = static_cast<double>(frameW);
    const double fh = static_cast<double>(frameH);
    const double sw = static_cast<double>(srcWidth > 0u ? srcWidth : frameW);
    const double sh = static_cast<double>(srcHeight > 0u ? srcHeight : frameH);

    switch (kind) {
        case CoordTransformKind::Direct:
            fx = sx;
            fy = sy;
            break;
        case CoordTransformKind::Rebase:
            fx = sx * rebase.scaleX + rebase.offsetX;
            fy = sy * rebase.scaleY + rebase.offsetY;
            break;
        case CoordTransformKind::Nls: {
            const double span = (std::max)(1e-9, nls.activeHi - nls.activeLo);
            const double uSrc = sx / (std::max)(1.0, sw);
            const double vSrc = sy / (std::max)(1.0, sh);
            // Shader samples out(u_out) = src(NlsMap(u_out)); invert NlsMap to find where u_src landed.
            if (nls.warpAxis == 0) {
                const double target = std::clamp((uSrc - nls.activeLo) / span, 0.0, 1.0);
                const double uOutNorm = InvertNlsMap(target, nls.stretchRatio, nls.curve,
                                                     nls.geometry, nls.centerProtection);
                fx = (nls.activeLo + uOutNorm * span) * fw;
                fy = vSrc * fh;
            } else {
                const double target = std::clamp((vSrc - nls.activeLo) / span, 0.0, 1.0);
                const double vOutNorm = InvertNlsMap(target, nls.stretchRatio, nls.curve,
                                                     nls.geometry, nls.centerProtection);
                fx = uSrc * fw;
                fy = (nls.activeLo + vOutNorm * span) * fh;
            }
            break;
        }
        case CoordTransformKind::Anamorphic: {
            const double scaledX = (sx / (std::max)(1.0, sw)) * fw;
            const double scaledY = (sy / (std::max)(1.0, sh)) * fh;
            fx = scaledX;
            fy = scaledY;
            if (!ValidAnamorphicLens(anamorphic.lens)) break;
            const double physicalTarget = AnamorphicPhysicalTarget(
                anamorphic.screenConfigured, anamorphic.screenAspect,
                anamorphic.outputAspect, anamorphic.lens);
            const double rasterAspect = physicalTarget / anamorphic.lens;
            const double srcOverRaster = (anamorphic.sourceAspect / anamorphic.lens) /
                                         (std::max)(1e-9, rasterAspect);
            const double cx = 0.5 * fw;
            const double cy = 0.5 * fh;
            if (srcOverRaster >= 1.0) {
                const double scaleY = 1.0 / srcOverRaster;
                fx = scaledX;
                fy = cy + (scaledY - cy) * scaleY + anamorphic.verticalPadShift * fh;
            } else {
                fx = cx + (scaledX - cx) * srcOverRaster;
                fy = scaledY + anamorphic.verticalPadShift * fh;
            }
            break;
        }
    }
}

void EncodeSingleCopyLuma(uint16_t* luma, uint32_t stridePx, const Rect& copyRect, uint32_t uPx,
                          BitDepth depth, RangeMode range, const StampPayload& payload) noexcept {
    const StampLevels lv = ComputeModerateLevels(depth, range);
    EncodeSingleCopyRaw(luma, stridePx, copyRect, uPx, lv.lowCode, lv.highCode, payload);
}

void EncodeDualStampLuma(uint16_t* luma, uint32_t stridePx, uint32_t /*frameW*/, uint32_t /*frameH*/,
                         BitDepth depth, RangeMode range,
                         const StampLayout& layout, const StampPayload& payload) noexcept {
    EncodeSingleCopyLuma(luma, stridePx, layout.copyA, layout.uPx, depth, range, payload);
    EncodeSingleCopyLuma(luma, stridePx, layout.copyB, layout.uPx, depth, range, payload);
}

void EncodeDualStampRawCodes(uint16_t* luma, uint32_t stridePx,
                             const StampLayout& layout, const StampPayload& payload,
                             uint16_t lowCode, uint16_t highCode) noexcept {
    EncodeSingleCopyRaw(luma, stridePx, layout.copyA, layout.uPx, lowCode, highCode, payload);
    EncodeSingleCopyRaw(luma, stridePx, layout.copyB, layout.uPx, lowCode, highCode, payload);
}

DecodeOutcome DecodeDualStampLuma(const uint16_t* luma, uint32_t stridePx,
                                  uint32_t frameW, uint32_t frameH,
                                  const StampLayout& layout,
                                  const CoordTransform& xform,
                                  const std::vector<ManifestBox>& manifest,
                                  double minContrastAbs) noexcept {
    DecodeOutcome out{};
    out.copyA = ReadCopy(luma, stridePx, frameW, frameH, layout.copyA, layout.uPx, xform, minContrastAbs);
    out.copyB = ReadCopy(luma, stridePx, frameW, frameH, layout.copyB, layout.uPx, xform, minContrastAbs);

    if (out.copyA.valid && out.copyB.valid) {
        if (out.copyA.payload == out.copyB.payload) {
            out.status = DecodeStatus::OkBothCopies;
            out.resolved = out.copyA.payload;
        } else {
            out.status = DecodeStatus::FaultDisagreement;
        }
        return out;
    }
    if (out.copyA.valid && !out.copyB.valid) {
        if (IsSubstantiallyOccluded(layout.copyB, layout.uPx, manifest)) {
            out.status = DecodeStatus::OkCopyA_B_Occluded;
            out.resolved = out.copyA.payload;
        } else if (out.copyB.mixed) {
            out.status = DecodeStatus::Mixed;
        } else {
            out.status = DecodeStatus::FaultUnoccludedDrop;
        }
        return out;
    }
    if (!out.copyA.valid && out.copyB.valid) {
        if (IsSubstantiallyOccluded(layout.copyA, layout.uPx, manifest)) {
            out.status = DecodeStatus::OkCopyB_A_Occluded;
            out.resolved = out.copyB.payload;
        } else if (out.copyA.mixed) {
            out.status = DecodeStatus::Mixed;
        } else {
            out.status = DecodeStatus::FaultUnoccludedDrop;
        }
        return out;
    }
    if (out.copyA.mixed || out.copyB.mixed) {
        out.status = DecodeStatus::Mixed;
        return out;
    }
    out.status = DecodeStatus::FaultBothUnreadable;
    return out;
}

SequenceCheckReport SoakV3SequenceChecker::Verify(const SequenceSpec& spec,
                                                  const std::vector<ObservedFrame>& observed) {
    SequenceCheckReport rep{};
    const size_t expectedN = spec.expectedFrames.size();
    const size_t observedN = observed.size();
    if (expectedN == 0u) {
        rep.passed = (observedN == 0u);
        if (!rep.passed) {
            rep.faults.push_back(SequenceFault{ SequenceFaultKind::LengthMismatch, 0u, 0u, 0u, 0.0 });
        }
        return rep;
    }

    const double lateLimit = (spec.maxLateSec > 0.0) ? spec.maxLateSec : spec.maxJitterSec;
    const double t0Offset = (spec.alignStartTime && observedN > 0u)
        ? (observed[0].presentTimeSec - spec.expectedFrames[0].nominalPresentTimeSec)
        : 0.0;

    std::unordered_set<uint32_t> expectedNonBlendIds;
    for (size_t i = 0; i < expectedN; ++i) {
        const ExpectedFrameSpec& e = spec.expectedFrames[i];
        const bool isLegalBlend =
            (spec.dejudderMode == DejudderExpectation::AllowInterpolatedBlend) &&
            e.allowInterpolatedBlend;
        if (!isLegalBlend) {
            expectedNonBlendIds.insert(e.frameIndex);
        }
    }

    std::unordered_set<uint32_t> observedCleanIds;
    bool hasPrevClean = false;
    uint32_t prevCleanId = 0u;
    uint32_t consecutiveUnexpectedRepeats = 0u;
    bool frozeRunReported = false;

    for (size_t i = 0; i < observedN; ++i) {
        const ObservedFrame& obs = observed[i];
        const bool hasExpected = (i < expectedN);
        const ExpectedFrameSpec exp = hasExpected
            ? spec.expectedFrames[i]
            : ExpectedFrameSpec{};
        const bool legalBlendSlot =
            (spec.dejudderMode == DejudderExpectation::AllowInterpolatedBlend) &&
            hasExpected &&
            exp.allowInterpolatedBlend;

        // 1. Presentation time & lateness checks.
        if (!std::isfinite(obs.presentTimeSec)) {
            ++rep.lateCount;
            rep.faults.push_back(SequenceFault{
                SequenceFaultKind::LateFrame, i, exp.frameIndex, 0u, 0.0
            });
        } else {
            if (i > 0u && std::isfinite(observed[i - 1u].presentTimeSec) &&
                obs.presentTimeSec < observed[i - 1u].presentTimeSec) {
                ++rep.lateCount;
                rep.faults.push_back(SequenceFault{
                    SequenceFaultKind::LateFrame, i, exp.frameIndex,
                    obs.decode.IsCleanValid() ? obs.decode.resolved.frameIndex : 0u,
                    obs.presentTimeSec - observed[i - 1u].presentTimeSec
                });
            }
            if (hasExpected) {
                const double lateness = (obs.presentTimeSec - t0Offset) - exp.nominalPresentTimeSec;
                if (lateness > rep.maxObservedLatenessSec) {
                    rep.maxObservedLatenessSec = lateness;
                }
                if (lateness > lateLimit + 1e-12) {
                    ++rep.lateCount;
                    rep.faults.push_back(SequenceFault{
                        SequenceFaultKind::LateFrame, i, exp.frameIndex,
                        obs.decode.IsCleanValid() ? obs.decode.resolved.frameIndex : 0u,
                        lateness
                    });
                }
            }
        }

        // 2. Decode status & de-judder blend legality checks.
        if (obs.decode.status == DecodeStatus::Mixed) {
            if (legalBlendSlot) {
                ++rep.legalMixedCount;
                consecutiveUnexpectedRepeats = 0u;
                frozeRunReported = false;
            } else {
                ++rep.mixedFaultCount;
                rep.faults.push_back(SequenceFault{
                    SequenceFaultKind::MixedFrame, i, exp.frameIndex, 0u, 0.0
                });
            }
            continue;
        }

        if (!obs.decode.IsCleanValid()) {
            ++rep.decodeFailureCount;
            rep.faults.push_back(SequenceFault{
                SequenceFaultKind::DecodeFailure, i, exp.frameIndex, 0u, 0.0
            });
            continue;
        }

        ++rep.cleanDecodedCount;
        const uint32_t gotId = obs.decode.resolved.frameIndex;
        observedCleanIds.insert(gotId);

        // 3. Order / Repeat / Frozen / Wrong-ID substitution checks against expected sequence.
        const bool matchesExpectedSlot = hasExpected && (gotId == exp.frameIndex);
        bool slotFlaggedOrderOrRepeat = false;
        if (hasPrevClean) {
            if (gotId == prevCleanId) {
                if (matchesExpectedSlot && (exp.isCadenceRepeat || legalBlendSlot)) {
                    // Legal declared cadence repeat or hold on an interpolated de-judder slot.
                    consecutiveUnexpectedRepeats = 0u;
                    frozeRunReported = false;
                } else {
                    slotFlaggedOrderOrRepeat = true;
                    ++consecutiveUnexpectedRepeats;
                    ++rep.unexpectedRepeatCount;
                    rep.faults.push_back(SequenceFault{
                        SequenceFaultKind::UnexpectedRepeat, i, exp.frameIndex, gotId, 0.0
                    });
                    if (consecutiveUnexpectedRepeats >= 2u && !frozeRunReported) {
                        frozeRunReported = true;
                        ++rep.frozenCount;
                        rep.faults.push_back(SequenceFault{
                            SequenceFaultKind::Frozen, i, exp.frameIndex, gotId, 0.0
                        });
                    }
                }
            } else {
                consecutiveUnexpectedRepeats = 0u;
                frozeRunReported = false;
                if (gotId < prevCleanId) {
                    // Strictly backwards frame ID -> out-of-order / swapped sequence.
                    slotFlaggedOrderOrRepeat = true;
                    ++rep.swappedCount;
                    rep.faults.push_back(SequenceFault{
                        SequenceFaultKind::SwappedOrder, i, exp.frameIndex, gotId, 0.0
                    });
                }
            }
        } else {
            consecutiveUnexpectedRepeats = 0u;
            frozeRunReported = false;
        }

        // Catch wrong-ID & wrong-cadence substitutions on expected slots (e.g. [0,0,0,1,1] vs
        // [0,1,2,3,4], [0,1,1,2,3] vs [0,1,2,3,99], or out-of-window ID on a de-judder blend slot)
        // without falsely flagging a clean monotone forward shift caused purely by a dropped frame.
        if (hasExpected && !slotFlaggedOrderOrRepeat) {
            if (legalBlendSlot) {
                if (gotId != exp.frameIndex && gotId != (exp.frameIndex + 1u)) {
                    ++rep.swappedCount;
                    rep.faults.push_back(SequenceFault{
                        SequenceFaultKind::SwappedOrder, i, exp.frameIndex, gotId, 0.0
                    });
                }
            } else if (!matchesExpectedSlot) {
                const bool unknownId = (expectedNonBlendIds.find(gotId) == expectedNonBlendIds.end());
                const bool wrongCadenceOrBackwards =
                    exp.isCadenceRepeat || (gotId < exp.frameIndex) || (observedN == expectedN);
                if (unknownId || wrongCadenceOrBackwards) {
                    ++rep.swappedCount;
                    rep.faults.push_back(SequenceFault{
                        SequenceFaultKind::SwappedOrder, i, exp.frameIndex, gotId, 0.0
                    });
                }
            }
        }

        hasPrevClean = true;
        prevCleanId = gotId;
    }

    // 4. Dropped expected frames (any non-interpolated expected ID never observed cleanly).
    std::unordered_set<uint32_t> checkedExpectedIds;
    for (size_t i = 0; i < expectedN; ++i) {
        const ExpectedFrameSpec& exp = spec.expectedFrames[i];
        if (exp.allowInterpolatedBlend &&
            spec.dejudderMode == DejudderExpectation::AllowInterpolatedBlend) {
            continue;
        }
        if (checkedExpectedIds.insert(exp.frameIndex).second) {
            if (observedCleanIds.find(exp.frameIndex) == observedCleanIds.end()) {
                ++rep.droppedCount;
                rep.faults.push_back(SequenceFault{
                    SequenceFaultKind::DroppedFrame, i, exp.frameIndex, 0u, 0.0
                });
            }
        }
    }

    if (observedN != expectedN) {
        rep.faults.push_back(SequenceFault{
            SequenceFaultKind::LengthMismatch,
            observedN,
            static_cast<uint32_t>(expectedN),
            static_cast<uint32_t>(observedN),
            0.0
        });
    }

    rep.passed = rep.faults.empty();
    return rep;
}

ActivePictureMetrics ComputeActivePictureMetrics(const uint16_t* curr,
                                                 const uint16_t* prev,
                                                 uint32_t stridePx,
                                                 uint32_t frameW,
                                                 uint32_t frameH,
                                                 const Rect* exclA,
                                                 const Rect* exclB) noexcept {
    ActivePictureMetrics m{};
    if (!curr || frameW == 0u || frameH == 0u || stridePx < frameW) return m;

    double sumLuma = 0.0;
    double sumAbsDiff = 0.0;
    double sumHpSq = 0.0;
    for (uint32_t y = 0; y < frameH; ++y) {
        for (uint32_t x = 0; x < frameW; ++x) {
            if (IsExcludedPixel(x, y, exclA, exclB)) continue;
            const size_t idx = static_cast<size_t>(y) * stridePx + x;
            const double v = static_cast<double>(curr[idx]);
            sumLuma += v;
            ++m.sampledPixels;
            if (prev) {
                sumAbsDiff += std::abs(v - static_cast<double>(prev[idx]));
            }
            if (x > 0u && x + 1u < frameW && y > 0u && y + 1u < frameH) {
                if (!IsExcludedPixel(x - 1u, y, exclA, exclB) &&
                    !IsExcludedPixel(x + 1u, y, exclA, exclB) &&
                    !IsExcludedPixel(x, y - 1u, exclA, exclB) &&
                    !IsExcludedPixel(x, y + 1u, exclA, exclB)) {
                    const double lap = 4.0 * v
                        - static_cast<double>(curr[idx - 1u])
                        - static_cast<double>(curr[idx + 1u])
                        - static_cast<double>(curr[idx - stridePx])
                        - static_cast<double>(curr[idx + stridePx]);
                    sumHpSq += lap * lap;
                    ++m.highPassPixels;
                }
            }
        }
    }

    if (m.sampledPixels > 0u) {
        m.meanLuma = sumLuma / static_cast<double>(m.sampledPixels);
        if (prev) {
            m.frameDiffMad = sumAbsDiff / static_cast<double>(m.sampledPixels);
        }
    }
    if (m.highPassPixels > 0u) {
        m.highPassRms = std::sqrt(sumHpSq / static_cast<double>(m.highPassPixels));
    }
    return m;
}

} // namespace Vpv::SoakV3
