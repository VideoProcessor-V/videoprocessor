#pragma once
// Standalone deterministic seeded moving scene generator for Soak V3 Stage 1.
// ZERO shared production VP-V headers or code included.

#include "SoakV3Stamp.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Vpv::SoakV3 {

class SplitMix64 {
public:
    explicit SplitMix64(uint64_t seed) noexcept : state_(seed) {}
    uint64_t Next() noexcept;

private:
    uint64_t state_;
};

class Xoshiro256StarStar {
public:
    explicit Xoshiro256StarStar(uint64_t seed) noexcept;
    uint64_t Next() noexcept;
    double NextUnitDouble() noexcept;
    double NextNormal(double sigma) noexcept;

private:
    uint64_t s_[4]{};
    bool hasSpare_{ false };
    double spare_{ 0.0 };
};

// Note: V210 is intentionally omitted because live capture paths in VP-V emit
// BGRA8/P010/P210/R210/R12B/R12L; NV12 is retained strictly for file-source tests.
enum class PixelFormat : uint8_t {
    NV12,  // 8-bit 4:2:0 semi-planar (file-source only)
    BGRA8, // 8-bit packed BGRA
    P010,  // 10-bit 4:2:0 semi-planar (16-bit LE, MSBs [15:6])
    P210,  // 10-bit 4:2:2 semi-planar (16-bit LE, MSBs [15:6])
    R210,  // 10-bit RGB 4:4:4 packed BE 32-bit [29:20]=R,[19:10]=G,[9:0]=B
    R12B,  // 12-bit RGB 4:4:4 packed BE (8 px / 36 B)
    R12L   // 12-bit RGB 4:4:4 packed LE (8 px / 36 B)
};

enum class SignalRange : uint8_t { Limited, Full };
enum class SignalType  : uint8_t { SDR, HDR10, HDR10Plus, HLG, LLDV, DV_TUNNEL };
enum class BarAspect   : uint8_t { Full_16x9, Flat_185, Scope_239, Academy_4x3 };

enum class CadenceMode : uint8_t {
    Fps23_976,
    Fps24,
    Fps25,
    Fps29_97,
    Fps30,
    Fps50,
    Fps59_94,
    Fps60,
    Pulldown3_2, // 5-frame cycle: A,A,A,B,B (repeats on phases 1,2,4)
    P24In30      // 5-frame cycle: 4 unique + 1 repeat (repeat on phase 4)
};

enum class CutFlag : uint32_t {
    None          = 0u,
    HardCut       = 1u << 0,
    FlashFrame    = 1u << 1,
    FlashThenCut  = 1u << 2,
    FadeToBlack   = 1u << 3,
    FadeFromBlack = 1u << 4,
    CrossDissolve = 1u << 5
};

