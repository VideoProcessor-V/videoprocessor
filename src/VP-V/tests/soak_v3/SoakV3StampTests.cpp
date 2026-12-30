#include "CppUnitTest.h"
#include "SoakV3Stamp.h"

#include <VP-V/modules/input/signal/dv_loopback/DvTunnelPacker.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Vpv::SoakV3;

namespace {

std::vector<uint16_t> MakeNeutralFrame(uint32_t w, uint32_t h, uint16_t code) {
    return std::vector<uint16_t>(static_cast<size_t>(w) * h, code);
}

// Deterministic textured picture used to measure APL, temporal MAD, and spatial high-pass RMS.
std::vector<uint16_t> MakeTexturedFrame(uint32_t w, uint32_t h, uint16_t base, uint32_t phase) {
    std::vector<uint16_t> out(static_cast<size_t>(w) * h, base);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const int32_t wave = static_cast<int32_t>(((x + phase) % 16u) - 8)
                               + static_cast<int32_t>(((y + phase) % 16u) - 8);
            const int32_t v = static_cast<int32_t>(base) + wave * 3;
            out[static_cast<size_t>(y) * w + x] = static_cast<uint16_t>(std::clamp(v, 0, 1023));
        }
    }
    return out;
}

// SMPTE ST 2084 (PQ) EOTF & OETF for monotone HDR/SDR tone-map survival checks.
double PqToNits(double ePrime) noexcept {
    constexpr double m1 = 2610.0 / 16384.0;
    constexpr double m2 = 2523.0 / 4096.0 * 128.0;
    constexpr double c1 = 3424.0 / 4096.0;
    constexpr double c2 = 2413.0 / 4096.0 * 32.0;
    constexpr double c3 = 2392.0 / 4096.0 * 32.0;
    const double e = std::clamp(ePrime, 0.0, 1.0);
    const double ep = std::pow(e, 1.0 / m2);
    const double num = std::max(ep - c1, 0.0);
    const double den = std::max(c2 - c3 * ep, 1e-12);
    return 10000.0 * std::pow(num / den, 1.0 / m1);
}

double NitsToPq(double nits) noexcept {
    constexpr double m1 = 2610.0 / 16384.0;
    constexpr double m2 = 2523.0 / 4096.0 * 128.0;
    constexpr double c1 = 3424.0 / 4096.0;
    constexpr double c2 = 2413.0 / 4096.0 * 32.0;
    constexpr double c3 = 2392.0 / 4096.0 * 32.0;
    const double y = std::clamp(nits / 10000.0, 0.0, 1.0);
    const double ym1 = std::pow(y, m1);
    return std::pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2);
}

uint16_t SampleBilinearClamped(const uint16_t* src, uint32_t w, uint32_t h, double sx, double sy) noexcept {
    // Texel-center convention matching GPU samplers (pixel k centered at k + 0.5).
    const double cx = std::clamp(sx - 0.5, 0.0, static_cast<double>(w - 1u));
    const double cy = std::clamp(sy - 0.5, 0.0, static_cast<double>(h - 1u));
    const uint32_t x0 = static_cast<uint32_t>(std::floor(cx));
    const uint32_t y0 = static_cast<uint32_t>(std::floor(cy));
    const uint32_t x1 = std::min(x0 + 1u, w - 1u);
    const uint32_t y1 = std::min(y0 + 1u, h - 1u);
    const double fx = cx - static_cast<double>(x0);
    const double fy = cy - static_cast<double>(y0);
    const double v00 = static_cast<double>(src[static_cast<size_t>(y0) * w + x0]);
    const double v10 = static_cast<double>(src[static_cast<size_t>(y0) * w + x1]);
    const double v01 = static_cast<double>(src[static_cast<size_t>(y1) * w + x0]);
    const double v11 = static_cast<double>(src[static_cast<size_t>(y1) * w + x1]);
    const double top = v00 * (1.0 - fx) + v10 * fx;
    const double bot = v01 * (1.0 - fx) + v11 * fx;
    return static_cast<uint16_t>(std::llround(top * (1.0 - fy) + bot * fy));
}

std::vector<uint16_t> BlendFramesLinear(const std::vector<uint16_t>& a,
                                        const std::vector<uint16_t>& b,
                                        double alpha) {
    std::vector<uint16_t> out(a.size(), 0u);
    for (size_t i = 0; i < a.size(); ++i) {
        const double v = (1.0 - alpha) * static_cast<double>(a[i]) + alpha * static_cast<double>(b[i]);
        out[i] = static_cast<uint16_t>(std::llround(v));
    }
    return out;
}

// Naive midpoint decoder used ONLY as an in-test negative control to prove that
// 10%/30%/45% linear blends genuinely fool midpoint cutting with a valid CRC.
bool NaiveMidpointDecodeCopyA(const uint16_t* luma, uint32_t stridePx,
                              const StampLayout& layout, uint32_t& outFrameIndex) noexcept {
    double sumHi = 0.0;
    double sumLo = 0.0;
    for (uint32_t col = 0; col < StampLayout::kDataCols; ++col) {
        const uint32_t cx = layout.copyA.x + (col + 1u) * layout.uPx + layout.uPx / 2u;
        const uint32_t cy = layout.copyA.y + layout.uPx / 2u;
        const double v = static_cast<double>(luma[static_cast<size_t>(cy) * stridePx + cx]);
        if ((col & 1u) == 0u) sumHi += v;
        else sumLo += v;
    }
    const double thr = 0.5 * ((sumLo / 8.0) + (sumHi / 8.0));
    std::array<uint8_t, 12> bytes{};
    for (uint32_t row = 0; row < StampLayout::kDataRows; ++row) {
        for (uint32_t col = 0; col < StampLayout::kDataCols; ++col) {
            const uint32_t cx = layout.copyA.x + (col + 1u) * layout.uPx + layout.uPx / 2u;
            const uint32_t cy = layout.copyA.y + (row + 1u) * layout.uPx + layout.uPx / 2u;
            const uint8_t bit = (static_cast<double>(luma[static_cast<size_t>(cy) * stridePx + cx]) >= thr) ? 1u : 0u;
            const uint32_t bitIdx = row * StampLayout::kDataCols + col;
            bytes[bitIdx / 8u] = static_cast<uint8_t>((bytes[bitIdx / 8u] << 1) | bit);
        }
    }
    const uint16_t gotCrc = static_cast<uint16_t>((static_cast<uint16_t>(bytes[10]) << 8) | bytes[11]);
    if (gotCrc != Crc16CcittFalse(bytes.data(), 10)) return false;
    outFrameIndex = (static_cast<uint32_t>(bytes[0]) << 24) |
                    (static_cast<uint32_t>(bytes[1]) << 16) |
                    (static_cast<uint32_t>(bytes[2]) << 8) |
                    (static_cast<uint32_t>(bytes[3]) << 0);
    return true;
}

} // namespace

