#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"
#include "SoakV3SceneGenerator.h"
#include "../support/HardwarePrerequisites.h"
#include <VP-V/modules/input/capture/virtual/VirtualCaptureConfig.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Vpv::SoakV3;

namespace {

double ComputeBgraLumaVariance(const GeneratedFrame& f) {
    const size_t n = static_cast<size_t>(f.width) * f.height;
    if (n == 0) return 0.0;
    double sum = 0.0;
    double sumSq = 0.0;
    for (uint32_t y = 0; y < f.height; ++y) {
        const uint8_t* row = f.data.data() + static_cast<size_t>(y) * f.strideBytes;
        for (uint32_t x = 0; x < f.width; ++x) {
            const double v = static_cast<double>(row[x * 4u + 1u]);
            sum += v;
            sumSq += v * v;
        }
    }
    const double mean = sum / static_cast<double>(n);
    return (sumSq / static_cast<double>(n)) - mean * mean;
}

uint64_t SumAbsByteDiff(const GeneratedFrame& a, const GeneratedFrame& b) {
    uint64_t diff = 0;
    const size_t n = std::min(a.data.size(), b.data.size());
    for (size_t i = 0; i < n; ++i) {
        const int d = static_cast<int>(a.data[i]) - static_cast<int>(b.data[i]);
        diff += static_cast<uint64_t>(d < 0 ? -d : d);
    }
    return diff;
}

uint16_t LoadU16Le(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t LoadU32Be(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

void UnpackR12Group(const uint8_t in36[36], bool bigEndian,
                    std::array<uint32_t, 8>& r,
                    std::array<uint32_t, 8>& g,
                    std::array<uint32_t, 8>& b) noexcept {
    uint8_t le[36];
    std::memcpy(le, in36, 36);
    if (bigEndian) {
        // S6: DeckLink R12B byte-swaps each of the nine 32-bit words relative to R12L.
        for (size_t word = 0; word < 9u; ++word) {
            uint8_t* w = le + word * 4u;
            std::swap(w[0], w[3]);
            std::swap(w[1], w[2]);
        }
    }
    size_t bitPos = 0;
    for (size_t i = 0; i < 8; ++i) {
        uint32_t chans[3] = { 0u, 0u, 0u };
        for (int c = 0; c < 3; ++c) {
            uint32_t v = 0u;
            for (int bit = 0; bit < 12; ++bit) {
                const uint32_t bval = (le[bitPos / 8] >> (bitPos % 8)) & 1u;
                v |= (bval << bit);
                ++bitPos;
            }
            chans[c] = v;
        }
        r[i] = chans[0];
        g[i] = chans[1];
        b[i] = chans[2];
    }
}

struct ScopedTempDir {
    std::filesystem::path dir;
    explicit ScopedTempDir(const std::string& leafName) {
        std::error_code ec;
        dir = std::filesystem::temp_directory_path(ec) / leafName;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

struct UnpackedCodeSummary {
    int bitDepth = 8;
    uint32_t minCode = 0xFFFFFFFFu;
    uint32_t maxCode = 0u;
    std::set<uint32_t> primaryCodes;
    bool bitPackingValid = true;
};

UnpackedCodeSummary UnpackPrimaryCodes(const GeneratedFrame& f) {
    UnpackedCodeSummary s{};
    const uint32_t w = f.width;
    const uint32_t h = f.height;
    auto record = [&](uint32_t code) {
        s.minCode = std::min(s.minCode, code);
        s.maxCode = std::max(s.maxCode, code);
        s.primaryCodes.insert(code);
    };

    switch (f.format) {
        case PixelFormat::BGRA8:
            s.bitDepth = 8;
            for (uint32_t y = 0; y < h; ++y) {
                const uint8_t* row = f.data.data() + static_cast<size_t>(y) * f.strideBytes;
                for (uint32_t x = 0; x < w; ++x) {
                    record(row[x * 4u + 0u]);
                    record(row[x * 4u + 1u]);
                    record(row[x * 4u + 2u]);
                    if (row[x * 4u + 3u] != 255u) s.bitPackingValid = false;
                }
            }
            break;

        case PixelFormat::NV12: {
            s.bitDepth = 8;
            const uint8_t* yPlane = f.data.data();
            for (uint32_t y = 0; y < h; ++y) {
                const uint8_t* row = yPlane + static_cast<size_t>(y) * f.strideBytes;
                for (uint32_t x = 0; x < w; ++x) {
                    record(row[x]);
                }
            }
            break;
        }

        case PixelFormat::P010:
        case PixelFormat::P210: {
            s.bitDepth = 10;
            const uint8_t* yPlane = f.data.data();
            const uint8_t* uvPlane = f.data.data() + static_cast<size_t>(f.strideBytes) * h;
            for (uint32_t y = 0; y < h; ++y) {
                const uint8_t* row = yPlane + static_cast<size_t>(y) * f.strideBytes;
                for (uint32_t x = 0; x < w; ++x) {
                    const uint16_t raw = LoadU16Le(row + x * 2u);
                    if ((raw & 0x3Fu) != 0u) s.bitPackingValid = false;
                    record(static_cast<uint32_t>(raw >> 6));
                }
            }
            const uint32_t uvRows = (f.format == PixelFormat::P010) ? ((h + 1u) / 2u) : h;
            for (uint32_t uy = 0; uy < uvRows; ++uy) {
                const uint8_t* uvRow = uvPlane + static_cast<size_t>(uy) * f.uvStrideBytes;
                for (uint32_t x = 0; x < w; x += 2u) {
                    const uint16_t cbRaw = LoadU16Le(uvRow + x * 2u);
                    const uint16_t crRaw = LoadU16Le(uvRow + x * 2u + 2u);
                    if ((cbRaw & 0x3Fu) != 0u || (crRaw & 0x3Fu) != 0u) s.bitPackingValid = false;
                }
            }
            break;
        }

        case PixelFormat::R210:
            s.bitDepth = 10;
            for (uint32_t y = 0; y < h; ++y) {
                const uint8_t* row = f.data.data() + static_cast<size_t>(y) * f.strideBytes;
                for (uint32_t x = 0; x < w; ++x) {
                    const uint32_t word = LoadU32Be(row + x * 4u);
                    if ((word >> 30) != 0u) s.bitPackingValid = false;
                    record((word >> 20) & 0x3FFu);
                    record((word >> 10) & 0x3FFu);
                    record(word & 0x3FFu);
                }
            }
            break;

        case PixelFormat::R12B:
        case PixelFormat::R12L: {
            s.bitDepth = 12;
            const bool be = (f.format == PixelFormat::R12B);
            for (uint32_t y = 0; y < h; ++y) {
                const uint8_t* row = f.data.data() + static_cast<size_t>(y) * f.strideBytes;
                for (uint32_t x0 = 0; x0 < w; x0 += 8u) {
                    std::array<uint32_t, 8> rr{}, gg{}, bb{};
                    UnpackR12Group(row + (x0 / 8u) * 36u, be, rr, gg, bb);
                    for (uint32_t k = 0; k < 8u && (x0 + k) < w; ++k) {
                        record(rr[k]);
                        record(gg[k]);
                        record(bb[k]);
                    }
                }
            }
            break;
        }
    }
    return s;
}

double SampleBgraChannelBilinear(const GeneratedFrame& f, double x, double y, uint32_t ch) noexcept {
    const double cx = std::clamp(x, 0.0, static_cast<double>(f.width - 1u));
    const double cy = std::clamp(y, 0.0, static_cast<double>(f.height - 1u));
    const uint32_t x0 = static_cast<uint32_t>(std::floor(cx));
    const uint32_t y0 = static_cast<uint32_t>(std::floor(cy));
    const uint32_t x1 = std::min(x0 + 1u, f.width - 1u);
    const uint32_t y1 = std::min(y0 + 1u, f.height - 1u);
    const double fx = cx - static_cast<double>(x0);
    const double fy = cy - static_cast<double>(y0);
    const auto px = [&](uint32_t pxX, uint32_t pxY) -> double {
        const uint8_t* row = f.data.data() + static_cast<size_t>(pxY) * f.strideBytes;
        return static_cast<double>(row[pxX * 4u + ch]);
    };
    const double top = px(x0, y0) * (1.0 - fx) + px(x1, y0) * fx;
    const double bot = px(x0, y1) * (1.0 - fx) + px(x1, y1) * fx;
    return top * (1.0 - fy) + bot * fy;
}

double ComputeShiftedBgraGreenMad(const GeneratedFrame& curr, const GeneratedFrame& prev,
                                  double dx, double dy, int32_t margin) noexcept {
    double sum = 0.0;
    uint64_t count = 0;
    for (int32_t y = margin; y < static_cast<int32_t>(curr.height) - margin; ++y) {
        const uint8_t* row = curr.data.data() + static_cast<size_t>(y) * curr.strideBytes;
        for (int32_t x = margin; x < static_cast<int32_t>(curr.width) - margin; ++x) {
            const double c = static_cast<double>(row[static_cast<size_t>(x) * 4u + 1u]);
            const double p = SampleBgraChannelBilinear(prev, static_cast<double>(x) - dx,
                                                       static_cast<double>(y) - dy, 1u);
            sum += std::abs(c - p);
            ++count;
        }
    }
    return count > 0u ? (sum / static_cast<double>(count)) : 0.0;
}

double ComputeBgraChannelMean(const GeneratedFrame& f, uint32_t ch) noexcept {
    double sum = 0.0;
    const size_t n = static_cast<size_t>(f.width) * f.height;
    if (n == 0u) return 0.0;
    for (uint32_t y = 0; y < f.height; ++y) {
        const uint8_t* row = f.data.data() + static_cast<size_t>(y) * f.strideBytes;
        for (uint32_t x = 0; x < f.width; ++x) {
            sum += static_cast<double>(row[x * 4u + ch]);
        }
    }
    return sum / static_cast<double>(n);
}

} // namespace

TEST_CLASS(SoakV3SceneGeneratorTests) {
public:
    TEST_METHOD(IdenticalSeedIsBitExact) {
        SceneConfig cfg{};
        cfg.seed = 0x123456789ABCDEF0ULL;
        cfg.width = 160;
        cfg.height = 90;
        cfg.format = PixelFormat::P010;
        cfg.primitive = ScenePrimitive::MovingObjectOverMovingBg;

        SoakV3SceneGenerator genA(cfg);
        SoakV3SceneGenerator genB(cfg);
        const GeneratedFrame fA = genA.GenerateFrame(7);
        const GeneratedFrame fB = genB.GenerateFrame(7);

        Assert::IsFalse(fA.hasInvalidFloat);
        Assert::IsFalse(fB.hasInvalidFloat);
        Assert::IsTrue(fA.data == fB.data);
        Assert::AreEqual(fA.manifest.fgBoundingBox.x0, fB.manifest.fgBoundingBox.x0);
        Assert::AreEqual(fA.manifest.fgBoundingBox.x1, fB.manifest.fgBoundingBox.x1);
        Assert::AreEqual(fA.manifest.bgMotionDx, fB.manifest.bgMotionDx);
    }

    TEST_METHOD(DistinctSeedsDiverge) {
        SceneConfig cfgA{};
        cfgA.seed = 1001ULL;
        cfgA.width = 128;
        cfgA.height = 72;
        cfgA.format = PixelFormat::BGRA8;
        cfgA.primitive = ScenePrimitive::PanConstant;

        SceneConfig cfgB = cfgA;
        cfgB.seed = 2002ULL;

        const GeneratedFrame fA = SoakV3SceneGenerator(cfgA).GenerateFrame(3);
        const GeneratedFrame fB = SoakV3SceneGenerator(cfgB).GenerateFrame(3);
        Assert::IsTrue(SumAbsByteDiff(fA, fB) > 0u);
    }

    TEST_METHOD(ManifestInvariantsAcrossPrimitives) {
        SceneConfig cfg{};
        cfg.width = 192;
        cfg.height = 108;
        cfg.hardCutAtFrame = 10;
        cfg.flashAtFrame = 15;
        cfg.flashDurationFrames = 2;
        cfg.barChangeAtFrame = 20;
        cfg.barAspectAfterChange = BarAspect::Scope_239;
        cfg.enableSubtitles = true;
        cfg.enableOverlayBox = true;
        cfg.enableMenuBox = true;

        cfg.primitive = ScenePrimitive::HardCut;
        SoakV3SceneGenerator cutGen(cfg);
        Assert::IsFalse(HasCutFlag(cutGen.BuildManifest(9).cutFlags, CutFlag::HardCut));
        Assert::IsTrue(HasCutFlag(cutGen.BuildManifest(10).cutFlags, CutFlag::HardCut));

        cfg.primitive = ScenePrimitive::FlashThenCut;
        SoakV3SceneGenerator flashGen(cfg);
        Assert::IsTrue(HasCutFlag(flashGen.BuildManifest(15).cutFlags, CutFlag::FlashFrame));
        Assert::IsTrue(HasCutFlag(flashGen.BuildManifest(16).cutFlags, CutFlag::FlashThenCut));
        Assert::IsTrue(HasCutFlag(flashGen.BuildManifest(17).cutFlags, CutFlag::HardCut));

        cfg.primitive = ScenePrimitive::LetterboxBarChange;
        SoakV3SceneGenerator barGen(cfg);
        const auto mBefore = barGen.BuildManifest(19);
        const auto mAfter = barGen.BuildManifest(20);
        Assert::IsTrue(mBefore.activeRect.IsInside(cfg.width, cfg.height));
        Assert::IsTrue(mAfter.activeRect.IsInside(cfg.width, cfg.height));
        Assert::IsTrue(mAfter.barAspect == BarAspect::Scope_239);
        Assert::IsTrue(mAfter.activeRect.Height() < mBefore.activeRect.Height());

        cfg.primitive = ScenePrimitive::BurnedInSubtitles;
        const auto mSub = SoakV3SceneGenerator(cfg).BuildManifest(5);
        Assert::IsTrue(mSub.occlusionBoxes.size() >= 3u);
        for (const auto& box : mSub.occlusionBoxes) {
            Assert::IsTrue(box.bounds.IsInside(cfg.width, cfg.height));
        }
    }

    TEST_METHOD(CadenceCyclesAndRepeatFlags) {
        SceneConfig cfg{};
        cfg.cadenceMode = CadenceMode::Pulldown3_2;
        SoakV3SceneGenerator pd(cfg);
        Assert::AreEqual(5u, pd.BuildManifest(0).cadenceCycleLength);
        Assert::IsFalse(pd.BuildManifest(0).isRepeatedFrame);
        Assert::IsTrue(pd.BuildManifest(1).isRepeatedFrame);
        Assert::IsTrue(pd.BuildManifest(2).isRepeatedFrame);
        Assert::IsFalse(pd.BuildManifest(3).isRepeatedFrame);
        Assert::IsTrue(pd.BuildManifest(4).isRepeatedFrame);

        cfg.cadenceMode = CadenceMode::P24In30;
        SoakV3SceneGenerator p24(cfg);
        Assert::AreEqual(5u, p24.BuildManifest(0).cadenceCycleLength);
        Assert::IsFalse(p24.BuildManifest(3).isRepeatedFrame);
        Assert::IsTrue(p24.BuildManifest(4).isRepeatedFrame);
    }

    // MF-1: Unpack every pixel across all 7 formats and verify real Limited-range BTB,
    // legal anchors, and WTW codes (plus legal-range StaticScene negative control).
    TEST_METHOD(AllFormatsAndRangesFiniteAndInRange) {
        const PixelFormat formats[] = {
            PixelFormat::NV12, PixelFormat::BGRA8, PixelFormat::P010,
            PixelFormat::P210, PixelFormat::R210, PixelFormat::R12B, PixelFormat::R12L
        };
        const SignalRange ranges[] = { SignalRange::Limited, SignalRange::Full };

        for (PixelFormat fmt : formats) {
            for (SignalRange rng : ranges) {
                SceneConfig cfg{};
                cfg.width = 192;
                cfg.height = 72;
                cfg.format = fmt;
                cfg.range = rng;
                cfg.primitive = ScenePrimitive::TestPatchesBtbWtwColor;
                const GeneratedFrame f = SoakV3SceneGenerator(cfg).GenerateFrame(0);
                Assert::IsFalse(f.hasInvalidFloat);
                Assert::IsTrue(f.data.size() > 0u);

                const UnpackedCodeSummary s = UnpackPrimaryCodes(f);
                Assert::IsTrue(s.bitPackingValid);
                const uint32_t absMax = (1u << s.bitDepth) - 1u;
                Assert::IsTrue(s.maxCode <= absMax);

                if (rng == SignalRange::Limited) {
                    const uint32_t legalBlack = 16u << (s.bitDepth - 8);
                    const uint32_t legalWhite = 235u << (s.bitDepth - 8);
                    // Real BTB (< legalBlack), exact legal anchors, and real WTW (> legalWhite).
                    Assert::IsTrue(s.minCode < legalBlack);
                    Assert::IsTrue(s.maxCode > legalWhite);
                    Assert::IsTrue(s.primaryCodes.count(legalBlack) > 0u);
                    Assert::IsTrue(s.primaryCodes.count(legalWhite) > 0u);
                    if (s.bitDepth == 8) {
                        constexpr uint32_t kCodes8[] = { 0u, 4u, 16u, 64u, 235u, 254u };
                        for (uint32_t code : kCodes8) {
                            Assert::IsTrue(s.primaryCodes.count(code) > 0u);
                        }
                    } else if (s.bitDepth == 10) {
                        constexpr uint32_t kCodes10[] = { 4u, 64u, 940u, 1019u };
                        for (uint32_t code : kCodes10) {
                            Assert::IsTrue(s.primaryCodes.count(code) > 0u);
                        }
                    } else {
                        constexpr uint32_t kCodes12[] = { 0u, 16u, 64u, 256u, 3760u, 4064u, 4076u };
                        for (uint32_t code : kCodes12) {
                            Assert::IsTrue(s.primaryCodes.count(code) > 0u);
                        }
                    }
                } else {
                    Assert::AreEqual(0u, s.minCode);
                    const uint32_t expectedHigh = (s.bitDepth == 8) ? 254u
                                                : (s.bitDepth == 10 ? 1019u : 4076u);
                    Assert::IsTrue(s.maxCode >= expectedHigh);
                }
            }

            // Negative control: non-excursion Limited StaticScene MUST remain strictly within legal [lo..hi].
            SceneConfig legalCfg{};
            legalCfg.width = 128;
            legalCfg.height = 72;
            legalCfg.format = fmt;
            legalCfg.range = SignalRange::Limited;
            legalCfg.primitive = ScenePrimitive::StaticScene;
            const GeneratedFrame legalFrame = SoakV3SceneGenerator(legalCfg).GenerateFrame(0);
            const UnpackedCodeSummary ls = UnpackPrimaryCodes(legalFrame);
            Assert::IsTrue(ls.bitPackingValid);
            const uint32_t legalBlack = 16u << (ls.bitDepth - 8);
            const uint32_t legalWhite = 235u << (ls.bitDepth - 8);
            Assert::IsTrue(ls.minCode >= legalBlack);
            Assert::IsTrue(ls.maxCode <= legalWhite);
        }
    }

    // MF-2: Real GenerateFrame pixel cross-checks proving manifest motion sign & magnitude
    // agree with rendered pixels, against zero-motion StaticScene and opposite-sign negative controls.
    TEST_METHOD(MotionDisplacementMatchesManifest) {
        SceneConfig base{};
        base.width = 192;
        base.height = 108;
        base.format = PixelFormat::BGRA8;
        base.range = SignalRange::Full;

        // 1. PanConstant: positive (dx=3, dy=1) shifts pixels RIGHT/DOWN identically to manifest.
        {
            SceneConfig cfg = base;
            cfg.primitive = ScenePrimitive::PanConstant;
            SoakV3SceneGenerator gen(cfg);
            const GeneratedFrame f4 = gen.GenerateFrame(4);
            const GeneratedFrame f5 = gen.GenerateFrame(5);
            const double dx = f5.manifest.bgMotionDx;
            const double dy = f5.manifest.bgMotionDy;
            Assert::AreEqual(3.0, dx);
            Assert::AreEqual(1.0, dy);

            const double alignedMad = ComputeShiftedBgraGreenMad(f5, f4, dx, dy, 8);
            const double oppositeMad = ComputeShiftedBgraGreenMad(f5, f4, -dx, -dy, 8);
            const double zeroShiftMad = ComputeShiftedBgraGreenMad(f5, f4, 0.0, 0.0, 8);
            Assert::AreEqual(0.0, alignedMad);
            Assert::IsTrue(oppositeMad > 10.0);
            Assert::IsTrue(zeroShiftMad > 10.0);
        }

        // Negative control: StaticScene has zero manifest motion and zero pixel displacement.
        {
            SceneConfig cfg = base;
            cfg.primitive = ScenePrimitive::StaticScene;
            SoakV3SceneGenerator gen(cfg);
            const GeneratedFrame s4 = gen.GenerateFrame(4);
            const GeneratedFrame s5 = gen.GenerateFrame(5);
            Assert::AreEqual(0.0, s5.manifest.bgMotionDx);
            Assert::AreEqual(0.0, s5.manifest.bgMotionDy);
            Assert::AreEqual(0.0, ComputeShiftedBgraGreenMad(s5, s4, 0.0, 0.0, 8));
        }

        // 2. PanSinusoidalJerk: exact frame-to-frame step ox(u)-ox(u-1), oy(u)-oy(u-1) matches pixels.
        // Pick frames 1->2 (away from the sin(0.35*u) peak at u~4.5 where dx crosses 0) so both axes move strongly.
        {
            SceneConfig cfg = base;
            cfg.primitive = ScenePrimitive::PanSinusoidalJerk;
            SoakV3SceneGenerator gen(cfg);
            const GeneratedFrame f1 = gen.GenerateFrame(1);
            const GeneratedFrame f2 = gen.GenerateFrame(2);
            const double dx = f2.manifest.bgMotionDx;
            const double dy = f2.manifest.bgMotionDy;
            Assert::IsTrue(std::abs(dx) > 0.5 && std::abs(dy) > 0.5);

            const double alignedMad = ComputeShiftedBgraGreenMad(f2, f1, dx, dy, 16);
            const double oppositeMad = ComputeShiftedBgraGreenMad(f2, f1, -dx, -dy, 16);
            const double zeroShiftMad = ComputeShiftedBgraGreenMad(f2, f1, 0.0, 0.0, 16);
            Assert::IsTrue(alignedMad < 5.0);
            Assert::IsTrue(alignedMad < oppositeMad * 0.25);
            Assert::IsTrue(alignedMad < zeroShiftMad * 0.25);
        }

        // 3. MovingObjectOverMovingBg: foreground box moves +5 px right and red pixels track it.
        {
            SceneConfig cfg = base;
            cfg.primitive = ScenePrimitive::MovingObjectOverMovingBg;
            SoakV3SceneGenerator gen(cfg);
            const GeneratedFrame f4 = gen.GenerateFrame(4);
            const GeneratedFrame f5 = gen.GenerateFrame(5);
            Assert::AreEqual(5, f5.manifest.fgBoundingBox.x0 - f4.manifest.fgBoundingBox.x0);
            Assert::AreEqual(5.0, f5.manifest.fgMotionDx);

            const int32_t cx = (f5.manifest.fgBoundingBox.x0 + f5.manifest.fgBoundingBox.x1) / 2;
            const int32_t cy = (f5.manifest.fgBoundingBox.y0 + f5.manifest.fgBoundingBox.y1) / 2;
            const uint8_t* px = f5.data.data() + static_cast<size_t>(cy) * f5.strideBytes + static_cast<size_t>(cx) * 4u;
            Assert::IsTrue(px[2] > 200u && px[1] < 90u && px[0] < 90u);
        }

        // 4. ParallaxTwoDepthWithPerson: static person foreground region (dx=0, dy=0) + moving far layer (+1 px).
        {
            SceneConfig cfg = base;
            cfg.primitive = ScenePrimitive::ParallaxTwoDepthWithPerson;
            SoakV3SceneGenerator gen(cfg);
            const GeneratedFrame f2 = gen.GenerateFrame(2);
            const GeneratedFrame f3 = gen.GenerateFrame(3);
            Assert::AreEqual(0.0, f3.manifest.fgMotionDx);
            Assert::AreEqual(0.0, f3.manifest.fgMotionDy);
            Assert::IsTrue(f3.manifest.fgBoundingBox.Width() > 0 && f3.manifest.fgBoundingBox.Height() > 0);
            Assert::AreEqual(static_cast<size_t>(3u), f3.manifest.motionRegions.size());
            Assert::IsTrue(f3.manifest.motionRegions[2].isForeground);
            Assert::AreEqual(0.0, f3.manifest.motionRegions[2].dx);

            // Person torso center is static between f2 and f3.
            const int32_t pxX = (f3.manifest.fgBoundingBox.x0 + f3.manifest.fgBoundingBox.x1) / 2;
            const int32_t pxY = f3.manifest.fgBoundingBox.y1 - 8;
            const uint8_t* p2 = f2.data.data() + static_cast<size_t>(pxY) * f2.strideBytes + static_cast<size_t>(pxX) * 4u;
            const uint8_t* p3 = f3.data.data() + static_cast<size_t>(pxY) * f3.strideBytes + static_cast<size_t>(pxX) * 4u;
            Assert::AreEqual(static_cast<uint32_t>(p2[0]), static_cast<uint32_t>(p3[0]));
            Assert::AreEqual(static_cast<uint32_t>(p2[1]), static_cast<uint32_t>(p3[1]));
            Assert::AreEqual(static_cast<uint32_t>(p2[2]), static_cast<uint32_t>(p3[2]));

            // Far layer outside the person shifts right by +1 px (exact match at x - 1).
            double farAligned = 0.0;
            double farZero = 0.0;
            uint64_t farCount = 0;
            for (int32_t y = 4; y < 40; ++y) {
                const uint8_t* r2 = f2.data.data() + static_cast<size_t>(y) * f2.strideBytes;
                const uint8_t* r3 = f3.data.data() + static_cast<size_t>(y) * f3.strideBytes;
                for (int32_t x = 4; x < 44; ++x) {
                    farAligned += std::abs(static_cast<double>(r3[x * 4u + 1u]) - static_cast<double>(r2[(x - 1) * 4u + 1u]));
                    farZero += std::abs(static_cast<double>(r3[x * 4u + 1u]) - static_cast<double>(r2[x * 4u + 1u]));
                    ++farCount;
                }
            }
            Assert::AreEqual(0.0, farAligned / static_cast<double>(farCount));
            Assert::IsTrue((farZero / static_cast<double>(farCount)) > 1.0);
        }
    }

    // MF-2: Real pixel checks for cuts, flash, fade, dissolve, letterbox legal black bars,
    // scrolled credits, and repeated-cadence bit-exact frame pairs.
    TEST_METHOD(TransitionsBarsCreditsAndCadencePixels) {
        // S3 HardCut: switches texture, spatial layout, palette, AND motion direction at hardCutAtFrame.
        {
            SceneConfig cfg{};
            cfg.width = 160;
            cfg.height = 90;
            cfg.format = PixelFormat::BGRA8;
            cfg.range = SignalRange::Full;
            cfg.primitive = ScenePrimitive::HardCut;
            cfg.hardCutAtFrame = 10;
            SoakV3SceneGenerator gen(cfg);
            const auto f8 = gen.GenerateFrame(8);
            const auto f9 = gen.GenerateFrame(9);
            const auto f10 = gen.GenerateFrame(10);
            const auto f11 = gen.GenerateFrame(11);

            // Distinct manifest motion vectors before vs after the cut.
            Assert::IsTrue(f9.manifest.bgMotionDx > 0.0);
            Assert::AreEqual(0.0, f9.manifest.bgMotionDy);
            Assert::IsTrue(f11.manifest.bgMotionDx < 0.0);
            Assert::IsTrue(f11.manifest.bgMotionDy > 0.0);
            Assert::IsTrue(f9.manifest.bgMotionDx != f11.manifest.bgMotionDx);
            Assert::IsTrue(f9.manifest.bgMotionDy != f11.manifest.bgMotionDy);

            // Side A motion moves pixels between f8 and f9; Side B moves pixels differently between f10 and f11.
            Assert::IsTrue(SumAbsByteDiff(f8, f9) > 1000u);
            Assert::IsTrue(SumAbsByteDiff(f10, f11) > 1000u);

            // Across the cut (f9 -> f10): large pixel jump, palette flip (warm -> cool), AND
            // spatial layout shift (right-side region changes independently of uniform brightness).
            Assert::IsTrue(SumAbsByteDiff(f9, f10) > 10000u);
            Assert::IsTrue(ComputeBgraChannelMean(f9, 2u) > ComputeBgraChannelMean(f9, 0u));
            Assert::IsTrue(ComputeBgraChannelMean(f10, 0u) > ComputeBgraChannelMean(f10, 2u));

            // Verify Side B interior texture shifts by (f11.bgMotionDx, f11.bgMotionDy), not Side A's vector.
            double sumBAligned = 0.0;
            double sumBAsSideA = 0.0;
            uint64_t cntB = 0u;
            for (int32_t y = 10; y < 44; ++y) {
                const uint8_t* r11 = f11.data.data() + static_cast<size_t>(y) * f11.strideBytes;
                for (int32_t x = 10; x < 84; ++x) {
                    const double c = static_cast<double>(r11[static_cast<size_t>(x) * 4u + 1u]);
                    const double pAligned = SampleBgraChannelBilinear(
                        f10, static_cast<double>(x) - f11.manifest.bgMotionDx,
                        static_cast<double>(y) - f11.manifest.bgMotionDy, 1u);
                    const double pWrong = SampleBgraChannelBilinear(
                        f10, static_cast<double>(x) - f9.manifest.bgMotionDx,
                        static_cast<double>(y) - f9.manifest.bgMotionDy, 1u);
                    sumBAligned += std::abs(c - pAligned);
                    sumBAsSideA += std::abs(c - pWrong);
                    ++cntB;
                }
            }
            Assert::AreEqual(0.0, sumBAligned / static_cast<double>(cntB));
            Assert::IsTrue((sumBAsSideA / static_cast<double>(cntB)) > 5.0);
        }

        // FlashThenCut: flash frames jump near white, followed by a cut to palette 1.
        {
            SceneConfig cfg{};
            cfg.width = 128;
            cfg.height = 72;
            cfg.format = PixelFormat::BGRA8;
            cfg.range = SignalRange::Full;
            cfg.primitive = ScenePrimitive::FlashThenCut;
            cfg.flashAtFrame = 15;
            cfg.flashDurationFrames = 2;
            SoakV3SceneGenerator gen(cfg);
            const auto before = gen.GenerateFrame(14);
            const auto flash = gen.GenerateFrame(15);
            const auto after = gen.GenerateFrame(17);
            Assert::IsTrue(ComputeBgraChannelMean(flash, 1u) > 240.0);
            Assert::IsTrue(ComputeBgraChannelMean(flash, 1u) > ComputeBgraChannelMean(before, 1u) + 80.0);
            Assert::IsTrue(SumAbsByteDiff(before, after) > 10000u);
        }

        // FadeToFromBlack (Limited): midpoint hits exact legal black (16), ends recover.
        {
            SceneConfig cfg{};
            cfg.width = 128;
            cfg.height = 72;
            cfg.format = PixelFormat::BGRA8;
            cfg.range = SignalRange::Limited;
            cfg.primitive = ScenePrimitive::FadeToFromBlack;
            cfg.sequenceLength = 20;
            SoakV3SceneGenerator gen(cfg);
            const auto fStart = gen.GenerateFrame(0);
            const auto fMid = gen.GenerateFrame(10);
            const auto fEnd = gen.GenerateFrame(20);
            Assert::IsTrue(ComputeBgraChannelMean(fStart, 1u) > 80.0);
            Assert::AreEqual(16.0, ComputeBgraChannelMean(fMid, 1u));
            Assert::IsTrue(ComputeBgraChannelMean(fEnd, 1u) > 80.0);
        }

        // CrossDissolve: midpoint pixel values average start and end within 1 LSB.
        {
            SceneConfig cfg{};
            cfg.width = 128;
            cfg.height = 72;
            cfg.format = PixelFormat::BGRA8;
            cfg.range = SignalRange::Full;
            cfg.primitive = ScenePrimitive::CrossDissolve;
            cfg.sequenceLength = 11;
            SoakV3SceneGenerator gen(cfg);
            const auto f0 = gen.GenerateFrame(0);
            const auto f5 = gen.GenerateFrame(5);
            const auto f10 = gen.GenerateFrame(10);
            Assert::IsTrue(SumAbsByteDiff(f0, f10) > 10000u);
            for (size_t i = 0; i < f5.data.size(); ++i) {
                const double avg = 0.5 * (static_cast<double>(f0.data[i]) + static_cast<double>(f10.data[i]));
                Assert::IsTrue(std::abs(static_cast<double>(f5.data[i]) - avg) <= 1.0);
            }
        }

        // LetterboxBarChange (P010 Limited): bar rows have exact 10-bit legal black (Y=64, C=512).
        {
            SceneConfig cfg{};
            cfg.width = 192;
            cfg.height = 108;
            cfg.format = PixelFormat::P010;
            cfg.range = SignalRange::Limited;
            cfg.primitive = ScenePrimitive::LetterboxBarChange;
            cfg.barChangeAtFrame = 10;
            cfg.barAspectAfterChange = BarAspect::Scope_239;
            const auto f = SoakV3SceneGenerator(cfg).GenerateFrame(10);
            Assert::IsTrue(f.manifest.activeRect.y0 > 0 && f.manifest.activeRect.y1 < static_cast<int32_t>(cfg.height));

            const uint8_t* yPlane = f.data.data();
            const uint8_t* uvPlane = f.data.data() + static_cast<size_t>(f.strideBytes) * f.height;
            for (int32_t y = 0; y < static_cast<int32_t>(f.height); ++y) {
                if (y >= f.manifest.activeRect.y0 && y < f.manifest.activeRect.y1) continue;
                const uint8_t* row = yPlane + static_cast<size_t>(y) * f.strideBytes;
                for (uint32_t x = 0; x < f.width; ++x) {
                    Assert::AreEqual(64u, static_cast<uint32_t>(LoadU16Le(row + x * 2u) >> 6));
                }
                if ((y & 1) == 0 && (y + 1) < f.manifest.activeRect.y0) {
                    const uint8_t* uvRow = uvPlane + static_cast<size_t>(y / 2) * f.uvStrideBytes;
                    for (uint32_t x = 0; x < f.width; x += 2u) {
                        Assert::AreEqual(512u, static_cast<uint32_t>(LoadU16Le(uvRow + x * 2u) >> 6));
                        Assert::AreEqual(512u, static_cast<uint32_t>(LoadU16Le(uvRow + x * 2u + 2u) >> 6));
                    }
                }
            }
        }

        // CreditsScroll: bright text lines move upward with frame index inside the Credits box.
        {
            SceneConfig cfg{};
            cfg.width = 160;
            cfg.height = 90;
            cfg.format = PixelFormat::BGRA8;
            cfg.range = SignalRange::Full;
            cfg.primitive = ScenePrimitive::CreditsScroll;
            SoakV3SceneGenerator gen(cfg);
            const auto f1 = gen.GenerateFrame(1);
            const auto f6 = gen.GenerateFrame(6);
            Assert::IsFalse(f1.manifest.occlusionBoxes.empty());
            Assert::IsFalse(f6.manifest.occlusionBoxes.empty());
            const SceneRect b1 = f1.manifest.occlusionBoxes[0].bounds;
            const SceneRect b6 = f6.manifest.occlusionBoxes[0].bounds;
            Assert::IsTrue(b6.y0 < b1.y0);

            auto hasBrightCreditPixel = [](const GeneratedFrame& f, const SceneRect& box) -> bool {
                for (int32_t y = box.y0; y < box.y1; ++y) {
                    const uint8_t* row = f.data.data() + static_cast<size_t>(y) * f.strideBytes;
                    for (int32_t x = box.x0; x < box.x1; ++x) {
                        if (row[x * 4u + 1u] > 220u) return true;
                    }
                }
                return false;
            };
            Assert::IsTrue(hasBrightCreditPixel(f1, b1));
            Assert::IsTrue(hasBrightCreditPixel(f6, b6));
        }

        // Repeated-cadence bit-exact frame pairs (Pulldown3_2 & P24In30).
        {
            SceneConfig cfg{};
            cfg.width = 128;
            cfg.height = 72;
            cfg.format = PixelFormat::P010;
            cfg.primitive = ScenePrimitive::PanConstant;
            cfg.grainSigma = 0.03;
            cfg.cadenceMode = CadenceMode::Pulldown3_2;
            SoakV3SceneGenerator pd(cfg);
            const auto f0 = pd.GenerateFrame(0);
            const auto f1 = pd.GenerateFrame(1);
            const auto f2 = pd.GenerateFrame(2);
            const auto f3 = pd.GenerateFrame(3);
            const auto f4 = pd.GenerateFrame(4);
            Assert::IsTrue(f0.data == f1.data);
            Assert::IsTrue(f0.data == f2.data);
            Assert::IsTrue(f3.data == f4.data);
            Assert::IsTrue(SumAbsByteDiff(f0, f3) > 0u);

            cfg.cadenceMode = CadenceMode::P24In30;
            SoakV3SceneGenerator p24(cfg);
            const auto p2 = p24.GenerateFrame(2);
            const auto p3 = p24.GenerateFrame(3);
            const auto p4 = p24.GenerateFrame(4);
            Assert::IsTrue(p3.data == p4.data);
            Assert::IsTrue(SumAbsByteDiff(p2, p3) > 0u);
        }
    }

    // MF-6: Odd width/height must align UV stride cleanly and never overflow NV12/P010/P210 buffers.
    TEST_METHOD(OddWidthSubsampledFormatsSafe) {
        const PixelFormat formats[] = {
            PixelFormat::NV12, PixelFormat::BGRA8, PixelFormat::P010,
            PixelFormat::P210, PixelFormat::R210, PixelFormat::R12B, PixelFormat::R12L
        };
        const uint32_t dims[][2] = { { 127u, 71u }, { 33u, 19u } };

        for (const auto& dim : dims) {
            const uint32_t w = dim[0];
            const uint32_t h = dim[1];
            const uint32_t alignedEvenW = (w + 1u) & ~1u;
            for (PixelFormat fmt : formats) {
                SceneConfig cfg{};
                cfg.width = w;
                cfg.height = h;
                cfg.format = fmt;
                cfg.range = SignalRange::Limited;
                cfg.primitive = ScenePrimitive::PanConstant;

                uint32_t expPrimary = 0, expUv = 0;
                const size_t expBytes = SoakV3SceneGenerator::ComputeBufferSizeBytes(fmt, w, h, expPrimary, expUv);
                const GeneratedFrame f = SoakV3SceneGenerator(cfg).GenerateFrame(2);
                Assert::IsFalse(f.hasInvalidFloat);
                Assert::AreEqual(expBytes, f.data.size());
                Assert::AreEqual(expPrimary, f.strideBytes);
                Assert::AreEqual(expUv, f.uvStrideBytes);

                if (fmt == PixelFormat::NV12) {
                    Assert::AreEqual(alignedEvenW, f.uvStrideBytes);
                    // Final odd column (x = w - 1, even) chroma pair sits at bytes [w - 1, w] < uvStrideBytes.
                    const uint8_t* uvPlane = f.data.data() + static_cast<size_t>(f.strideBytes) * h;
                    Assert::IsTrue(uvPlane[w - 1u] >= 16u && uvPlane[w] >= 16u);
                } else if (fmt == PixelFormat::P010 || fmt == PixelFormat::P210) {
                    Assert::AreEqual(alignedEvenW * 2u, f.uvStrideBytes);
                    const uint8_t* uvPlane = f.data.data() + static_cast<size_t>(f.strideBytes) * h;
                    const uint16_t cb = LoadU16Le(uvPlane + (w - 1u) * 2u);
                    const uint16_t cr = LoadU16Le(uvPlane + (w - 1u) * 2u + 2u);
                    Assert::IsTrue((cb >> 6) >= 64u && (cr >> 6) >= 64u);
                }
            }
        }
    }

    TEST_METHOD(GrainVarianceAndTemporalIndependence) {
        SceneConfig soft{};
        soft.width = 128;
        soft.height = 72;
        soft.format = PixelFormat::BGRA8;
        soft.primitive = ScenePrimitive::GrainSoft;
        soft.independentFrameNoise = true;

        SceneConfig heavy = soft;
        heavy.primitive = ScenePrimitive::GrainHeavy;

        const double vSoft = ComputeBgraLumaVariance(SoakV3SceneGenerator(soft).GenerateFrame(0));
        const double vHeavy = ComputeBgraLumaVariance(SoakV3SceneGenerator(heavy).GenerateFrame(0));
        Assert::IsTrue(vHeavy > vSoft);

        SceneConfig locked = heavy;
        locked.independentFrameNoise = false;
        const auto l0 = SoakV3SceneGenerator(locked).GenerateFrame(0);
        const auto l1 = SoakV3SceneGenerator(locked).GenerateFrame(1);
        Assert::AreEqual(static_cast<uint64_t>(0), SumAbsByteDiff(l0, l1));

        const auto i0 = SoakV3SceneGenerator(heavy).GenerateFrame(0);
        const auto i1 = SoakV3SceneGenerator(heavy).GenerateFrame(1);
        Assert::IsTrue(SumAbsByteDiff(i0, i1) > 0u);
    }

    TEST_METHOD(LocalClipLoaderMissingDirGraceful) {
        LocalClipLoader loader("Z:\\__soak_v3_nonexistent_dir__\\");
        std::vector<ClipInfo> clips;
        Assert::AreEqual(static_cast<int>(ClipLoadStatus::DirectoryNotFound),
                         static_cast<int>(loader.ListClips(clips)));
        std::string resolved;
        Assert::AreEqual(static_cast<int>(ClipLoadStatus::DirectoryNotFound),
                         static_cast<int>(loader.ResolveClipPath("missing.mkv", resolved)));
    }

    // MF-5: Honor HardwarePrerequisites::RequireOrSkip(Kind::Footage) and verify LoadFrameStub
    // never mislabels synthetic placeholder pixels as fromRealClip = true.
    BEGIN_TEST_METHOD_ATTRIBUTE(LoadRealFilmClipFootage)
        TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
    END_TEST_METHOD_ATTRIBUTE()
    TEST_METHOD(LoadRealFilmClipFootage) {
        LocalClipLoader loader("D:\\testclips\\");
        std::vector<ClipInfo> clips;
        const ClipLoadStatus st = loader.ListClips(clips);
        const bool hasClips = (st == ClipLoadStatus::Ok && !clips.empty());
        if (!HardwarePrerequisites::RequireOrSkip(
                HardwarePrerequisites::Kind::Footage,
                "LoadRealFilmClipFootage",
                hasClips,
                "D:\\testclips\\ missing or contains no regular clip files")) {
            return;
        }

        Assert::IsTrue(clips.front().sizeBytes > 0u);
        std::string resolved;
        Assert::AreEqual(static_cast<int>(ClipLoadStatus::Ok),
                         static_cast<int>(loader.ResolveClipPath(clips.front().fileName, resolved)));
        Assert::IsFalse(resolved.empty());

        SceneConfig cfg{};
        cfg.width = 128;
        cfg.height = 72;
        GeneratedFrame stubFrame{};
        const ClipLoadStatus loadSt = loader.LoadFrameStub(clips.front().fileName, 0, cfg, stubFrame);
        Assert::AreEqual(static_cast<int>(ClipLoadStatus::NotSupported), static_cast<int>(loadSt));
        Assert::AreEqual(std::string("not supported"), std::string(ClipLoadStatusToString(loadSt)));
        Assert::IsTrue(stubFrame.data.empty());
        Assert::IsFalse(stubFrame.manifest.fromRealClip);
        Assert::AreEqual(resolved, stubFrame.manifest.clipPath);
    }

    // S6: Verify R12B byte order directly against fixed expected bytes from DeckLink's layout
    // (matching AnalysisLumaSource::ReadR12BPixel) — never a self-mirroring reader!
    TEST_METHOD(R12BMatchesDeckLinkFixedBytes) {
        SceneConfig cfg{};
        cfg.width = 192; // divisible by 8 (24 groups/row) and exact 16:9 with height=108 (no pillarbox)
        cfg.height = 108;
        cfg.format = PixelFormat::R12B;
        cfg.range = SignalRange::Full;
        cfg.primitive = ScenePrimitive::TestPatchesBtbWtwColor;
        cfg.embedStamp = false;

        const GeneratedFrame f = SoakV3SceneGenerator(cfg).GenerateFrame(0);
        Assert::IsFalse(f.hasInvalidFloat);

        // Band 3 (y = 81..107): 6 equal-width primary bars of 32 px each (4 R12 groups per bar):
        //   Bar 0 (x=0..31):   Pure Red   (R=0xFFF, G=0x000, B=0x000)
        //   Bar 1 (x=32..63):  Pure Green (R=0x000, G=0xFFF, B=0x000)
        //   Bar 2 (x=64..95):  Pure Blue  (R=0x000, G=0x000, B=0xFFF)
        const uint8_t* band3Row = f.data.data() + static_cast<size_t>(90u) * f.strideBytes;

        // Pure Red 8-px group (group 0, bytes 0..7):
        //   Word 0 LE = {0xFF, 0x0F, 0x00, 0x00} -> R12B BE word 0 = {0x00, 0x00, 0x0F, 0xFF}
        //   Word 1 LE = {0xF0, 0xFF, 0x00, 0x00} -> R12B BE word 1 = {0x00, 0x00, 0xFF, 0xF0}
        const uint8_t expectedRed8[8] = { 0x00u, 0x00u, 0x0Fu, 0xFFu, 0x00u, 0x00u, 0xFFu, 0xF0u };
        for (size_t i = 0; i < 8u; ++i) {
            Assert::AreEqual(static_cast<uint32_t>(expectedRed8[i]),
                             static_cast<uint32_t>(band3Row[i]));
        }

        // Pure Green 8-px group (x=32 -> group 4, byte offset 4*36 = 144):
        //   Word 0 LE = {0x00, 0xF0, 0xFF, 0x00} -> R12B BE word 0 = {0x00, 0xFF, 0xF0, 0x00}
        //   Word 1 LE = {0x00, 0x00, 0xFF, 0x0F} -> R12B BE word 1 = {0x0F, 0xFF, 0x00, 0x00}
        const uint8_t* greenGroup = band3Row + 4u * 36u;
        const uint8_t expectedGreen8[8] = { 0x00u, 0xFFu, 0xF0u, 0x00u, 0x0Fu, 0xFFu, 0x00u, 0x00u };
        for (size_t i = 0; i < 8u; ++i) {
            Assert::AreEqual(static_cast<uint32_t>(expectedGreen8[i]),
                             static_cast<uint32_t>(greenGroup[i]));
        }

        // Pure Blue 8-px group (x=64 -> group 8, byte offset 8*36 = 288):
        //   Word 0 LE = {0x00, 0x00, 0x00, 0xFF} -> R12B BE word 0 = {0xFF, 0x00, 0x00, 0x00}
        //   Word 1 LE = {0x0F, 0x00, 0x00, 0xF0} -> R12B BE word 1 = {0xF0, 0x00, 0x00, 0x0F}
        //   Word 2 LE = {0xFF, 0x00, 0x00, 0x00} -> R12B BE word 2 = {0x00, 0x00, 0x00, 0xFF}
        const uint8_t* blueGroup = band3Row + 8u * 36u;
        const uint8_t expectedBlue12[12] = {
            0xFFu, 0x00u, 0x00u, 0x00u,
            0xF0u, 0x00u, 0x00u, 0x0Fu,
            0x00u, 0x00u, 0x00u, 0xFFu
        };
        for (size_t i = 0; i < 12u; ++i) {
            Assert::AreEqual(static_cast<uint32_t>(expectedBlue12[i]),
                             static_cast<uint32_t>(blueGroup[i]));
        }

        // Asymmetric non-palindromic code check — Band 2 (y = 60), Bar 1 (Yellow: R=0.75, G=0.75, B=0.0 -> 0xBFF):
        // x=32..39 lies strictly inside Bar 1 (bar span for 7 bars on 192 px is 27.4..54.8 px).
        //   Word 0 LE = {0xFF, 0xFB, 0xBF, 0x00} -> R12B BE word 0 = {0x00, 0xBF, 0xFB, 0xFF}
        const uint8_t* yellowGroup = f.data.data() + static_cast<size_t>(60u) * f.strideBytes + 4u * 36u;
        const uint8_t expectedYellow4[4] = { 0x00u, 0xBFu, 0xFBu, 0xFFu };
        for (size_t i = 0; i < 4u; ++i) {
            Assert::AreEqual(static_cast<uint32_t>(expectedYellow4[i]),
                             static_cast<uint32_t>(yellowGroup[i]));
        }

        // Full 36-byte (9-word) DeckLink R12B vector across 8 DISTINCT pixels:
        // Band 1 (y = 36), right-half linear ramp x = 128..135 (group 16, byte offset 16 * 36 = 576).
        // Exact 12-bit Full-range RGB codes for x = 128..135 (w = 192, u = x / 191, v = (u - 0.5) / 0.5):
        //   {0x572, 0x59C, 0x5C7, 0x5F2, 0x61D, 0x648, 0x673, 0x69E}.
        // Expected 36 bytes independently verified against all 8 cases of AnalysisLumaSource::ReadR12BPixel:
        const uint8_t* rampGroup = f.data.data() + static_cast<size_t>(36u) * f.strideBytes + 16u * 36u;
        const uint8_t expectedRamp36[36] = {
            0x72u, 0x57u, 0x25u, 0x72u, 0xC5u, 0x9Cu, 0x59u, 0xC5u,
            0x5Cu, 0x75u, 0xC7u, 0x59u, 0xF2u, 0x5Fu, 0x25u, 0xC7u,
            0xD6u, 0x1Du, 0x5Fu, 0x25u, 0x64u, 0x86u, 0x1Du, 0x61u,
            0x73u, 0x64u, 0x86u, 0x48u, 0xE6u, 0x73u, 0x67u, 0x36u,
            0x69u, 0xE6u, 0x9Eu, 0x69u
        };
        for (size_t i = 0; i < 36u; ++i) {
            Assert::AreEqual(static_cast<uint32_t>(expectedRamp36[i]),
                             static_cast<uint32_t>(rampGroup[i]));
        }
    }

    // S6: Verify R12L byte order directly against independent hand-derived little-endian
    // DeckLink R12L wire bytes (8 RGB12 pixels packed LSB-first across 36 bytes / 9 x 32-bit LE words)
    // — never calling UnpackR12Group or UnpackPrimaryCodes!
    TEST_METHOD(R12LMatchesDeckLinkFixedBytes) {
        SceneConfig cfg{};
        cfg.width = 192; // divisible by 8 (24 groups/row) and exact 16:9 with height=108 (no pillarbox)
        cfg.height = 108;
        cfg.format = PixelFormat::R12L;
        cfg.range = SignalRange::Full;
        cfg.primitive = ScenePrimitive::TestPatchesBtbWtwColor;
        cfg.embedStamp = false;

        const GeneratedFrame f = SoakV3SceneGenerator(cfg).GenerateFrame(0);
        Assert::IsFalse(f.hasInvalidFloat);

        const uint8_t* band3Row = f.data.data() + static_cast<size_t>(90u) * f.strideBytes;

        // Pure Red 8-px group (R=0xFFF, G=0x000, B=0x000), group 0 bytes 0..7:
        const uint8_t expectedRed8[8] = { 0xFFu, 0x0Fu, 0x00u, 0x00u, 0xF0u, 0xFFu, 0x00u, 0x00u };
        for (size_t i = 0; i < 8u; ++i) {
            Assert::AreEqual(static_cast<uint32_t>(expectedRed8[i]),
                             static_cast<uint32_t>(band3Row[i]));
        }

        // Pure Green 8-px group (R=0x000, G=0xFFF, B=0x000), group 4 byte offset 144:
        const uint8_t* greenGroup = band3Row + 4u * 36u;
        const uint8_t expectedGreen8[8] = { 0x00u, 0xF0u, 0xFFu, 0x00u, 0x00u, 0x00u, 0xFFu, 0x0Fu };
        for (size_t i = 0; i < 8u; ++i) {
            Assert::AreEqual(static_cast<uint32_t>(expectedGreen8[i]),
                             static_cast<uint32_t>(greenGroup[i]));
        }

        // Pure Blue 8-px group (R=0x000, G=0x000, B=0xFFF), group 8 byte offset 288:
        const uint8_t* blueGroup = band3Row + 8u * 36u;
        const uint8_t expectedBlue12[12] = {
            0x00u, 0x00u, 0x00u, 0xFFu,
            0x0Fu, 0x00u, 0x00u, 0xF0u,
            0xFFu, 0x00u, 0x00u, 0x00u
        };
        for (size_t i = 0; i < 12u; ++i) {
            Assert::AreEqual(static_cast<uint32_t>(expectedBlue12[i]),
                             static_cast<uint32_t>(blueGroup[i]));
        }

        // Asymmetric Yellow check — Band 2 (y = 60), Bar 1 (R=0xBFF, G=0xBFF, B=0x000):
        const uint8_t* yellowGroup = f.data.data() + static_cast<size_t>(60u) * f.strideBytes + 4u * 36u;
        const uint8_t expectedYellow4[4] = { 0xFFu, 0xFBu, 0xBFu, 0x00u };
        for (size_t i = 0; i < 4u; ++i) {
            Assert::AreEqual(static_cast<uint32_t>(expectedYellow4[i]),
                             static_cast<uint32_t>(yellowGroup[i]));
        }

        // Full 36-byte (9 LE words) vector across 8 DISTINCT pixels:
        // Band 1 (y = 36), right-half linear ramp x = 128..135 (group 16, byte offset 576):
        //   {0x572, 0x59C, 0x5C7, 0x5F2, 0x61D, 0x648, 0x673, 0x69E}.
        const uint8_t* rampGroup = f.data.data() + static_cast<size_t>(36u) * f.strideBytes + 16u * 36u;
        const uint8_t expectedRamp36[36] = {
            0x72u, 0x25u, 0x57u, 0x72u, 0xC5u, 0x59u, 0x9Cu, 0xC5u,
            0x59u, 0xC7u, 0x75u, 0x5Cu, 0xC7u, 0x25u, 0x5Fu, 0xF2u,
            0x25u, 0x5Fu, 0x1Du, 0xD6u, 0x61u, 0x1Du, 0x86u, 0x64u,
            0x48u, 0x86u, 0x64u, 0x73u, 0x36u, 0x67u, 0x73u, 0xE6u,
            0x69u, 0x9Eu, 0xE6u, 0x69u
        };
        for (size_t i = 0; i < 36u; ++i) {
            Assert::AreEqual(static_cast<uint32_t>(expectedRamp36[i]),
                             static_cast<uint32_t>(rampGroup[i]));
        }
    }

    // S7: Pre-packing dual SoakV3Stamp embedded inside SoakV3SceneGenerator survives packing
    // across ALL 7 pixel formats (NV12/BGRA8/P010/P210/R210/R12B/R12L) and both Limited/Full ranges.
    TEST_METHOD(PrePackingStampRoundTripsAllFormats) {
        constexpr uint32_t kW = 640u;
        constexpr uint32_t kH = 360u;
        StampLayout layout{};
        Assert::IsTrue(MakeStampLayout(kW, kH, layout));

        const PixelFormat formats[] = {
            PixelFormat::NV12, PixelFormat::BGRA8, PixelFormat::P010,
            PixelFormat::P210, PixelFormat::R210, PixelFormat::R12B, PixelFormat::R12L
        };
        const SignalRange ranges[] = { SignalRange::Limited, SignalRange::Full };

        for (PixelFormat fmt : formats) {
            const BitDepth depth =
                (fmt == PixelFormat::NV12 || fmt == PixelFormat::BGRA8) ? BitDepth::B8
                : ((fmt == PixelFormat::R12B || fmt == PixelFormat::R12L) ? BitDepth::B12 : BitDepth::B10);
            for (SignalRange rng : ranges) {
                SceneConfig cfg{};
                cfg.width = kW;
                cfg.height = kH;
                cfg.format = fmt;
                cfg.range = rng;
                cfg.primitive = ScenePrimitive::PanConstant;
                cfg.embedStamp = true;

                const GeneratedFrame frame = SoakV3SceneGenerator(cfg).GenerateFrame(17u);
                Assert::IsTrue(frame.manifest.stampEmbedded);
                Assert::AreEqual(17u, frame.manifest.stampPayload.frameIndex);

                std::vector<uint16_t> luma;
                Assert::IsTrue(SoakV3SceneGenerator::ExtractLumaPlaneForStampDecode(frame, luma));
                const RangeMode rm = (rng == SignalRange::Full) ? RangeMode::Full : RangeMode::Limited;
                const StampLevels lv = ComputeModerateLevels(depth, rm);

                const DecodeOutcome dec = DecodeDualStampLuma(
                    luma.data(), kW, kW, kH, layout, CoordTransform{}, {}, lv.minContrastAbs);
                Assert::AreEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(dec.status));
                Assert::IsTrue(dec.resolved == frame.manifest.stampPayload);
            }
        }

        // Negative control: disabling embedStamp produces a frame whose stamp MUST NOT decode.
        SceneConfig unstampedCfg{};
        unstampedCfg.width = kW;
        unstampedCfg.height = kH;
        unstampedCfg.format = PixelFormat::P010;
        unstampedCfg.range = SignalRange::Limited;
        unstampedCfg.embedStamp = false;
        const GeneratedFrame unstamped = SoakV3SceneGenerator(unstampedCfg).GenerateFrame(17u);
        Assert::IsFalse(unstamped.manifest.stampEmbedded);
        std::vector<uint16_t> unstampedLuma;
        Assert::IsTrue(SoakV3SceneGenerator::ExtractLumaPlaneForStampDecode(unstamped, unstampedLuma));
        const StampLevels lv10 = ComputeModerateLevels(BitDepth::B10, RangeMode::Limited);
        const DecodeOutcome noDec = DecodeDualStampLuma(
            unstampedLuma.data(), kW, kW, kH, layout, CoordTransform{}, {}, lv10.minContrastAbs);
        Assert::IsFalse(noDec.IsCleanValid());
    }

    // M5: WritePreparedSequence emits a VPVSEQ01 container (72-byte header + N*64-byte frame table
    // + raw packed payloads) + VirtualCaptureConfig-compatible manifest.json that validates
    // byte-for-byte with VirtualCapture::ValidateVirtualSequenceHeader / ResolveAndValidateSequenceConfig
    // and round-trips every packed frame through DecodeDualStampLuma + SoakV3SequenceChecker.
    TEST_METHOD(PreparedSequenceBinaryAndManifestRoundTrip) {
        static_assert(sizeof(PreparedSequenceHeader) == sizeof(VirtualCapture::VirtualSequenceFileHeader),
                      "PreparedSequenceHeader size must match VirtualSequenceFileHeader");
        static_assert(sizeof(PreparedSequenceFrameRecord) == sizeof(VirtualCapture::VirtualSequenceFrameRecord),
                      "PreparedSequenceFrameRecord size must match VirtualSequenceFrameRecord");

        ScopedTempDir tmp("vpv_soak_v3_seq_roundtrip_test");
        const std::string binPath = (tmp.dir / "sequence.vpvseq").string();
        const std::string jsonPath = (tmp.dir / "manifest.json").string();

        SceneConfig cfg{};
        cfg.width = 640u;
        cfg.height = 360u;
        cfg.format = PixelFormat::P010;
        cfg.range = SignalRange::Limited;
        cfg.cadenceMode = CadenceMode::Fps60;
        cfg.primitive = ScenePrimitive::PanConstant;
        cfg.embedStamp = true;

        constexpr uint32_t kFrameCount = 5u;
        SoakV3SceneGenerator gen(cfg);
        Assert::IsTrue(gen.WritePreparedSequence(binPath, jsonPath, kFrameCount, true));

        PreparedSequenceHeader hdr{};
        Assert::IsTrue(SoakV3SceneGenerator::ReadPreparedSequenceHeader(binPath, hdr));
        Assert::AreEqual(0, std::memcmp(hdr.magic, "VPVSEQ01", 8u));
        Assert::AreEqual(1u, hdr.version);
        Assert::AreEqual(72u, hdr.headerSize);
        Assert::AreEqual(64u, hdr.frameRecordSize);
        Assert::AreEqual(static_cast<uint32_t>(PreparedSequenceHeader::kFlagLoopHint), hdr.flags);
        Assert::AreEqual(static_cast<uint64_t>(kFrameCount), hdr.frameCount);
        Assert::AreEqual(static_cast<uint64_t>(72u), hdr.frameTableOffset);
        Assert::AreEqual(static_cast<uint64_t>(72u + kFrameCount * 64u), hdr.payloadOffset);
        Assert::AreEqual(cfg.width, hdr.defaultWidth);
        Assert::AreEqual(cfg.height, hdr.defaultHeight);
        Assert::AreEqual(static_cast<uint32_t>(VirtualCapture::VirtualPixelFormat::P010), hdr.defaultFormat);
        Assert::AreEqual(60u, hdr.defaultFpsNum);
        Assert::AreEqual(1u, hdr.defaultFpsDen);

        uint32_t expStride = 0u, expUvStride = 0u;
        const size_t frameBytes = SoakV3SceneGenerator::ComputeBufferSizeBytes(
            cfg.format, cfg.width, cfg.height, expStride, expUvStride);
        Assert::AreEqual(expStride, hdr.defaultStride);

        const uint64_t expectedFileBytes =
            hdr.payloadOffset + static_cast<uint64_t>(kFrameCount) * static_cast<uint64_t>(frameBytes);
        Assert::AreEqual(expectedFileBytes, static_cast<uint64_t>(std::filesystem::file_size(binPath)));

        // Cross-check byte-for-byte with the real prod feeder validator in VirtualCaptureConfig.h.
        VirtualCapture::VirtualSequenceFileHeader prodHdr{};
        uint64_t prodFileSize = 0u;
        std::string prodDiag;
        const std::wstring wideBinPath = (tmp.dir / "sequence.vpvseq").wstring();
        const std::wstring wideJsonPath = (tmp.dir / "manifest.json").wstring();
        Assert::IsTrue(VirtualCapture::ValidateVirtualSequenceHeader(
            wideBinPath, prodHdr, prodFileSize, &prodDiag));
        Assert::AreEqual(expectedFileBytes, prodFileSize);
        Assert::AreEqual(static_cast<uint64_t>(kFrameCount), prodHdr.frameCount);

        VirtualCapture::VirtualCaptureConfig prodCfg{};
        prodCfg.manifestFile = wideJsonPath;
        Assert::IsTrue(VirtualCapture::ResolveAndValidateSequenceConfig(
            prodCfg, tmp.dir.wstring(), false, &prodDiag));
        Assert::AreEqual(cfg.width, prodCfg.width);
        Assert::AreEqual(cfg.height, prodCfg.height);
        Assert::AreEqual(60u, prodCfg.fps.numerator);
        Assert::AreEqual(1u, prodCfg.fps.denominator);
        Assert::AreEqual(static_cast<uint32_t>(VirtualCapture::VirtualPixelFormat::P010),
                         static_cast<uint32_t>(prodCfg.pixelFormat));
        Assert::IsTrue(VirtualCapture::IsValidVirtualCaptureConfig(prodCfg));

        // Verify all 64-byte frame records and decode every packed frame's dual stamp.
        std::vector<PreparedSequenceFrameRecord> records;
        Assert::IsTrue(SoakV3SceneGenerator::ReadPreparedSequenceFrameRecords(binPath, records));
        Assert::AreEqual(static_cast<size_t>(kFrameCount), records.size());

        std::ifstream binIn(binPath, std::ios::binary);
        Assert::IsTrue(binIn.is_open());

        StampLayout layout{};
        Assert::IsTrue(MakeStampLayout(cfg.width, cfg.height, layout));
        const StampLevels lv = ComputeModerateLevels(BitDepth::B10, RangeMode::Limited);
        SequenceSpec spec{};
        spec.maxLateSec = 0.5 / 60.0;
        std::vector<ObservedFrame> observed;

        for (uint32_t i = 0; i < kFrameCount; ++i) {
            const PreparedSequenceFrameRecord& rec = records[i];
            Assert::AreEqual(hdr.payloadOffset + static_cast<uint64_t>(i) * frameBytes, rec.payloadOffset);
            Assert::AreEqual(static_cast<uint64_t>(frameBytes), rec.payloadBytes);
            Assert::AreEqual(static_cast<uint64_t>(i), rec.sourceFrameId);
            Assert::AreEqual(cfg.width, rec.width);
            Assert::AreEqual(cfg.height, rec.height);
            Assert::AreEqual(expStride, rec.strideBytes);
            Assert::AreEqual(static_cast<uint32_t>(VirtualCapture::VirtualPixelFormat::P010), rec.pixelFormat);
            Assert::AreEqual(60u, rec.fpsNum);
            Assert::AreEqual(1u, rec.fpsDen);
            Assert::AreEqual(1u, rec.eotf);       // SDR
            Assert::AreEqual(4u, rec.colorSpace); // REC_709

            GeneratedFrame loaded{};
            loaded.format = cfg.format;
            loaded.width = rec.width;
            loaded.height = rec.height;
            loaded.strideBytes = rec.strideBytes;
            loaded.uvStrideBytes = expUvStride;
            loaded.data.resize(static_cast<size_t>(rec.payloadBytes));
            binIn.seekg(static_cast<std::streamoff>(rec.payloadOffset));
            binIn.read(reinterpret_cast<char*>(loaded.data.data()), static_cast<std::streamsize>(rec.payloadBytes));
            Assert::AreEqual(static_cast<std::streamsize>(rec.payloadBytes), binIn.gcount());

            std::vector<uint16_t> luma;
            Assert::IsTrue(SoakV3SceneGenerator::ExtractLumaPlaneForStampDecode(loaded, luma));
            const DecodeOutcome dec = DecodeDualStampLuma(
                luma.data(), cfg.width, cfg.width, cfg.height, layout, CoordTransform{}, {}, lv.minContrastAbs);
            Assert::AreEqual(static_cast<int>(DecodeStatus::OkBothCopies), static_cast<int>(dec.status));
            Assert::AreEqual(i, dec.resolved.frameIndex);

            const double t = static_cast<double>(i) / 60.0;
            spec.expectedFrames.push_back(ExpectedFrameSpec{ i, t, false, false });
            observed.push_back(ObservedFrame{ dec, t });
        }

        const SequenceCheckReport rep = SoakV3SequenceChecker::Verify(spec, observed);
        Assert::IsTrue(rep.passed);
        Assert::AreEqual(kFrameCount, rep.cleanDecodedCount);

        // Verify JSON manifest contents.
        std::ifstream jsonIn(jsonPath, std::ios::binary);
        Assert::IsTrue(jsonIn.is_open());
        std::ostringstream oss;
        oss << jsonIn.rdbuf();
        const std::string jsonText = oss.str();
        Assert::IsTrue(jsonText.find("\"magic\": \"VPVSEQ01\"") != std::string::npos);
        Assert::IsTrue(jsonText.find("\"frame_count\": 5") != std::string::npos);
        Assert::IsTrue(jsonText.find("\"stamp_embedded\": true") != std::string::npos);
        Assert::IsTrue(jsonText.find("\"stamp_frame_index\": 4") != std::string::npos);
    }

    // S4: Repeated frames in Pulldown3_2 and P24In30 MUST declare exact zero motion in manifest
    // (bg, fg, and all motionRegions), while non-repeated frames retain real motion.
    TEST_METHOD(RepeatedCadenceFramesDeclareZeroMotion) {
        const CadenceMode modes[] = { CadenceMode::Pulldown3_2, CadenceMode::P24In30 };
        const ScenePrimitive primitives[] = {
            ScenePrimitive::PanConstant,
            ScenePrimitive::PanSinusoidalJerk,
            ScenePrimitive::MovingObjectOverMovingBg,
            ScenePrimitive::ParallaxTwoDepthWithPerson,
            ScenePrimitive::HardCut
        };

        for (CadenceMode mode : modes) {
            for (ScenePrimitive prim : primitives) {
                SceneConfig cfg{};
                cfg.width = 160u;
                cfg.height = 90u;
                cfg.cadenceMode = mode;
                cfg.primitive = prim;
                cfg.hardCutAtFrame = 20u;
                SoakV3SceneGenerator gen(cfg);

                uint32_t repeatedChecked = 0u;
                uint32_t movingChecked = 0u;
                for (uint64_t f = 0; f < 10u; ++f) {
                    const SoakV3SceneManifest m = gen.BuildManifest(f);
                    if (m.isRepeatedFrame) {
                        ++repeatedChecked;
                        Assert::AreEqual(0.0, m.bgMotionDx);
                        Assert::AreEqual(0.0, m.bgMotionDy);
                        Assert::AreEqual(0.0, m.fgMotionDx);
                        Assert::AreEqual(0.0, m.fgMotionDy);
                        for (size_t r = 0; r < m.motionRegions.size(); ++r) {
                            Assert::AreEqual(0.0, m.motionRegions[r].dx);
                            Assert::AreEqual(0.0, m.motionRegions[r].dy);
                        }
                    } else if (f > 0u) {
                        ++movingChecked;
                        bool anyNonZero = (m.bgMotionDx != 0.0 || m.bgMotionDy != 0.0 ||
                                           m.fgMotionDx != 0.0 || m.fgMotionDy != 0.0);
                        for (size_t r = 0; r < m.motionRegions.size(); ++r) {
                            if (m.motionRegions[r].dx != 0.0 || m.motionRegions[r].dy != 0.0) {
                                anyNonZero = true;
                            }
                        }
                        Assert::IsTrue(anyNonZero);
                    }
                }
                Assert::IsTrue(repeatedChecked >= 2u);
                Assert::IsTrue(movingChecked >= 2u);
            }
        }
    }

    // S12: LocalClipLoader scans subdirectories recursively and LoadFrameStub returns
    // ClipLoadStatus::NotSupported ("not supported") rather than fake Ok synthetic pixels.
    TEST_METHOD(LocalClipLoaderReturnsNotSupportedForExistingFile) {
        ScopedTempDir tmp("vpv_soak_v3_clip_loader_test");
        const std::filesystem::path nestedDir = tmp.dir / "hdr10_clips";
        std::error_code ec;
        std::filesystem::create_directories(nestedDir, ec);
        const std::filesystem::path clipFile = nestedDir / "sample.mkv";
        {
            std::ofstream out(clipFile, std::ios::binary);
            out << "dummy_clip_bytes";
        }

        LocalClipLoader loader(tmp.dir.string());
        std::vector<ClipInfo> clips;
        Assert::AreEqual(static_cast<int>(ClipLoadStatus::Ok),
                         static_cast<int>(loader.ListClips(clips)));
        Assert::AreEqual(static_cast<size_t>(1u), clips.size());

        std::string resolved;
        Assert::AreEqual(static_cast<int>(ClipLoadStatus::Ok),
                         static_cast<int>(loader.ResolveClipPath(clips[0].fileName, resolved)));

        SceneConfig cfg{};
        cfg.width = 128u;
        cfg.height = 72u;
        GeneratedFrame frame{};
        const ClipLoadStatus loadSt = loader.LoadFrameStub(clips[0].fileName, 0u, cfg, frame);
        Assert::AreEqual(static_cast<int>(ClipLoadStatus::NotSupported), static_cast<int>(loadSt));
        Assert::AreEqual(std::string("not supported"), std::string(ClipLoadStatusToString(loadSt)));
        Assert::IsTrue(frame.data.empty());
        Assert::IsFalse(frame.manifest.fromRealClip);
        Assert::AreEqual(resolved, frame.manifest.clipPath);
    }
};
