#pragma once

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <limits>
#include <string>

#include <VP-V/modules/input/capture/filesource/RationalRate.h>

namespace Vpv { namespace SoakV3 { namespace VirtualCapture {

enum class VirtualPixelFormat : uint32_t {
    BGRA8 = 0u,
    P010  = 1u,
    P210  = 2u,
    R210  = 3u,
    R12B  = 4u,
    R12L  = 5u
};

inline bool IsValidVirtualPixelFormat(uint32_t raw) noexcept {
    return raw <= static_cast<uint32_t>(VirtualPixelFormat::R12L);
}

inline const char* VirtualPixelFormatName(VirtualPixelFormat format) noexcept {
    switch (format) {
    case VirtualPixelFormat::BGRA8: return "BGRA8";
    case VirtualPixelFormat::P010:  return "P010";
    case VirtualPixelFormat::P210:  return "P210";
    case VirtualPixelFormat::R210:  return "R210";
    case VirtualPixelFormat::R12B:  return "R12B";
    case VirtualPixelFormat::R12L:  return "R12L";
    default:                        return "UNKNOWN";
    }
}

// ---------------------------------------------------------------------------
// Prepared Stamped Sequence Binary Container Format (VPVSEQ01, little-endian)
//
// Layout:
//   [0 .. 71]                          VirtualSequenceFileHeader (72 bytes)
//   [frameTableOffset .. +N*64)        N x VirtualSequenceFrameRecord (64 bytes each)
//   [payloadOffset .. EOF)             Raw pre-generated frame bytes referenced by each record
//
// Each frame record carries its own width, height, stride, pixel format, rational FPS,
// EOTF, color space, segmentId, and flags so multi-segment format switches (M10) are
// represented directly inside the sequence with ZERO per-pixel drawing on delivery.
// ---------------------------------------------------------------------------

inline const char* VirtualSequenceMagic() noexcept {
    return "VPVSEQ01";
}

struct VirtualSequenceConstants {
    static constexpr size_t   kMagicSize             = 8u;
    static constexpr uint32_t kVersion               = 1u;
    static constexpr uint32_t kSeqFlagLoopHint       = 1u << 0;
    static constexpr uint32_t kFrameFlagFormatSwitch = 1u << 0;
    static constexpr uint32_t kFrameFlagRepeated     = 1u << 1;
    static constexpr uint32_t kFrameFlagHardCut      = 1u << 2;
    // Matches EOTF enum upper bound (HLG = 4) and ColorSpace enum upper bound (BT_2020 = 8).
    static constexpr uint32_t kMaxEotfValue          = 4u;
    static constexpr uint32_t kMaxColorSpaceValue    = 8u;
};

struct VirtualSequenceFileHeader {
    char     magic[8];          // "VPVSEQ01"
    uint32_t version;           // 1
    uint32_t headerSize;        // 72 (sizeof(VirtualSequenceFileHeader))
    uint32_t frameRecordSize;   // 64 (sizeof(VirtualSequenceFrameRecord))
    uint32_t flags;             // VirtualSequenceConstants::kSeqFlag*
    uint64_t frameCount;        // >= 1
    uint64_t frameTableOffset;  // >= 72
    uint64_t payloadOffset;     // >= frameTableOffset + frameCount * 64
    uint32_t defaultWidth;      // Initial / default width (px)
    uint32_t defaultHeight;     // Initial / default height (px)
    uint32_t defaultStride;     // Initial / default primary row stride (bytes; 0 = tightly packed)
    uint32_t defaultFormat;     // VirtualPixelFormat uint32_t code
    uint32_t defaultFpsNum;     // Initial / default rational FPS numerator
    uint32_t defaultFpsDen;     // Initial / default rational FPS denominator
};
static_assert(sizeof(VirtualSequenceFileHeader) == 72u,
              "VirtualSequenceFileHeader must be 72 bytes with natural alignment");

struct VirtualSequenceFrameRecord {
    uint64_t payloadOffset;     // Absolute byte offset in .vpvseq file
    uint64_t payloadBytes;      // Exact byte length of raw pixel payload in file
    uint64_t sourceFrameId;     // Stamped source frame index for diagnostics / manifest parity
    uint32_t width;             // Frame width in pixels
    uint32_t height;            // Frame height in pixels
    uint32_t strideBytes;       // Primary row stride in bytes (0 = tightly packed)
    uint32_t pixelFormat;       // VirtualPixelFormat uint32_t code
    uint32_t fpsNum;            // Rational FPS numerator
    uint32_t fpsDen;            // Rational FPS denominator
    uint32_t segmentId;         // Segment index (0, 1, ...) for format switch / scene tracking
    uint32_t flags;             // VirtualSequenceConstants::kFrameFlag*
    uint32_t eotf;              // 0=UNKNOWN, 1=SDR, 2=HDR, 3=PQ, 4=HLG
    uint32_t colorSpace;        // 0=UNKNOWN..8=BT_2020 (matches ColorSpace enum)
};
static_assert(sizeof(VirtualSequenceFrameRecord) == 64u,
              "VirtualSequenceFrameRecord must be 64 bytes with natural alignment");

struct VirtualCaptureConfig {
    std::wstring deviceName = L"VP-V Virtual Test Capture [VIRTUAL CAPTURE]";
    long long inputId = 1;
    std::wstring inputName = L"Virtual HDMI 1";

    uint32_t width = 1920;
    uint32_t height = 1080; // GENERAL-REF: default synthetic test-feeder raster (overridden by config or sequence)
    filesource::RationalRate fps{ 60000, 1001 };
    VirtualPixelFormat pixelFormat = VirtualPixelFormat::BGRA8;

    // Pre-allocated ring buffer pool (enforced in [2, kMaxRingBufferCount] and bounded by
    // VirtualCaptureLimits::kMaxRingPoolBytes).
    // Default 48 leaves headroom above typical configured Alpha FIFO capacities
    // (AlphaQueuePolicy::HardCapacity(configuredQueueSize) returns NormalizeDesiredDepth(configuredQueueSize),
    // not a fixed constant 32), early-upload staging slots, and in-flight capture frames so
    // 60 Hz playback avoids pool exhaustion during transient shader compile stalls.
    uint32_t ringBufferCount = 48;

    double hwLatencyMs = 4.0;
    double jitterMs = 0.0;

    // Injectable fault controls (0 = disabled).
    uint64_t dropEveryN = 0;
    uint64_t missEveryN = 0;
    uint64_t lateEveryN = 0;
    double lateDelayMs = 0.0;

    // Mid-stream format switch for synthetic mode (0 = disabled).
    uint64_t formatSwitchAfterFrames = 0;
    uint32_t switchWidth = 1280;
    uint32_t switchHeight = 720; // GENERAL-REF: default synthetic format-switch test target (overridden by config)
    filesource::RationalRate switchFps{ 60, 1 }; // GENERAL-REF: default synthetic format-switch test rate (overridden by config)
    bool hasSwitchPixelFormat = false;
    VirtualPixelFormat switchPixelFormat = VirtualPixelFormat::BGRA8;