TEST_CLASS(SoakV3StampTests) {
public:
    TEST_METHOD(RoundTripAllBitDepthsAndRanges) {
        StampLayout layout{};
        Assert::IsTrue(MakeStampLayout(1920u, 1080u, layout));
        StampPayload payload{ 42u, 3u, 0x123456u, 7u, BarGeometryTag::Scope239, 0u };
        const BitDepth depths[] = { BitDepth::B8, BitDepth::B10, BitDepth::B12 };
        const RangeMode ranges[] = { RangeMode::Limited, RangeMode::Full };

        for (BitDepth d : depths) {
            const int bits = static_cast<int>(d);
            for (RangeMode r : ranges) {
                const StampLevels lv = ComputeModerateLevels(d, r);
                const uint16_t legalBlack = (r == RangeMode::Limited)
                    ? static_cast<uint16_t>(16u << (bits - 8)) : 0u;
                const uint16_t legalWhite = (r == RangeMode::Limited)
                    ? static_cast<uint16_t>(235u << (bits - 8)) : static_cast<uint16_t>((1u << bits) - 1u);
                Assert::IsTrue(lv.lowCode > legalBlack);
                Assert::IsTrue(lv.highCode < legalWhite);

                auto frame = MakeNeutralFrame(1920u, 1080u, lv.lowCode);
                EncodeDualStampLuma(frame.data(), 1920u, 1920u, 1080u, d, r, layout, payload);
                const DecodeOutcome out = DecodeDualStampLuma(
                    frame.data(), 1920u, 1920u, 1080u, layout, CoordTransform{}, {}, lv.minContrastAbs);
                Assert::AreEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(out.status));
                Assert::IsTrue(out.resolved == payload);
                Assert::IsTrue(out.copyA.contrast >= lv.minContrastAbs);
                Assert::IsTrue(out.copyB.contrast >= lv.minContrastAbs);
            }
        }

        // General 4:3 ∩ 2.39 common active area placement across arbitrary resolutions.
        const uint32_t dims[][2] = {
            { 1280u, 720u }, { 1920u, 1080u }, { 2560u, 1440u }, { 3840u, 2160u }
        };
        for (const auto& dim : dims) {
            const uint32_t fw = dim[0];
            const uint32_t fh = dim[1];
            StampLayout l{};
            Assert::IsTrue(MakeStampLayout(fw, fh, l));
            const uint32_t padX = static_cast<uint32_t>(std::ceil(0.5 * (fw - fh * (4.0 / 3.0))));
            const uint32_t padY = static_cast<uint32_t>(std::ceil(0.5 * (fh - fw / 2.39)));
            Assert::IsTrue(l.copyA.x >= padX && l.copyA.y >= padY);
            Assert::IsTrue(l.copyB.x + l.copyB.w <= fw - padX);
            Assert::IsTrue(l.copyB.y + l.copyB.h <= fh - padY);
            Assert::IsFalse(l.copyA.Overlaps(l.copyB));
        }
    }

    TEST_METHOD(ManifestAwareOcclusionAndTearDetection) {
        StampLayout layout{};
        Assert::IsTrue(MakeStampLayout(1920u, 1080u, layout));
        const StampLevels lv = ComputeModerateLevels(BitDepth::B10, RangeMode::Limited);
        StampPayload p1{ 100u, 1u, 0x001000u, 2u, BarGeometryTag::Flat185, 0u };
        StampPayload p2{ 101u, 2u, 0x001001u, 2u, BarGeometryTag::Flat185, 0u };

        // Case 1: Copy B disagreeing with Copy A -> ALWAYS hard tear fault.
        auto tear = MakeNeutralFrame(1920u, 1080u, lv.lowCode);
        EncodeSingleCopyLuma(tear.data(), 1920u, layout.copyA, layout.uPx, BitDepth::B10, RangeMode::Limited, p1);
        EncodeSingleCopyLuma(tear.data(), 1920u, layout.copyB, layout.uPx, BitDepth::B10, RangeMode::Limited, p2);
        auto tearRes = DecodeDualStampLuma(tear.data(), 1920u, 1920u, 1080u, layout, CoordTransform{}, {}, lv.minContrastAbs);
        Assert::AreEqual(static_cast<int>(DecodeStatus::FaultDisagreement), static_cast<int>(tearRes.status));

        // Case 2: Copy B wiped with NO manifest box -> FaultUnoccludedDrop.
        auto drop = MakeNeutralFrame(1920u, 1080u, lv.lowCode);
        EncodeSingleCopyLuma(drop.data(), 1920u, layout.copyA, layout.uPx, BitDepth::B10, RangeMode::Limited, p1);
        auto dropRes = DecodeDualStampLuma(drop.data(), 1920u, 1920u, 1080u, layout, CoordTransform{}, {}, lv.minContrastAbs);
        Assert::AreEqual(static_cast<int>(DecodeStatus::FaultUnoccludedDrop), static_cast<int>(dropRes.status));

        // Case 3 (Defect #1 fix): 1-px edge touch on Copy B MUST NOT excuse a dropped copy.
        Rect onePxEdge{ layout.copyB.x, layout.copyB.y, 1u, 1u };
        std::vector<ManifestBox> edgeTouch = { { onePxEdge, "subtitle_edge" } };
        Assert::IsFalse(IsSubstantiallyOccluded(layout.copyB, layout.uPx, edgeTouch));
        auto edgeRes = DecodeDualStampLuma(drop.data(), 1920u, 1920u, 1080u, layout, CoordTransform{}, edgeTouch, lv.minContrastAbs);
        Assert::AreEqual(static_cast<int>(DecodeStatus::FaultUnoccludedDrop), static_cast<int>(edgeRes.status));

        // Case 4: Overlapping duplicate small boxes MUST be deduplicated (no double-counting).
        const Rect payloadB = GetPayloadRect(layout.copyB, layout.uPx); // 64 x 24 = 1536 px
        Rect smallPayloadBox{ payloadB.x, payloadB.y, 3u, 24u }; // 72 / 1536 = 4.6875% (< 10%)
        std::vector<ManifestBox> tenIdentical(10u, ManifestBox{ smallPayloadBox, "dup_overlay" });
        Assert::IsFalse(IsSubstantiallyOccluded(layout.copyB, layout.uPx, tenIdentical));

        // Case 5: ~10% payload threshold boundary (< 10% false, >= 10% true).
        Rect payloadUnder10{ payloadB.x, payloadB.y, 6u, 24u }; // 144 / 1536 = 9.375% < 10%
        Rect payloadOver10{ payloadB.x, payloadB.y, 7u, 24u };  // 168 / 1536 = 10.9375% >= 10%
        Assert::IsFalse(IsSubstantiallyOccluded(layout.copyB, layout.uPx, { { payloadUnder10, "sub" } }));
        Assert::IsTrue(IsSubstantiallyOccluded(layout.copyB, layout.uPx, { { payloadOver10, "sub" } }));

        // Case 6: Exact 25% full-box threshold boundary (504 / 2016 = 25% vs 503 / 2016 < 25%)
        // while keeping payload overlap well below 10% (24 / 1536 = 1.56%).
        std::vector<ManifestBox> borderAndTinyPayload = {
            { Rect{ layout.copyB.x, layout.copyB.y, layout.copyB.w, layout.uPx }, "top_sync" },        // 72*4 = 288 px
            { Rect{ layout.copyB.x, layout.copyB.y + layout.uPx, layout.uPx, layout.copyB.h - layout.uPx }, "left_quiet" }, // 4*24 = 96 px
            { Rect{ layout.copyB.x + layout.copyB.w - layout.uPx, layout.copyB.y + layout.uPx, layout.uPx, layout.copyB.h - layout.uPx }, "right_quiet" }, // 96 px
            { Rect{ payloadB.x, payloadB.y, 1u, 23u }, "tiny_payload_23" } // total = 480 + 23 = 503 < 504 (25%)
        };
        Assert::IsFalse(IsSubstantiallyOccluded(layout.copyB, layout.uPx, borderAndTinyPayload));
        borderAndTinyPayload.back().bounds.h = 24u; // total = 480 + 24 = 504 == 25.0%
        Assert::IsTrue(IsSubstantiallyOccluded(layout.copyB, layout.uPx, borderAndTinyPayload));

        // Case 7: Full Copy B occlusion -> OkCopyA_B_Occluded.
        std::vector<ManifestBox> fullOccB = { { layout.copyB, "subtitle" } };
        Assert::IsTrue(IsSubstantiallyOccluded(layout.copyB, layout.uPx, fullOccB));
        auto occResB = DecodeDualStampLuma(drop.data(), 1920u, 1920u, 1080u, layout, CoordTransform{}, fullOccB, lv.minContrastAbs);
        Assert::AreEqual(static_cast<int>(DecodeStatus::OkCopyA_B_Occluded), static_cast<int>(occResB.status));
        Assert::IsTrue(occResB.resolved == p1);

        // Case 8: Copy A wiped with Copy A manifest box -> OkCopyB_A_Occluded.
        auto dropA = MakeNeutralFrame(1920u, 1080u, lv.lowCode);
        EncodeSingleCopyLuma(dropA.data(), 1920u, layout.copyB, layout.uPx, BitDepth::B10, RangeMode::Limited, p1);
        std::vector<ManifestBox> fullOccA = { { layout.copyA, "overlay" } };
        auto occResA = DecodeDualStampLuma(dropA.data(), 1920u, 1920u, 1080u, layout, CoordTransform{}, fullOccA, lv.minContrastAbs);
        Assert::AreEqual(static_cast<int>(DecodeStatus::OkCopyB_A_Occluded), static_cast<int>(occResA.status));
        Assert::IsTrue(occResA.resolved == p1);

        // Case 9: Both copies unreadable -> FaultBothUnreadable even when occluded.
        auto blank = MakeNeutralFrame(1920u, 1080u, lv.lowCode);
        std::vector<ManifestBox> bothOcc = { { layout.copyA, "overlay" }, { layout.copyB, "subtitle" } };
        auto bothRes = DecodeDualStampLuma(blank.data(), 1920u, 1920u, 1080u, layout, CoordTransform{}, bothOcc, lv.minContrastAbs);
        Assert::AreEqual(static_cast<int>(DecodeStatus::FaultBothUnreadable), static_cast<int>(bothRes.status));
    }

    // Defect #3 fix: real VP-V DV tunnel packer round-trip via DvLoopback::BuildTunnelRgb8
    // + monotone PQ -> SDR (100-nit, 8-bit) and HDR (1000-nit, 10-bit) tone-map survival.
    TEST_METHOD(PrePackingDolbyVisionTunnelSurvival) {
        constexpr uint32_t kW = 1920u;
        constexpr uint32_t kH = 1080u;
        StampLayout layout{};
        Assert::IsTrue(MakeStampLayout(kW, kH, layout));
        const StampLevels lv = ComputeModerateLevels(BitDepth::B12, RangeMode::Full);
        StampPayload payload{ 777u, 0u, 0xABCDEFu, 9u, BarGeometryTag::Scope239, 0u };

        DvLoopback::IptPicture pic;
        pic.Resize(kW, kH);
        std::fill(pic.i.begin(), pic.i.end(), lv.lowCode);
        EncodeDualStampLuma(pic.i.data(), kW, kW, kH, BitDepth::B12, RangeMode::Full, layout, payload);

        DvLoopback::DmFields dm = DvLoopback::DmFields::Ipt();
        dm.ext.push_back(DvLoopback::Ext::L1(62u, 3079u, 1200u));
        DvLoopback::PacketHeader hdr{};
        hdr.affectedId = 1u;
        hdr.currentId = 1u;

        std::vector<uint8_t> rgb8;
        Assert::IsTrue(DvLoopback::BuildTunnelRgb8(pic, dm, hdr, rgb8, nullptr));
        Assert::AreEqual(static_cast<size_t>(kW) * kH * 3u, rgb8.size());

        // Exact inverse of DvLoopback::PackRgb8 for 12-bit I (luma): y = (G << 4) | (B & 0x0F).
        std::vector<uint16_t> unpackedI(static_cast<size_t>(kW) * kH, 0u);
        for (size_t p = 0; p < unpackedI.size(); ++p) {
            const uint16_t g = rgb8[p * 3u + 1u];
            const uint16_t b = rgb8[p * 3u + 2u];
            unpackedI[p] = static_cast<uint16_t>((g << 4) | (b & 0x0Fu));
        }

        const DecodeOutcome out = DecodeDualStampLuma(
            unpackedI.data(), kW, kW, kH, layout, CoordTransform{}, {}, lv.minContrastAbs);
        Assert::AreEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(out.status));
        Assert::IsTrue(out.resolved == payload);
        Assert::IsTrue(out.copyA.contrast >= lv.minContrastAbs);
        Assert::IsTrue(out.copyB.contrast >= lv.minContrastAbs);

        // Pass unpacked 12-bit I through monotone PQ -> SDR (100-nit, 8-bit Limited)
        // and PQ -> HDR (1000-nit, 10-bit Limited) tone-map curves and verify full decode.
        std::vector<uint16_t> sdr8(unpackedI.size(), 0u);
        std::vector<uint16_t> hdr10(unpackedI.size(), 0u);
        for (size_t p = 0; p < unpackedI.size(); ++p) {
            const double nits = PqToNits(static_cast<double>(unpackedI[p]) / 4095.0);
            const double sdrLin = nits / (nits + 100.0);
            const double sdrEnc = std::pow(std::clamp(sdrLin, 0.0, 1.0), 1.0 / 2.2);
            sdr8[p] = static_cast<uint16_t>(std::llround(16.0 + sdrEnc * 219.0));

            const double hdrNits = 1000.0 * (nits / (nits + 1000.0));
            const double hdrPq = NitsToPq(hdrNits);
            hdr10[p] = static_cast<uint16_t>(std::llround(64.0 + hdrPq * 876.0));
        }

        const StampLevels lvSdr8 = ComputeModerateLevels(BitDepth::B8, RangeMode::Limited);
        const DecodeOutcome sdrOut = DecodeDualStampLuma(
            sdr8.data(), kW, kW, kH, layout, CoordTransform{}, {}, lvSdr8.minContrastAbs);
        Assert::AreEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(sdrOut.status));
        Assert::IsTrue(sdrOut.resolved == payload);
        Assert::IsTrue(sdrOut.copyA.contrast >= lvSdr8.minContrastAbs);
        Assert::IsTrue(sdrOut.copyB.contrast >= lvSdr8.minContrastAbs);

        const StampLevels lvHdr10 = ComputeModerateLevels(BitDepth::B10, RangeMode::Limited);
        const DecodeOutcome hdrOut = DecodeDualStampLuma(
            hdr10.data(), kW, kW, kH, layout, CoordTransform{}, {}, lvHdr10.minContrastAbs);
        Assert::AreEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(hdrOut.status));
        Assert::IsTrue(hdrOut.resolved == payload);
        Assert::IsTrue(hdrOut.copyA.contrast >= lvHdr10.minContrastAbs);
        Assert::IsTrue(hdrOut.copyB.contrast >= lvHdr10.minContrastAbs);
    }

    // Defect #2 fix: assert ALL 4 fields of exclA and exclB + real active-picture metrics invariance
    // + naive full-range 0/1023 negative control.
    TEST_METHOD(NoStampControlRoiExclusion) {
        constexpr uint32_t kW = 1920u;
        constexpr uint32_t kH = 1080u;
        StampLayout layout{};
        Assert::IsTrue(MakeStampLayout(kW, kH, layout));
        Rect exclA{};
        Rect exclB{};
        GetExcludedRois(layout, kW, kH, exclA, exclB);

        Assert::AreEqual(layout.copyA.x - layout.uPx, exclA.x);
        Assert::AreEqual(layout.copyA.y - layout.uPx, exclA.y);
        Assert::AreEqual(layout.copyA.w + 2u * layout.uPx, exclA.w);
        Assert::AreEqual(layout.copyA.h + 2u * layout.uPx, exclA.h);

        Assert::AreEqual(layout.copyB.x - layout.uPx, exclB.x);
        Assert::AreEqual(layout.copyB.y - layout.uPx, exclB.y);
        Assert::AreEqual(layout.copyB.w + 2u * layout.uPx, exclB.w);
        Assert::AreEqual(layout.copyB.h + 2u * layout.uPx, exclB.h);

        auto prevFrame = MakeTexturedFrame(kW, kH, 480u, 0u);
        auto unstamped = MakeTexturedFrame(kW, kH, 480u, 2u);
        auto moderateStamped = unstamped;
        auto naiveFullRangeStamped = unstamped;

        StampPayload payload{ 1u, 0u, 1u, 0u, BarGeometryTag::Full16x9, 0u };
        EncodeDualStampLuma(moderateStamped.data(), kW, kW, kH,
                            BitDepth::B10, RangeMode::Limited, layout, payload);
        EncodeDualStampRawCodes(naiveFullRangeStamped.data(), kW, layout, payload, 0u, 1023u);

        // Masked metrics MUST be bit-identical (exact 0.0 difference across APL, MAD, high-pass RMS).
        const auto mUnstampedMasked = ComputeActivePictureMetrics(
            unstamped.data(), prevFrame.data(), kW, kW, kH, &exclA, &exclB);
        const auto mModerateMasked = ComputeActivePictureMetrics(
            moderateStamped.data(), prevFrame.data(), kW, kW, kH, &exclA, &exclB);
        Assert::IsTrue(mUnstampedMasked.frameDiffMad > 0.0);
        Assert::AreEqual(mUnstampedMasked.meanLuma, mModerateMasked.meanLuma);
        Assert::AreEqual(mUnstampedMasked.frameDiffMad, mModerateMasked.frameDiffMad);
        Assert::AreEqual(mUnstampedMasked.highPassRms, mModerateMasked.highPassRms);

        // Negative control (unmasked): moderate 0.20/0.55 stamp MUST disturb APL, MAD, and high-pass RMS
        // strictly less than a naive full-range 0/1023 stamp (and non-zero to prove unmasked sensitivity).
        const auto mUnstampedFull = ComputeActivePictureMetrics(
            unstamped.data(), prevFrame.data(), kW, kW, kH, nullptr, nullptr);
        const auto mModerateFull = ComputeActivePictureMetrics(
            moderateStamped.data(), prevFrame.data(), kW, kW, kH, nullptr, nullptr);
        const auto mNaiveFull = ComputeActivePictureMetrics(
            naiveFullRangeStamped.data(), prevFrame.data(), kW, kW, kH, nullptr, nullptr);

        const double modAplShift = std::abs(mModerateFull.meanLuma - mUnstampedFull.meanLuma);
        const double naiveAplShift = std::abs(mNaiveFull.meanLuma - mUnstampedFull.meanLuma);
        const double modMadShift = std::abs(mModerateFull.frameDiffMad - mUnstampedFull.frameDiffMad);
        const double naiveMadShift = std::abs(mNaiveFull.frameDiffMad - mUnstampedFull.frameDiffMad);
        const double modRmsShift = std::abs(mModerateFull.highPassRms - mUnstampedFull.highPassRms);
        const double naiveRmsShift = std::abs(mNaiveFull.highPassRms - mUnstampedFull.highPassRms);

        Assert::IsTrue(modAplShift > 0.0 && modAplShift < naiveAplShift);
        Assert::IsTrue(modMadShift > 0.0 && modMadShift < naiveMadShift);
        Assert::IsTrue(modRmsShift > 0.0 && modRmsShift < naiveRmsShift);
    }

    // MF-3: Real forward-warped image round-trip for Rebase, Nls (H & V, 1080p & 1080p->4K),
    // and Anamorphic (1080p->4K pillarbox & letterbox), with Direct negative controls.
    TEST_METHOD(CoordTransformForwardWarpRoundTrip) {
        constexpr uint32_t kSrcW = 1920u;
        constexpr uint32_t kSrcH = 1080u;
        StampLayout srcLayout{};
        Assert::IsTrue(MakeStampLayout(kSrcW, kSrcH, srcLayout));
        const StampLevels lv = ComputeModerateLevels(BitDepth::B10, RangeMode::Limited);
        StampPayload payload{ 2026u, 4u, 0x334455u, 11u, BarGeometryTag::Scope239, 3u };

        auto srcFrame = MakeNeutralFrame(kSrcW, kSrcH, lv.lowCode);
        EncodeDualStampLuma(srcFrame.data(), kSrcW, kSrcW, kSrcH,
                            BitDepth::B10, RangeMode::Limited, srcLayout, payload);

        // 1. Rebase (affine scale + translation)
        {
            CoordTransform xf{};
            xf.kind = CoordTransformKind::Rebase;
            xf.srcWidth = kSrcW;
            xf.srcHeight = kSrcH;
            xf.rebase = RebaseParams{ 144.0, 81.0, 0.85, 0.85 };

            auto warped = MakeNeutralFrame(kSrcW, kSrcH, lv.lowCode);
            for (uint32_t y = 0; y < kSrcH; ++y) {
                const double sy = (static_cast<double>(y) + 0.5 - xf.rebase.offsetY) / xf.rebase.scaleY;
                if (sy < 0.0 || sy >= static_cast<double>(kSrcH)) continue;
                for (uint32_t x = 0; x < kSrcW; ++x) {
                    const double sx = (static_cast<double>(x) + 0.5 - xf.rebase.offsetX) / xf.rebase.scaleX;
                    if (sx < 0.0 || sx >= static_cast<double>(kSrcW)) continue;
                    warped[static_cast<size_t>(y) * kSrcW + x] =
                        SampleBilinearClamped(srcFrame.data(), kSrcW, kSrcH, sx, sy);
                }
            }

            const auto okRes = DecodeDualStampLuma(
                warped.data(), kSrcW, kSrcW, kSrcH, srcLayout, xf, {}, lv.minContrastAbs);
            Assert::AreEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(okRes.status));
            Assert::IsTrue(okRes.resolved == payload);

            // Negative control: Direct transform MUST fail on rebased frame.
            const auto directRes = DecodeDualStampLuma(
                warped.data(), kSrcW, kSrcW, kSrcH, srcLayout, CoordTransform{}, {}, lv.minContrastAbs);
            Assert::AreNotEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(directRes.status));
        }

        // 2. NLS horizontal & vertical (real vp_NLS.glsl forward sampling out(x_out) = src(NlsMap(x_out)))
        // Tested at both 1080p -> 1080p and 1080p -> 4K.
        for (int axis = 0; axis <= 1; ++axis) {
            const uint32_t outW = (axis == 0) ? 3840u : kSrcW;
            const uint32_t outH = (axis == 0) ? 2160u : kSrcH;
            CoordTransform xf{};
            xf.kind = CoordTransformKind::Nls;
            xf.srcWidth = kSrcW;
            xf.srcHeight = kSrcH;
            xf.nls.stretchRatio = 1.35;
            xf.nls.warpAxis = axis;
            xf.nls.curve = 2.0;
            xf.nls.geometry = 1;
            xf.nls.centerProtection = 0.30;
            xf.nls.activeLo = 0.0;
            xf.nls.activeHi = 1.0;

            auto warped = MakeNeutralFrame(outW, outH, lv.lowCode);
            for (uint32_t y = 0; y < outH; ++y) {
                const double vOut = (static_cast<double>(y) + 0.5) / static_cast<double>(outH);
                const double vSrc = (axis == 1)
                    ? NlsMap(vOut, xf.nls.stretchRatio, xf.nls.curve, xf.nls.geometry, xf.nls.centerProtection)
                    : vOut;
                const double sy = vSrc * static_cast<double>(kSrcH);
                for (uint32_t x = 0; x < outW; ++x) {
                    const double uOut = (static_cast<double>(x) + 0.5) / static_cast<double>(outW);
                    const double uSrc = (axis == 0)
                        ? NlsMap(uOut, xf.nls.stretchRatio, xf.nls.curve, xf.nls.geometry, xf.nls.centerProtection)
                        : uOut;
                    const double sx = uSrc * static_cast<double>(kSrcW);
                    warped[static_cast<size_t>(y) * outW + x] =
                        SampleBilinearClamped(srcFrame.data(), kSrcW, kSrcH, sx, sy);
                }
            }

            const auto okRes = DecodeDualStampLuma(
                warped.data(), outW, outW, outH, srcLayout, xf, {}, lv.minContrastAbs);
            Assert::AreEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(okRes.status));
            Assert::IsTrue(okRes.resolved == payload);

            // Negative control: Direct transform MUST fail on NLS-warped output.
            const auto directRes = DecodeDualStampLuma(
                warped.data(), outW, outW, outH, srcLayout, CoordTransform{}, {}, lv.minContrastAbs);
            Assert::AreNotEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(directRes.status));
        }

        // 3. Anamorphic (1080p -> 4K): both pillarboxed (srcOverRaster < 1) and letterboxed (srcOverRaster > 1).
        const AnamorphicParams anaCases[] = {
            AnamorphicParams{ 1.33, 16.0 / 9.0, 2.39, 16.0 / 9.0, true, 0.0 },
            AnamorphicParams{ 1.25, 2.39, 16.0 / 9.0, 16.0 / 9.0, true, 0.02 }
        };
        for (const auto& ana : anaCases) {
            constexpr uint32_t kOutW = 3840u;
            constexpr uint32_t kOutH = 2160u;
            CoordTransform xf{};
            xf.kind = CoordTransformKind::Anamorphic;
            xf.srcWidth = kSrcW;
            xf.srcHeight = kSrcH;
            xf.anamorphic = ana;

            const double physicalTarget = AnamorphicPhysicalTarget(
                ana.screenConfigured, ana.screenAspect, ana.outputAspect, ana.lens);
            const double rasterAspect = physicalTarget / ana.lens;
            const double srcOverRaster = (ana.sourceAspect / ana.lens) / std::max(1e-9, rasterAspect);
            const double cx = 0.5 * static_cast<double>(kOutW);
            const double cy = 0.5 * static_cast<double>(kOutH);
            const double padShiftPx = ana.verticalPadShift * static_cast<double>(kOutH);

            auto warped = MakeNeutralFrame(kOutW, kOutH, lv.lowCode);
            for (uint32_t y = 0; y < kOutH; ++y) {
                double scaledY = (static_cast<double>(y) + 0.5) - padShiftPx;
                if (srcOverRaster >= 1.0) {
                    scaledY = cy + (scaledY - cy) * srcOverRaster;
                }
                const double sy = (scaledY / static_cast<double>(kOutH)) * static_cast<double>(kSrcH);
                if (sy < 0.0 || sy >= static_cast<double>(kSrcH)) continue;
                for (uint32_t x = 0; x < kOutW; ++x) {
                    double scaledX = static_cast<double>(x) + 0.5;
                    if (srcOverRaster < 1.0) {
                        scaledX = cx + (scaledX - cx) / srcOverRaster;
                    }
                    const double sx = (scaledX / static_cast<double>(kOutW)) * static_cast<double>(kSrcW);
                    if (sx < 0.0 || sx >= static_cast<double>(kSrcW)) continue;
                    warped[static_cast<size_t>(y) * kOutW + x] =
                        SampleBilinearClamped(srcFrame.data(), kSrcW, kSrcH, sx, sy);
                }
            }

            const auto okRes = DecodeDualStampLuma(
                warped.data(), kOutW, kOutW, kOutH, srcLayout, xf, {}, lv.minContrastAbs);
            Assert::AreEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(okRes.status));
            Assert::IsTrue(okRes.resolved == payload);

            // Negative control: Direct transform MUST fail on 1080p -> 4K anamorphic output.
            const auto directRes = DecodeDualStampLuma(
                warped.data(), kOutW, kOutW, kOutH, srcLayout, CoordTransform{}, {}, lv.minContrastAbs);
            Assert::AreNotEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(directRes.status));
        }
    }

    // M7: 10%, 30%, and 45% linear blends of frame N and frame N+1 MUST be rejected as
    // DecodeStatus::Mixed (never falsely decoded as pure N), with a naive midpoint
    // negative control proving midpoint cutting falsely accepts all three as pure N.
    TEST_METHOD(LinearBlendRejectedAsMixedWithNaiveMidpointNegativeControl) {
        constexpr uint32_t kW = 1920u;
        constexpr uint32_t kH = 1080u;
        StampLayout layout{};
        Assert::IsTrue(MakeStampLayout(kW, kH, layout));

        const StampPayload pN{ 42u, 0u, 0x001000u, 1u, BarGeometryTag::Full16x9, 0u };
        const StampPayload pNext{ 43u, 1u, 0x0015DCu, 1u, BarGeometryTag::Full16x9, 0u };
        const double blendAlphas[] = { 0.10, 0.30, 0.45 };
        const BitDepth depths[] = { BitDepth::B8, BitDepth::B10, BitDepth::B12 };
        const RangeMode ranges[] = { RangeMode::Limited, RangeMode::Full };

        for (BitDepth d : depths) {
            for (RangeMode r : ranges) {
                const StampLevels lv = ComputeModerateLevels(d, r);
                auto frameN = MakeNeutralFrame(kW, kH, lv.lowCode);
                auto frameNext = MakeNeutralFrame(kW, kH, lv.lowCode);
                EncodeDualStampLuma(frameN.data(), kW, kW, kH, d, r, layout, pN);
                EncodeDualStampLuma(frameNext.data(), kW, kW, kH, d, r, layout, pNext);

                // Clean frame N still passes with zero deadband cells.
                const DecodeOutcome cleanOut = DecodeDualStampLuma(
                    frameN.data(), kW, kW, kH, layout, CoordTransform{}, {}, lv.minContrastAbs);
                Assert::AreEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(cleanOut.status));
                Assert::IsFalse(cleanOut.copyA.mixed);
                Assert::AreEqual(0u, cleanOut.copyA.deadbandCellCount);

                for (double alpha : blendAlphas) {
                    auto blended = BlendFramesLinear(frameN, frameNext, alpha);

                    // Negative control: naive midpoint decoder falsely accepts the blended picture
                    // as pure frame N with valid CRC-16.
                    uint32_t naiveDecodedId = 0u;
                    Assert::IsTrue(NaiveMidpointDecodeCopyA(blended.data(), kW, layout, naiveDecodedId));
                    Assert::AreEqual(pN.frameIndex, naiveDecodedId);

                    // Real M7 decoder MUST reject as Mixed (never clean frame N).
                    const DecodeOutcome mixedOut = DecodeDualStampLuma(
                        blended.data(), kW, kW, kH, layout, CoordTransform{}, {}, lv.minContrastAbs);
                    Assert::AreEqual(static_cast<int>(FrameDecodeStatus::Mixed), static_cast<int>(mixedOut.status));
                    Assert::IsFalse(mixedOut.IsCleanValid());
                    Assert::IsTrue(mixedOut.copyA.mixed);
                    Assert::IsTrue(mixedOut.copyB.mixed);
                    Assert::IsTrue(mixedOut.copyA.deadbandCellCount > 0u);
                    Assert::IsTrue(mixedOut.copyB.deadbandCellCount > 0u);
                }
            }
        }
    }

    // M6 + M7: Whole-sequence order, cadence, timing, and de-judder blend checker.
    // Explicit RED tests for Frozen, Repeated, Dropped, Swapped, Late, and Mixed (10/30/45%)
    // plus positive controls for clean strict pass-through, 3:2 pulldown, and legal de-judder.
    TEST_METHOD(SequenceCheckerCatchesFrozenRepeatedDroppedSwappedLateAndMixed) {
        constexpr uint32_t kW = 1280u;
        constexpr uint32_t kH = 720u;
        constexpr double kFramePeriod = 1.0 / 60.0;
        constexpr double kMaxLateSec = 0.5 * kFramePeriod;

        StampLayout layout{};
        Assert::IsTrue(MakeStampLayout(kW, kH, layout));
        const StampLevels lv = ComputeModerateLevels(BitDepth::B10, RangeMode::Limited);

        // Pre-render real stamped frames 0..5 and decode each through DecodeDualStampLuma.
        std::vector<std::vector<uint16_t>> frames(6u);
        std::vector<DecodeOutcome> decoded(6u);
        for (uint32_t i = 0; i < 6u; ++i) {
            frames[i] = MakeNeutralFrame(kW, kH, lv.lowCode);
            StampPayload p{ i, 0u, i * 1500u, 0u, BarGeometryTag::Full16x9, 0u };
            EncodeDualStampLuma(frames[i].data(), kW, kW, kH,
                                BitDepth::B10, RangeMode::Limited, layout, p);
            decoded[i] = DecodeDualStampLuma(
                frames[i].data(), kW, kW, kH, layout, CoordTransform{}, {}, lv.minContrastAbs);
            Assert::AreEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(decoded[i].status));
        }

        auto makeStrictSpec = [&](uint32_t count) {
            SequenceSpec spec{};
            spec.maxJitterSec = kMaxLateSec;
            spec.maxLateSec = kMaxLateSec;
            spec.dejudderMode = DejudderExpectation::StrictPassThrough;
            for (uint32_t i = 0; i < count; ++i) {
                spec.expectedFrames.push_back(ExpectedFrameSpec{
                    i, static_cast<double>(i) * kFramePeriod, false, false
                });
            }
            return spec;
        };

        const SequenceSpec strict6 = makeStrictSpec(6u);

        // Positive control 1: clean strict pass-through sequence PASSES.
        {
            std::vector<ObservedFrame> obs;
            for (uint32_t i = 0; i < 6u; ++i) {
                obs.push_back(ObservedFrame{ decoded[i], static_cast<double>(i) * kFramePeriod + 0.001 });
            }
            const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(strict6, obs);
            Assert::IsTrue(rep.passed);
            Assert::AreEqual(6u, rep.cleanDecodedCount);
            Assert::AreEqual(static_cast<size_t>(0u), rep.faults.size());
        }

        // Positive control 2: legal 3:2 pulldown cadence [0,0,0,1,1] PASSES.
        {
            SequenceSpec pdSpec{};
            pdSpec.maxLateSec = kMaxLateSec;
            pdSpec.dejudderMode = DejudderExpectation::StrictPassThrough;
            const uint32_t ids[5] = { 0u, 0u, 0u, 1u, 1u };
            const bool reps[5] = { false, true, true, false, true };
            std::vector<ObservedFrame> obs;
            for (uint32_t i = 0; i < 5u; ++i) {
                pdSpec.expectedFrames.push_back(ExpectedFrameSpec{
                    ids[i], static_cast<double>(i) * kFramePeriod, false, reps[i]
                });
                obs.push_back(ObservedFrame{ decoded[ids[i]], static_cast<double>(i) * kFramePeriod });
            }
            const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(pdSpec, obs);
            Assert::IsTrue(rep.passed);
        }

        // Positive control 3: legal de-judder cadence (anchors clean + intermediate 50% blends) PASSES,
        // while the exact same observed sequence FAILS under StrictPassThrough.
        {
            auto blend01 = BlendFramesLinear(frames[0], frames[1], 0.50);
            auto blend12 = BlendFramesLinear(frames[1], frames[2], 0.50);
            const DecodeOutcome decBlend01 = DecodeDualStampLuma(
                blend01.data(), kW, kW, kH, layout, CoordTransform{}, {}, lv.minContrastAbs);
            const DecodeOutcome decBlend12 = DecodeDualStampLuma(
                blend12.data(), kW, kW, kH, layout, CoordTransform{}, {}, lv.minContrastAbs);
            Assert::AreEqual(static_cast<int>(DecodeStatus::Mixed), static_cast<int>(decBlend01.status));
            Assert::AreEqual(static_cast<int>(DecodeStatus::Mixed), static_cast<int>(decBlend12.status));

            SequenceSpec djSpec{};
            djSpec.maxLateSec = kMaxLateSec;
            djSpec.dejudderMode = DejudderExpectation::AllowInterpolatedBlend;
            djSpec.expectedFrames = {
                ExpectedFrameSpec{ 0u, 0.0 * kFramePeriod, false, false },
                ExpectedFrameSpec{ 0u, 1.0 * kFramePeriod, true,  false },
                ExpectedFrameSpec{ 1u, 2.0 * kFramePeriod, false, false },
                ExpectedFrameSpec{ 1u, 3.0 * kFramePeriod, true,  false },
                ExpectedFrameSpec{ 2u, 4.0 * kFramePeriod, false, false }
            };
            const std::vector<ObservedFrame> djObs = {
                ObservedFrame{ decoded[0], 0.0 * kFramePeriod },
                ObservedFrame{ decBlend01, 1.0 * kFramePeriod },
                ObservedFrame{ decoded[1], 2.0 * kFramePeriod },
                ObservedFrame{ decBlend12, 3.0 * kFramePeriod },
                ObservedFrame{ decoded[2], 4.0 * kFramePeriod }
            };
            const SequenceCheckReport passRep = SoakV3SequenceChecker::Verify(djSpec, djObs);
            Assert::IsTrue(passRep.passed);
            Assert::AreEqual(3u, passRep.cleanDecodedCount);
            Assert::AreEqual(2u, passRep.legalMixedCount);

            // Same blended sequence MUST fail when StrictPassThrough is required.
            SequenceSpec strictDj = djSpec;
            strictDj.dejudderMode = DejudderExpectation::StrictPassThrough;
            const SequenceCheckReport failStrict = SoakV3SequenceChecker::Verify(strictDj, djObs);
            Assert::IsFalse(failStrict.passed);
            Assert::IsTrue(failStrict.HasFault(SequenceFaultKind::MixedFrame));
            Assert::AreEqual(2u, failStrict.mixedFaultCount);

            // Blending an ANCHOR slot (slot 2) MUST fail even in AllowInterpolatedBlend mode.
            std::vector<ObservedFrame> badAnchor = djObs;
            badAnchor[2].decode = decBlend12;
            const SequenceCheckReport failAnchor = SoakV3SequenceChecker::Verify(djSpec, badAnchor);
            Assert::IsFalse(failAnchor.passed);
            Assert::IsTrue(failAnchor.HasFault(SequenceFaultKind::MixedFrame));
        }

        // RED 1 — Frozen frame: [0, 1, 1, 1, 1, 1]
        {
            const uint32_t seq[6] = { 0u, 1u, 1u, 1u, 1u, 1u };
            std::vector<ObservedFrame> obs;
            for (uint32_t i = 0; i < 6u; ++i) {
                obs.push_back(ObservedFrame{ decoded[seq[i]], static_cast<double>(i) * kFramePeriod });
            }
            const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(strict6, obs);
            Assert::IsFalse(rep.passed);
            Assert::IsTrue(rep.HasFault(SequenceFaultKind::Frozen));
            Assert::IsTrue(rep.frozenCount >= 1u);
            Assert::IsTrue(rep.HasFault(SequenceFaultKind::DroppedFrame));
        }

        // RED 2 — Unexpected repeated frame: [0, 1, 2, 2, 3, 4]
        {
            const uint32_t seq[6] = { 0u, 1u, 2u, 2u, 3u, 4u };
            std::vector<ObservedFrame> obs;
            for (uint32_t i = 0; i < 6u; ++i) {
                obs.push_back(ObservedFrame{ decoded[seq[i]], static_cast<double>(i) * kFramePeriod });
            }
            const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(strict6, obs);
            Assert::IsFalse(rep.passed);
            Assert::IsTrue(rep.HasFault(SequenceFaultKind::UnexpectedRepeat));
            Assert::AreEqual(1u, rep.unexpectedRepeatCount);
            Assert::IsFalse(rep.HasFault(SequenceFaultKind::Frozen));
        }

        // RED 3 — Dropped frame: [0, 1, 2, 4, 5] (missing frame 3)
        {
            const uint32_t seq[5] = { 0u, 1u, 2u, 4u, 5u };
            std::vector<ObservedFrame> obs;
            for (uint32_t i = 0; i < 5u; ++i) {
                obs.push_back(ObservedFrame{ decoded[seq[i]], static_cast<double>(i) * kFramePeriod });
            }
            const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(strict6, obs);
            Assert::IsFalse(rep.passed);
            Assert::IsTrue(rep.HasFault(SequenceFaultKind::DroppedFrame));
            Assert::AreEqual(1u, rep.droppedCount);
        }

        // RED 4 — Swapped frame order: [0, 1, 3, 2, 4, 5] (N+1 before N)
        {
            const uint32_t seq[6] = { 0u, 1u, 3u, 2u, 4u, 5u };
            std::vector<ObservedFrame> obs;
            for (uint32_t i = 0; i < 6u; ++i) {
                obs.push_back(ObservedFrame{ decoded[seq[i]], static_cast<double>(i) * kFramePeriod });
            }
            const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(strict6, obs);
            Assert::IsFalse(rep.passed);
            Assert::IsTrue(rep.HasFault(SequenceFaultKind::SwappedOrder));
            Assert::AreEqual(2u, rep.swappedCount);
            Assert::AreEqual(0u, rep.droppedCount);
        }

        // RED 5 — Late frame: frame 3 presented past nominal + maxLateSec
        {
            std::vector<ObservedFrame> obs;
            for (uint32_t i = 0; i < 6u; ++i) {
                const double extra = (i == 3u) ? (kMaxLateSec + 0.005) : 0.0;
                obs.push_back(ObservedFrame{ decoded[i], static_cast<double>(i) * kFramePeriod + extra });
            }
            const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(strict6, obs);
            Assert::IsFalse(rep.passed);
            Assert::IsTrue(rep.HasFault(SequenceFaultKind::LateFrame));
            Assert::AreEqual(1u, rep.lateCount);
        }

        // RED 6 — Mixed frame (10%, 30%, 45% linear blends) in strict pass-through sequence
        const double blendAlphas[] = { 0.10, 0.30, 0.45 };
        for (double alpha : blendAlphas) {
            auto mixed23 = BlendFramesLinear(frames[2], frames[3], alpha);
            const DecodeOutcome decMixed = DecodeDualStampLuma(
                mixed23.data(), kW, kW, kH, layout, CoordTransform{}, {}, lv.minContrastAbs);
            Assert::AreEqual(static_cast<int>(DecodeStatus::Mixed), static_cast<int>(decMixed.status));

            std::vector<ObservedFrame> obs;
            for (uint32_t i = 0; i < 6u; ++i) {
                obs.push_back(ObservedFrame{
                    (i == 2u) ? decMixed : decoded[i],
                    static_cast<double>(i) * kFramePeriod
                });
            }
            const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(strict6, obs);
            Assert::IsFalse(rep.passed);
            Assert::IsTrue(rep.HasFault(SequenceFaultKind::MixedFrame));
            Assert::AreEqual(1u, rep.mixedFaultCount);
        }

        // RED 7 — Wrong-cadence and wrong-ID substitutions MUST FAIL:
        // (a) Expected 3:2 pulldown [0,0,0,1,1] vs observed [0,1,2,3,4]
        {
            SequenceSpec pdSpec{};
            pdSpec.maxLateSec = kMaxLateSec;
            const uint32_t expIds[5] = { 0u, 0u, 0u, 1u, 1u };
            const bool expReps[5] = { false, true, true, false, true };
            std::vector<ObservedFrame> obs;
            for (uint32_t i = 0; i < 5u; ++i) {
                pdSpec.expectedFrames.push_back(ExpectedFrameSpec{
                    expIds[i], static_cast<double>(i) * kFramePeriod, false, expReps[i]
                });
                obs.push_back(ObservedFrame{ decoded[i], static_cast<double>(i) * kFramePeriod });
            }
            const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(pdSpec, obs);
            Assert::IsFalse(rep.passed);
            Assert::IsTrue(rep.HasFault(SequenceFaultKind::SwappedOrder));
        }

        // (b) Expected [0,1,1,2,3] vs observed [0,1,2,3,99] (unknown substituted tail ID)
        {
            auto frame99 = MakeNeutralFrame(kW, kH, lv.lowCode);
            StampPayload p99{ 99u, 0u, 99u * 1500u, 0u, BarGeometryTag::Full16x9, 0u };
            EncodeDualStampLuma(frame99.data(), kW, kW, kH,
                                BitDepth::B10, RangeMode::Limited, layout, p99);
            const DecodeOutcome dec99 = DecodeDualStampLuma(
                frame99.data(), kW, kW, kH, layout, CoordTransform{}, {}, lv.minContrastAbs);
            Assert::AreEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(dec99.status));

            SequenceSpec subSpec{};
            subSpec.maxLateSec = kMaxLateSec;
            const uint32_t expIds[5] = { 0u, 1u, 1u, 2u, 3u };
            const bool expReps[5] = { false, false, true, false, false };
            for (uint32_t i = 0; i < 5u; ++i) {
                subSpec.expectedFrames.push_back(ExpectedFrameSpec{
                    expIds[i], static_cast<double>(i) * kFramePeriod, false, expReps[i]
                });
            }
            const std::vector<ObservedFrame> obs = {
                ObservedFrame{ decoded[0], 0.0 * kFramePeriod },
                ObservedFrame{ decoded[1], 1.0 * kFramePeriod },
                ObservedFrame{ decoded[2], 2.0 * kFramePeriod },
                ObservedFrame{ decoded[3], 3.0 * kFramePeriod },
                ObservedFrame{ dec99,      4.0 * kFramePeriod }
            };
            const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(subSpec, obs);
            Assert::IsFalse(rep.passed);
            Assert::IsTrue(rep.HasFault(SequenceFaultKind::SwappedOrder));
        }

        // (c) StrictPassThrough MUST ignore allowInterpolatedBlend on repeat slots
        {
            SequenceSpec strictBlendFlag{};
            strictBlendFlag.maxLateSec = kMaxLateSec;
            strictBlendFlag.dejudderMode = DejudderExpectation::StrictPassThrough;
            strictBlendFlag.expectedFrames = {
                ExpectedFrameSpec{ 0u, 0.0 * kFramePeriod, false, false },
                ExpectedFrameSpec{ 0u, 1.0 * kFramePeriod, true,  false }, // allowInterpolatedBlend ignored in strict!
                ExpectedFrameSpec{ 1u, 2.0 * kFramePeriod, false, false }
            };
            const std::vector<ObservedFrame> obs = {
                ObservedFrame{ decoded[0], 0.0 * kFramePeriod },
                ObservedFrame{ decoded[0], 1.0 * kFramePeriod },
                ObservedFrame{ decoded[1], 2.0 * kFramePeriod }
            };
            const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(strictBlendFlag, obs);
            Assert::IsFalse(rep.passed);
            Assert::IsTrue(rep.HasFault(SequenceFaultKind::UnexpectedRepeat));
        }

        // RED 8 — Backwards presentation timestamp (t[3] < t[2]) MUST FAIL with LateFrame
        {
            std::vector<ObservedFrame> obs;
            for (uint32_t i = 0; i < 6u; ++i) {
                const double t = (i == 3u) ? (1.5 * kFramePeriod) : (static_cast<double>(i) * kFramePeriod);
                obs.push_back(ObservedFrame{ decoded[i], t });
            }
            const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(strict6, obs);
            Assert::IsFalse(rep.passed);
            Assert::IsTrue(rep.HasFault(SequenceFaultKind::LateFrame));
            Assert::IsTrue(rep.lateCount >= 1u);
        }

        // RED 9 — Decode failure (torn/unreadable frame inside sequence) MUST FAIL with DecodeFailure
        {
            auto blank = MakeNeutralFrame(kW, kH, lv.lowCode);
            const DecodeOutcome decFail = DecodeDualStampLuma(
                blank.data(), kW, kW, kH, layout, CoordTransform{}, {}, lv.minContrastAbs);
            Assert::AreEqual(static_cast<int>(DecodeStatus::FaultBothUnreadable), static_cast<int>(decFail.status));

            std::vector<ObservedFrame> obs;
            for (uint32_t i = 0; i < 6u; ++i) {
                obs.push_back(ObservedFrame{
                    (i == 4u) ? decFail : decoded[i],
                    static_cast<double>(i) * kFramePeriod
                });
            }
            const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(strict6, obs);
            Assert::IsFalse(rep.passed);
            Assert::IsTrue(rep.HasFault(SequenceFaultKind::DecodeFailure));
            Assert::AreEqual(1u, rep.decodeFailureCount);
        }
    }

    TEST_METHOD(RectUint32OverflowSafe) {
        const uint32_t kMax = 0xFFFFFFFFu;
        const Rect nearMax{ kMax - 10u, kMax - 10u, 20u, 20u };
        const Rect low{ 0u, 0u, 50u, 50u };
        // Without uint64_t edge math, x + w wraps to 9 and falsely overlaps low.
        Assert::IsFalse(nearMax.Overlaps(low));
        Assert::IsFalse(low.Overlaps(nearMax));
        Assert::IsTrue(nearMax.Intersect(low).Empty());

        const Rect overlapMax{ kMax - 5u, kMax - 5u, 20u, 20u };
        Assert::IsTrue(nearMax.Overlaps(overlapMax));
        const Rect inter = nearMax.Intersect(overlapMax);
        Assert::AreEqual(kMax - 5u, inter.x);
        Assert::AreEqual(kMax - 5u, inter.y);
        Assert::AreEqual(15u, inter.w);
        Assert::AreEqual(15u, inter.h);

        const Rect exp = nearMax.Expand(100u, kMax, kMax);
        Assert::AreEqual(kMax - 110u, exp.x);
        Assert::AreEqual(kMax - 110u, exp.y);
        Assert::AreEqual(110u, exp.w);
        Assert::AreEqual(110u, exp.h);

        Assert::IsTrue(nearMax.ContainsPoint(kMax, kMax));
        Assert::IsFalse(nearMax.ContainsPoint(0u, 0u));
        Assert::IsFalse(nearMax.ContainsPoint(5u, 5u));
    }
};
