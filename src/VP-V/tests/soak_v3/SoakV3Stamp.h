#pragma once
// Standalone Soak V3 Stage 1 test-side dual moderate-level source pixel stamp.
// ZERO production VP-V headers included.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Vpv::SoakV3 {

enum class RangeMode : uint8_t { Limited = 0, Full = 1 };
enum class BitDepth  : uint8_t { B8 = 8, B10 = 10, B12 = 12 };
enum class BarGeometryTag : uint8_t {
    Full16x9 = 0, Flat185 = 1, Scope239 = 2, Academy43 = 3, Unknown = 15
};

struct Rect {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;

    bool Empty() const noexcept { return w == 0u || h == 0u; }
    uint64_t Area() const noexcept {
        return static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    }
    bool Overlaps(const Rect& o) const noexcept {
        if (Empty() || o.Empty()) return false;
        const uint64_t r0 = static_cast<uint64_t>(x) + static_cast<uint64_t>(w);
        const uint64_t r1 = static_cast<uint64_t>(o.x) + static_cast<uint64_t>(o.w);
        const uint64_t b0 = static_cast<uint64_t>(y) + static_cast<uint64_t>(h);
        const uint64_t b1 = static_cast<uint64_t>(o.y) + static_cast<uint64_t>(o.h);
        return !(r0 <= o.x || r1 <= x || b0 <= o.y || b1 <= y);
    }
    Rect Intersect(const Rect& o) const noexcept {
        if (!Overlaps(o)) return Rect{};
        const uint64_t x0 = (x > o.x) ? x : o.x;
        const uint64_t y0 = (y > o.y) ? y : o.y;
        const uint64_t r0 = static_cast<uint64_t>(x) + static_cast<uint64_t>(w);
        const uint64_t r1 = static_cast<uint64_t>(o.x) + static_cast<uint64_t>(o.w);
        const uint64_t b0 = static_cast<uint64_t>(y) + static_cast<uint64_t>(h);
        const uint64_t b1 = static_cast<uint64_t>(o.y) + static_cast<uint64_t>(o.h);
        const uint64_t x1 = (r0 < r1) ? r0 : r1;
        const uint64_t y1 = (b0 < b1) ? b0 : b1;
        return (x1 > x0 && y1 > y0)
            ? Rect{ static_cast<uint32_t>(x0), static_cast<uint32_t>(y0),
                    static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0) }
            : Rect{};
    }
    Rect Expand(uint32_t guard, uint32_t maxW, uint32_t maxH) const noexcept {
        const uint64_t x0 = (x > guard) ? (static_cast<uint64_t>(x) - guard) : 0u;
        const uint64_t y0 = (y > guard) ? (static_cast<uint64_t>(y) - guard) : 0u;
        const uint64_t rx = static_cast<uint64_t>(x) + static_cast<uint64_t>(w) + static_cast<uint64_t>(guard);
        const uint64_t by = static_cast<uint64_t>(y) + static_cast<uint64_t>(h) + static_cast<uint64_t>(guard);
        const uint64_t x1 = (rx < maxW) ? rx : static_cast<uint64_t>(maxW);
        const uint64_t y1 = (by < maxH) ? by : static_cast<uint64_t>(maxH);
        if (x1 <= x0 || y1 <= y0) return Rect{};
        return Rect{ static_cast<uint32_t>(x0), static_cast<uint32_t>(y0),
                     static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0) };
    }
    bool ContainsPoint(uint32_t px, uint32_t py) const noexcept {
        if (Empty()) return false;
        const uint64_t r = static_cast<uint64_t>(x) + static_cast<uint64_t>(w);
        const uint64_t b = static_cast<uint64_t>(y) + static_cast<uint64_t>(h);
        return px >= x && static_cast<uint64_t>(px) < r && py >= y && static_cast<uint64_t>(py) < b;
    }
};

struct StampLevels {
    // Derived moderate signal pair: E'_lo = 0.20 (2.4293 nits PQ), E'_hi = 0.55 (151.0206 nits PQ).
    // Delta = 0.35 beats kMinContrast (0.25 * 2^depth) across 8/10/12-bit limited & full ranges
    // while staying strictly below ITU-R BT.2408 diffuse white (203 nits).
    static constexpr double kNormLo      = 0.20;
    static constexpr double kNormHi      = 0.55;
    static constexpr double kMinContrast = 0.25;