    // Prepared stamped sequence playback (M5 / M10). Empty = synthetic fallback.
    std::wstring sequenceFile;
    std::wstring manifestFile;
    bool loopSequence = true;
    bool loopSequenceExplicit = false;
    bool manifestResolved = false;
    uint64_t maxFrames = 0; // 0 = unlimited when looping, or frameCount when non-looping

    // Optional simulated capture-card clock drift in ppm (0.0 = locked to PC QPC).
    double clockDriftPpm = 0.0;

    // Optional manifest cross-check expectations (0 / false = not specified in manifest).
    uint64_t manifestExpectedFrameCount = 0;
    uint32_t manifestExpectedWidth = 0;
    uint32_t manifestExpectedHeight = 0;
    uint32_t manifestExpectedStride = 0;
    bool manifestHasPixelFormat = false;
    VirtualPixelFormat manifestExpectedPixelFormat = VirtualPixelFormat::BGRA8;
    filesource::RationalRate manifestExpectedFps{ 0, 0 };

    uint64_t seed = 0x50A3F00Du;

    static constexpr const wchar_t* kEnvVarName = L"VP_VIRTUAL_CAPTURE_CONFIG";
    static constexpr const wchar_t* kMandatoryTag = L" [VIRTUAL CAPTURE]";
};

struct VirtualCaptureLimits {
    // Derived from DisplayMode::DisplayMode (min 100 px, 23..120 Hz) and 8K UHD upper bound (7680 px).
    static constexpr uint32_t kMinDimension = 100u;
    static constexpr uint32_t kMaxDimension = 7680u;
    static constexpr double kMinFpsHz = 23.0;
    static constexpr double kMaxFpsHz = 120.0; // GENERAL-REF: matches DisplayMode::DisplayMode upper bound (23..120 Hz)
    // +/-1% oscillator tolerance ceiling (10,000 ppm) so (1 + ppm * 1e-6) stays strictly in [0.99, 1.01].
    static constexpr double kMaxClockDriftPpm = 10000.0;
    // Derived upper bounds for injected fault/timing delays (prevents absurd sleeps or QPC overflow):
    // 10,000 ms = 2 * DeckLinkCaptureDelivery's 5.0 s stats window; 1,000 ms jitter exceeds 23 frames at 23 Hz.
    static constexpr double kMaxHwLatencyMs = 10000.0;
    static constexpr double kMaxJitterMs = 1000.0;
    static constexpr double kMaxLateDelayMs = 10000.0;
    // Derived ring pool upper bound: 64 frames (>1 s at 60 Hz) bounds upfront slot count.
    static constexpr uint32_t kMinRingBufferCount = 2u;
    static constexpr uint32_t kMaxRingBufferCount = 64u;
    // Derived upfront ring-pool RAM ceiling: kMaxRingBufferCount (64) frames of 4K UHD
    // (3840x2160) in the largest packed format (R12B/R12L = 36 bpp = 4.5 B/px):
    // 64 * ((3840 * 2160 * 36) / 8) = 2,388,787,200 bytes (~2.22 GiB).
    // Admits every 1080p/4K format up to 64 frames and smaller 8K pools (e.g., 8K BGRA8 x 16 = 2.12 GB),
    // while deterministically rejecting extreme allocations (e.g., 8K BGRA8 x 48 = 6.37 GB).
    // GENERAL-REF: reference raster used ONLY to derive the ring-pool RAM ceiling, NOT a resolution limit.
    static constexpr uint32_t kRefUhdWidth = 3840u;
    // GENERAL-REF: reference raster used ONLY to derive the ring-pool RAM ceiling, NOT a resolution limit.
    static constexpr uint32_t kRefUhdHeight = 2160u;
    static constexpr uint64_t kMaxRingPoolBytes =
        static_cast<uint64_t>(kMaxRingBufferCount) *
        ((static_cast<uint64_t>(kRefUhdWidth) * static_cast<uint64_t>(kRefUhdHeight) * 36ull) / 8ull);
    // Derived metadata text read limit (16 MiB) preventing accidental multi-GB binary file ingestion as config/manifest.
    static constexpr uint64_t kMaxConfigFileBytes = 16ull * 1024ull * 1024ull;
    // Derived VPVSEQ01 frame-table memory ceiling: 4 * kMaxConfigFileBytes (64 MiB) -> 1,048,576 frame records
    // (~2.4 hours at 120 fps, ~4.85 hours at 60 fps), preventing OOM on forged frameCount headers.
    static constexpr uint64_t kMaxSequenceFrameTableBytes = 4ull * kMaxConfigFileBytes;
    static constexpr uint64_t kMaxSequenceFrames =
        kMaxSequenceFrameTableBytes / sizeof(VirtualSequenceFrameRecord);
};

inline bool IsValidVirtualDimension(uint32_t width,
                                    uint32_t height,
                                    VirtualPixelFormat format) noexcept {
    if (width < VirtualCaptureLimits::kMinDimension || width > VirtualCaptureLimits::kMaxDimension) {
        return false;
    }
    if (height < VirtualCaptureLimits::kMinDimension || height > VirtualCaptureLimits::kMaxDimension) {
        return false;
    }
    if (format == VirtualPixelFormat::P010 && ((width & 1u) != 0u || (height & 1u) != 0u)) {
        return false;
    }
    if (format == VirtualPixelFormat::P210 && ((width & 1u) != 0u)) {
        return false;
    }
    if ((format == VirtualPixelFormat::R12B || format == VirtualPixelFormat::R12L) &&
        ((width % 8u) != 0u)) {
        // R12B/R12L pack 8 pixels per 36-byte group; non-multiples of 8 produce partial/word-split rows.
        return false;
    }
    return true;
}

inline size_t ComputeVirtualRowBytes(uint32_t width, VirtualPixelFormat format) noexcept {
    if (width == 0u) return 0u;
    const uint64_t w = static_cast<uint64_t>(width);
    uint64_t row = 0u;
    switch (format) {
    case VirtualPixelFormat::BGRA8:
        row = w * 4u;
        break;
    case VirtualPixelFormat::P010:
    case VirtualPixelFormat::P210:
        if ((width & 1u) != 0u) return 0u;
        row = w * 2u;
        break;
    case VirtualPixelFormat::R210:
        // Matches VideoState::BytesPerRow(): ((width + 63) / 64) * 256.
        row = ((w + 63u) / 64u) * 256u;
        break;
    case VirtualPixelFormat::R12B:
    case VirtualPixelFormat::R12L:
        // 8 pixels per 36-byte group; require width % 8 == 0 to match VideoState::BytesPerRow() without word-splitting.
        if ((width % 8u) != 0u) return 0u;
        row = (w * 36u) / 8u;
        break;
    default:
        return 0u;
    }
    if (row == 0u || row > static_cast<uint64_t>((std::numeric_limits<size_t>::max)())) {
        return 0u;
    }
    return static_cast<size_t>(row);
}

inline size_t ComputeVirtualFrameBytes(uint32_t width,
                                       uint32_t height,
                                       VirtualPixelFormat format) noexcept {
    if (width == 0u || height == 0u) return 0u;
    if (format == VirtualPixelFormat::P010 && ((height & 1u) != 0u)) return 0u;
    const size_t rowBytes = ComputeVirtualRowBytes(width, format);
    if (rowBytes == 0u) return 0u;
    uint64_t totalRows = static_cast<uint64_t>(height);
    if (format == VirtualPixelFormat::P010) {
        totalRows += static_cast<uint64_t>(height / 2u);
    } else if (format == VirtualPixelFormat::P210) {
        totalRows *= 2u;
    }
    const uint64_t row64 = static_cast<uint64_t>(rowBytes);
    if (totalRows > ((std::numeric_limits<uint64_t>::max)() / row64)) return 0u;
    const uint64_t totalBytes = row64 * totalRows;
    if (totalBytes > static_cast<uint64_t>((std::numeric_limits<size_t>::max)())) {
        return 0u;
    }
    return static_cast<size_t>(totalBytes);
}

inline uint64_t ComputeVirtualStoredBytes(uint32_t width,
                                          uint32_t height,
                                          uint32_t strideBytes,
                                          VirtualPixelFormat format) noexcept {
    if (width == 0u || height == 0u) return 0u;
    if (format == VirtualPixelFormat::P010 && ((height & 1u) != 0u)) return 0u;
    const size_t tightRow = ComputeVirtualRowBytes(width, format);
    if (tightRow == 0u) return 0u;
    const uint64_t effStride = (strideBytes == 0u)
        ? static_cast<uint64_t>(tightRow)
        : static_cast<uint64_t>(strideBytes);
    if (effStride < static_cast<uint64_t>(tightRow)) return 0u;
    uint64_t totalRows = static_cast<uint64_t>(height);
    if (format == VirtualPixelFormat::P010) {
        totalRows += static_cast<uint64_t>(height / 2u);
    } else if (format == VirtualPixelFormat::P210) {
        totalRows *= 2u;
    }
    if (totalRows > ((std::numeric_limits<uint64_t>::max)() / effStride)) return 0u;
    return effStride * totalRows;
}

inline bool IsValidVirtualRate(const filesource::RationalRate& rate) noexcept {
    if (!rate.IsValid()) return false;
    if (rate.denominator >= rate.numerator) return false;
    const double hz = rate.Hz();
    return std::isfinite(hz) &&
           hz >= VirtualCaptureLimits::kMinFpsHz &&
           hz <= VirtualCaptureLimits::kMaxFpsHz;
}

inline bool IsRingPoolWithinMemoryBudget(uint32_t poolCount, size_t maxSlotBytes) noexcept {
    if (poolCount == 0u || maxSlotBytes == 0u) return false;
    return static_cast<uint64_t>(maxSlotBytes) <=
           (VirtualCaptureLimits::kMaxRingPoolBytes / static_cast<uint64_t>(poolCount));
}

inline bool IsValidVirtualCaptureConfig(const VirtualCaptureConfig& cfg) noexcept {
    if (!IsValidVirtualDimension(cfg.width, cfg.height, cfg.pixelFormat)) return false;
    if (!IsValidVirtualRate(cfg.fps)) return false;
    if (cfg.ringBufferCount > VirtualCaptureLimits::kMaxRingBufferCount) return false;
    const size_t primaryBytes = ComputeVirtualFrameBytes(cfg.width, cfg.height, cfg.pixelFormat);
    if (primaryBytes == 0u) return false;
    size_t maxFrameBytes = primaryBytes;
    if (cfg.formatSwitchAfterFrames > 0u) {
        const VirtualPixelFormat swFmt = cfg.hasSwitchPixelFormat
            ? cfg.switchPixelFormat
            : cfg.pixelFormat;
        if (!IsValidVirtualDimension(cfg.switchWidth, cfg.switchHeight, swFmt)) return false;
        if (!IsValidVirtualRate(cfg.switchFps)) return false;
        const size_t switchBytes = ComputeVirtualFrameBytes(cfg.switchWidth, cfg.switchHeight, swFmt);
        if (switchBytes == 0u) return false;
        if (switchBytes > maxFrameBytes) maxFrameBytes = switchBytes;
    }
    const uint32_t effectivePoolCount =
        (cfg.ringBufferCount < VirtualCaptureLimits::kMinRingBufferCount)
            ? VirtualCaptureLimits::kMinRingBufferCount
            : cfg.ringBufferCount;
    if (!IsRingPoolWithinMemoryBudget(effectivePoolCount, maxFrameBytes)) return false;
    if (!std::isfinite(cfg.hwLatencyMs) || cfg.hwLatencyMs < 0.0 ||
        cfg.hwLatencyMs > VirtualCaptureLimits::kMaxHwLatencyMs) return false;
    if (!std::isfinite(cfg.jitterMs) || cfg.jitterMs < 0.0 ||
        cfg.jitterMs > VirtualCaptureLimits::kMaxJitterMs) return false;
    if (!std::isfinite(cfg.lateDelayMs) || cfg.lateDelayMs < 0.0 ||
        cfg.lateDelayMs > VirtualCaptureLimits::kMaxLateDelayMs) return false;
    if (!std::isfinite(cfg.clockDriftPpm) ||
        std::fabs(cfg.clockDriftPpm) > VirtualCaptureLimits::kMaxClockDriftPpm) {
        return false;
    }
    return true;
}

namespace Detail {

inline std::wstring TrimWide(const std::wstring& s) {
    size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) ++start;
    size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) --end;
    return s.substr(start, end - start);
}

inline std::string TrimAscii(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

inline std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

inline std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), &out[0], needed);
    return out;
}

