// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// =========================================================================
// SoakOutputCapture.h — Env-Gated Live Rendered-Output Capture (Soak V3 N4)
// =========================================================================
// Purpose:
//   Strictly test-armed rendered-output frame capture for Soak V3 live stamp
//   verification. Armed ONLY when BOTH process environment variables
//   `VP_VIRTUAL_CAPTURE_CONFIG` and `VP_VPV_SOAK_OUTPUT_CAPTURE_PATH` are
//   set and non-empty. 100% inert (single cached bool check, zero GPU/CPU/IO
//   overhead) for all normal user launches and all other tests.
//
// Binary File Format ("VPVOCAP1", little-endian):
//   [0..23]  SoakCaptureFileHeader (24 bytes):
//              char     magic[8]    = "VPVOCAP1"
//              uint32_t version     = 1
//              uint32_t headerSize  = 24
//              uint64_t qpcFreq     = QueryPerformanceFrequency()
//   Repeated per presented frame:
//            SoakCapturedFrameHeader (72 bytes)
//            uint16_t luma[width * height]  (BT.709 luma in 0..255 or 0..1023)
//
// Thread-Affinity Contract:
//   - Render thread only (StageRenderedBackbuffer in AfterRender BEFORE Present;
//     CommitPresentedFrame in AfterPresent AFTER Present with real swapEndQpc;
//     Release in LvrHostTeardown Stage 1 while d3d11->device is live).
// =========================================================================

#include <atlbase.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <windows.h>

#pragma warning(push)
#pragma warning(disable : 4201 4244 4324)
#include <libplacebo/d3d11.h>
#include <libplacebo/renderer.h>
#include <libplacebo/swapchain.h>
#pragma warning(pop)

#include <DebugLog.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace Vpv { namespace SoakV3 {

// Process-wide session index registry implemented out-of-line in LvrHostTeardown.cpp
// so GPU device recreates and ImplState rebuilds never reset `.gen<N>` to 0.
uint32_t AllocateNextSoakCaptureSession(const std::wstring& baseOutputPath);
void ResetSoakCaptureSessionRegistryForTest(const std::wstring& baseOutputPath);

struct SoakCaptureFileHeader {
    char     magic[8];
    uint32_t version;
    uint32_t headerSize;
    uint64_t qpcFrequency;
};
static_assert(sizeof(SoakCaptureFileHeader) == 24u,
              "SoakCaptureFileHeader must be 24 bytes");

struct SoakCapturedFrameHeader {
    int64_t  presentQpc;
    uint64_t frameGeneration;
    uint64_t sourceSequence;
    uint32_t pathway;     // 0 = vpv, 1 = original
    uint32_t width;       // backbuffer width
    uint32_t height;      // backbuffer height
    float    cropX0;      // target.crop.x0
    float    cropY0;      // target.crop.y0
    float    cropX1;      // target.crop.x1
    float    cropY1;      // target.crop.y1
    uint32_t srcWidth;    // renderImage primary plane width
    uint32_t srcHeight;   // renderImage primary plane height
    uint32_t lumaBits;    // 8 (BGRA8/RGBA8) or 10 (R10G10B10A2/FP16)
    uint32_t lumaBytes;   // width * height * sizeof(uint16_t)
    uint32_t reserved;    // explicit 8-byte alignment padding (0)
};
static_assert(sizeof(SoakCapturedFrameHeader) == 72u,
              "SoakCapturedFrameHeader must be 72 bytes");

class SoakOutputCapture {
public:
    // Derived from 5 s at 60 Hz (300 frames, ~1.16 GiB at 1080p uint16_t luma).
    static constexpr uint32_t kDefaultCaptureSeconds = 5u;
    static constexpr uint32_t kRefCaptureFpsHz = 60u;
    static constexpr uint64_t kRef1080pLumaFrameBytes = 1920ull * 1080ull * sizeof(uint16_t);
    static constexpr uint64_t kMaxCaptureByteBudget = 8ull * 1024ull * 1024ull * 1024ull; // 8 GiB
    static constexpr uint32_t kDefaultMaxFrames = kDefaultCaptureSeconds * kRefCaptureFpsHz;
    static constexpr uint32_t kMaxFramesCeiling =
        static_cast<uint32_t>(kMaxCaptureByteBudget / kRef1080pLumaFrameBytes);
    // Derived minimum free disk headroom: 16 frames of 4K uint16_t luma (~253 MiB), rounded to 256 MiB,
    // or at least 2x current frame bytes for larger rasters.
    static constexpr uint64_t kMinFreeDiskBytes = 256ull * 1024ull * 1024ull;

