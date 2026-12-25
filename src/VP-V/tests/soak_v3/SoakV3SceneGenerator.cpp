#include "SoakV3SceneGenerator.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <system_error>

namespace Vpv::SoakV3 {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 2.0 * kPi;
constexpr uint64_t kGoldenGamma = 0x9E3779B97F4A7C15ULL;

constexpr double kPanConstantDx = 3.0;
constexpr double kPanConstantDy = 1.0;
constexpr double kMovingBgDx = 2.0;
constexpr double kMovingBgDy = 0.5;
constexpr double kMovingFgDx = 5.0;
constexpr double kParallaxFarDx = 1.0;
constexpr double kParallaxNearDx = 3.5;

inline void ComputeSinusoidalOffset(uint64_t uIdx, double& outOx, double& outOy) noexcept {
    const double t = static_cast<double>(uIdx);
    outOx = 24.0 * std::sin(t * 0.35);
    outOy = 12.0 * std::cos(t * 0.25);
}

SceneRect ComputePersonBoundingBox(const SceneRect& active) noexcept {
    const int32_t cx = (active.x0 + active.x1) / 2;
    const int32_t aw = std::max(1, active.Width());
    const int32_t ah = std::max(1, active.Height());
    const int32_t headTop = active.y0 + static_cast<int32_t>(std::floor(ah * (0.30 - 0.13)));
    const int32_t halfW = std::max(aw / 5, static_cast<int32_t>(std::ceil(aw * 0.085)));
    return SceneRect{
        std::clamp(cx - halfW, active.x0, active.x1),
        std::clamp(cx + halfW, active.x0, active.x1),
        std::clamp(headTop, active.y0, active.y1),
        active.y1
    };
}

inline uint64_t RotL(uint64_t x, int k) noexcept {
    return (x << k) | (x >> (64 - k));
}

inline uint64_t DeriveFrameSeed(uint64_t baseSeed, uint64_t frameIndex, uint64_t salt) noexcept {
    SplitMix64 sm(baseSeed ^ (frameIndex * kGoldenGamma) ^ salt);
    return sm.Next();
}

inline double Clamp01(double v) noexcept {
    if (!std::isfinite(v)) return 0.0;
    return std::clamp(v, 0.0, 1.0);
}

inline double SampleRichTexture(double x, double y, double seedPhase, int variant) noexcept {
    const double s0 = std::sin((x + seedPhase * 17.0) * 0.055) * std::cos((y + seedPhase * 11.0) * 0.045);
    const double s1 = std::sin((x * 0.13 - y * 0.09) + seedPhase * 3.1);
    const double checker = (((static_cast<int>(std::floor(x / 16.0)) +
                              static_cast<int>(std::floor(y / 16.0))) & 1) != 0) ? 0.18 : -0.18;
    const double base = (variant == 0) ? 0.45 : 0.35;
    return std::clamp(base + 0.18 * s0 + 0.10 * s1 + 0.50 * checker, 0.05, 0.95);
}

struct RgbBuffer {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<double> r;
    std::vector<double> g;
    std::vector<double> b;
    bool allowLegalExcursion = false;
    bool hasInvalidFloat = false;

    void Resize(uint32_t w, uint32_t h) {
        width = w;
        height = h;
        const size_t n = static_cast<size_t>(w) * h;
        r.assign(n, 0.0);
        g.assign(n, 0.0);
        b.assign(n, 0.0);
    }

