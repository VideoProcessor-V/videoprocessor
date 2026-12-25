#pragma once

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <sstream>
#include <string>

#include <VP-V/modules/input/capture/filesource/RationalRate.h>

namespace Vpv { namespace SoakV3 { namespace VirtualCapture {

enum class VirtualPixelFormat {
    BGRA8,
    P010
};

struct VirtualCaptureConfig {
    std::wstring deviceName = L"VP-V Virtual Test Capture [VIRTUAL CAPTURE]";
    long long inputId = 1;
    std::wstring inputName = L"Virtual HDMI 1";

    uint32_t width = 1920;
    uint32_t height = 1080;
    filesource::RationalRate fps{ 60000, 1001 };
    VirtualPixelFormat pixelFormat = VirtualPixelFormat::BGRA8;

    // Pre-allocated ring buffer pool (>= 2 enforced).
    uint32_t ringBufferCount = 4;

    double hwLatencyMs = 4.0;
    double jitterMs = 0.0;

    // Injectable fault controls (0 = disabled).
    uint64_t dropEveryN = 0;
    uint64_t missEveryN = 0;
    uint64_t lateEveryN = 0;
    double lateDelayMs = 0.0;

    // Mid-stream format switch (0 = disabled).
    uint64_t formatSwitchAfterFrames = 0;
    uint32_t switchWidth = 1280;
    uint32_t switchHeight = 720;
    filesource::RationalRate switchFps{ 60, 1 };

    uint64_t seed = 0x50A3F00Du;