    SoakOutputCapture() noexcept {
        try {
            wchar_t vcBuf[8] = {};
            const DWORD vcLen = GetEnvironmentVariableW(
                L"VP_VIRTUAL_CAPTURE_CONFIG", vcBuf, static_cast<DWORD>(sizeof(vcBuf) / sizeof(vcBuf[0])));
            if (vcLen == 0u) return;

            const DWORD pathLen = GetEnvironmentVariableW(
                L"VP_VPV_SOAK_OUTPUT_CAPTURE_PATH", nullptr, 0u);
            if (pathLen <= 1u || pathLen > 32768u) return;

            std::wstring path(static_cast<size_t>(pathLen), L'\0');
            const DWORD got = GetEnvironmentVariableW(
                L"VP_VPV_SOAK_OUTPUT_CAPTURE_PATH", &path[0], pathLen);
            if (got == 0u || got >= pathLen) return;
            path.resize(static_cast<size_t>(got));
            if (path.empty()) return;

            m_baseOutputPath = std::move(path);
            m_activeOutputPath = m_baseOutputPath;
            m_maxFrames = kDefaultMaxFrames;

            char maxBuf[32] = {};
            const DWORD maxLen = GetEnvironmentVariableA(
                "VP_VPV_SOAK_OUTPUT_CAPTURE_MAX_FRAMES", maxBuf, static_cast<DWORD>(sizeof(maxBuf)));
            if (maxLen > 0u && maxLen < sizeof(maxBuf)) {
                uint32_t parsed = 0u;
                if (ParseStrictUint32(maxBuf, parsed) && parsed >= 1u) {
                    if (parsed > kMaxFramesCeiling) {
                        parsed = kMaxFramesCeiling;
                    }
                    m_maxFrames = parsed;
                }
            }

            LARGE_INTEGER freq{};
            if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) {
                try {
                    DebugLog::Log(
                        "SoakV3OutputCapture: QueryPerformanceFrequency failed (quad=%lld); NOT armed",
                        static_cast<long long>(freq.QuadPart));
                } catch (...) {}
                m_armed = false;
                return;
            }
            m_qpcFreq = static_cast<uint64_t>(freq.QuadPart);
            m_armed = true;
        } catch (...) {
            m_armed = false;
        }
    }

    ~SoakOutputCapture() noexcept {
        Release();
    }

    SoakOutputCapture(const SoakOutputCapture&) = delete;
    SoakOutputCapture& operator=(const SoakOutputCapture&) = delete;

    bool IsArmed() const noexcept { return m_armed; }

    // Called in AfterRender (strictly AFTER pl_render_image and BEFORE Present) so
    // backbuffer 0 contains the exact pixels rendered for this frame regardless of
    // DXGI swap effect (BITBLT or FLIP_DISCARD).
    void StageRenderedBackbuffer(
        pl_d3d11 d3d11,
        pl_swapchain swapchain,
        IDXGISwapChain1* vpOwnedSwapchain) noexcept
    {
        if (!m_armed || m_framesWritten >= m_maxFrames || m_writeFailed || m_sessionOpenFailed) return;
        m_stagedValid = false;
        if (!d3d11 || !d3d11->device || !d3d11->gpu) {
            if (!m_loggedNullD3d11) {
                m_loggedNullD3d11 = true;
                try {
                    DebugLog::Log("SoakV3OutputCapture: StageRenderedBackbuffer skipped (d3d11/device/gpu null)");
                } catch (...) {}
            }
            ++m_errors;
            return;
        }

        try {
            pl_gpu_flush(d3d11->gpu);

            CComPtr<ID3D11Texture2D> backBuffer;
            if (vpOwnedSwapchain) {
                if (FAILED(vpOwnedSwapchain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) || !backBuffer) {
                    ++m_errors;
                    return;
                }
            } else if (swapchain) {
                CComPtr<IDXGISwapChain> nativeSwapchain;
                nativeSwapchain.Attach(pl_d3d11_swapchain_unwrap(swapchain));
                if (!nativeSwapchain ||
                    FAILED(nativeSwapchain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) ||
                    !backBuffer)
                {
                    ++m_errors;
                    return;
                }
            } else {
                ++m_errors;
                return;
            }

            D3D11_TEXTURE2D_DESC desc{};
            backBuffer->GetDesc(&desc);
            if (!IsSupportedFormat(desc.Format) ||
                desc.SampleDesc.Count != 1u ||
                desc.Width == 0u ||
                desc.Height == 0u)
            {
                ++m_errors;
                return;
            }

            if (!m_stagingTex ||
                m_stagedDesc.Width != desc.Width ||
                m_stagedDesc.Height != desc.Height ||
                m_stagedDesc.Format != desc.Format)
            {
                m_stagingTex.Release();
                D3D11_TEXTURE2D_DESC stagingDesc = desc;
                stagingDesc.Usage = D3D11_USAGE_STAGING;
                stagingDesc.BindFlags = 0;
                stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                stagingDesc.MiscFlags = 0;
                stagingDesc.MipLevels = 1;
                stagingDesc.ArraySize = 1;
                stagingDesc.SampleDesc.Count = 1;
                stagingDesc.SampleDesc.Quality = 0;
                if (FAILED(d3d11->device->CreateTexture2D(&stagingDesc, nullptr, &m_stagingTex)) ||
                    !m_stagingTex)
                {
                    ++m_errors;
                    return;
                }
            }

            CComPtr<ID3D11DeviceContext> context;
            d3d11->device->GetImmediateContext(&context);
            if (!context) {
                ++m_errors;
                return;
            }
            context->CopyResource(m_stagingTex, backBuffer);
            m_stagedDesc = desc;
            m_stagedValid = true;
        } catch (...) {
            m_stagedValid = false;
            ++m_errors;
        }
    }

    // Called in AfterPresent strictly when (rendered && submitted) with the real swapEndQpc.
    void CommitPresentedFrame(
        pl_d3d11 d3d11,
        const pl_frame& renderImage,
        const pl_frame& target,
        uint64_t sourceSequence,
        uint64_t frameGeneration,
        bool originalPathway,
        int64_t swapEndQpc) noexcept
    {
        if (!m_armed) return;
        const bool wasStaged = m_stagedValid;
        m_stagedValid = false;
        if (!wasStaged || !m_stagingTex || !d3d11 || !d3d11->device ||
            m_framesWritten >= m_maxFrames || m_writeFailed || m_sessionOpenFailed) {
            return;
        }

        try {
            const uint32_t w = m_stagedDesc.Width;
            const uint32_t h = m_stagedDesc.Height;
            constexpr uint64_t kMaxLumaBytes = (std::min)(
                static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)()),
                static_cast<uint64_t>((std::numeric_limits<std::streamsize>::max)()));
            constexpr uint64_t kMaxLumaPixels = kMaxLumaBytes / sizeof(uint16_t);
            const uint64_t pixelCount64 = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
            if (w == 0u || h == 0u || pixelCount64 > kMaxLumaPixels) {
                LatchWriteFailure("luma_buffer_overflow");
                return;
            }
            const size_t pixelCount = static_cast<size_t>(pixelCount64);
            const uint64_t lumaBytes64 = pixelCount64 * sizeof(uint16_t);
            const uint64_t expectedFrameBytes =
                static_cast<uint64_t>(sizeof(SoakCapturedFrameHeader)) + lumaBytes64;

            if (!EnsureFileOpen(expectedFrameBytes)) {
                ++m_errors;
                return;
            }

            // M15: Resize m_lumaBuf strictly BEFORE Map() so bad_alloc/exception can never leak a mapped texture.
            m_lumaBuf.resize(pixelCount);

            CComPtr<ID3D11DeviceContext> context;
            d3d11->device->GetImmediateContext(&context);
            if (!context) {
                ++m_errors;
                return;
            }

            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(context->Map(m_stagingTex, 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
                ++m_errors;
                return;
            }
            struct ScopedTextureUnmap {
                ID3D11DeviceContext* ctx = nullptr;
                ID3D11Resource* res = nullptr;
                ~ScopedTextureUnmap() noexcept {
                    if (ctx && res) ctx->Unmap(res, 0);
                }
            } unmapGuard{ context, m_stagingTex };

            const uint64_t bpp = (m_stagedDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8ull : 4ull;
            if (static_cast<uint64_t>(mapped.RowPitch) < static_cast<uint64_t>(w) * bpp) {
                LatchWriteFailure("invalid_row_pitch");
                return;
            }

            const uint32_t lumaBits = (m_stagedDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                       m_stagedDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM)
                ? 8u
                : 10u;

            uint64_t nonFiniteCount = 0u;
            for (uint32_t y = 0u; y < h; ++y) {
                const uint8_t* srcRow =
                    static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
                uint16_t* dstRow = m_lumaBuf.data() + static_cast<size_t>(y) * w;
                ExtractLumaRow(srcRow, dstRow, w, m_stagedDesc.Format, nonFiniteCount);
            }
            if (nonFiniteCount > 0u) {
                m_errors += nonFiniteCount;
                if (!m_loggedNonFinite) {
                    m_loggedNonFinite = true;
                    try {
                        DebugLog::Log(
                            "SoakV3OutputCapture: non-finite FP16 pixel(s) detected (count=%llu); emitted 0",
                            static_cast<unsigned long long>(nonFiniteCount));
                    } catch (...) {}
                }
            }

            uint32_t srcW = 0u;
            uint32_t srcH = 0u;
            if (renderImage.num_planes > 0 && renderImage.planes[0].texture) {
                srcW = static_cast<uint32_t>((std::max)(0, renderImage.planes[0].texture->params.w));
                srcH = static_cast<uint32_t>((std::max)(0, renderImage.planes[0].texture->params.h));
            }
            if (srcW == 0u || srcH == 0u) {
                const double cropW = static_cast<double>(renderImage.crop.x1) - static_cast<double>(renderImage.crop.x0);
                const double cropH = static_cast<double>(renderImage.crop.y1) - static_cast<double>(renderImage.crop.y0);
                constexpr double kMaxU32Double = static_cast<double>((std::numeric_limits<uint32_t>::max)());
                if (std::isfinite(cropW) && cropW > 0.0 && cropW <= kMaxU32Double) {
                    srcW = static_cast<uint32_t>(cropW);
                }
                if (std::isfinite(cropH) && cropH > 0.0 && cropH <= kMaxU32Double) {
                    srcH = static_cast<uint32_t>(cropH);
                }
            }

            SoakCapturedFrameHeader fh{};
            fh.presentQpc = swapEndQpc;
            fh.frameGeneration = frameGeneration;
            fh.sourceSequence = sourceSequence;
            fh.pathway = originalPathway ? 1u : 0u;
            fh.width = w;
            fh.height = h;
            fh.cropX0 = target.crop.x0;
            fh.cropY0 = target.crop.y0;
            fh.cropX1 = target.crop.x1;
            fh.cropY1 = target.crop.y1;
            fh.srcWidth = srcW;
            fh.srcHeight = srcH;
            fh.lumaBits = lumaBits;
            fh.lumaBytes = static_cast<uint32_t>(lumaBytes64);

            m_file.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
            m_file.write(reinterpret_cast<const char*>(m_lumaBuf.data()),
                         static_cast<std::streamsize>(fh.lumaBytes));
            if (!m_file.good()) {
                LatchWriteFailure("frame_write_failed");
                return;
            }
            ++m_framesWritten;
            if ((m_framesWritten % 15u) == 0u) {
                m_file.flush();
                if (!m_file.good()) {
                    LatchWriteFailure("periodic_flush_failed");
                    return;
                }
            }
        } catch (...) {
            ++m_errors;
        }
    }

    void Release() noexcept {
        m_stagedValid = false;
        m_stagingTex.Release();
        m_stagedDesc = {};
        if (m_file.is_open()) {
            try {
                if (!m_writeFailed) {
                    m_file.flush();
                    if (!m_file.good()) {
                        LatchWriteFailure("release_flush_failed");
                    }
                }
                const bool hadPriorWriteFailure = m_writeFailed;
                m_file.close();
                if (!hadPriorWriteFailure && m_file.fail()) {
                    LatchWriteFailure("release_close_failed");
                }
            } catch (...) {
                LatchWriteFailure("release_close_exception");
            }
        }
        if (m_armed && (m_hasActiveSession || m_sessionOpenFailed || m_writeFailed)) {
            m_everLogged = true;
            try {
                const std::wstring logPath =
                    m_activeOutputPath.empty() ? SessionOutputPath(m_sessionIndex) : m_activeOutputPath;
                const std::string utf8Path = WidePathToUtf8(logPath);
                DebugLog::Log(
                    "SoakV3OutputCapture: closed path=%s frames_captured=%llu errors=%llu session=%u",
                    utf8Path.c_str(),
                    static_cast<unsigned long long>(m_framesWritten),
                    static_cast<unsigned long long>(m_errors),
                    m_sessionIndex);
            } catch (...) {}
        } else if (m_armed && !m_everLogged) {
            m_everLogged = true;
            try {
                const std::wstring logPath =
                    m_activeOutputPath.empty() ? SessionOutputPath(m_sessionIndex) : m_activeOutputPath;
                const std::string utf8Path = WidePathToUtf8(logPath);
                DebugLog::Log(
                    "SoakV3OutputCapture: closed (no_session) path=%s frames_captured=%llu errors=%llu session=%u",
                    utf8Path.c_str(),
                    static_cast<unsigned long long>(m_framesWritten),
                    static_cast<unsigned long long>(m_errors),
                    m_sessionIndex);
            } catch (...) {}
        }
        if (m_hasActiveSession || m_sessionOpenFailed || m_writeFailed) {
            m_activeOutputPath.clear();
            m_framesWritten = 0ull;
            m_errors = 0ull;
            m_hasActiveSession = false;
            m_sessionOpenFailed = false;
            m_writeFailed = false;
            m_loggedNullD3d11 = false;
            m_loggedNonFinite = false;
        }
        m_lumaBuf.clear();
        m_lumaBuf.shrink_to_fit();
    }