inline std::string WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), &out[0], needed, nullptr, nullptr);
    return out;
}

inline std::string UnescapeJsonString(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && (i + 1u) < s.size()) {
            const char next = s[i + 1u];
            if (next == '\\' || next == '"' || next == '/') {
                out.push_back(next);
                ++i;
                continue;
            }
            if (next == 't') { out.push_back('\t'); ++i; continue; }
            if (next == 'n') { out.push_back('\n'); ++i; continue; }
            if (next == 'r') { out.push_back('\r'); ++i; continue; }
        }
        out.push_back(s[i]);
    }
    return out;
}

inline std::string StripQuotes(std::string s, bool jsonMode = false) {
    s = TrimAscii(s);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        const std::string inner = s.substr(1, s.size() - 2);
        return jsonMode ? UnescapeJsonString(inner) : inner;
    }
    if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

// Base-10 integer parser; accepts base-16 strictly on explicit 0x/0X prefix (never octal on leading '0').
inline bool ParseUint64(const std::string& raw, uint64_t& out) {
    const std::string v = StripQuotes(raw);
    if (v.empty() || v.front() == '-' || v.front() == '+') return false;
    int base = 10;
    const char* digits = v.c_str();
    if (v.size() >= 2 && v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) {
        base = 16;
        digits = v.c_str() + 2;
        if (*digits == '\0') return false;
    }
    errno = 0;
    char* endPtr = nullptr;
    const unsigned long long parsed = std::strtoull(digits, &endPtr, base);
    if (errno != 0 || endPtr == digits || *endPtr != '\0') return false;
    out = static_cast<uint64_t>(parsed);
    return true;
}