    static constexpr const wchar_t* kEnvVarName = L"VP_VIRTUAL_CAPTURE_CONFIG";
    static constexpr const wchar_t* kMandatoryTag = L" [VIRTUAL CAPTURE]";
};

struct VirtualCaptureLimits {
    // Derived from DisplayMode::DisplayMode (min 100 px, 23..120 Hz) and 8K UHD upper bound (7680 px).
    static constexpr uint32_t kMinDimension = 100u;
    static constexpr uint32_t kMaxDimension = 7680u;
    static constexpr double kMinFpsHz = 23.0;
    static constexpr double kMaxFpsHz = 120.0;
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
    return true;
}

inline bool IsValidVirtualRate(const filesource::RationalRate& rate) noexcept {
    if (!rate.IsValid()) return false;
    if (rate.denominator >= rate.numerator) return false;
    const double hz = rate.Hz();
    return std::isfinite(hz) &&
           hz >= VirtualCaptureLimits::kMinFpsHz &&
           hz <= VirtualCaptureLimits::kMaxFpsHz;
}

inline bool IsValidVirtualCaptureConfig(const VirtualCaptureConfig& cfg) noexcept {
    if (!IsValidVirtualDimension(cfg.width, cfg.height, cfg.pixelFormat)) return false;
    if (!IsValidVirtualRate(cfg.fps)) return false;
    if (cfg.formatSwitchAfterFrames > 0u) {
        if (!IsValidVirtualDimension(cfg.switchWidth, cfg.switchHeight, cfg.pixelFormat)) return false;
        if (!IsValidVirtualRate(cfg.switchFps)) return false;
    }
    if (!std::isfinite(cfg.hwLatencyMs) || cfg.hwLatencyMs < 0.0) return false;
    if (!std::isfinite(cfg.jitterMs) || cfg.jitterMs < 0.0) return false;
    if (!std::isfinite(cfg.lateDelayMs) || cfg.lateDelayMs < 0.0) return false;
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

inline std::string StripQuotes(std::string s) {
    s = TrimAscii(s);
    if (s.size() >= 2 &&
        ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

inline bool ParseUint64(const std::string& raw, uint64_t& out) {
    const std::string v = StripQuotes(raw);
    if (v.empty() || v.front() == '-') return false;
    errno = 0;
    char* endPtr = nullptr;
    const unsigned long long parsed = std::strtoull(v.c_str(), &endPtr, 0);
    if (errno != 0 || endPtr == v.c_str() || *endPtr != '\0') return false;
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

inline void ApplyKeyValue(VirtualCaptureConfig& cfg,
                          const std::string& rawKey,
                          const std::string& rawVal) {
    const std::string key = ToLowerAscii(StripQuotes(rawKey));
    const std::string val = StripQuotes(rawVal);

    if (key == "device_name" || key == "name") {
        if (!val.empty()) cfg.deviceName = Utf8ToWide(val);
    } else if (key == "input_id") {
        uint64_t tmp = 0;
        if (ParseUint64(val, tmp)) cfg.inputId = static_cast<long long>(tmp);
    } else if (key == "input_name") {
        if (!val.empty()) cfg.inputName = Utf8ToWide(val);
    } else if (key == "width") {
        uint32_t tmp = 0;
        if (ParseUint32(val, tmp)) cfg.width = tmp;
    } else if (key == "height") {
        uint32_t tmp = 0;
        if (ParseUint32(val, tmp)) cfg.height = tmp;
    } else if (key == "fps_num") {
        uint32_t tmp = 0;
        if (ParseUint32(val, tmp)) cfg.fps.numerator = tmp;
    } else if (key == "fps_den") {
        uint32_t tmp = 0;
        if (ParseUint32(val, tmp)) cfg.fps.denominator = tmp;
    } else if (key == "pixel_format" || key == "format") {
        const std::string fmt = ToLowerAscii(val);
        if (fmt == "p010" || fmt == "p010le") cfg.pixelFormat = VirtualPixelFormat::P010;
        else if (fmt == "bgra" || fmt == "bgra8") cfg.pixelFormat = VirtualPixelFormat::BGRA8;
    } else if (key == "ring_buffer_count" || key == "ring_buffers") {
        uint32_t tmp = 0;
        if (ParseUint32(val, tmp)) cfg.ringBufferCount = (tmp < 2u) ? 2u : tmp;
    } else if (key == "hw_latency_ms") {
        double tmp = 0.0;
        if (ParseDouble(val, tmp) && tmp >= 0.0) cfg.hwLatencyMs = tmp;
    } else if (key == "jitter_ms") {
        double tmp = 0.0;
        if (ParseDouble(val, tmp) && tmp >= 0.0) cfg.jitterMs = tmp;
    } else if (key == "drop_every_n") {
        uint64_t tmp = 0;
        if (ParseUint64(val, tmp)) cfg.dropEveryN = tmp;
    } else if (key == "miss_every_n") {
        uint64_t tmp = 0;
        if (ParseUint64(val, tmp)) cfg.missEveryN = tmp;
    } else if (key == "late_every_n") {
        uint64_t tmp = 0;
        if (ParseUint64(val, tmp)) cfg.lateEveryN = tmp;
    } else if (key == "late_delay_ms") {
        double tmp = 0.0;
        if (ParseDouble(val, tmp) && tmp >= 0.0) cfg.lateDelayMs = tmp;
    } else if (key == "format_switch_after_frames") {
        uint64_t tmp = 0;
        if (ParseUint64(val, tmp)) cfg.formatSwitchAfterFrames = tmp;
    } else if (key == "switch_width") {
        uint32_t tmp = 0;
        if (ParseUint32(val, tmp)) cfg.switchWidth = tmp;
    } else if (key == "switch_height") {
        uint32_t tmp = 0;
        if (ParseUint32(val, tmp)) cfg.switchHeight = tmp;
    } else if (key == "switch_fps_num") {
        uint32_t tmp = 0;
        if (ParseUint32(val, tmp)) cfg.switchFps.numerator = tmp;
    } else if (key == "switch_fps_den") {
        uint32_t tmp = 0;
        if (ParseUint32(val, tmp)) cfg.switchFps.denominator = tmp;
    } else if (key == "seed") {
        uint64_t tmp = 0;
        if (ParseUint64(val, tmp)) cfg.seed = tmp;
    }
}

inline void ParseKeyValueText(VirtualCaptureConfig& cfg, const std::string& text) {
    std::string normalized = text;
    for (char& ch : normalized) {
        if (ch == '\r' || ch == ';' || ch == ',' || ch == '{' || ch == '}') ch = '\n';
    }
    std::istringstream iss(normalized);
    std::string line;
    while (std::getline(iss, line)) {
        line = TrimAscii(line);
        if (line.empty() || line.front() == '#' || line.front() == '[') continue;
        const size_t sep = line.find_first_of("=:");
        if (sep == std::string::npos) continue;
        ApplyKeyValue(cfg, line.substr(0, sep), line.substr(sep + 1));
    }
}

} // namespace Detail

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

inline bool LoadVirtualCaptureConfigFromEnv(VirtualCaptureConfig& outConfig) {
    std::wstring envValue;
    if (!ReadEnvVarRaw(VirtualCaptureConfig::kEnvVarName, envValue)) return false;

    VirtualCaptureConfig cfg;
    const bool looksInline =
        (envValue.find(L'=') != std::wstring::npos) || (envValue.front() == L'{');
    if (looksInline) {
        Detail::ParseKeyValueText(cfg, Detail::WideToUtf8(envValue));
    } else {
        std::ifstream file(envValue, std::ios::binary);
        if (!file.is_open()) {
            return false;
        }
        std::ostringstream oss;
        oss << file.rdbuf();
        Detail::ParseKeyValueText(cfg, oss.str());
    }

    if (cfg.ringBufferCount < 2u) cfg.ringBufferCount = 2u;
    if (!IsValidVirtualDimension(cfg.width, cfg.height, cfg.pixelFormat) ||
        !IsValidVirtualRate(cfg.fps) ||
        !IsValidVirtualDimension(cfg.switchWidth, cfg.switchHeight, cfg.pixelFormat) ||
        !IsValidVirtualRate(cfg.switchFps) ||
        !IsValidVirtualCaptureConfig(cfg)) {
        return false;
    }

    cfg.deviceName = EnsureVirtualCaptureTag(cfg.deviceName);
    outConfig = std::move(cfg);
    return true;
}

} } } // namespace Vpv::SoakV3::VirtualCapture