    // Per-cell valid bit band margins derived from signal quantization and blend physics (M7 / M28):
    // - kBitBandMarginFrac (0.08): worst-case 8-bit limited quantization + bilinear warp interior
    //   edge bleed is <= 6% of contrast; 8% absorbs that while keeping a 84%-of-contrast deadband
    //   (lo + 0.08, hi - 0.08) that catches the smallest required blend fault (alpha = 0.10).
    // - kBitOuterTolFrac (0.15): outer overshoot/undershoot allowance beyond the nominal low/high
    //   levels, derived from Gibbs/Lanczos ringing bound (~10% peak overshoot on a hard unit step)
    //   plus 8-bit limited quantization + PQ/sRGB transfer curvature (~5%): 0.10 + 0.05 = 0.15.
    // Valid 0 must lie in [lo - outerTol, lo + margin], valid 1 in [hi - margin, hi + outerTol].
    static constexpr double kBitBandMarginFrac   = 0.08;
    static constexpr double kBitOuterTolFrac     = 0.15;

    uint16_t lowCode = 0;
    uint16_t highCode = 0;
    double   midpoint = 0.0;
    double   minContrastAbs = 0.0;
};

StampLevels ComputeModerateLevels(BitDepth depth, RangeMode range) noexcept;

struct StampPayload {
    uint32_t       frameIndex = 0;
    uint8_t        cadencePhase = 0;
    uint32_t       sourcePtsTick24 = 0; // lower 24 bits
    uint8_t        sceneSegmentId = 0;
    BarGeometryTag barGeometryTag = BarGeometryTag::Full16x9;
    uint8_t        reserved4 = 0;       // lower 4 bits

    bool operator==(const StampPayload& o) const noexcept {
        return frameIndex == o.frameIndex &&
               cadencePhase == o.cadencePhase &&
               (sourcePtsTick24 & 0xFFFFFFu) == (o.sourcePtsTick24 & 0xFFFFFFu) &&
               sceneSegmentId == o.sceneSegmentId &&
               barGeometryTag == o.barGeometryTag &&
               (reserved4 & 0x0Fu) == (o.reserved4 & 0x0Fu);
    }
    bool operator!=(const StampPayload& o) const noexcept { return !(*this == o); }
};

struct StampLayout {
    static constexpr uint32_t kTotalColsU = 18; // 1u quiet + 16u active + 1u quiet
    static constexpr uint32_t kTotalRowsU = 7;  // 1u sync row + 6u data rows (96 bits)
    static constexpr uint32_t kDataCols   = 16;
    static constexpr uint32_t kDataRows   = 6;
    static constexpr uint32_t kAnchorU    = 2;
    static constexpr uint32_t kGuardRoiU  = 1;
    static constexpr double   kInnerLo    = 0.25;
    static constexpr double   kInnerHi    = 0.75;

    // Substantial occlusion thresholds (Defect #1 + R4 sync_sub fix):
    // Require >= 25% overlap of the full stamp box OR >= 10% overlap of the alternating sync row
    // OR >= 10% overlap of payload cells.
    static constexpr uint64_t kOcclusionBoxNumerator     = 1;
    static constexpr uint64_t kOcclusionBoxDenominator   = 4;
    static constexpr uint64_t kOcclusionDataNumerator    = 1;
    static constexpr uint64_t kOcclusionDataDenominator  = 10;

    uint32_t uPx = 4;
    Rect     copyA{};
    Rect     copyB{};
};

bool MakeStampLayout(uint32_t frameW, uint32_t frameH, StampLayout& out) noexcept;
Rect GetPayloadRect(const Rect& copyRect, uint32_t uPx) noexcept;
void GetExcludedRois(const StampLayout& layout, uint32_t frameW, uint32_t frameH,
                     Rect& outA, Rect& outB) noexcept;
uint16_t Crc16CcittFalse(const uint8_t* data, size_t len) noexcept;