inline bool ParseUint32(const std::string& raw, uint32_t& out) {
    uint64_t tmp = 0;
    if (!ParseUint64(raw, tmp) || tmp > 0xFFFFFFFFull) return false;
    out = static_cast<uint32_t>(tmp);
    return true;
}

inline bool ParseDouble(const std::string& raw, double& out) {
    const std::string v = StripQuotes(raw);
    if (v.empty()) return false;
    errno = 0;
    char* endPtr = nullptr;
    const double parsed = std::strtod(v.c_str(), &endPtr);
    if (errno != 0 || endPtr == v.c_str() || *endPtr != '\0' || !std::isfinite(parsed)) return false;
    out = parsed;
    return true;
}

inline bool ParseBool(const std::string& raw, bool& out) {
    const std::string v = ToLowerAscii(StripQuotes(raw));
    if (v == "1" || v == "true" || v == "yes" || v == "on") {
        out = true;
        return true;
    }
    if (v == "0" || v == "false" || v == "no" || v == "off") {
        out = false;
        return true;
    }
    return false;
}

inline bool ParsePixelFormat(const std::string& raw, VirtualPixelFormat& out) {
    const std::string fmt = ToLowerAscii(StripQuotes(raw));
    if (fmt == "bgra" || fmt == "bgra8") { out = VirtualPixelFormat::BGRA8; return true; }
    if (fmt == "p010" || fmt == "p010le") { out = VirtualPixelFormat::P010; return true; }
    if (fmt == "p210" || fmt == "p210le") { out = VirtualPixelFormat::P210; return true; }
    if (fmt == "r210") { out = VirtualPixelFormat::R210; return true; }
    if (fmt == "r12b") { out = VirtualPixelFormat::R12B; return true; }
    if (fmt == "r12l") { out = VirtualPixelFormat::R12L; return true; }
    return false;
}

inline std::wstring ParentDirectoryOf(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return {};
    return path.substr(0, pos);
}

inline bool IsAbsolutePath(const std::wstring& path) {
    if (path.size() >= 2 && path[1] == L':') return true;
    if (path.size() >= 2 &&
        ((path[0] == L'\\' && path[1] == L'\\') || (path[0] == L'/' && path[1] == L'/'))) {
        return true;
    }
    return false;
}

inline bool FileExistsWide(const std::wstring& path) {
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u);
}

inline std::wstring ResolveRelativePath(const std::wstring& path, const std::wstring& baseDir) {
    if (path.empty() || baseDir.empty() || IsAbsolutePath(path)) return path;
    // Check relative to config/manifest directory first, then fall back to process CWD.
    const std::wstring joined = baseDir + L"\\" + path;
    if (FileExistsWide(joined)) return joined;
    if (FileExistsWide(path)) return path;
    return joined;
}

class ScopedWinHandle {
public:
    explicit ScopedWinHandle(HANDLE h = INVALID_HANDLE_VALUE) noexcept : m_h(h) {}
    ~ScopedWinHandle() { Close(); }
    ScopedWinHandle(const ScopedWinHandle&) = delete;
    ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;

    HANDLE Get() const noexcept { return m_h; }
    bool Valid() const noexcept { return m_h != nullptr && m_h != INVALID_HANDLE_VALUE; }
    void Close() noexcept {
        if (Valid()) {
            CloseHandle(m_h);
            m_h = INVALID_HANDLE_VALUE;
        }
    }

private:
    HANDLE m_h;
};