inline CutFlag operator|(CutFlag a, CutFlag b) noexcept {
    return static_cast<CutFlag>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
inline CutFlag& operator|=(CutFlag& a, CutFlag b) noexcept {
    a = a | b;
    return a;
}
inline bool HasCutFlag(CutFlag mask, CutFlag flag) noexcept {
    return (static_cast<uint32_t>(mask) & static_cast<uint32_t>(flag)) != 0u;
}

enum class ScenePrimitive : uint8_t {
    PanConstant,
    PanSinusoidalJerk,
    MovingObjectOverMovingBg,
    ParallaxTwoDepthWithPerson, // 2-depth parallax + half-frame person + still camera
    HardCut,
    FlashThenCut,
    FadeToFromBlack,
    CrossDissolve,
    CreditsScroll,
    GrainSoft,
    GrainHeavy,
    StaticScene,
    BurnedInSubtitles,
    LetterboxBarChange,
    TestPatchesBtbWtwColor
};

enum class OcclusionKind : uint8_t { Subtitle, Overlay, Menu, Credits };

struct SceneRect {
    int32_t x0{ 0 };
    int32_t x1{ 0 };
    int32_t y0{ 0 };
    int32_t y1{ 0 };

    int32_t Width() const noexcept { return x1 - x0; }
    int32_t Height() const noexcept { return y1 - y0; }
    bool IsInside(int32_t frameW, int32_t frameH) const noexcept {
        return x0 >= 0 && y0 >= 0 && x0 <= x1 && y0 <= y1 && x1 <= frameW && y1 <= frameH;
    }
};

struct MotionRegion {
    uint32_t regionId{ 0 };
    SceneRect bounds{};
    double dx{ 0.0 };
    double dy{ 0.0 };
    uint32_t depthLayer{ 0 };
    bool isForeground{ false };
};

struct OcclusionBox {
    OcclusionKind kind{ OcclusionKind::Subtitle };
    SceneRect bounds{};
};

struct SoakV3SceneManifest {
    uint64_t seed{ 0 };
    uint64_t frameIndex{ 0 };
    uint32_t width{ 0 };
    uint32_t height{ 0 };
    ScenePrimitive primitive{ ScenePrimitive::StaticScene };
    PixelFormat format{ PixelFormat::P010 };
    SignalRange range{ SignalRange::Limited };
    SignalType signalType{ SignalType::SDR };
    bool isHdr{ false };
    double peakNits{ 100.0 };
    double bgMotionDx{ 0.0 };
    double bgMotionDy{ 0.0 };
    double fgMotionDx{ 0.0 };
    double fgMotionDy{ 0.0 };
    SceneRect fgBoundingBox{};
    std::vector<MotionRegion> motionRegions;
    CutFlag cutFlags{ CutFlag::None };
    double fadeFactor{ 1.0 };
    double dissolveAlpha{ 0.0 };
    BarAspect barAspect{ BarAspect::Full_16x9 };
    SceneRect activeRect{};
    std::vector<OcclusionBox> occlusionBoxes;
    CadenceMode cadenceMode{ CadenceMode::Fps23_976 };
    uint32_t cadencePhase{ 0 };
    uint32_t cadenceCycleLength{ 1 };
    bool isRepeatedFrame{ false };
    double nominalFps{ 24000.0 / 1001.0 };
    double sourceFrameTimeSec{ 0.0 };
    double grainSigma{ 0.0 };
    bool independentFrameNoise{ true };
    bool fromRealClip{ false };
    std::string clipPath;
    uint64_t clipFrameIndex{ 0 };
    bool stampEmbedded{ false };
    StampPayload stampPayload{};
};

struct GeneratedFrame {
    SoakV3SceneManifest manifest;
    PixelFormat format{ PixelFormat::P010 };
    uint32_t width{ 0 };
    uint32_t height{ 0 };
    uint32_t strideBytes{ 0 };
    uint32_t uvStrideBytes{ 0 };
    std::vector<uint8_t> data;
    bool hasInvalidFloat{ false };
};

struct SceneConfig {
    uint64_t seed{ 0x50A3000300000001ULL };
    uint32_t width{ 320 };
    uint32_t height{ 180 };
    PixelFormat format{ PixelFormat::P010 };
    SignalRange range{ SignalRange::Limited };
    SignalType signalType{ SignalType::SDR };
    CadenceMode cadenceMode{ CadenceMode::Fps23_976 };
    ScenePrimitive primitive{ ScenePrimitive::PanConstant };
    BarAspect barAspect{ BarAspect::Full_16x9 };
    uint64_t sequenceLength{ 60 };
    double grainSigma{ 0.0 };
    bool independentFrameNoise{ true };
    uint32_t hardCutAtFrame{ 15 };
    uint32_t flashAtFrame{ 25 };
    uint32_t flashDurationFrames{ 2 };
    uint32_t barChangeAtFrame{ 30 };
    BarAspect barAspectAfterChange{ BarAspect::Scope_239 };
    bool enableSubtitles{ false };
    bool enableOverlayBox{ false };
    bool enableMenuBox{ false };
    bool embedStamp{ true };
};

enum class ClipLoadStatus : uint8_t {
    Ok,
    DirectoryNotFound,
    ClipNotFound,
    EmptyDirectory,
    UnsupportedFormat,
    ReadError,
    NotSupported
};

const char* ClipLoadStatusToString(ClipLoadStatus status) noexcept;

// M5: Prepared stamped raw sequence binary container (VPVSEQ01, little-endian),
// aligned byte-for-byte with VirtualCapture::VirtualSequenceFileHeader (72 bytes)
// and VirtualCapture::VirtualSequenceFrameRecord (64 bytes).
//
// Header layout (72 bytes, Python `<8sIIIIQQQIIIIII`):
//   [0..7]   magic[8]         = {'V','P','V','S','E','Q','0','1'}
//   [8..11]  version          = 1
//   [12..15] headerSize       = 72
//   [16..19] frameRecordSize  = 64
//   [20..23] flags            (bit 0 = 1 loop hint)
//   [24..31] frameCount       (uint64)
//   [32..39] frameTableOffset (uint64, 72)
//   [40..47] payloadOffset    (uint64, 72 + frameCount * 64)
//   [48..51] defaultWidth     (px)
//   [52..55] defaultHeight    (px)
//   [56..59] defaultStride    (bytes; 0 = tight)
//   [60..63] defaultFormat    (0=BGRA8, 1=P010, 2=P210, 3=R210, 4=R12B, 5=R12L)
//   [64..67] defaultFpsNum    (rational FPS numerator)
//   [68..71] defaultFpsDen    (rational FPS denominator)
struct PreparedSequenceHeader {
    static constexpr uint32_t kVersion             = 1u;
    static constexpr uint32_t kHeaderSizeBytes     = 72u;
    static constexpr uint32_t kFrameRecordSizeBytes = 64u;
    static constexpr uint32_t kFlagLoopHint        = 1u << 0;

    char     magic[8] = { 'V', 'P', 'V', 'S', 'E', 'Q', '0', '1' };
    uint32_t version{ kVersion };
    uint32_t headerSize{ kHeaderSizeBytes };
    uint32_t frameRecordSize{ kFrameRecordSizeBytes };
    uint32_t flags{ kFlagLoopHint };
    uint64_t frameCount{ 0 };
    uint64_t frameTableOffset{ kHeaderSizeBytes };
    uint64_t payloadOffset{ kHeaderSizeBytes };
    uint32_t defaultWidth{ 0 };
    uint32_t defaultHeight{ 0 };
    uint32_t defaultStride{ 0 };
    uint32_t defaultFormat{ 0 };
    uint32_t defaultFpsNum{ 24000u };
    uint32_t defaultFpsDen{ 1001u };
};
static_assert(sizeof(PreparedSequenceHeader) == 72u,
              "PreparedSequenceHeader must match 72-byte VPVSEQ01 layout");

// Per-frame table record (64 bytes, little-endian, Python `<QQQIIIIIIIIII`).
struct PreparedSequenceFrameRecord {
    static constexpr uint32_t kFlagFormatSwitch = 1u << 0;
    static constexpr uint32_t kFlagRepeated     = 1u << 1;
    static constexpr uint32_t kFlagHardCut      = 1u << 2;

    uint64_t payloadOffset{ 0 };
    uint64_t payloadBytes{ 0 };
    uint64_t sourceFrameId{ 0 };
    uint32_t width{ 0 };
    uint32_t height{ 0 };
    uint32_t strideBytes{ 0 };
    uint32_t pixelFormat{ 0 }; // 0=BGRA8, 1=P010, 2=P210, 3=R210, 4=R12B, 5=R12L
    uint32_t fpsNum{ 24000u };
    uint32_t fpsDen{ 1001u };
    uint32_t segmentId{ 0 };
    uint32_t flags{ 0 };
    uint32_t eotf{ 1u };       // 0=UNKNOWN, 1=SDR, 2=HDR, 3=PQ, 4=HLG
    uint32_t colorSpace{ 4u }; // 0=UNKNOWN, 4=REC_709, 8=BT_2020
};
static_assert(sizeof(PreparedSequenceFrameRecord) == 64u,
              "PreparedSequenceFrameRecord must match 64-byte VPVSEQ01 layout");

struct ClipInfo {
    std::string path;
    std::string fileName;
    uint64_t sizeBytes{ 0 };
};

// Clean seam for local licensed real film clips (D:\testclips\, [TestCategory("Footage")]).
class LocalClipLoader {
public:
    explicit LocalClipLoader(std::string rootDir = "D:\\testclips\\") noexcept;
    const std::string& RootDir() const noexcept { return rootDir_; }
    ClipLoadStatus ListClips(std::vector<ClipInfo>& outClips) const noexcept;
    ClipLoadStatus ResolveClipPath(const std::string& clipName, std::string& outFullPath) const noexcept;
    ClipLoadStatus LoadFrameStub(const std::string& clipName, uint64_t frameIndex,
                                 const SceneConfig& config, GeneratedFrame& outFrame) const noexcept;

private:
    std::string rootDir_;
};

class SoakV3SceneGenerator {
public:
    explicit SoakV3SceneGenerator(const SceneConfig& config) noexcept;
    GeneratedFrame GenerateFrame(uint64_t frameIndex) const;
    SoakV3SceneManifest BuildManifest(uint64_t frameIndex) const;

    static size_t ComputeBufferSizeBytes(PixelFormat format, uint32_t width, uint32_t height,
                                         uint32_t& outPrimaryStride, uint32_t& outUvStride) noexcept;
    static SceneRect ComputeActiveRect(uint32_t width, uint32_t height, BarAspect aspect) noexcept;
    static uint32_t QuantizeNormalized(double norm, int bitDepth, SignalRange range,
                                       bool isChroma, bool allowLegalExcursion) noexcept;
    static double GetNominalFps(CadenceMode mode) noexcept;
    static void GetRationalFps(CadenceMode mode, uint32_t& outNum, uint32_t& outDen) noexcept;
    static uint32_t GetCadenceCycleLength(CadenceMode mode) noexcept;
    static bool IsHdrSignal(SignalType signal) noexcept;
    static bool ExtractLumaPlaneForStampDecode(const GeneratedFrame& frame,
                                               std::vector<uint16_t>& outLuma) noexcept;
    static bool ReadPreparedSequenceHeader(const std::string& sequenceBinPath,
                                           PreparedSequenceHeader& outHeader) noexcept;
    static bool ReadPreparedSequenceFrameRecords(const std::string& sequenceBinPath,
                                                 std::vector<PreparedSequenceFrameRecord>& outRecords);
    static bool ToVirtualPixelFormatCode(PixelFormat format, uint32_t& outCode) noexcept;

    bool WritePreparedSequence(const std::string& sequenceBinPath,
                               const std::string& manifestJsonPath,
                               uint32_t frameCount,
                               bool loopHint = true) const;

private:
    SceneConfig config_;
};

} // namespace Vpv::SoakV3