    void SetPixel(uint32_t x, uint32_t y, double rv, double gv, double bv) noexcept {
        if (!std::isfinite(rv) || !std::isfinite(gv) || !std::isfinite(bv)) {
            hasInvalidFloat = true;
            rv = 0.0;
            gv = 0.0;
            bv = 0.0;
        }
        const size_t idx = static_cast<size_t>(y) * width + x;
        r[idx] = rv;
        g[idx] = gv;
        b[idx] = bv;
    }
};

void FillBackgroundTexture(RgbBuffer& buf, const SceneRect& active, double offsetX, double offsetY,
                           double seedPhase, int paletteVariant) noexcept {
    for (int32_t y = active.y0; y < active.y1; ++y) {
        for (int32_t x = active.x0; x < active.x1; ++x) {
            // Positive offsetX/offsetY shifts rendered pixels RIGHT/DOWN matching fgBoundingBox motion.
            const double t = SampleRichTexture(static_cast<double>(x) - offsetX,
                                               static_cast<double>(y) - offsetY,
                                               seedPhase, paletteVariant);
            if (paletteVariant == 0) {
                const double rv = std::clamp(t * 1.05 + 0.05, 0.0, 1.0);
                const double gv = std::clamp(t * 0.92 + 0.08, 0.0, 1.0);
                const double bv = std::clamp(t * 0.78 + 0.14, 0.0, 1.0);
                buf.SetPixel(static_cast<uint32_t>(x), static_cast<uint32_t>(y), rv, gv, bv);
            } else {
                const double rv = std::clamp(t * 0.72 + 0.18, 0.0, 1.0);
                const double gv = std::clamp(t * 1.08 + 0.02, 0.0, 1.0);
                const double bv = std::clamp(t * 1.12 + 0.04, 0.0, 1.0);
                buf.SetPixel(static_cast<uint32_t>(x), static_cast<uint32_t>(y), rv, gv, bv);
            }
        }
    }
}

void PaintRect(RgbBuffer& buf, const SceneRect& r, double rv, double gv, double bv) noexcept {
    const int32_t x0 = std::clamp(r.x0, 0, static_cast<int32_t>(buf.width));
    const int32_t x1 = std::clamp(r.x1, 0, static_cast<int32_t>(buf.width));
    const int32_t y0 = std::clamp(r.y0, 0, static_cast<int32_t>(buf.height));
    const int32_t y1 = std::clamp(r.y1, 0, static_cast<int32_t>(buf.height));
    for (int32_t y = y0; y < y1; ++y) {
        for (int32_t x = x0; x < x1; ++x) {
            buf.SetPixel(static_cast<uint32_t>(x), static_cast<uint32_t>(y), rv, gv, bv);
        }
    }
}

void PaintPersonSilhouette(RgbBuffer& buf, const SceneRect& active) noexcept {
    const int32_t cx = (active.x0 + active.x1) / 2;
    const int32_t aw = std::max(1, active.Width());
    const int32_t ah = std::max(1, active.Height());
    // Head + shoulders + torso occupying roughly half the active frame height/width.
    const double headCx = static_cast<double>(cx);
    const double headCy = static_cast<double>(active.y0) + ah * 0.30;
    const double headRx = aw * 0.085;
    const double headRy = ah * 0.13;
    const SceneRect torso{
        cx - aw / 5,
        cx + aw / 5,
        active.y0 + static_cast<int32_t>(ah * 0.42),
        active.y1
    };
    PaintRect(buf, torso, 0.28, 0.30, 0.36);

    for (int32_t y = active.y0; y < active.y1; ++y) {
        for (int32_t x = active.x0; x < active.x1; ++x) {
            const double dx = (static_cast<double>(x) - headCx) / std::max(1.0, headRx);
            const double dy = (static_cast<double>(y) - headCy) / std::max(1.0, headRy);
            if (dx * dx + dy * dy <= 1.0) {
                buf.SetPixel(static_cast<uint32_t>(x), static_cast<uint32_t>(y), 0.72, 0.56, 0.48);
            }
        }
    }
}

void PaintTestPatches(RgbBuffer& buf, const SceneRect& active, SignalRange range) noexcept {
    buf.allowLegalExcursion = true;
    const int32_t aw = std::max(1, active.Width());
    const int32_t ah = std::max(1, active.Height());
    const int32_t bandH = std::max(1, ah / 4);

    // Band 0: 8-bit exact code patches {0, 4, 16, 64, 235, 254} (BTB, legal anchors, WTW).
    constexpr std::array<double, 6> kBand0Codes{ 0.0, 4.0, 16.0, 64.0, 235.0, 254.0 };
    // Band 1: 10-bit exact code patches {4, 64, 940, 1019} (BTB, legal anchors, WTW) + linear ramp.
    constexpr std::array<double, 4> kBand1Codes{ 4.0, 64.0, 940.0, 1019.0 };
    // Band 2: 75% SMPTE colour bars
    constexpr std::array<std::array<double, 3>, 7> kSmpte75{{
        {{ 0.75, 0.75, 0.75 }}, {{ 0.75, 0.75, 0.00 }}, {{ 0.00, 0.75, 0.75 }},
        {{ 0.00, 0.75, 0.00 }}, {{ 0.75, 0.00, 0.75 }}, {{ 0.75, 0.00, 0.00 }},
        {{ 0.00, 0.00, 0.75 }}
    }};
    // Band 3: BT.2020 primaries & complements
    constexpr std::array<std::array<double, 3>, 6> kPrimaries{{
        {{ 1.0, 0.0, 0.0 }}, {{ 0.0, 1.0, 0.0 }}, {{ 0.0, 0.0, 1.0 }},
        {{ 0.0, 1.0, 1.0 }}, {{ 1.0, 0.0, 1.0 }}, {{ 1.0, 1.0, 0.0 }}
    }};

    for (int32_t y = active.y0; y < active.y1; ++y) {
        const int32_t ry = y - active.y0;
        const int band = std::min(3, ry / bandH);
        for (int32_t x = active.x0; x < active.x1; ++x) {
            const int32_t rx = x - active.x0;
            const double u = static_cast<double>(rx) / static_cast<double>(std::max(1, aw - 1));
            if (band == 0) {
                const size_t idx = std::min<size_t>(
                    kBand0Codes.size() - 1,
                    static_cast<size_t>(u * static_cast<double>(kBand0Codes.size())));
                // Map target limited code directly to normalized [lo..hi] excursion (no double-scaling).
                const double v = (range == SignalRange::Limited)
                    ? ((kBand0Codes[idx] - 16.0) / (235.0 - 16.0))
                    : (kBand0Codes[idx] / 255.0);
                buf.SetPixel(static_cast<uint32_t>(x), static_cast<uint32_t>(y), v, v, v);
            } else if (band == 1) {
                if (u < 0.5) {
                    const size_t idx = std::min<size_t>(
                        kBand1Codes.size() - 1,
                        static_cast<size_t>((u / 0.5) * static_cast<double>(kBand1Codes.size())));
                    const double v = (range == SignalRange::Limited)
                        ? ((kBand1Codes[idx] - 64.0) / (940.0 - 64.0))
                        : (kBand1Codes[idx] / 1023.0);
                    buf.SetPixel(static_cast<uint32_t>(x), static_cast<uint32_t>(y), v, v, v);
                } else {
                    const double v = (u - 0.5) / 0.5;
                    buf.SetPixel(static_cast<uint32_t>(x), static_cast<uint32_t>(y), v, v, v);
                }
            } else if (band == 2) {
                const size_t idx = std::min<size_t>(
                    kSmpte75.size() - 1,
                    static_cast<size_t>(u * static_cast<double>(kSmpte75.size())));
                const auto& c = kSmpte75[idx];
                buf.SetPixel(static_cast<uint32_t>(x), static_cast<uint32_t>(y), c[0], c[1], c[2]);
            } else {
                const size_t idx = std::min<size_t>(
                    kPrimaries.size() - 1,
                    static_cast<size_t>(u * static_cast<double>(kPrimaries.size())));
                const auto& c = kPrimaries[idx];
                buf.SetPixel(static_cast<uint32_t>(x), static_cast<uint32_t>(y), c[0], c[1], c[2]);
            }
        }
    }
}

void GetColorMatrix(SignalType signal, double& kr, double& kb) noexcept {
    if (signal == SignalType::SDR) {
        kr = 0.2126;
        kb = 0.0722;
    } else {
        // BT.2020 for HDR10 / HDR10+ / HLG / LLDV / DV_TUNNEL
        kr = 0.2627;
        kb = 0.0593;
    }
}

void RgbToYcbcr(double r, double g, double b, double kr, double kb,
                double& yOut, double& cbOut, double& crOut) noexcept {
    const double kg = 1.0 - kr - kb;
    const double y = kr * r + kg * g + kb * b;
    const double cb = (b - y) / (2.0 * (1.0 - kb)) + 0.5;
    const double cr = (r - y) / (2.0 * (1.0 - kr)) + 0.5;
    yOut = y;
    cbOut = cb;
    crOut = cr;
}

inline void StoreU16Le(uint8_t* dst, uint16_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

inline void StoreU32Be(uint8_t* dst, uint32_t v) noexcept {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[3] = static_cast<uint8_t>(v & 0xFFu);
}

void PackR12Group(const std::array<uint32_t, 8>& r,
                  const std::array<uint32_t, 8>& g,
                  const std::array<uint32_t, 8>& b,
                  bool bigEndian,
                  uint8_t out36[36]) noexcept {
    std::memset(out36, 0, 36);
    // 8 pixels * 3 channels * 12 bits = 288 bits = 36 bytes.
    size_t bitPos = 0;
    for (size_t i = 0; i < 8; ++i) {
        const uint32_t chans[3] = { r[i] & 0xFFFu, g[i] & 0xFFFu, b[i] & 0xFFFu };
        for (int c = 0; c < 3; ++c) {
            const uint32_t v = chans[c];
            if (bigEndian) {
                for (int bit = 11; bit >= 0; --bit) {
                    const uint8_t bval = static_cast<uint8_t>((v >> bit) & 1u);
                    out36[bitPos / 8] |= static_cast<uint8_t>(bval << (7 - (bitPos % 8)));
                    ++bitPos;
                }
            } else {
                for (int bit = 0; bit < 12; ++bit) {
                    const uint8_t bval = static_cast<uint8_t>((v >> bit) & 1u);
                    out36[bitPos / 8] |= static_cast<uint8_t>(bval << (bitPos % 8));
                    ++bitPos;
                }
            }
        }
    }
}

uint64_t ResolveUniqueFrameIndex(uint64_t frameIndex, CadenceMode mode,
                                 uint32_t& outPhase, uint32_t& outCycleLen,
                                 bool& outRepeated) noexcept {
    outCycleLen = SoakV3SceneGenerator::GetCadenceCycleLength(mode);
    outPhase = static_cast<uint32_t>(frameIndex % outCycleLen);
    if (mode == CadenceMode::Pulldown3_2) {
        // 5-frame cycle: A, A, A, B, B
        const uint64_t group = frameIndex / 5u;
        const uint64_t base = group * 2u;
        if (outPhase < 3u) {
            outRepeated = (outPhase > 0u);
            return base;
        }
        outRepeated = (outPhase == 4u);
        return base + 1u;
    }
    if (mode == CadenceMode::P24In30) {
        // 5-frame cycle: 0, 1, 2, 3, 3
        const uint64_t group = frameIndex / 5u;
        const uint64_t base = group * 4u;
        if (outPhase < 4u) {
            outRepeated = false;
            return base + outPhase;
        }
        outRepeated = true;
        return base + 3u;
    }
    outRepeated = false;
    return frameIndex;
}

} // namespace

// ---------------------------------------------------------------------------
// SplitMix64 & Xoshiro256StarStar
// ---------------------------------------------------------------------------

uint64_t SplitMix64::Next() noexcept {
    uint64_t z = (state_ += kGoldenGamma);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

Xoshiro256StarStar::Xoshiro256StarStar(uint64_t seed) noexcept {
    SplitMix64 sm(seed);
    for (int i = 0; i < 4; ++i) {
        s_[i] = sm.Next();
    }
}

uint64_t Xoshiro256StarStar::Next() noexcept {
    const uint64_t result = RotL(s_[1] * 5u, 7) * 9u;
    const uint64_t t = s_[1] << 17;
    s_[2] ^= s_[0];
    s_[3] ^= s_[1];
    s_[1] ^= s_[2];
    s_[0] ^= s_[3];
    s_[2] ^= t;
    s_[3] = RotL(s_[3], 45);
    return result;
}

double Xoshiro256StarStar::NextUnitDouble() noexcept {
    return static_cast<double>(Next() >> 11) * (1.0 / 9007199254740992.0);
}

double Xoshiro256StarStar::NextNormal(double sigma) noexcept {
    if (sigma <= 0.0) return 0.0;
    if (hasSpare_) {
        hasSpare_ = false;
        return spare_ * sigma;
    }
    const double u1 = std::max(1e-12, NextUnitDouble());
    const double u2 = NextUnitDouble();
    const double mag = std::sqrt(-2.0 * std::log(u1));
    spare_ = mag * std::sin(kTwoPi * u2);
    hasSpare_ = true;
    return (mag * std::cos(kTwoPi * u2)) * sigma;
}

// ---------------------------------------------------------------------------
// LocalClipLoader
// ---------------------------------------------------------------------------

LocalClipLoader::LocalClipLoader(std::string rootDir) noexcept
    : rootDir_(std::move(rootDir)) {}

ClipLoadStatus LocalClipLoader::ListClips(std::vector<ClipInfo>& outClips) const noexcept {
    outClips.clear();
    std::error_code ec;
    const std::filesystem::path root(rootDir_);
    if (!std::filesystem::exists(root, ec) || ec) {
        return ClipLoadStatus::DirectoryNotFound;
    }
    if (!std::filesystem::is_directory(root, ec) || ec) {
        return ClipLoadStatus::DirectoryNotFound;
    }
    for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
        if (ec) return ClipLoadStatus::ReadError;
        if (!entry.is_regular_file(ec) || ec) continue;
        ClipInfo info{};
        info.path = entry.path().string();
        info.fileName = entry.path().filename().string();
        info.sizeBytes = static_cast<uint64_t>(entry.file_size(ec));
        if (ec) info.sizeBytes = 0;
        outClips.push_back(std::move(info));
    }
    std::sort(outClips.begin(), outClips.end(),
              [](const ClipInfo& a, const ClipInfo& b) { return a.fileName < b.fileName; });
    return outClips.empty() ? ClipLoadStatus::EmptyDirectory : ClipLoadStatus::Ok;
}

ClipLoadStatus LocalClipLoader::ResolveClipPath(const std::string& clipName,
                                                std::string& outFullPath) const noexcept {
    outFullPath.clear();
    std::error_code ec;
    const std::filesystem::path root(rootDir_);
    if (!std::filesystem::exists(root, ec) || ec || !std::filesystem::is_directory(root, ec)) {
        return ClipLoadStatus::DirectoryNotFound;
    }
    const std::filesystem::path candidate = root / clipName;
    if (!std::filesystem::exists(candidate, ec) || ec || !std::filesystem::is_regular_file(candidate, ec)) {
        return ClipLoadStatus::ClipNotFound;
    }
    outFullPath = candidate.string();
    return ClipLoadStatus::Ok;
}

ClipLoadStatus LocalClipLoader::LoadFrameStub(const std::string& clipName, uint64_t frameIndex,
                                              const SceneConfig& config,
                                              GeneratedFrame& outFrame) const noexcept {
    std::string fullPath;
    const ClipLoadStatus st = ResolveClipPath(clipName, fullPath);
    if (st != ClipLoadStatus::Ok) {
        return st;
    }
    // Stage 1 synthetic placeholder until FFmpeg real-clip decode lands in Stage 2.
    // Never claim fromRealClip = true for synthetic pixels.
    SoakV3SceneGenerator gen(config);
    outFrame = gen.GenerateFrame(frameIndex);
    outFrame.manifest.fromRealClip = false;
    outFrame.manifest.clipPath = fullPath;
    outFrame.manifest.clipFrameIndex = frameIndex;
    return ClipLoadStatus::Ok;
}

// ---------------------------------------------------------------------------
// SoakV3SceneGenerator
// ---------------------------------------------------------------------------

SoakV3SceneGenerator::SoakV3SceneGenerator(const SceneConfig& config) noexcept
    : config_(config) {}

bool SoakV3SceneGenerator::IsHdrSignal(SignalType signal) noexcept {
    return signal != SignalType::SDR;
}

double SoakV3SceneGenerator::GetNominalFps(CadenceMode mode) noexcept {
    switch (mode) {
        case CadenceMode::Fps23_976:  return 24000.0 / 1001.0;
        case CadenceMode::Fps24:      return 24.0;
        case CadenceMode::Fps25:      return 25.0;
        case CadenceMode::Fps29_97:   return 30000.0 / 1001.0;
        case CadenceMode::Fps30:      return 30.0;
        case CadenceMode::Fps50:      return 50.0;
        case CadenceMode::Fps59_94:   return 60000.0 / 1001.0;
        case CadenceMode::Fps60:      return 60.0;
        case CadenceMode::Pulldown3_2:return 60000.0 / 1001.0;
        case CadenceMode::P24In30:    return 30000.0 / 1001.0;
    }
    return 24000.0 / 1001.0;
}

uint32_t SoakV3SceneGenerator::GetCadenceCycleLength(CadenceMode mode) noexcept {
    switch (mode) {
        case CadenceMode::Pulldown3_2:
        case CadenceMode::P24In30:
            return 5u;
        default:
            return 1u;
    }
}

SceneRect SoakV3SceneGenerator::ComputeActiveRect(uint32_t width, uint32_t height,
                                                  BarAspect aspect) noexcept {
    const int32_t w = static_cast<int32_t>(width);
    const int32_t h = static_cast<int32_t>(height);
    if (w <= 0 || h <= 0) return SceneRect{};

    double targetRatio = 16.0 / 9.0;
    if (aspect == BarAspect::Flat_185) targetRatio = 1.85;
    else if (aspect == BarAspect::Scope_239) targetRatio = 2.39;
    else if (aspect == BarAspect::Academy_4x3) targetRatio = 4.0 / 3.0;

    const double frameRatio = static_cast<double>(w) / static_cast<double>(h);
    if (std::abs(targetRatio - frameRatio) < 1e-4) {
        return SceneRect{ 0, w, 0, h };
    }
    if (targetRatio > frameRatio) {
        const int32_t activeH = std::max(2, static_cast<int32_t>(std::llround(w / targetRatio)) & ~1);
        const int32_t padY = (h - activeH) / 2;
        return SceneRect{ 0, w, padY, padY + activeH };
    }
    const int32_t activeW = std::max(2, static_cast<int32_t>(std::llround(h * targetRatio)) & ~1);
    const int32_t padX = (w - activeW) / 2;
    return SceneRect{ padX, padX + activeW, 0, h };
}

uint32_t SoakV3SceneGenerator::QuantizeNormalized(double norm, int bitDepth, SignalRange range,
                                                  bool isChroma, bool allowLegalExcursion) noexcept {
    const uint32_t absMax = (1u << bitDepth) - 1u;
    if (!std::isfinite(norm)) norm = 0.0;
    if (range == SignalRange::Full) {
        const double n = Clamp01(norm);
        const int64_t code = std::llround(n * static_cast<double>(absMax));
        return static_cast<uint32_t>(std::clamp<int64_t>(code, 0, absMax));
    }
    const int shift = bitDepth - 8;
    const double lo = static_cast<double>(16 << shift);
    const double hi = static_cast<double>((isChroma ? 240 : 235) << shift);
    const double n = allowLegalExcursion ? norm : Clamp01(norm);
    const double minBound = allowLegalExcursion ? 0.0 : lo;
    const double maxBound = allowLegalExcursion ? static_cast<double>(absMax) : hi;
    const double scaled = std::clamp(lo + n * (hi - lo), minBound, maxBound);
    return static_cast<uint32_t>(std::llround(scaled));
}

size_t SoakV3SceneGenerator::ComputeBufferSizeBytes(PixelFormat format, uint32_t width, uint32_t height,
                                                    uint32_t& outPrimaryStride,
                                                    uint32_t& outUvStride) noexcept {
    outPrimaryStride = 0;
    outUvStride = 0;
    const uint32_t alignedWidthEven = (width + 1u) & ~1u;
    switch (format) {
        case PixelFormat::NV12:
            outPrimaryStride = width;
            outUvStride = alignedWidthEven;
            return static_cast<size_t>(outPrimaryStride) * height +
                   static_cast<size_t>(outUvStride) * ((height + 1u) / 2u);
        case PixelFormat::BGRA8:
            outPrimaryStride = width * 4u;
            return static_cast<size_t>(outPrimaryStride) * height;
        case PixelFormat::P010:
            outPrimaryStride = width * 2u;
            outUvStride = alignedWidthEven * 2u;
            return static_cast<size_t>(outPrimaryStride) * height +
                   static_cast<size_t>(outUvStride) * ((height + 1u) / 2u);
        case PixelFormat::P210:
            outPrimaryStride = width * 2u;
            outUvStride = alignedWidthEven * 2u;
            return static_cast<size_t>(outPrimaryStride) * height +
                   static_cast<size_t>(outUvStride) * height;
        case PixelFormat::R210:
            outPrimaryStride = ((width + 63u) / 64u) * 256u;
            return static_cast<size_t>(outPrimaryStride) * height;
        case PixelFormat::R12B:
        case PixelFormat::R12L: {
            const uint32_t groupsPerRow = (width + 7u) / 8u;
            outPrimaryStride = groupsPerRow * 36u;
            return static_cast<size_t>(outPrimaryStride) * height;
        }
    }
    return 0;
}

SoakV3SceneManifest SoakV3SceneGenerator::BuildManifest(uint64_t frameIndex) const {
    SoakV3SceneManifest m{};
    m.seed = config_.seed;
    m.frameIndex = frameIndex;
    m.width = config_.width;
    m.height = config_.height;
    m.primitive = config_.primitive;
    m.format = config_.format;
    m.range = config_.range;
    m.signalType = config_.signalType;
    m.isHdr = IsHdrSignal(config_.signalType);
    m.peakNits = m.isHdr ? 1000.0 : 100.0;
    m.cadenceMode = config_.cadenceMode;
    m.nominalFps = GetNominalFps(config_.cadenceMode);
    m.sourceFrameTimeSec = static_cast<double>(frameIndex) / m.nominalFps;
    m.independentFrameNoise = config_.independentFrameNoise;

    uint32_t phase = 0;
    uint32_t cycleLen = 1;
    bool repeated = false;
    const uint64_t uIdx = ResolveUniqueFrameIndex(frameIndex, config_.cadenceMode, phase, cycleLen, repeated);
    m.cadencePhase = phase;
    m.cadenceCycleLength = cycleLen;
    m.isRepeatedFrame = repeated;

    m.barAspect = (config_.primitive == ScenePrimitive::LetterboxBarChange &&
                   frameIndex >= config_.barChangeAtFrame)
                      ? config_.barAspectAfterChange
                      : config_.barAspect;
    m.activeRect = ComputeActiveRect(config_.width, config_.height, m.barAspect);

    if (config_.grainSigma > 0.0) {
        m.grainSigma = config_.grainSigma;
    } else if (config_.primitive == ScenePrimitive::GrainSoft) {
        m.grainSigma = 0.012;
    } else if (config_.primitive == ScenePrimitive::GrainHeavy) {
        m.grainSigma = 0.045;
    }

    const int32_t aw = std::max(1, m.activeRect.Width());
    const int32_t ah = std::max(1, m.activeRect.Height());

    switch (config_.primitive) {
        case ScenePrimitive::PanConstant:
            m.bgMotionDx = kPanConstantDx;
            m.bgMotionDy = kPanConstantDy;
            break;
        case ScenePrimitive::PanSinusoidalJerk: {
            if (uIdx > 0u) {
                double oxCurr = 0.0, oyCurr = 0.0;
                double oxPrev = 0.0, oyPrev = 0.0;
                ComputeSinusoidalOffset(uIdx, oxCurr, oyCurr);
                ComputeSinusoidalOffset(uIdx - 1u, oxPrev, oyPrev);
                m.bgMotionDx = oxCurr - oxPrev;
                m.bgMotionDy = oyCurr - oyPrev;
            } else {
                m.bgMotionDx = 0.0;
                m.bgMotionDy = 0.0;
            }
            break;
        }
        case ScenePrimitive::MovingObjectOverMovingBg: {
            m.bgMotionDx = kMovingBgDx;
            m.bgMotionDy = kMovingBgDy;
            m.fgMotionDx = kMovingFgDx;
            m.fgMotionDy = 0.0;
            const int32_t fw = std::max(8, aw / 6);
            const int32_t fh = std::max(8, ah / 4);
            const int32_t travel = std::max(1, aw - fw);
            const int32_t fx = m.activeRect.x0 + static_cast<int32_t>((uIdx * 5u) % static_cast<uint64_t>(travel));
            const int32_t fy = m.activeRect.y0 + (ah - fh) / 2;
            m.fgBoundingBox = SceneRect{ fx, fx + fw, fy, fy + fh };
            m.motionRegions.push_back(MotionRegion{ 1u, m.fgBoundingBox, m.fgMotionDx, m.fgMotionDy, 1u, true });
            break;
        }
        case ScenePrimitive::ParallaxTwoDepthWithPerson: {
            const int32_t midY = (m.activeRect.y0 + m.activeRect.y1) / 2;
            m.bgMotionDx = 0.0;
            m.bgMotionDy = 0.0;
            m.fgMotionDx = 0.0;
            m.fgMotionDy = 0.0;
            m.fgBoundingBox = ComputePersonBoundingBox(m.activeRect);
            m.motionRegions.push_back(MotionRegion{
                1u, SceneRect{ m.activeRect.x0, m.activeRect.x1, m.activeRect.y0, midY },
                kParallaxFarDx, 0.0, 0u, false
            });
            m.motionRegions.push_back(MotionRegion{
                2u, SceneRect{ m.activeRect.x0, m.activeRect.x1, midY, m.activeRect.y1 },
                kParallaxNearDx, 0.0, 1u, false
            });
            m.motionRegions.push_back(MotionRegion{
                3u, m.fgBoundingBox, 0.0, 0.0, 2u, true
            });
            break;
        }
        case ScenePrimitive::HardCut:
            if (frameIndex == config_.hardCutAtFrame) {
                m.cutFlags |= CutFlag::HardCut;
            }
            break;
        case ScenePrimitive::FlashThenCut:
            if (frameIndex >= config_.flashAtFrame &&
                frameIndex < config_.flashAtFrame + config_.flashDurationFrames) {
                m.cutFlags |= CutFlag::FlashFrame | CutFlag::FlashThenCut;
            } else if (frameIndex == config_.flashAtFrame + config_.flashDurationFrames) {
                m.cutFlags |= CutFlag::HardCut | CutFlag::FlashThenCut;
            }
            break;
        case ScenePrimitive::FadeToFromBlack: {
            const double half = std::max(1.0, static_cast<double>(config_.sequenceLength) * 0.5);
            const double pos = static_cast<double>(frameIndex);
            if (pos <= half) {
                m.fadeFactor = std::clamp(1.0 - pos / half, 0.0, 1.0);
                m.cutFlags |= CutFlag::FadeToBlack;
            } else {
                m.fadeFactor = std::clamp((pos - half) / half, 0.0, 1.0);
                m.cutFlags |= CutFlag::FadeFromBlack;
            }
            break;
        }
        case ScenePrimitive::CrossDissolve:
            m.dissolveAlpha = std::clamp(
                static_cast<double>(frameIndex) / static_cast<double>(std::max<uint64_t>(1, config_.sequenceLength - 1)),
                0.0, 1.0);
            m.cutFlags |= CutFlag::CrossDissolve;
            break;
        case ScenePrimitive::CreditsScroll: {
            const int32_t bandH = std::max(8, ah / 5);
            const int32_t yOffset = static_cast<int32_t>((uIdx * 3u) % static_cast<uint64_t>(std::max(1, ah)));
            const int32_t y0 = std::clamp(m.activeRect.y1 - yOffset, m.activeRect.y0, m.activeRect.y1 - 1);
            const int32_t y1 = std::min(m.activeRect.y1, y0 + bandH);
            m.occlusionBoxes.push_back(OcclusionBox{
                OcclusionKind::Credits,
                SceneRect{ m.activeRect.x0 + aw / 8, m.activeRect.x1 - aw / 8, y0, y1 }
            });
            break;
        }
        default:
            break;
    }

    if (config_.primitive == ScenePrimitive::BurnedInSubtitles || config_.enableSubtitles) {
        const int32_t sh = std::max(6, ah / 10);
        m.occlusionBoxes.push_back(OcclusionBox{
            OcclusionKind::Subtitle,
            SceneRect{ m.activeRect.x0 + aw / 6, m.activeRect.x1 - aw / 6,
                       m.activeRect.y1 - sh - std::max(2, ah / 24),
                       m.activeRect.y1 - std::max(2, ah / 24) }
        });
    }
    if (config_.enableOverlayBox) {
        m.occlusionBoxes.push_back(OcclusionBox{
            OcclusionKind::Overlay,
            SceneRect{ m.activeRect.x0 + 4, m.activeRect.x0 + std::min(aw - 4, std::max(20, aw / 4)),
                       m.activeRect.y0 + 4, m.activeRect.y0 + std::min(ah - 4, std::max(16, ah / 5)) }
        });
    }
    if (config_.enableMenuBox) {
        m.occlusionBoxes.push_back(OcclusionBox{
            OcclusionKind::Menu,
            SceneRect{ m.activeRect.x1 - std::min(aw - 4, std::max(24, aw / 3)), m.activeRect.x1 - 4,
                       m.activeRect.y0 + 4, m.activeRect.y0 + std::min(ah - 4, std::max(24, ah / 3)) }
        });
    }

    return m;
}

GeneratedFrame SoakV3SceneGenerator::GenerateFrame(uint64_t frameIndex) const {
    GeneratedFrame out{};
    out.manifest = BuildManifest(frameIndex);
    out.format = config_.format;
    out.width = config_.width;
    out.height = config_.height;

    const size_t totalBytes = ComputeBufferSizeBytes(
        config_.format, config_.width, config_.height, out.strideBytes, out.uvStrideBytes);
    out.data.assign(totalBytes, 0u);
    if (config_.width == 0 || config_.height == 0 || totalBytes == 0) {
        return out;
    }

    uint32_t phase = 0;
    uint32_t cycleLen = 1;
    bool repeated = false;
    const uint64_t uIdx = ResolveUniqueFrameIndex(frameIndex, config_.cadenceMode, phase, cycleLen, repeated);

    RgbBuffer rgb{};
    rgb.Resize(config_.width, config_.height);
    const double seedPhase = static_cast<double>(config_.seed & 0xFFFFu) * 0.01;
    const SceneRect& active = out.manifest.activeRect;

    switch (config_.primitive) {
        case ScenePrimitive::PanConstant:
            FillBackgroundTexture(rgb, active, kPanConstantDx * static_cast<double>(uIdx),
                                  kPanConstantDy * static_cast<double>(uIdx), seedPhase, 0);
            break;
        case ScenePrimitive::PanSinusoidalJerk: {
            double ox = 0.0;
            double oy = 0.0;
            ComputeSinusoidalOffset(uIdx, ox, oy);
            FillBackgroundTexture(rgb, active, ox, oy, seedPhase, 0);
            break;
        }
        case ScenePrimitive::MovingObjectOverMovingBg:
            FillBackgroundTexture(rgb, active, kMovingBgDx * static_cast<double>(uIdx),
                                  kMovingBgDy * static_cast<double>(uIdx), seedPhase, 0);
            PaintRect(rgb, out.manifest.fgBoundingBox, 0.90, 0.25, 0.20);
            break;
        case ScenePrimitive::ParallaxTwoDepthWithPerson: {
            const int32_t midY = (active.y0 + active.y1) / 2;
            const SceneRect farRect{ active.x0, active.x1, active.y0, midY };
            const SceneRect nearRect{ active.x0, active.x1, midY, active.y1 };
            FillBackgroundTexture(rgb, farRect, static_cast<double>(uIdx) * kParallaxFarDx, 0.0, seedPhase, 0);
            FillBackgroundTexture(rgb, nearRect, static_cast<double>(uIdx) * kParallaxNearDx, 0.0, seedPhase + 1.7, 1);
            PaintPersonSilhouette(rgb, active);
            break;
        }
        case ScenePrimitive::HardCut:
            FillBackgroundTexture(rgb, active, 0.0, 0.0, seedPhase,
                                  (frameIndex >= config_.hardCutAtFrame) ? 1 : 0);
            break;
        case ScenePrimitive::FlashThenCut:
            if (HasCutFlag(out.manifest.cutFlags, CutFlag::FlashFrame)) {
                PaintRect(rgb, active, 0.98, 0.98, 0.98);
            } else {
                const int variant = (frameIndex >= config_.flashAtFrame + config_.flashDurationFrames) ? 1 : 0;
                FillBackgroundTexture(rgb, active, 0.0, 0.0, seedPhase, variant);
            }
            break;
        case ScenePrimitive::FadeToFromBlack:
            FillBackgroundTexture(rgb, active, 0.0, 0.0, seedPhase, 0);
            for (size_t i = 0; i < rgb.r.size(); ++i) {
                rgb.r[i] *= out.manifest.fadeFactor;
                rgb.g[i] *= out.manifest.fadeFactor;
                rgb.b[i] *= out.manifest.fadeFactor;
            }
            break;
        case ScenePrimitive::CrossDissolve: {
            RgbBuffer bufB{};
            bufB.Resize(config_.width, config_.height);
            FillBackgroundTexture(rgb, active, 0.0, 0.0, seedPhase, 0);
            FillBackgroundTexture(bufB, active, 0.0, 0.0, seedPhase + 2.3, 1);
            const double a = out.manifest.dissolveAlpha;
            for (size_t i = 0; i < rgb.r.size(); ++i) {
                rgb.r[i] = rgb.r[i] * (1.0 - a) + bufB.r[i] * a;
                rgb.g[i] = rgb.g[i] * (1.0 - a) + bufB.g[i] * a;
                rgb.b[i] = rgb.b[i] * (1.0 - a) + bufB.b[i] * a;
            }
            break;
        }
        case ScenePrimitive::TestPatchesBtbWtwColor:
            PaintTestPatches(rgb, active, config_.range);
            break;
        default:
            FillBackgroundTexture(rgb, active, 0.0, 0.0, seedPhase, 0);
            break;
    }

    // Apply occlusion boxes (subtitles, overlay, menu, credits)
    for (const auto& box : out.manifest.occlusionBoxes) {
        if (box.kind == OcclusionKind::Credits) {
            for (int32_t y = box.bounds.y0; y < box.bounds.y1; y += 4) {
                PaintRect(rgb, SceneRect{ box.bounds.x0, box.bounds.x1, y, std::min(y + 2, box.bounds.y1) },
                          0.92, 0.92, 0.92);
            }
        } else if (box.kind == OcclusionKind::Subtitle) {
            PaintRect(rgb, box.bounds, 0.90, 0.90, 0.85);
        } else if (box.kind == OcclusionKind::Overlay) {
            PaintRect(rgb, box.bounds, 0.15, 0.55, 0.85);
        } else {
            PaintRect(rgb, box.bounds, 0.20, 0.20, 0.25);
        }
    }

    // Apply deterministic grain inside active picture
    if (out.manifest.grainSigma > 0.0) {
        const uint64_t noiseSeed = config_.independentFrameNoise
            ? DeriveFrameSeed(config_.seed, uIdx, 0x475241494EULL)
            : DeriveFrameSeed(config_.seed, 0ULL, 0x475241494EULL);
        Xoshiro256StarStar rng(noiseSeed);
        for (int32_t y = active.y0; y < active.y1; ++y) {
            for (int32_t x = active.x0; x < active.x1; ++x) {
                const size_t idx = static_cast<size_t>(y) * config_.width + x;
                const double n = rng.NextNormal(out.manifest.grainSigma);
                rgb.r[idx] = std::clamp(rgb.r[idx] + n, 0.0, 1.0);
                rgb.g[idx] = std::clamp(rgb.g[idx] + n, 0.0, 1.0);
                rgb.b[idx] = std::clamp(rgb.b[idx] + n, 0.0, 1.0);
            }
        }
    }

    out.hasInvalidFloat = rgb.hasInvalidFloat;

    double kr = 0.2126;
    double kb = 0.0722;
    GetColorMatrix(config_.signalType, kr, kb);

    const uint32_t w = config_.width;
    const uint32_t h = config_.height;
    const bool exc = rgb.allowLegalExcursion;

    switch (config_.format) {
        case PixelFormat::BGRA8:
            for (uint32_t y = 0; y < h; ++y) {
                uint8_t* row = out.data.data() + static_cast<size_t>(y) * out.strideBytes;
                for (uint32_t x = 0; x < w; ++x) {
                    const size_t idx = static_cast<size_t>(y) * w + x;
                    row[x * 4u + 0u] = static_cast<uint8_t>(QuantizeNormalized(rgb.b[idx], 8, config_.range, false, exc));
                    row[x * 4u + 1u] = static_cast<uint8_t>(QuantizeNormalized(rgb.g[idx], 8, config_.range, false, exc));
                    row[x * 4u + 2u] = static_cast<uint8_t>(QuantizeNormalized(rgb.r[idx], 8, config_.range, false, exc));
                    row[x * 4u + 3u] = 255u;
                }
            }
            break;

        case PixelFormat::NV12: {
            uint8_t* yPlane = out.data.data();
            uint8_t* uvPlane = out.data.data() + static_cast<size_t>(out.strideBytes) * h;
            for (uint32_t y = 0; y < h; ++y) {
                for (uint32_t x = 0; x < w; ++x) {
                    const size_t idx = static_cast<size_t>(y) * w + x;
                    double yy = 0.0, cb = 0.0, cr = 0.0;
                    RgbToYcbcr(rgb.r[idx], rgb.g[idx], rgb.b[idx], kr, kb, yy, cb, cr);
                    yPlane[static_cast<size_t>(y) * out.strideBytes + x] =
                        static_cast<uint8_t>(QuantizeNormalized(yy, 8, config_.range, false, exc));
                    if ((y & 1u) == 0u && (x & 1u) == 0u) {
                        uint8_t* uv = uvPlane + static_cast<size_t>(y / 2u) * out.uvStrideBytes + x;
                        uv[0] = static_cast<uint8_t>(QuantizeNormalized(cb, 8, config_.range, true, exc));
                        uv[1] = static_cast<uint8_t>(QuantizeNormalized(cr, 8, config_.range, true, exc));
                    }
                }
            }
            break;
        }

        case PixelFormat::P010: {
            uint8_t* yPlane = out.data.data();
            uint8_t* uvPlane = out.data.data() + static_cast<size_t>(out.strideBytes) * h;
            for (uint32_t y = 0; y < h; ++y) {
                for (uint32_t x = 0; x < w; ++x) {
                    const size_t idx = static_cast<size_t>(y) * w + x;
                    double yy = 0.0, cb = 0.0, cr = 0.0;
                    RgbToYcbcr(rgb.r[idx], rgb.g[idx], rgb.b[idx], kr, kb, yy, cb, cr);
                    const uint16_t y10 = static_cast<uint16_t>(QuantizeNormalized(yy, 10, config_.range, false, exc) << 6);
                    StoreU16Le(yPlane + static_cast<size_t>(y) * out.strideBytes + x * 2u, y10);
                    if ((y & 1u) == 0u && (x & 1u) == 0u) {
                        const uint16_t cb10 = static_cast<uint16_t>(QuantizeNormalized(cb, 10, config_.range, true, exc) << 6);
                        const uint16_t cr10 = static_cast<uint16_t>(QuantizeNormalized(cr, 10, config_.range, true, exc) << 6);
                        uint8_t* uv = uvPlane + static_cast<size_t>(y / 2u) * out.uvStrideBytes + x * 2u;
                        StoreU16Le(uv + 0u, cb10);
                        StoreU16Le(uv + 2u, cr10);
                    }
                }
            }
            break;
        }

        case PixelFormat::P210: {
            uint8_t* yPlane = out.data.data();
            uint8_t* uvPlane = out.data.data() + static_cast<size_t>(out.strideBytes) * h;
            for (uint32_t y = 0; y < h; ++y) {
                for (uint32_t x = 0; x < w; ++x) {
                    const size_t idx = static_cast<size_t>(y) * w + x;
                    double yy = 0.0, cb = 0.0, cr = 0.0;
                    RgbToYcbcr(rgb.r[idx], rgb.g[idx], rgb.b[idx], kr, kb, yy, cb, cr);
                    const uint16_t y10 = static_cast<uint16_t>(QuantizeNormalized(yy, 10, config_.range, false, exc) << 6);
                    StoreU16Le(yPlane + static_cast<size_t>(y) * out.strideBytes + x * 2u, y10);
                    if ((x & 1u) == 0u) {
                        const uint16_t cb10 = static_cast<uint16_t>(QuantizeNormalized(cb, 10, config_.range, true, exc) << 6);
                        const uint16_t cr10 = static_cast<uint16_t>(QuantizeNormalized(cr, 10, config_.range, true, exc) << 6);
                        uint8_t* uv = uvPlane + static_cast<size_t>(y) * out.uvStrideBytes + x * 2u;
                        StoreU16Le(uv + 0u, cb10);
                        StoreU16Le(uv + 2u, cr10);
                    }
                }
            }
            break;
        }

        case PixelFormat::R210:
            for (uint32_t y = 0; y < h; ++y) {
                uint8_t* row = out.data.data() + static_cast<size_t>(y) * out.strideBytes;
                for (uint32_t x = 0; x < w; ++x) {
                    const size_t idx = static_cast<size_t>(y) * w + x;
                    const uint32_t r10 = QuantizeNormalized(rgb.r[idx], 10, config_.range, false, exc);
                    const uint32_t g10 = QuantizeNormalized(rgb.g[idx], 10, config_.range, false, exc);
                    const uint32_t b10 = QuantizeNormalized(rgb.b[idx], 10, config_.range, false, exc);
                    StoreU32Be(row + x * 4u, (r10 << 20) | (g10 << 10) | b10);
                }
            }
            break;

        case PixelFormat::R12B:
        case PixelFormat::R12L: {
            const bool bigEndian = (config_.format == PixelFormat::R12B);
            for (uint32_t y = 0; y < h; ++y) {
                uint8_t* row = out.data.data() + static_cast<size_t>(y) * out.strideBytes;
                for (uint32_t x0 = 0; x0 < w; x0 += 8u) {
                    std::array<uint32_t, 8> rr{};
                    std::array<uint32_t, 8> gg{};
                    std::array<uint32_t, 8> bb{};
                    for (uint32_t k = 0; k < 8u; ++k) {
                        const uint32_t px = std::min(x0 + k, w - 1u);
                        const size_t idx = static_cast<size_t>(y) * w + px;
                        rr[k] = QuantizeNormalized(rgb.r[idx], 12, config_.range, false, exc);
                        gg[k] = QuantizeNormalized(rgb.g[idx], 12, config_.range, false, exc);
                        bb[k] = QuantizeNormalized(rgb.b[idx], 12, config_.range, false, exc);
                    }
                    PackR12Group(rr, gg, bb, bigEndian, row + (x0 / 8u) * 36u);
                }
            }
            break;
        }
    }

    return out;
}

} // namespace Vpv::SoakV3