inline bool ReadTextFileBounded(const std::wstring& path,
                                uint64_t maxBytes,
                                std::string& outText,
                                std::string& outError) {
    outText.clear();
    outError.clear();
    ScopedWinHandle file(CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (!file.Valid()) {
        outError = "cannot open file '" + WideToUtf8(path) +
                   "' (win32_error=" + std::to_string(GetLastError()) + ")";
        return false;
    }
    LARGE_INTEGER fileSizeLi{};
    if (!GetFileSizeEx(file.Get(), &fileSizeLi) || fileSizeLi.QuadPart < 0) {
        outError = "failed to query file size for '" + WideToUtf8(path) + "'";
        return false;
    }
    const uint64_t fileSize = static_cast<uint64_t>(fileSizeLi.QuadPart);
    if (fileSize > maxBytes) {
        outError = "file '" + WideToUtf8(path) + "' exceeds " +
                   std::to_string(maxBytes) + "-byte metadata limit";
        return false;
    }
    if (fileSize == 0u) return true;
    outText.resize(static_cast<size_t>(fileSize));
    size_t totalRead = 0u;
    while (totalRead < outText.size()) {
        const size_t remaining = outText.size() - totalRead;
        const DWORD chunk = static_cast<DWORD>((std::min)(remaining, size_t{ 1u << 20 }));
        DWORD got = 0u;
        if (!ReadFile(file.Get(), &outText[totalRead], chunk, &got, nullptr)) {
            outError = "ReadFile failed on '" + WideToUtf8(path) +
                       "' (win32_error=" + std::to_string(GetLastError()) + ")";
            outText.clear();
            return false;
        }
        if (got == 0u) break;
        totalRead += static_cast<size_t>(got);
    }
    outText.resize(totalRead);
    return true;
}

struct ParseTrack {
    bool hasLoopOverride = false;
    bool hasError = false;
    std::string errorMessage;

    void Fail(const std::string& msg) {
        if (!hasError) {
            hasError = true;
            errorMessage = msg;
        }
    }
};

inline void ApplyKeyValue(VirtualCaptureConfig& cfg,
                          const std::string& rawKey,
                          const std::string& rawVal,
                          bool isManifestMode,
                          bool jsonMode,
                          ParseTrack& track) {
    const std::string key = ToLowerAscii(StripQuotes(rawKey, jsonMode));
    const std::string val = StripQuotes(rawVal, jsonMode);

    if (key == "device_name" || key == "name") {
        if (!val.empty()) cfg.deviceName = Utf8ToWide(val);
    } else if (key == "input_id") {
        uint64_t tmp = 0;
        if (!ParseUint64(val, tmp) ||
            tmp > static_cast<uint64_t>((std::numeric_limits<long long>::max)())) {
            track.Fail("invalid input_id: " + val);
            return;
        }
        cfg.inputId = static_cast<long long>(tmp);
    } else if (key == "input_name") {
        if (!val.empty()) cfg.inputName = Utf8ToWide(val);
    } else if (key == "width") {
        uint32_t tmp = 0;
        if (!ParseUint32(val, tmp)) { track.Fail("invalid width: " + val); return; }
        if (isManifestMode) cfg.manifestExpectedWidth = tmp;
        else cfg.width = tmp;
    } else if (key == "height") {
        uint32_t tmp = 0;
        if (!ParseUint32(val, tmp)) { track.Fail("invalid height: " + val); return; }
        if (isManifestMode) cfg.manifestExpectedHeight = tmp;
        else cfg.height = tmp;
    } else if (key == "fps_num" || key == "frame_rate_num") {
        uint32_t tmp = 0;
        if (!ParseUint32(val, tmp)) { track.Fail("invalid fps_num: " + val); return; }
        if (isManifestMode) cfg.manifestExpectedFps.numerator = tmp;
        else cfg.fps.numerator = tmp;
    } else if (key == "fps_den" || key == "frame_rate_den") {
        uint32_t tmp = 0;
        if (!ParseUint32(val, tmp)) { track.Fail("invalid fps_den: " + val); return; }
        if (isManifestMode) cfg.manifestExpectedFps.denominator = tmp;
        else cfg.fps.denominator = tmp;
    } else if (key == "pixel_format" || key == "format") {
        VirtualPixelFormat fmt = VirtualPixelFormat::BGRA8;
        if (!ParsePixelFormat(val, fmt)) { track.Fail("invalid pixel_format: " + val); return; }
        if (isManifestMode) {
            cfg.manifestHasPixelFormat = true;
            cfg.manifestExpectedPixelFormat = fmt;
        } else {
            cfg.pixelFormat = fmt;
        }
    } else if (key == "stride" || key == "stride_bytes") {
        uint32_t tmp = 0;
        if (!ParseUint32(val, tmp)) { track.Fail("invalid stride_bytes: " + val); return; }
        if (isManifestMode) cfg.manifestExpectedStride = tmp;
    } else if (key == "frame_count") {
        uint64_t tmp = 0;
        if (!ParseUint64(val, tmp)) { track.Fail("invalid frame_count: " + val); return; }
        if (isManifestMode) cfg.manifestExpectedFrameCount = tmp;
    } else if (key == "sequence_file") {
        if (!val.empty()) {
            if (!isManifestMode || cfg.sequenceFile.empty()) {
                cfg.sequenceFile = Utf8ToWide(val);
            }
        }
    } else if (key == "manifest_file") {
        if (!val.empty() && !isManifestMode) {
            cfg.manifestFile = Utf8ToWide(val);
        }
    } else if (key == "loop_sequence" || key == "loop") {
        bool tmp = true;
        if (!ParseBool(val, tmp)) { track.Fail("invalid loop_sequence: " + val); return; }
        if (!isManifestMode) {
            cfg.loopSequence = tmp;
            cfg.loopSequenceExplicit = true;
            track.hasLoopOverride = true;
        } else if (!track.hasLoopOverride && !cfg.loopSequenceExplicit) {
            cfg.loopSequence = tmp;
        }
    } else if (key == "max_frames") {
        uint64_t tmp = 0;
        if (!ParseUint64(val, tmp)) { track.Fail("invalid max_frames: " + val); return; }
        if (!isManifestMode || cfg.maxFrames == 0u) cfg.maxFrames = tmp;
    } else if (key == "clock_drift_ppm") {
        double tmp = 0.0;
        if (!ParseDouble(val, tmp) || std::fabs(tmp) > VirtualCaptureLimits::kMaxClockDriftPpm) {
            track.Fail("invalid clock_drift_ppm: " + val);
            return;
        }
        cfg.clockDriftPpm = tmp;
    } else if (key == "ring_buffer_count" || key == "ring_buffers") {
        uint32_t tmp = 0;
        if (!ParseUint32(val, tmp) || tmp > VirtualCaptureLimits::kMaxRingBufferCount) {
            track.Fail("invalid ring_buffer_count: " + val);
            return;
        }
        cfg.ringBufferCount = tmp;
    } else if (key == "hw_latency_ms") {
        double tmp = 0.0;
        if (!ParseDouble(val, tmp) || tmp < 0.0 || tmp > VirtualCaptureLimits::kMaxHwLatencyMs) {
            track.Fail("invalid hw_latency_ms: " + val);
            return;
        }
        cfg.hwLatencyMs = tmp;
    } else if (key == "jitter_ms") {
        double tmp = 0.0;
        if (!ParseDouble(val, tmp) || tmp < 0.0 || tmp > VirtualCaptureLimits::kMaxJitterMs) {
            track.Fail("invalid jitter_ms: " + val);
            return;
        }
        cfg.jitterMs = tmp;
    } else if (key == "drop_every_n") {
        uint64_t tmp = 0;
        if (!ParseUint64(val, tmp)) { track.Fail("invalid drop_every_n: " + val); return; }
        cfg.dropEveryN = tmp;
    } else if (key == "miss_every_n") {
        uint64_t tmp = 0;
        if (!ParseUint64(val, tmp)) { track.Fail("invalid miss_every_n: " + val); return; }
        cfg.missEveryN = tmp;
    } else if (key == "late_every_n") {
        uint64_t tmp = 0;
        if (!ParseUint64(val, tmp)) { track.Fail("invalid late_every_n: " + val); return; }
        cfg.lateEveryN = tmp;
    } else if (key == "late_delay_ms") {
        double tmp = 0.0;
        if (!ParseDouble(val, tmp) || tmp < 0.0 || tmp > VirtualCaptureLimits::kMaxLateDelayMs) {
            track.Fail("invalid late_delay_ms: " + val);
            return;
        }
        cfg.lateDelayMs = tmp;
    } else if (key == "format_switch_after_frames") {
        uint64_t tmp = 0;
        if (!ParseUint64(val, tmp)) { track.Fail("invalid format_switch_after_frames: " + val); return; }
        cfg.formatSwitchAfterFrames = tmp;
    } else if (key == "switch_width") {
        uint32_t tmp = 0;
        if (!ParseUint32(val, tmp)) { track.Fail("invalid switch_width: " + val); return; }
        cfg.switchWidth = tmp;
    } else if (key == "switch_height") {
        uint32_t tmp = 0;
        if (!ParseUint32(val, tmp)) { track.Fail("invalid switch_height: " + val); return; }
        cfg.switchHeight = tmp;
    } else if (key == "switch_fps_num") {
        uint32_t tmp = 0;
        if (!ParseUint32(val, tmp)) { track.Fail("invalid switch_fps_num: " + val); return; }
        cfg.switchFps.numerator = tmp;
    } else if (key == "switch_fps_den") {
        uint32_t tmp = 0;
        if (!ParseUint32(val, tmp)) { track.Fail("invalid switch_fps_den: " + val); return; }
        cfg.switchFps.denominator = tmp;
    } else if (key == "switch_pixel_format" || key == "switch_format") {
        VirtualPixelFormat fmt = VirtualPixelFormat::BGRA8;
        if (!ParsePixelFormat(val, fmt)) { track.Fail("invalid switch_pixel_format: " + val); return; }
        cfg.hasSwitchPixelFormat = true;
        cfg.switchPixelFormat = fmt;
    } else if (key == "seed") {
        uint64_t tmp = 0;
        if (!ParseUint64(val, tmp)) { track.Fail("invalid seed: " + val); return; }
        cfg.seed = tmp;
    } else if (!isManifestMode) {
        track.Fail("unknown config key: " + key);
    }
}

// Quote-aware and nesting-aware parser supporting both INI/key=value text and flat/nested JSON.
// In JSON mode (text starts with '{'), only top-level root object scalar keys are applied so
// nested arrays (e.g. "frames": [...]) never clobber top-level metadata.
inline void ParseKeyValueText(VirtualCaptureConfig& cfg,
                              const std::string& text,
                              bool isManifestMode,
                              ParseTrack& track) {
    const std::string trimmed = TrimAscii(text);
    if (trimmed.empty()) return;

    const bool jsonMode = (trimmed.front() == '{');
    if (jsonMode) {
        int braceDepth = 0;
        int bracketDepth = 0;
        bool inQuote = false;
        char quoteChar = '\0';
        std::string currentEntry;

        auto flushEntry = [&]() {
            const std::string entry = TrimAscii(currentEntry);
            currentEntry.clear();
            if (entry.empty()) return;
            bool q = false;
            char qc = '\0';
            size_t sep = std::string::npos;
            for (size_t i = 0; i < entry.size(); ++i) {
                const char c = entry[i];
                if (q) {
                    if (c == '\\' && (i + 1u) < entry.size()) { ++i; continue; }
                    if (c == qc) q = false;
                } else {
                    if (c == '"' || c == '\'') { q = true; qc = c; }
                    else if (c == ':') { sep = i; break; }
                }
            }
            if (sep == std::string::npos) {
                track.Fail("malformed JSON entry: " + entry);
                return;
            }
            const std::string k = entry.substr(0, sep);
            const std::string v = TrimAscii(entry.substr(sep + 1));
            if (v.empty()) {
                track.Fail("empty JSON value for key: " + k);
                return;
            }
            if (v.front() == '{' || v.front() == '[') return;
            ApplyKeyValue(cfg, k, v, isManifestMode, true, track);
        };

        for (size_t i = 0; i < trimmed.size(); ++i) {
            const char c = trimmed[i];
            if (inQuote) {
                if (braceDepth == 1 && bracketDepth == 0) currentEntry.push_back(c);
                if (c == '\\' && (i + 1u) < trimmed.size()) {
                    ++i;
                    if (braceDepth == 1 && bracketDepth == 0) currentEntry.push_back(trimmed[i]);
                    continue;
                }
                if (c == quoteChar) inQuote = false;
                continue;
            }
            if (c == '"' || c == '\'') {
                inQuote = true;
                quoteChar = c;
                if (braceDepth == 1 && bracketDepth == 0) currentEntry.push_back(c);
                continue;
            }
            if (c == '{') {
                ++braceDepth;
                if (braceDepth == 2 && bracketDepth == 0) {
                    currentEntry.push_back(c);
                }
                continue;
            }
            if (c == '}') {
                if (braceDepth == 1 && bracketDepth == 0) flushEntry();
                --braceDepth;
                if (braceDepth < 0) {
                    track.Fail("unbalanced '}' in JSON");
                    return;
                }
                continue;
            }
            if (c == '[') {
                if (braceDepth == 1 && bracketDepth == 0) currentEntry.push_back(c);
                ++bracketDepth;
                continue;
            }
            if (c == ']') {
                --bracketDepth;
                if (bracketDepth < 0) {
                    track.Fail("unbalanced ']' in JSON");
                    return;
                }
                continue;
            }
            if (braceDepth == 1 && bracketDepth == 0) {
                if (c == ',' || c == ';') {
                    flushEntry();
                } else if (c != '\r' && c != '\n') {
                    currentEntry.push_back(c);
                }
            }
        }
        if (inQuote || braceDepth != 0 || bracketDepth != 0) {
            track.Fail("unterminated or unbalanced JSON");
        }
        return;
    }

    // Key=Value / INI text mode (quote-aware splitting on '\n', '\r', ';').
    bool inQuote = false;
    char quoteChar = '\0';
    std::string entry;
    auto flushLine = [&]() {
        const std::string line = TrimAscii(entry);
        entry.clear();
        if (line.empty() || line.front() == '#' || line.front() == '[') return;
        const size_t sep = line.find_first_of("=:");
        if (sep == std::string::npos) {
            if (!isManifestMode) track.Fail("malformed config line (missing '='): " + line);
            return;
        }
        ApplyKeyValue(cfg, line.substr(0, sep), line.substr(sep + 1), isManifestMode, false, track);
    };

    for (size_t i = 0; i < trimmed.size(); ++i) {
        const char c = trimmed[i];
        if (inQuote) {
            entry.push_back(c);
            if (c == quoteChar) inQuote = false;
            continue;
        }
        if (c == '"' || c == '\'') {
            inQuote = true;
            quoteChar = c;
            entry.push_back(c);
            continue;
        }
        if (c == '\n' || c == '\r' || c == ';') {
            flushLine();
        } else {
            entry.push_back(c);
        }
    }
    if (inQuote) {
        track.Fail("unterminated quoted string");
        return;
    }
    flushLine();
}

inline void ParseKeyValueText(VirtualCaptureConfig& cfg, const std::string& text) {
    ParseTrack track;
    ParseKeyValueText(cfg, text, false, track);
}

} // namespace Detail