// Exact match to shaders/vp_NLS.glsl:58-99
struct NlsParams {
    double stretchRatio = 1.0;
    int    warpAxis = 0;       // 0=H, 1=V
    double curve = 2.0;
    int    geometry = 1;       // 0=power, nonzero=center-protected quintic Hermite
    double centerProtection = 0.0;
    double activeLo = 0.0;
    double activeHi = 1.0;
};
double NlsMap(double coordinate, double effectiveRatio, double curve,
              int geometry, double centerProtection) noexcept;

// Exact match to src/VideoProcessor-Lib/vprenderer/AnamorphicPresentation.h:11-67
struct AnamorphicParams {
    double lens = 1.0;
    double sourceAspect = 16.0 / 9.0;
    double screenAspect = 16.0 / 9.0;
    double outputAspect = 16.0 / 9.0;
    bool   screenConfigured = true;
    double verticalPadShift = 0.0;
};
bool ValidAnamorphicLens(double lens) noexcept;
double AnamorphicPhysicalTarget(bool configured, double screen, double outputAspect, double lens) noexcept;

struct RebaseParams {
    double offsetX = 0.0;
    double offsetY = 0.0;
    double scaleX  = 1.0;
    double scaleY  = 1.0;
};

enum class CoordTransformKind : uint8_t { Direct = 0, Rebase = 1, Nls = 2, Anamorphic = 3 };

struct CoordTransform {
    CoordTransformKind kind = CoordTransformKind::Direct;
    uint32_t           srcWidth = 0;  // 0 = same as frameW
    uint32_t           srcHeight = 0; // 0 = same as frameH
    RebaseParams       rebase{};
    NlsParams          nls{};
    AnamorphicParams   anamorphic{};

    void MapSourceToFrame(double sx, double sy, uint32_t frameW, uint32_t frameH,
                          double& fx, double& fy) const noexcept;
};

struct ManifestBox {
    Rect        bounds{};
    const char* reason = ""; // "subtitle", "overlay", "menu"
};

enum class DecodeStatus : uint8_t {
    OkBothCopies        = 0,
    OkCopyA_B_Occluded  = 1,
    OkCopyB_A_Occluded  = 2,
    FaultDisagreement   = 3, // ALWAYS a hard tear/corruption fault
    FaultUnoccludedDrop = 4, // unreadable copy with no substantially covering manifest box
    FaultBothUnreadable = 5,
    Mixed               = 6  // M7: one or more payload cells landed in the inter-rail deadband
};

using FrameDecodeStatus = DecodeStatus;

enum class DejudderExpectation : uint8_t {
    StrictPassThrough      = 0, // Every frame must decode cleanly; any Mixed frame is a fault
    AllowInterpolatedBlend = 1  // Declared intermediate de-judder slots may legally be Mixed
};

struct CopyDecodeResult {
    bool         valid = false;
    bool         mixed = false;
    uint32_t     deadbandCellCount = 0;
    uint32_t     outOfBandCellCount = 0;
    double       maxBitDeviationFrac = 0.0;
    StampPayload payload{};
    double       measuredLow = 0.0;
    double       measuredHi = 0.0;
    double       contrast = 0.0;
};

struct DecodeOutcome {
    DecodeStatus     status = DecodeStatus::FaultBothUnreadable;
    CopyDecodeResult copyA{};
    CopyDecodeResult copyB{};
    StampPayload     resolved{};

    bool IsCleanValid() const noexcept {
        return status == DecodeStatus::OkBothCopies ||
               status == DecodeStatus::OkCopyA_B_Occluded ||
               status == DecodeStatus::OkCopyB_A_Occluded;
    }
};

// M6: Whole-sequence order, cadence, blend-legality, and presentation-time checker.
enum class SequenceFaultKind : uint8_t {
    None             = 0,
    Frozen           = 1, // Same frame ID stuck across >= 2 consecutive unexpected slots
    UnexpectedRepeat = 2, // Duplicate frame ID outside a declared cadence repeat slot
    DroppedFrame     = 3, // Expected non-interpolated frame ID missing from observed sequence
    SwappedOrder     = 4, // Out-of-order / non-monotone frame ID (e.g. N+1 before N)
    LateFrame        = 5, // Present timestamp exceeded allowed jitter/late deadline or went backwards
    MixedFrame       = 6, // Mixed/blended frame on a slot where blend is NOT legal
    DecodeFailure    = 7, // Tear, unoccluded drop, or unreadable stamp
    LengthMismatch   = 8  // Observed sequence length differs from expected sequence length
};