private:
    static bool IsSupportedFormat(DXGI_FORMAT fmt) noexcept {
        return fmt == DXGI_FORMAT_R10G10B10A2_UNORM ||
               fmt == DXGI_FORMAT_B8G8R8A8_UNORM ||
               fmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
               fmt == DXGI_FORMAT_R16G16B16A16_FLOAT;
    }

    static float HalfToFloat(uint16_t h) noexcept {
        const uint32_t sign = (static_cast<uint32_t>(h & 0x8000u)) << 16;
        uint32_t exp = (h >> 10) & 0x1Fu;
        uint32_t mant = h & 0x03FFu;
        uint32_t bits = 0u;
        if (exp == 0u) {
            if (mant == 0u) {
                bits = sign;
            } else {
                exp = 127u - 14u;
                while ((mant & 0x0400u) == 0u) {
                    mant <<= 1;
                    --exp;
                }
                mant &= 0x03FFu;
                bits = sign | (exp << 23) | (mant << 13);
            }
        } else if (exp == 31u) {
            bits = sign | 0x7F800000u | (mant << 13);
        } else {
            bits = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
        }
        float out = 0.0f;
        std::memcpy(&out, &bits, sizeof(out));
        return out;
    }

    static bool ParseStrictUint32(const char* raw, uint32_t& out) noexcept {
        if (!raw) return false;
        while (*raw == ' ' || *raw == '\t' || *raw == '\r' || *raw == '\n') ++raw;
        if (*raw == '\0' || *raw == '-' || *raw == '+') return false;
        for (const char* p = raw; *p != '\0'; ++p) {
            if (*p < '0' || *p > '9') return false;
        }
        errno = 0;
        char* endPtr = nullptr;
        const unsigned long long v = std::strtoull(raw, &endPtr, 10);
        if (errno != 0 || endPtr == raw || *endPtr != '\0' ||
            v > static_cast<unsigned long long>((std::numeric_limits<uint32_t>::max)())) {
            return false;
        }
        out = static_cast<uint32_t>(v);
        return true;
    }

    static void ExtractLumaRow(
        const uint8_t* srcRow,
        uint16_t* dstRow,
        uint32_t w,
        DXGI_FORMAT fmt,
        uint64_t& nonFiniteErrors) noexcept
    {
        // ITU-R BT.709 luma weights (exact standard coefficients).
        constexpr double kWr = 0.2126;
        constexpr double kWg = 0.7152;
        constexpr double kWb = 0.0722;

        if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
            const uint32_t* px = reinterpret_cast<const uint32_t*>(srcRow);
            for (uint32_t x = 0u; x < w; ++x) {
                const uint32_t v = px[x];
                const double r = static_cast<double>(v & 0x3FFu);
                const double g = static_cast<double>((v >> 10) & 0x3FFu);
                const double b = static_cast<double>((v >> 20) & 0x3FFu);
                const long y = std::lround(kWr * r + kWg * g + kWb * b);
                dstRow[x] = static_cast<uint16_t>((std::max)(0L, (std::min)(1023L, y)));
            }
            return;
        }
        if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM) {
            for (uint32_t x = 0u; x < w; ++x) {
                const double b = static_cast<double>(srcRow[x * 4u + 0u]);
                const double g = static_cast<double>(srcRow[x * 4u + 1u]);
                const double r = static_cast<double>(srcRow[x * 4u + 2u]);
                const long y = std::lround(kWr * r + kWg * g + kWb * b);
                dstRow[x] = static_cast<uint16_t>((std::max)(0L, (std::min)(255L, y)));
            }
            return;
        }
        if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM) {
            for (uint32_t x = 0u; x < w; ++x) {
                const double r = static_cast<double>(srcRow[x * 4u + 0u]);
                const double g = static_cast<double>(srcRow[x * 4u + 1u]);
                const double b = static_cast<double>(srcRow[x * 4u + 2u]);
                const long y = std::lround(kWr * r + kWg * g + kWb * b);
                dstRow[x] = static_cast<uint16_t>((std::max)(0L, (std::min)(255L, y)));
            }
            return;
        }
        // DXGI_FORMAT_R16G16B16A16_FLOAT (scRGB: linear 1.0 = 80 nits):
        // M13: Reject NaN/±Inf explicitly (emit 0, increment nonFiniteErrors) so NaN is never
        // clamped to 1023 peak white.
        // BH2 #3: Encode extended-range BT.709 linear luminance via SMPTE ST 2084 PQ OETF
        // instead of clamping linear RGB at 1.0 so HDR PQ stamps (e.g. 151 nits = 1.888 linear)
        // and mix_alpha=0.30 blends (1.331 linear) stay cleanly separated instead of saturating to 1023.
        constexpr double kScRgbRefNits = 80.0;
        constexpr double kPqMaxNits = 10000.0;
        constexpr double kPqM1 = 2610.0 / 16384.0;
        constexpr double kPqM2 = (2523.0 / 4096.0) * 128.0;
        constexpr double kPqC1 = 3424.0 / 4096.0;
        constexpr double kPqC2 = (2413.0 / 4096.0) * 32.0;
        constexpr double kPqC3 = (2392.0 / 4096.0) * 32.0;
        const uint16_t* px = reinterpret_cast<const uint16_t*>(srcRow);
        for (uint32_t x = 0u; x < w; ++x) {
            const float fr = HalfToFloat(px[x * 4u + 0u]);
            const float fg = HalfToFloat(px[x * 4u + 1u]);
            const float fb = HalfToFloat(px[x * 4u + 2u]);
            if (!std::isfinite(fr) || !std::isfinite(fg) || !std::isfinite(fb)) {
                ++nonFiniteErrors;
                dstRow[x] = 0u;
                continue;
            }
            const double yLinear = kWr * static_cast<double>(fr) +
                                   kWg * static_cast<double>(fg) +
                                   kWb * static_cast<double>(fb);
            const double yNorm = (std::max)(0.0, (std::min)(1.0, (yLinear * kScRgbRefNits) / kPqMaxNits));
            const double p = std::pow(yNorm, kPqM1);
            const double pq = std::pow((kPqC1 + kPqC2 * p) / (1.0 + kPqC3 * p), kPqM2);
            const long y = std::lround(pq * 1023.0);
            dstRow[x] = static_cast<uint16_t>((std::max)(0L, (std::min)(1023L, y)));
        }
    }

    void LatchWriteFailure(const char* reason) noexcept {
        ++m_errors;
        if (m_writeFailed) return;
        m_writeFailed = true;
        try {
            DebugLog::Log(
                "SoakV3OutputCapture: write_failed path=%s session=%u reason=%s",
                WidePathToUtf8(m_activeOutputPath).c_str(),
                m_sessionIndex,
                reason ? reason : "unknown");
        } catch (...) {}
    }

    static std::wstring ParentDirectoryOf(const std::wstring& path) {
        const size_t pos = path.find_last_of(L"\\/");
        if (pos == std::wstring::npos) return L".";
        if (pos == 2u && path[1] == L':') return path.substr(0u, 3u);
        return path.substr(0u, pos);
    }

    // Session 0 uses baseOutputPath verbatim for backward compatibility with single-session
    // readers; subsequent GPU sessions on the same ImplState use `<baseOutputPath>.gen<N>`.
    std::wstring SessionOutputPath(uint32_t sessionIndex) const {
        return (sessionIndex == 0u)
            ? m_baseOutputPath
            : (m_baseOutputPath + L".gen" + std::to_wstring(sessionIndex));
    }

    static std::string WidePathToUtf8(const std::wstring& path) {
        if (path.empty()) return {};
        const int n = WideCharToMultiByte(
            CP_UTF8, 0, path.c_str(), static_cast<int>(path.size()),
            nullptr, 0, nullptr, nullptr);
        if (n <= 0) return {};
        std::string utf8(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(
            CP_UTF8, 0, path.c_str(), static_cast<int>(path.size()),
            &utf8[0], n, nullptr, nullptr);
        return utf8;
    }

    bool EnsureFileOpen(uint64_t expectedFrameBytes) {
        if (m_file.is_open()) return true;
        if (m_sessionOpenFailed) return false;

        // M14: Check free disk headroom BEFORE creating/opening the output capture file.
        const uint64_t requiredFree = (std::max)(kMinFreeDiskBytes, expectedFrameBytes * 2ull);
        const std::wstring parentDir = ParentDirectoryOf(m_baseOutputPath);
        ULARGE_INTEGER freeBytes{};
        if (!GetDiskFreeSpaceExW(parentDir.c_str(), &freeBytes, nullptr, nullptr)) {
            m_sessionOpenFailed = true;
            try {
                DebugLog::Log(
                    "SoakV3OutputCapture: open_failed path=%s reason=disk_free_query_failed win32_error=%lu",
                    WidePathToUtf8(m_baseOutputPath).c_str(),
                    static_cast<unsigned long>(GetLastError()));
            } catch (...) {}
            return false;
        }
        if (freeBytes.QuadPart < requiredFree) {
            m_sessionOpenFailed = true;
            try {
                DebugLog::Log(
                    "SoakV3OutputCapture: open_failed path=%s reason=insufficient_disk_space "
                    "free_bytes=%llu required_bytes=%llu",
                    WidePathToUtf8(m_baseOutputPath).c_str(),
                    static_cast<unsigned long long>(freeBytes.QuadPart),
                    static_cast<unsigned long long>(requiredFree));
            } catch (...) {}
            return false;
        }

        // M4 + F2-03: Allocate session index from module registry and atomically reserve an unused
        // filename slot via CREATE_NEW so multiple DLLs in the same process or stale files on disk
        // can never silently clobber an existing capture file.
        // Bounded probe ceiling (independent of frame-budget constants) so a broken directory or
        // hundreds of stale files fail fast with an explicit diagnostic instead of looping thousands of times.
        constexpr uint32_t kMaxSessionSlotProbes = 256u;
        bool reservedSlot = false;
        for (uint32_t probe = 0u; probe < kMaxSessionSlotProbes; ++probe) {
            const uint32_t candidateIndex = AllocateNextSoakCaptureSession(m_baseOutputPath);
            const std::wstring candidatePath = SessionOutputPath(candidateIndex);
            HANDLE h = CreateFileW(
                candidatePath.c_str(),
                GENERIC_WRITE,
                FILE_SHARE_READ,
                nullptr,
                CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
                m_sessionIndex = candidateIndex;
                m_activeOutputPath = candidatePath;
                reservedSlot = true;
                break;
            }
            const DWORD createErr = GetLastError();
            if (createErr == ERROR_FILE_EXISTS || createErr == ERROR_ALREADY_EXISTS) {
                continue;
            }
            m_sessionIndex = candidateIndex;
            m_activeOutputPath = candidatePath;
            m_sessionOpenFailed = true;
            try {
                DebugLog::Log(
                    "SoakV3OutputCapture: open_failed path=%s session=%u reason=slot_reserve_failed win32_error=%lu",
                    WidePathToUtf8(m_activeOutputPath).c_str(),
                    m_sessionIndex,
                    static_cast<unsigned long>(createErr));
            } catch (...) {}
            return false;
        }
        if (!reservedSlot) {
            m_sessionOpenFailed = true;
            try {
                DebugLog::Log(
                    "SoakV3OutputCapture: open_failed path=%s reason=no_free_session_slot probes=%u",
                    WidePathToUtf8(m_baseOutputPath).c_str(),
                    kMaxSessionSlotProbes);
            } catch (...) {}
            return false;
        }

        errno = 0;
        SetLastError(0);
        m_file.open(m_activeOutputPath, std::ios::binary | std::ios::trunc);
        if (!m_file.is_open()) {
            const DWORD win32Err = GetLastError();
            const int cErrno = errno;
            DeleteFileW(m_activeOutputPath.c_str());
            m_sessionOpenFailed = true;
            try {
                DebugLog::Log(
                    "SoakV3OutputCapture: open_failed path=%s session=%u win32_error=%lu errno=%d",
                    WidePathToUtf8(m_activeOutputPath).c_str(),
                    m_sessionIndex,
                    static_cast<unsigned long>(win32Err),
                    cErrno);
            } catch (...) {}
            return false;
        }
        SoakCaptureFileHeader hdr{};
        std::memcpy(hdr.magic, "VPVOCAP1", 8u);
        hdr.version = 1u;
        hdr.headerSize = sizeof(SoakCaptureFileHeader);
        hdr.qpcFrequency = m_qpcFreq;
        m_file.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        m_file.flush();
        if (!m_file.good()) {
            m_sessionOpenFailed = true;
            try {
                m_file.close();
                DeleteFileW(m_activeOutputPath.c_str());
                DebugLog::Log(
                    "SoakV3OutputCapture: open_failed path=%s session=%u reason=header_write_failed",
                    WidePathToUtf8(m_activeOutputPath).c_str(),
                    m_sessionIndex);
            } catch (...) {}
            return false;
        }
        // M14: Mark session active strictly AFTER header write + flush succeed.
        m_hasActiveSession = true;
        try {
            DebugLog::Log(
                "SoakV3OutputCapture: opened path=%s session=%u",
                WidePathToUtf8(m_activeOutputPath).c_str(),
                m_sessionIndex);
        } catch (...) {}
        return true;
    }

    bool m_armed = false;
    bool m_stagedValid = false;
    bool m_hasActiveSession = false;
    bool m_sessionOpenFailed = false;
    bool m_writeFailed = false;
    bool m_loggedNullD3d11 = false;
    bool m_loggedNonFinite = false;
    bool m_everLogged = false;
    uint32_t m_sessionIndex = 0u;
    std::wstring m_baseOutputPath;
    std::wstring m_activeOutputPath;
    uint32_t m_maxFrames = kDefaultMaxFrames;
    uint64_t m_qpcFreq = 1ull;
    uint64_t m_framesWritten = 0ull;
    uint64_t m_errors = 0ull;
    D3D11_TEXTURE2D_DESC m_stagedDesc{};
    CComPtr<ID3D11Texture2D> m_stagingTex;
    std::vector<uint16_t> m_lumaBuf;
    std::ofstream m_file;
};

} } // namespace Vpv::SoakV3