inline bool ValidateVirtualSequenceHeaderMemory(const uint8_t* data,
                                                uint64_t fileSize,
                                                VirtualSequenceFileHeader& outHeader,
                                                std::string* outDiagnostic = nullptr) {
    auto setDiag = [&](const std::string& msg) {
        if (outDiagnostic) *outDiagnostic = msg;
    };

    std::memset(&outHeader, 0, sizeof(outHeader));
    if (!data || fileSize < sizeof(VirtualSequenceFileHeader)) {
        setDiag("sequence_file truncated (size < 72-byte VPVSEQ01 header)");
        return false;
    }

    std::memcpy(&outHeader, data, sizeof(outHeader));

    if (std::memcmp(outHeader.magic, VirtualSequenceMagic(), VirtualSequenceConstants::kMagicSize) != 0) {
        setDiag("sequence_file bad magic (expected VPVSEQ01)");
        return false;
    }
    if (outHeader.version != VirtualSequenceConstants::kVersion) {
        setDiag("sequence_file unsupported version=" + std::to_string(outHeader.version));
        return false;
    }
    if (outHeader.headerSize != sizeof(VirtualSequenceFileHeader)) {
        setDiag("sequence_file headerSize mismatch");
        return false;
    }
    if (outHeader.frameRecordSize != sizeof(VirtualSequenceFrameRecord)) {
        setDiag("sequence_file frameRecordSize mismatch");
        return false;
    }
    if (outHeader.frameCount == 0u) {
        setDiag("sequence_file frameCount is 0");
        return false;
    }
    if (outHeader.frameCount > VirtualCaptureLimits::kMaxSequenceFrames) {
        setDiag("sequence_file frameCount exceeds kMaxSequenceFrames=" +
                std::to_string(VirtualCaptureLimits::kMaxSequenceFrames));
        return false;
    }
    if (outHeader.frameTableOffset < outHeader.headerSize ||
        outHeader.frameTableOffset > fileSize) {
        setDiag("sequence_file frameTableOffset out of bounds");
        return false;
    }
    const uint64_t maxFramesBySizeT =
        static_cast<uint64_t>((std::numeric_limits<size_t>::max)() / sizeof(VirtualSequenceFrameRecord));
    const uint64_t maxFramesByUint64 =
        (std::numeric_limits<uint64_t>::max)() / sizeof(VirtualSequenceFrameRecord);
    if (outHeader.frameCount > maxFramesBySizeT || outHeader.frameCount > maxFramesByUint64) {
        setDiag("sequence_file frameCount overflow");
        return false;
    }
    const uint64_t tableBytes = outHeader.frameCount * sizeof(VirtualSequenceFrameRecord);
    if (tableBytes > (fileSize - outHeader.frameTableOffset)) {
        setDiag("sequence_file frame table exceeds file size");
        return false;
    }
    if (outHeader.payloadOffset < (outHeader.frameTableOffset + tableBytes) ||
        outHeader.payloadOffset > fileSize) {
        setDiag("sequence_file payloadOffset out of bounds");
        return false;
    }
    if (!IsValidVirtualPixelFormat(outHeader.defaultFormat)) {
        setDiag("sequence_file defaultFormat invalid");
        return false;
    }
    const VirtualPixelFormat defFmt = static_cast<VirtualPixelFormat>(outHeader.defaultFormat);
    if (!IsValidVirtualDimension(outHeader.defaultWidth, outHeader.defaultHeight, defFmt)) {
        setDiag("sequence_file defaultWidth/defaultHeight invalid");
        return false;
    }
    if (!IsValidVirtualRate(filesource::RationalRate{ outHeader.defaultFpsNum, outHeader.defaultFpsDen })) {
        setDiag("sequence_file defaultFps invalid");
        return false;
    }
    if (outHeader.defaultStride != 0u) {
        const size_t minRow = ComputeVirtualRowBytes(outHeader.defaultWidth, defFmt);
        if (minRow == 0u || static_cast<size_t>(outHeader.defaultStride) < minRow) {
            setDiag("sequence_file defaultStride smaller than packed row bytes");
            return false;
        }
    }
    return true;
}