struct ExpectedFrameSpec {
    uint32_t frameIndex = 0;
    double   nominalPresentTimeSec = 0.0;
    bool     allowInterpolatedBlend = false;
    bool     isCadenceRepeat = false;
};

struct SequenceSpec {
    std::vector<ExpectedFrameSpec> expectedFrames;
    double              maxJitterSec = 0.0;
    double              maxLateSec = 0.0;
    DejudderExpectation dejudderMode = DejudderExpectation::StrictPassThrough;
    bool                alignStartTime = false;
};

struct ObservedFrame {
    DecodeOutcome decode{};
    double        presentTimeSec = 0.0;
};

struct SequenceFault {
    SequenceFaultKind kind = SequenceFaultKind::None;
    size_t            observedSlot = 0;
    uint32_t          expectedFrameIndex = 0;
    uint32_t          observedFrameIndex = 0;
    double            latenessSec = 0.0;
};

struct SequenceCheckReport {
    bool                       passed = false;
    std::vector<SequenceFault> faults;
    uint32_t                   cleanDecodedCount = 0;
    uint32_t                   legalMixedCount = 0;
    uint32_t                   frozenCount = 0;
    uint32_t                   unexpectedRepeatCount = 0;
    uint32_t                   droppedCount = 0;
    uint32_t                   swappedCount = 0;
    uint32_t                   lateCount = 0;
    uint32_t                   mixedFaultCount = 0;
    uint32_t                   decodeFailureCount = 0;
    double                     maxObservedLatenessSec = 0.0;

    bool HasFault(SequenceFaultKind kind) const noexcept {
        for (size_t i = 0; i < faults.size(); ++i) {
            if (faults[i].kind == kind) return true;
        }
        return false;
    }
};

class SoakV3SequenceChecker {
public:
    static SequenceCheckReport Verify(const SequenceSpec& spec,
                                      const std::vector<ObservedFrame>& observed);
};

// Returns true iff `manifest` substantially occludes `copyRect`
// (intersection >= 25% of stamp area OR >= 10% of sync row OR >= 10% of payload data-cell area).
bool IsSubstantiallyOccluded(const Rect& copyRect, uint32_t uPx,
                             const std::vector<ManifestBox>& manifest);

void EncodeDualStampLuma(uint16_t* luma, uint32_t stridePx, uint32_t frameW, uint32_t frameH,
                         BitDepth depth, RangeMode range,
                         const StampLayout& layout, const StampPayload& payload) noexcept;

void EncodeSingleCopyLuma(uint16_t* luma, uint32_t stridePx, const Rect& copyRect, uint32_t uPx,
                          BitDepth depth, RangeMode range, const StampPayload& payload) noexcept;

// Encodes using explicit raw codes (used for naive full-range 0/1023 negative-control tests).
void EncodeDualStampRawCodes(uint16_t* luma, uint32_t stridePx,
                             const StampLayout& layout, const StampPayload& payload,
                             uint16_t lowCode, uint16_t highCode) noexcept;

DecodeOutcome DecodeDualStampLuma(const uint16_t* luma, uint32_t stridePx,
                                  uint32_t frameW, uint32_t frameH,
                                  const StampLayout& layout,
                                  const CoordTransform& xform,
                                  const std::vector<ManifestBox>& manifest,
                                  double minContrastAbs) noexcept;

// Active-picture metric seam (Defect #2): APL, temporal MAD, and spatial high-pass RMS.
struct ActivePictureMetrics {
    double meanLuma = 0.0;
    double frameDiffMad = 0.0;
    double highPassRms = 0.0;
    uint64_t sampledPixels = 0;
    uint64_t highPassPixels = 0;
};

ActivePictureMetrics ComputeActivePictureMetrics(const uint16_t* curr,
                                                 const uint16_t* prev,
                                                 uint32_t stridePx,
                                                 uint32_t frameW,
                                                 uint32_t frameH,
                                                 const Rect* exclA,
                                                 const Rect* exclB) noexcept;

} // namespace Vpv::SoakV3