inline bool ValidateVirtualSequenceHeader(const std::wstring& sequencePath,
                                          VirtualSequenceFileHeader& outHeader,
                                          uint64_t& outFileSize,
                                          std::string* outDiagnostic = nullptr) {
    auto setDiag = [&](const std::string& msg) {
        if (outDiagnostic) *outDiagnostic = msg;
    };

    std::memset(&outHeader, 0, sizeof(outHeader));
    outFileSize = 0u;

    if (sequencePath.empty()) {
        setDiag("sequence_file path is empty");
        return false;
    }

    Detail::ScopedWinHandle file(CreateFileW(
        sequencePath.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (!file.Valid()) {
        setDiag("cannot open sequence_file '" + Detail::WideToUtf8(sequencePath) +
                "' (win32_error=" + std::to_string(GetLastError()) + ")");
        return false;
    }

    LARGE_INTEGER fileSizeLi{};
    if (!GetFileSizeEx(file.Get(), &fileSizeLi) || fileSizeLi.QuadPart <= 0) {
        setDiag("sequence_file empty or size query failed for '" + Detail::WideToUtf8(sequencePath) + "'");
        return false;
    }
    outFileSize = static_cast<uint64_t>(fileSizeLi.QuadPart);
    if (outFileSize < sizeof(VirtualSequenceFileHeader)) {
        setDiag("sequence_file truncated (size < 72-byte VPVSEQ01 header)");
        return false;
    }

    uint8_t headerBuf[sizeof(VirtualSequenceFileHeader)]{};
    DWORD bytesRead = 0;
    if (!ReadFile(file.Get(), headerBuf, static_cast<DWORD>(sizeof(headerBuf)), &bytesRead, nullptr) ||
        bytesRead != sizeof(headerBuf)) {
        setDiag("failed to read VPVSEQ01 header from sequence_file");
        return false;
    }

    return ValidateVirtualSequenceHeaderMemory(headerBuf, outFileSize, outHeader, outDiagnostic);
}

inline bool CrossCheckSequenceHeaderAgainstManifest(VirtualCaptureConfig& cfg,
                                                    const VirtualSequenceFileHeader& hdr,
                                                    std::string* outDiagnostic = nullptr) {
    auto setDiag = [&](const std::string& msg) {
        if (outDiagnostic) *outDiagnostic = msg;
    };

    if (cfg.manifestExpectedFrameCount > 0u && cfg.manifestExpectedFrameCount != hdr.frameCount) {
        setDiag("manifest frame_count (" + std::to_string(cfg.manifestExpectedFrameCount) +
                ") does not match sequence header frameCount (" + std::to_string(hdr.frameCount) + ")");
        return false;
    }
    if (cfg.manifestExpectedWidth > 0u && cfg.manifestExpectedWidth != hdr.defaultWidth) {
        setDiag("manifest width does not match sequence header defaultWidth");
        return false;
    }
    if (cfg.manifestExpectedHeight > 0u && cfg.manifestExpectedHeight != hdr.defaultHeight) {
        setDiag("manifest height does not match sequence header defaultHeight");
        return false;
    }
    if (cfg.manifestExpectedStride > 0u) {
        const VirtualPixelFormat defFmt = static_cast<VirtualPixelFormat>(hdr.defaultFormat);
        const size_t effectiveDefaultStride = (hdr.defaultStride > 0u)
            ? static_cast<size_t>(hdr.defaultStride)
            : ComputeVirtualRowBytes(hdr.defaultWidth, defFmt);
        if (static_cast<size_t>(cfg.manifestExpectedStride) != effectiveDefaultStride) {
            setDiag("manifest stride_bytes (" + std::to_string(cfg.manifestExpectedStride) +
                    ") does not match sequence effective default stride (" +
                    std::to_string(effectiveDefaultStride) + ")");
            return false;
        }
    }
    if (cfg.manifestHasPixelFormat &&
        static_cast<uint32_t>(cfg.manifestExpectedPixelFormat) != hdr.defaultFormat) {
        setDiag("manifest pixel_format does not match sequence header defaultFormat");
        return false;
    }
    if (cfg.manifestExpectedFps.numerator > 0u && cfg.manifestExpectedFps.denominator > 0u) {
        if (hdr.defaultFpsDen == 0u ||
            static_cast<uint64_t>(cfg.manifestExpectedFps.numerator) * static_cast<uint64_t>(hdr.defaultFpsDen) !=
            static_cast<uint64_t>(hdr.defaultFpsNum) * static_cast<uint64_t>(cfg.manifestExpectedFps.denominator)) {
            setDiag("manifest fps does not match sequence header defaultFps");
            return false;
        }
    }

    cfg.width = hdr.defaultWidth;
    cfg.height = hdr.defaultHeight;
    cfg.fps = filesource::RationalRate{ hdr.defaultFpsNum, hdr.defaultFpsDen };
    cfg.pixelFormat = static_cast<VirtualPixelFormat>(hdr.defaultFormat);
    return true;
}

inline bool ResolveManifestConfigOnly(VirtualCaptureConfig& cfg,
                                      const std::wstring& configBaseDir,
                                      bool hasLoopOverride,
                                      std::string* outDiagnostic = nullptr) {
    auto setDiag = [&](const std::string& msg) {
        if (outDiagnostic) *outDiagnostic = msg;
    };

    std::wstring manifestBaseDir = configBaseDir;
    if (!cfg.manifestFile.empty() && !cfg.manifestResolved) {
        cfg.manifestFile = Detail::ResolveRelativePath(cfg.manifestFile, configBaseDir);
        std::string manifestText;
        std::string readErr;
        if (!Detail::ReadTextFileBounded(
                cfg.manifestFile, VirtualCaptureLimits::kMaxConfigFileBytes, manifestText, readErr)) {
            setDiag("manifest_file read failed: " + readErr);
            return false;
        }
        Detail::ParseTrack mtrack;
        mtrack.hasLoopOverride = hasLoopOverride || cfg.loopSequenceExplicit;
        Detail::ParseKeyValueText(cfg, manifestText, true, mtrack);
        if (mtrack.hasError) {
            setDiag("manifest_file parse error: " + mtrack.errorMessage);
            return false;
        }
        manifestBaseDir = Detail::ParentDirectoryOf(cfg.manifestFile);
        if (cfg.sequenceFile.empty()) {
            setDiag("manifest_file specified without sequence_file");
            return false;
        }
        cfg.manifestResolved = true;
    }

    if (!cfg.sequenceFile.empty()) {
        const std::wstring baseDir = !manifestBaseDir.empty() ? manifestBaseDir : configBaseDir;
        cfg.sequenceFile = Detail::ResolveRelativePath(cfg.sequenceFile, baseDir);
    }
    return true;
}

inline bool ResolveAndValidateSequenceConfig(VirtualCaptureConfig& cfg,
                                             const std::wstring& configBaseDir,
                                             bool hasLoopOverride,
                                             std::string* outDiagnostic = nullptr) {
    if (!ResolveManifestConfigOnly(cfg, configBaseDir, hasLoopOverride, outDiagnostic)) {
        return false;
    }
    if (!cfg.sequenceFile.empty()) {
        VirtualSequenceFileHeader hdr{};
        uint64_t fileSize = 0u;
        if (!ValidateVirtualSequenceHeader(cfg.sequenceFile, hdr, fileSize, outDiagnostic)) {
            return false;
        }
        if (!CrossCheckSequenceHeaderAgainstManifest(cfg, hdr, outDiagnostic)) {
            return false;
        }
    }
    return true;
}

inline std::wstring EnsureVirtualCaptureTag(const std::wstring& baseName) {
    if (baseName.find(L"[VIRTUAL CAPTURE]") != std::wstring::npos) return baseName;
    return baseName + VirtualCaptureConfig::kMandatoryTag;
}

inline bool ReadEnvVarRaw(const wchar_t* name, std::wstring& outValue) {
    outValue.clear();
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) return false;
    std::wstring buf(static_cast<size_t>(required), L'\0');
    const DWORD written = GetEnvironmentVariableW(name, &buf[0], required);
    if (written == 0 || written >= required) return false;
    buf.resize(static_cast<size_t>(written));
    outValue = Detail::TrimWide(buf);
    return !outValue.empty();
}

inline bool LoadVirtualCaptureConfigFromEnv(VirtualCaptureConfig& outConfig,
                                            std::string* outDiagnostic = nullptr) {
    if (outDiagnostic) outDiagnostic->clear();

    std::wstring envValue;
    if (!ReadEnvVarRaw(VirtualCaptureConfig::kEnvVarName, envValue)) {
        // Unset or whitespace-only: normal non-soak launch, leave diagnostic empty.
        return false;
    }

    VirtualCaptureConfig cfg;
    Detail::ParseTrack track;
    std::wstring configBaseDir;

    // Check existing file on disk BEFORE looksInline so valid file paths containing '=' open as files.
    const bool isExistingFile = Detail::FileExistsWide(envValue);
    const bool looksInline =
        !isExistingFile &&
        ((envValue.find(L'=') != std::wstring::npos) || (envValue.front() == L'{'));
    if (looksInline) {
        Detail::ParseKeyValueText(cfg, Detail::WideToUtf8(envValue), false, track);
    } else {
        std::string fileText;
        std::string readErr;
        if (!Detail::ReadTextFileBounded(
                envValue, VirtualCaptureLimits::kMaxConfigFileBytes, fileText, readErr)) {
            if (outDiagnostic) *outDiagnostic = readErr;
            return false;
        }
        configBaseDir = Detail::ParentDirectoryOf(envValue);
        Detail::ParseKeyValueText(cfg, fileText, false, track);
    }

    if (track.hasError) {
        if (outDiagnostic) *outDiagnostic = "config parse error: " + track.errorMessage;
        return false;
    }

    if (!ResolveAndValidateSequenceConfig(cfg, configBaseDir, track.hasLoopOverride, outDiagnostic)) {
        return false;
    }

    // Leave ringBufferCount < kMinRingBufferCount unclamped here so VirtualCaptureDevice logs
    // the explicit clamp warning before clamping its backing pool to kMinRingBufferCount (2).
    if (!IsValidVirtualCaptureConfig(cfg)) {
        if (outDiagnostic) {
            *outDiagnostic = "invalid config values (dimensions/fps/ring_buffer_count/ring_pool_ram_budget/latency/jitter/clock_drift_ppm out of bounds)";
        }
        return false;
    }

    cfg.deviceName = EnsureVirtualCaptureTag(cfg.deviceName);
    outConfig = std::move(cfg);
    return true;
}

} } } // namespace Vpv::SoakV3::VirtualCapture
