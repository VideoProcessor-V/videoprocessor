// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "../include/DjBaseGpuPipeline.h"

#ifndef NOMINMAX
#define NOMINMAX
#include <windows.h>
#endif
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <limits>
#include <sstream>
#include <utility>
#include <vector>

namespace VpV::DejudderBaseGpu {

using Microsoft::WRL::ComPtr;

const char* GpuPassName(GpuPassId id) {
    switch (id) {
    case GpuPassId::A1_MotionIn:        return "A1_MotionIn";
    case GpuPassId::A1_HalfFrame:       return "A1_HalfFrame";
    case GpuPassId::A2_BgMotionCalm:    return "A2_BgMotionCalm";
    case GpuPassId::A2_BgMotionFill:    return "A2_BgMotionFill";
    case GpuPassId::A3_PrefilterLuma:   return "A3_PrefilterLuma";
    case GpuPassId::A3_PrefilterChroma: return "A3_PrefilterChroma";
    case GpuPassId::A4_OutlinePull:     return "A4_OutlinePull";
    case GpuPassId::A4_WoAssemble:      return "A4_WoAssemble";
    case GpuPassId::A4_RimPrep:         return "A4_RimPrep";
    case GpuPassId::A5_BlackBarUpdate:  return "A5_BlackBarUpdate";
    case GpuPassId::B0_PassthroughCopy: return "B0_PassthroughCopy";
    case GpuPassId::B1_BgAgree:         return "B1_BgAgree";
    case GpuPassId::B1_BgAssemble:      return "B1_BgAssemble";
    case GpuPassId::B1_BgHoleFill:      return "B1_BgHoleFill";
    case GpuPassId::B1_BgFetch:         return "B1_BgFetch";
    case GpuPassId::B2_PasteB:          return "B2_PasteB";
    case GpuPassId::B3_PasteA:          return "B3_PasteA";
    case GpuPassId::B3_Opt4Opt3:        return "B3_Opt4Opt3";
    case GpuPassId::B4_BarClampLock:    return "B4_BarClampLock";
    case GpuPassId::B4_TelemetryReduce: return "B4_TelemetryReduce";
    case GpuPassId::CornerLabelOverlay: return "CornerLabelOverlay";
    default:                            return "Unknown";
    }
}

int GpuPassStation(GpuPassId id) {
    switch (id) {
    case GpuPassId::A1_HalfFrame:
    case GpuPassId::B0_PassthroughCopy:
        return 1;
    case GpuPassId::A1_MotionIn:
        return 2;
    case GpuPassId::A2_BgMotionCalm:
    case GpuPassId::A2_BgMotionFill:
    case GpuPassId::B1_BgAgree:
    case GpuPassId::B1_BgAssemble:
    case GpuPassId::B1_BgHoleFill:
    case GpuPassId::B1_BgFetch:
        return 5;
    case GpuPassId::A3_PrefilterLuma:
    case GpuPassId::A3_PrefilterChroma:
    case GpuPassId::A4_OutlinePull:
    case GpuPassId::A4_WoAssemble:
    case GpuPassId::A4_RimPrep:
    case GpuPassId::B2_PasteB:
    case GpuPassId::B3_PasteA:
    case GpuPassId::B3_Opt4Opt3:
        return 6;
    case GpuPassId::A5_BlackBarUpdate:
    case GpuPassId::B4_BarClampLock:
    case GpuPassId::B4_TelemetryReduce:
    case GpuPassId::CornerLabelOverlay:
        return 7;
    default:
        return 0;
    }
}

namespace {

constexpr size_t kPassCount = static_cast<size_t>(GpuPassId::Count);
constexpr uint32_t kMaxIndex23 = (1u << 23);

struct Tex2DRes {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    uint32_t w = 0;
    uint32_t h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    uint64_t bytes = 0;

    void Reset() {
        uav.Reset();
        srv.Reset();
        tex.Reset();
        w = h = 0;
        fmt = DXGI_FORMAT_UNKNOWN;
        bytes = 0;
    }
};

struct BufRes {
    ComPtr<ID3D11Buffer> buf;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    uint64_t bytes = 0;

    void Reset() {
        uav.Reset();
        srv.Reset();
        buf.Reset();
        bytes = 0;
    }
};

uint32_t BytesPerTexel(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16u;
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R32G32_FLOAT:       return 8u;
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:           return 4u;
    case DXGI_FORMAT_R16_UNORM:          return 2u;
    case DXGI_FORMAT_R8_UINT:            return 1u;
    default:                             return 0u;
    }
}

uint32_t DivUp(uint32_t n, uint32_t d) {
    return (n + d - 1u) / d;
}

std::wstring ToWide(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

std::string WideDescToUtf8(const wchar_t* wstr) {
    if (!wstr || wstr[0] == L'\0') {
        return "Unknown";
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        std::string fallback;
        for (const wchar_t* p = wstr; *p != L'\0'; ++p) {
            fallback.push_back((*p < 128) ? static_cast<char>(*p) : '?');
        }
        return fallback.empty() ? "Unknown" : fallback;
    }
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, &out[0], needed, nullptr, nullptr);
    return out;
}

std::string QueryDeviceAdapterName(ID3D11Device* dev) {
    if (!dev) {
        return "Unknown";
    }
    ComPtr<IDXGIDevice> dxgiDev;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(dxgiDev.GetAddressOf()))) || !dxgiDev) {
        return "Unknown";
    }
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDev->GetAdapter(adapter.GetAddressOf())) || !adapter) {
        return "Unknown";
    }
    ComPtr<IDXGIAdapter1> adapter1;
    if (SUCCEEDED(adapter.As(&adapter1)) && adapter1) {
        DXGI_ADAPTER_DESC1 desc1{};
        if (SUCCEEDED(adapter1->GetDesc1(&desc1))) {
            return WideDescToUtf8(desc1.Description);
        }
    }
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(adapter->GetDesc(&desc))) {
        return WideDescToUtf8(desc.Description);
    }
    return "Unknown";
}

std::vector<ComPtr<IDXGIAdapter1>> EnumerateHighPerfHardwareAdapters() {
    std::vector<ComPtr<IDXGIAdapter1>> out;
    std::vector<LUID> seenLuids;
    auto hasLuid = [&](const LUID& luid) -> bool {
        for (const LUID& s : seenLuids) {
            if (s.LowPart == luid.LowPart && s.HighPart == luid.HighPart) {
                return true;
            }
        }
        return false;
    };

    ComPtr<IDXGIFactory1> factory1;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory1.GetAddressOf()))) || !factory1) {
        return out;
    }

    // Prefer DXGI 1.6 high-performance GPU enumeration (selects discrete dGPU over iGPU).
    ComPtr<IDXGIFactory6> factory6;
    if (SUCCEEDED(factory1.As(&factory6)) && factory6) {
        for (UINT idx = 0; ; ++idx) {
            ComPtr<IDXGIAdapter1> cand;
            const HRESULT hr = factory6->EnumAdapterByGpuPreference(
                idx,
                DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                IID_PPV_ARGS(cand.GetAddressOf()));
            if (hr == DXGI_ERROR_NOT_FOUND || FAILED(hr) || !cand) {
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(cand->GetDesc1(&desc))) {
                continue;
            }
            if ((desc.Flags & (DXGI_ADAPTER_FLAG_SOFTWARE | DXGI_ADAPTER_FLAG_REMOTE)) != 0u
                || (desc.VendorId == 0x1414u && desc.DeviceId == 0x008cu)) {
                continue;
            }
            if (hasLuid(desc.AdapterLuid)) {
                continue;
            }
            seenLuids.push_back(desc.AdapterLuid);
            out.push_back(std::move(cand));
        }
    }

    // Fallback: enumerate all non-software adapters sorted descending by DedicatedVideoMemory.
    if (out.empty()) {
        struct AdapterEntry {
            ComPtr<IDXGIAdapter1> adapter;
            SIZE_T dedicatedVram = 0;
        };
        std::vector<AdapterEntry> fallback;
        for (UINT idx = 0; ; ++idx) {
            ComPtr<IDXGIAdapter1> cand;
            const HRESULT hr = factory1->EnumAdapters1(idx, cand.GetAddressOf());
            if (hr == DXGI_ERROR_NOT_FOUND || FAILED(hr) || !cand) {
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(cand->GetDesc1(&desc))) {
                continue;
            }
            if ((desc.Flags & (DXGI_ADAPTER_FLAG_SOFTWARE | DXGI_ADAPTER_FLAG_REMOTE)) != 0u
                || (desc.VendorId == 0x1414u && desc.DeviceId == 0x008cu)) {
                continue;
            }
            if (hasLuid(desc.AdapterLuid)) {
                continue;
            }
            seenLuids.push_back(desc.AdapterLuid);
            fallback.push_back({ std::move(cand), desc.DedicatedVideoMemory });
        }
        std::stable_sort(fallback.begin(), fallback.end(), [](const AdapterEntry& a, const AdapterEntry& b) {
            return a.dedicatedVram > b.dedicatedVram;
        });
        out.reserve(fallback.size());
        for (auto& e : fallback) {
            out.push_back(std::move(e.adapter));
        }
    }
    return out;
}

bool ValidateDjTensorView(
    const DjPackTensorView* tv,
    const char* name,
    uint32_t expected_fmt,
    uint32_t expected_w,
    uint32_t expected_h,
    std::string* out_error) {
    if (!tv) {
        if (out_error) {
            *out_error = std::string("Missing tensor: ") + name;
        }
        return false;
    }
    if (!tv->raw_bytes) {
        if (out_error) {
            *out_error = std::string("Null raw_bytes pointer on tensor: ") + name;
        }
        return false;
    }
    if (tv->dxgi_format != expected_fmt || tv->width != expected_w || tv->height != expected_h) {
        if (out_error) {
            std::ostringstream ss;
            ss << "Tensor '" << name << "' format/dims mismatch: got fmt=" << tv->dxgi_format
               << " (" << tv->width << "x" << tv->height << "), want fmt=" << expected_fmt
               << " (" << expected_w << "x" << expected_h << ")";
            *out_error = ss.str();
        }
        return false;
    }
    if (expected_w == 0u || expected_h == 0u) {
        if (out_error) {
            *out_error = std::string("Zero expected dimensions on tensor: ") + name;
        }
        return false;
    }
    const uint32_t bpp = BytesPerTexelForDjFormat(expected_fmt);
    const uint64_t minPitch = static_cast<uint64_t>(expected_w) * static_cast<uint64_t>(bpp);
    const uint64_t rowPitch = static_cast<uint64_t>(tv->row_pitch);
    if (bpp == 0u || rowPitch < minPitch) {
        if (out_error) {
            std::ostringstream ss;
            ss << "Tensor '" << name << "' row_pitch insufficient: got " << tv->row_pitch
               << ", want >= " << minPitch;
            *out_error = ss.str();
        }
        return false;
    }
    const uint64_t rowsMinus1 = static_cast<uint64_t>(expected_h - 1u);
    if (rowsMinus1 > 0u && rowPitch > (std::numeric_limits<uint64_t>::max() - minPitch) / rowsMinus1) {
        if (out_error) {
            *out_error = std::string("Tensor byte span overflows uint64 on tensor: ") + name;
        }
        return false;
    }
    const uint64_t requiredBytes = rowPitch * rowsMinus1 + minPitch;
    if (static_cast<uint64_t>(tv->byte_size) < requiredBytes) {
        if (out_error) {
            std::ostringstream ss;
            ss << "Tensor '" << name << "' byte_size insufficient: got " << tv->byte_size
               << ", want >= " << requiredBytes;
            *out_error = ss.str();
        }
        return false;
    }
    return true;
}

// Constant buffer structs matching HLSL cbuffers (16-byte aligned).
struct alignas(16) CbStation1 {
    uint32_t W4, H4, W, H;
};
static_assert(sizeof(CbStation1) == 16, "CbStation1 must be 16 bytes (1x 16-byte vector)");

struct alignas(16) CbStation2 {
    uint32_t WC, HC, W, H;
    uint32_t mirrorSwap, hasCamFwd, hasCamBwd, pad0;
};
static_assert(sizeof(CbStation2) == 32, "CbStation2 must be 32 bytes (2x 16-byte vectors)");

struct alignas(16) CbBgMotion {
    uint32_t W, H, DstW, DstH;
    uint32_t side, blurRadius;
    float sigma, apart;
    float least, weightEps;
    uint32_t blurWeightOnly, hasRepaired;
};
static_assert(sizeof(CbBgMotion) == 48, "CbBgMotion must be 48 bytes (3x 16-byte vectors)");

struct alignas(16) CbBgFetch {
    uint32_t W4, H4, W, H;
    float sEff, scMax;
    uint32_t availMask, skipA;
    uint32_t useAgree, useCoveredBg, partPixelLuma, prefilterMask;
    uint32_t tilesX, tilesY, writeP4, pad1;
};
static_assert(sizeof(CbBgFetch) == 64, "CbBgFetch must be 64 bytes (4x 16-byte vectors)");
static_assert(offsetof(CbBgFetch, writeP4) == 56, "CbBgFetch::writeP4 offset mismatch vs HLSL gWriteP4");

struct alignas(16) CbPrefilter {
    uint32_t W, H, pad0, pad1;
};
static_assert(sizeof(CbPrefilter) == 16, "CbPrefilter must be 16 bytes (1x 16-byte vector)");

struct alignas(16) CbCutPrep {
    uint32_t W4, H4, W, H;
    int32_t radius;
    float sc, opt5Scale, alongWd;
    uint32_t useOpt5, useSoftShare, replicatePad, selectStage;
    float rangeLo, rangeHi, pad0, pad1;
};
static_assert(sizeof(CbCutPrep) == 64, "CbCutPrep must be 64 bytes (4x 16-byte vectors)");

struct alignas(16) CbDraw {
    uint32_t W4, H4, W, H;
    float sEff;
    uint32_t useSoftShare, useOpt5, useKeep;
    uint32_t partPixelLuma, hasPrefilterA, hasPrefilterB, hasWo;
    uint32_t opt4Hold, waterMode, writeP4, pad1;
};
static_assert(sizeof(CbDraw) == 64, "CbDraw must be 64 bytes (4x 16-byte vectors)");
static_assert(offsetof(CbDraw, writeP4) == 56, "CbDraw::writeP4 offset mismatch vs HLSL gWriteP4");

struct alignas(16) CbStation7 {
    uint32_t W4, H4, W, H;
    uint32_t useOpt2, hasL12Bar, availMask, hasAgreeBad;
    int32_t barBox4[4];
    uint32_t useRepaired, repValidMask, cellTrustMask, waterHoldFilm;
    uint32_t WC, HC, repHasUnMarkMask, doubtValidMask;
    uint32_t writeP4, pad7_0, pad7_1, pad7_2;
};
static_assert(sizeof(CbStation7) == 96, "CbStation7 must be 96 bytes (6x 16-byte vectors)");
static_assert(offsetof(CbStation7, doubtValidMask) == 76, "CbStation7::doubtValidMask offset mismatch vs HLSL gDoubtValidMask");
static_assert(offsetof(CbStation7, writeP4) == 80, "CbStation7::writeP4 offset mismatch vs HLSL gWriteP4");

struct alignas(16) CbCornerLabel {
    uint32_t W4, H4, boxW, boxH;
    uint32_t charCount, scale, pad0, pad1;
    uint32_t chars[16];
};
static_assert(sizeof(CbCornerLabel) == 96, "CbCornerLabel must be 96 bytes (6x 16-byte vectors)");

} // namespace

struct DjBaseGpuPipeline::Impl {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    bool owns_device = false;
    std::string shader_dir;
    std::string adapter_name;
    std::string adapter_fallback_warnings;

    bool initialized = false;
    bool configured = false;
    uint32_t W4 = 0, H4 = 0, W = 0, H = 0, WC = 0, HC = 0;
    uint32_t tilesX = 0, tilesY = 0;
    DjBaseSwitches sw{};
    VramBudgetBreakdown vram{};

    // Sampler & shared constant buffer (single b0 slot -> zero risk of 14-CBV overflow).
    ComPtr<ID3D11SamplerState> linearClampSampler;
    ComPtr<ID3D11Buffer> cbGeneric;

    // Compiled compute shaders (55 compiled entry points; CSPackMotionCells in Station2_MotionIn.hlsl is unused).
    ComPtr<ID3D11ComputeShader> csBuildHalfFrame;
    ComPtr<ID3D11ComputeShader> csPassthroughCopy;
    ComPtr<ID3D11ComputeShader> csUpsampleCameraHalf;
    ComPtr<ID3D11ComputeShader> csBgInitResidual;
    ComPtr<ID3D11ComputeShader> csWeightedBlurH;
    ComPtr<ID3D11ComputeShader> csWeightedBlurV;
    ComPtr<ID3D11ComputeShader> csCalmOutlierUpdate;
    ComPtr<ID3D11ComputeShader> csPyramidInit;
    ComPtr<ID3D11ComputeShader> csPyramidDown;
    ComPtr<ID3D11ComputeShader> csPyramidBase;
    ComPtr<ID3D11ComputeShader> csPyramidUp;
    ComPtr<ID3D11ComputeShader> csBgComposeFinal;
    ComPtr<ID3D11ComputeShader> csSoft3Half;
    ComPtr<ID3D11ComputeShader> csBgAgreeSamples;
    ComPtr<ID3D11ComputeShader> csBgAgreeVote;
    ComPtr<ID3D11ComputeShader> csBgAssemble;
    ComPtr<ID3D11ComputeShader> csBgHoleFill;
    ComPtr<ID3D11ComputeShader> csBgFetchLuma;
    ComPtr<ID3D11ComputeShader> csBgFetchChroma;
    ComPtr<ID3D11ComputeShader> csPrefilterLumaH;
    ComPtr<ID3D11ComputeShader> csPrefilterLumaV;
    ComPtr<ID3D11ComputeShader> csPrefilterChromaH;
    ComPtr<ID3D11ComputeShader> csPrefilterChromaV;
    ComPtr<ID3D11ComputeShader> csPullMorph;
    ComPtr<ID3D11ComputeShader> csPullBoxH;
    ComPtr<ID3D11ComputeShader> csPullBoxVAndProject;
    ComPtr<ID3D11ComputeShader> csAlongStep;
    ComPtr<ID3D11ComputeShader> csPullFinalize;
    ComPtr<ID3D11ComputeShader> csCopyFg4Direct;
    ComPtr<ID3D11ComputeShader> csExtractPullFields;
    ComPtr<ID3D11ComputeShader> csBoxAvgH;
    ComPtr<ID3D11ComputeShader> csBoxAvgV;
    ComPtr<ID3D11ComputeShader> csDilateScalar1;
    ComPtr<ID3D11ComputeShader> csRimInitFgAndSpeed;
    ComPtr<ID3D11ComputeShader> csRimSelectG;
    ComPtr<ID3D11ComputeShader> csRimHalfMasksAndTcInit;
    ComPtr<ID3D11ComputeShader> csRimTcFallback;
    ComPtr<ID3D11ComputeShader> csRimThinDilate;
    ComPtr<ID3D11ComputeShader> csRimEstInit;
    ComPtr<ID3D11ComputeShader> csRimAlphaFinalize;
    ComPtr<ID3D11ComputeShader> csInitFgBounds4K;
    ComPtr<ID3D11ComputeShader> csInitFgBoundsHalfUV;
    ComPtr<ID3D11ComputeShader> csPoolMaxH;
    ComPtr<ID3D11ComputeShader> csPoolMaxV;
    ComPtr<ID3D11ComputeShader> csSelectCascadedBounds;
    ComPtr<ID3D11ComputeShader> csPasteBLuma;
    ComPtr<ID3D11ComputeShader> csPasteBChroma;
    ComPtr<ID3D11ComputeShader> csPasteALuma;
    ComPtr<ID3D11ComputeShader> csPasteAChroma;
    ComPtr<ID3D11ComputeShader> csApplyOpt4MaskAndHold;
    ComPtr<ID3D11ComputeShader> csApplyOpt3Water;
    ComPtr<ID3D11ComputeShader> csBarClampLockLuma;
    ComPtr<ID3D11ComputeShader> csBarClampLockChroma;
    ComPtr<ID3D11ComputeShader> csReduceUnsureCounters;
    ComPtr<ID3D11ComputeShader> csDrawCornerLabel;

    // 4-slot persistent rings (Design C Section 4).
    std::array<Tex2DRes, 4> srcY;
    std::array<Tex2DRes, 4> srcUV;
    std::array<Tex2DRes, 4> halfYuv;
    std::array<Tex2DRes, 4> softHalfYuv;
    std::array<Tex2DRes, 4> preY;
    std::array<Tex2DRes, 4> preUV;
    std::array<bool, 4> preValid{ false, false, false, false };
    std::array<Tex2DRes, 4> cellF;
    std::array<Tex2DRes, 4> cellG;
    std::array<Tex2DRes, 4> cellCam;
    std::array<bool, 4> cellValid{ false, false, false, false };
    std::array<bool, 4> cellFValid{ false, false, false, false };
    std::array<bool, 4> cellGValid{ false, false, false, false };
    std::array<bool, 2> djPackWaWbValid{ false, false };
    std::array<std::array<bool, 2>, 2> packHasRepSide{ { { false, false }, { false, false } } };
    std::array<Tex2DRes, 4> fgZoneUn;
    std::array<Tex2DRes, 4> doubtFlags;
    std::array<bool, 4> doubtFlagsValid{ false, false, false, false };
    std::array<Tex2DRes, 4> repFlags;
    std::array<bool, 4> repFlagsValid{ false, false, false, false };
    std::array<bool, 4> repHasUnMark{ false, false, false, false };
    bool lastBgAgreeRan = false;

    // 2-slot active pair {A=0, B=1} buffers (fg4_pre needs ONLY 2 slots!).
    std::array<Tex2DRes, 2> fg4Pre;
    std::array<Tex2DRes, 2> fg4Post;
    std::array<Tex2DRes, 2> waWb;
    std::array<Tex2DRes, 2> vaVb;
    std::array<Tex2DRes, 2> maMb;
    std::array<Tex2DRes, 2> baBb;
    std::array<Tex2DRes, 2> tMat;
    std::array<Tex2DRes, 2> fixY0;
    std::array<Tex2DRes, 2> fixC0;
    std::array<Tex2DRes, 2> repAV;
    std::array<Tex2DRes, 2> repBV;

    // Closest rim prep (active closest frame P only).
    Tex2DRes woY0;
    Tex2DRes woC0;
    Tex2DRes woFrIdx;
    Tex2DRes rimAlphaA;
    Tex2DRes rimGMap;
    Tex2DRes rimHMap;
    Tex2DRes rimHalfMasksA;
    Tex2DRes rimHalfMasksB;
    Tex2DRes rimTcHalf;
    Tex2DRes fgBounds4K;
    Tex2DRes fgBounds4KTmp;
    Tex2DRes fgBounds4KSel;
    Tex2DRes fgBoundsHalf;
    Tex2DRes fgBoundsHalfTmp;
    Tex2DRes fgBoundsHalfSel;
    Tex2DRes shownAlphaA;
    BufRes wTcAnyBuf;

    // Packed fr_idx, subpixel frac, and tile-culled hole-fill state.
    Tex2DRes frIdxA;
    Tex2DRes frIdxB;
    Tex2DRes frIdxBg;
    Tex2DRes fracA;
    Tex2DRes fracB;
    BufRes tileUnseenBuf;

    // Agreement scratch (half-res).
    std::array<Tex2DRes, 4> agreeSamples;
    Tex2DRes agreeBad;

    // Half-res calm() & pull-push pyramid scratch (up to 10 levels).
    Tex2DRes bgWorkA;
    Tex2DRes bgWorkB;
    Tex2DRes bgWorkC;
    Tex2DRes bgFillA;
    Tex2DRes bgFillB;
    std::vector<Tex2DRes> pyrAn;
    std::vector<Tex2DRes> pyrUp;

    // 4K transient scratch (prefilter H, outline_pull morph/box, along ping-pong).
    Tex2DRes scratchFullF2;
    Tex2DRes scratchHalfF4;
    Tex2DRes scratchFullF4A;
    Tex2DRes scratchFullF4B;
    Tex2DRes scratchFullF1A;
    Tex2DRes scratchFullF1B;
    Tex2DRes scratchFullF1C;

    // Output targets + background plate + pre-PasteA snapshot + bar ref + sidecar.
    Tex2DRes bgY;
    Tex2DRes bgUV;
    Tex2DRes outY;
    Tex2DRes outUV;
    Tex2DRes snapY;
    Tex2DRes snapUV;
    Tex2DRes barRefY;
    Tex2DRes barRefUV;
    bool hasBarRef = false;
    Tex2DRes sidecarOF;
    Tex2DRes sidecarCF;
    Tex2DRes sidecarFrF;
    Tex2DRes sidecarIdxF;

    // Injectable external views (Claude 10:15 memory limit).
    bool useExternalOutput = false;
    ExternalOutputViews extOut{};
    bool useExternalScratch = false;
    ExternalScratchViews extScratch{};

    // Telemetry counters & staging readback resources.
    BufRes countersBuf;
    ComPtr<ID3D11Buffer> countersStaging;
    ComPtr<ID3D11Texture2D> readbackYStaging;
    ComPtr<ID3D11Texture2D> readbackUVStaging;
    ComPtr<ID3D11Texture2D> readbackFrIdxStaging;
    // Parity-only p4 / rim-aux dump resources (allocated strictly when enableParityP4Dump == true).
    bool enableParityP4Dump = false;
    bool p4OutAllocated = false;
    Tex2DRes p4Out;
    Tex2DRes postBFrIdxParity;
    ComPtr<ID3D11Texture2D> readbackP4Staging;

    // GPU timestamp queries (enabled from pass 1).
    ComPtr<ID3D11Query> disjointQuery;
    std::array<ComPtr<ID3D11Query>, kPassCount> tsStart;
    std::array<ComPtr<ID3D11Query>, kPassCount> tsEnd;
    std::array<bool, kPassCount> passRecorded{};
    bool disjointOpen = false;
    bool queryInitFailed = false;
    double pendingHalfFrameMs = 0.0;
    bool pendingHalfFrameDisjoint = false;
    bool stageARanSinceLastStageB = false;

    StationTimingsMs lastTimings{};
    FallbackTelemetry lastTelemetry{};

    ID3D11Texture2D* ActiveOutYTex() const { return useExternalOutput ? extOut.out_y_tex : outY.tex.Get(); }
    ID3D11ShaderResourceView* ActiveOutYSrv() const { return useExternalOutput ? extOut.out_y_srv : outY.srv.Get(); }
    ID3D11UnorderedAccessView* ActiveOutYUav() const { return useExternalOutput ? extOut.out_y_uav : outY.uav.Get(); }
    ID3D11Texture2D* ActiveOutUVTex() const { return useExternalOutput ? extOut.out_uv_tex : outUV.tex.Get(); }
    ID3D11ShaderResourceView* ActiveOutUVSrv() const { return useExternalOutput ? extOut.out_uv_srv : outUV.srv.Get(); }
    ID3D11UnorderedAccessView* ActiveOutUVUav() const { return useExternalOutput ? extOut.out_uv_uav : outUV.uav.Get(); }

    ID3D11ShaderResourceView* ActiveScratchFullF2Srv() const {
        return (useExternalScratch && extScratch.full_f2_srv && extScratch.full_f2_uav) ? extScratch.full_f2_srv : scratchFullF2.srv.Get();
    }
    ID3D11UnorderedAccessView* ActiveScratchFullF2Uav() const {
        return (useExternalScratch && extScratch.full_f2_srv && extScratch.full_f2_uav) ? extScratch.full_f2_uav : scratchFullF2.uav.Get();
    }
    ID3D11ShaderResourceView* ActiveScratchHalfF4Srv() const {
        return (useExternalScratch && extScratch.half_f4_srv && extScratch.half_f4_uav) ? extScratch.half_f4_srv : scratchHalfF4.srv.Get();
    }
    ID3D11UnorderedAccessView* ActiveScratchHalfF4Uav() const {
        return (useExternalScratch && extScratch.half_f4_srv && extScratch.half_f4_uav) ? extScratch.half_f4_uav : scratchHalfF4.uav.Get();
    }

    bool CompileCS(
        const std::string& file,
        const char* entry,
        ComPtr<ID3D11ComputeShader>* out_cs,
        std::string* err) {
        std::string full = shader_dir;
        if (!full.empty() && full.back() != '\\' && full.back() != '/') {
            full.push_back('\\');
        }
        full += file;
        const std::wstring wpath = ToWide(full);
        ComPtr<ID3DBlob> codeBlob;
        ComPtr<ID3DBlob> errBlob;
        const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
        HRESULT hr = D3DCompileFromFile(
            wpath.c_str(),
            nullptr,
            D3D_COMPILE_STANDARD_FILE_INCLUDE,
            entry,
            "cs_5_0",
            flags,
            0,
            &codeBlob,
            &errBlob);
        if (FAILED(hr)) {
            if (err) {
                std::ostringstream ss;
                ss << "Shader compile failed (" << file << "::" << entry << ", hr=0x" << std::hex << hr << "): ";
                if (errBlob && errBlob->GetBufferPointer()) {
                    ss << static_cast<const char*>(errBlob->GetBufferPointer());
                }
                *err = ss.str();
            }
            return false;
        }
        hr = device->CreateComputeShader(
            codeBlob->GetBufferPointer(), codeBlob->GetBufferSize(), nullptr, out_cs->ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            if (err) {
                *err = "CreateComputeShader failed for " + file + "::" + entry;
            }
            return false;
        }
        return true;
    }

    bool CreateTex2D(
        uint32_t w,
        uint32_t h,
        DXGI_FORMAT fmt,
        bool needUav,
        Tex2DRes* out,
        uint64_t* bucketBytes,
        std::string* err) {
        out->Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (needUav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
        HRESULT hr = device->CreateTexture2D(&td, nullptr, out->tex.GetAddressOf());
        if (FAILED(hr)) {
            if (err) {
                std::ostringstream ss;
                ss << "CreateTexture2D failed (" << w << "x" << h << ", fmt=" << static_cast<uint32_t>(fmt)
                   << ", hr=0x" << std::hex << hr << ")";
                *err = ss.str();
            }
            return false;
        }
        hr = device->CreateShaderResourceView(out->tex.Get(), nullptr, out->srv.GetAddressOf());
        if (FAILED(hr)) {
            if (err) {
                *err = "CreateShaderResourceView failed";
            }
            return false;
        }
        if (needUav) {
            hr = device->CreateUnorderedAccessView(out->tex.Get(), nullptr, out->uav.GetAddressOf());
            if (FAILED(hr)) {
                if (err) {
                    *err = "CreateUnorderedAccessView failed";
                }
                return false;
            }
        }
        out->w = w;
        out->h = h;
        out->fmt = fmt;
        out->bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * BytesPerTexel(fmt);
        if (bucketBytes) {
            *bucketBytes += out->bytes;
        }
        return true;
    }

    bool CreateStructBuf(uint32_t elemCount, uint32_t stride, BufRes* out, uint64_t* bucketBytes, std::string* err) {
        out->Reset();
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = elemCount * stride;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = stride;
        HRESULT hr = device->CreateBuffer(&bd, nullptr, out->buf.GetAddressOf());
        if (FAILED(hr)) {
            if (err) *err = "CreateBuffer (structured) failed";
            return false;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = elemCount;
        hr = device->CreateShaderResourceView(out->buf.Get(), &sd, out->srv.GetAddressOf());
        if (FAILED(hr)) {
            if (err) *err = "CreateShaderResourceView (structured) failed";
            return false;
        }
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_UNKNOWN;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = elemCount;
        hr = device->CreateUnorderedAccessView(out->buf.Get(), &ud, out->uav.GetAddressOf());
        if (FAILED(hr)) {
            if (err) *err = "CreateUnorderedAccessView (structured) failed";
            return false;
        }
        out->bytes = bd.ByteWidth;
        if (bucketBytes) *bucketBytes += out->bytes;
        return true;
    }

    void ClearComputeBindings() {
        static ID3D11ShaderResourceView* const kNullSrvs[32] = {};
        static ID3D11UnorderedAccessView* const kNullUavs[8] = {};
        ctx->CSSetShaderResources(0, 32, kNullSrvs);
        ctx->CSSetUnorderedAccessViews(0, 8, kNullUavs, nullptr);
    }

    template <typename T>
    void UpdateCb(const T& data) {
        static_assert(sizeof(T) <= 256, "Constant buffer payload exceeds generic 256-B CB");
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hr = ctx->Map(cbGeneric.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
        if (SUCCEEDED(hr) && mapped.pData) {
            std::memcpy(mapped.pData, &data, sizeof(T));
            ctx->Unmap(cbGeneric.Get(), 0);
        } else {
            std::cerr << "[DjBaseGpuPipeline] UpdateCb Map failed (hr=0x"
                      << std::hex << hr << std::dec << ")\n";
        }
        ID3D11Buffer* cbs[1] = { cbGeneric.Get() };
        ctx->CSSetConstantBuffers(0, 1, cbs);
    }

    void ZeroPassRange(GpuPassId first, GpuPassId last) {
        const size_t lo = static_cast<size_t>(first);
        const size_t hi = std::min<size_t>(static_cast<size_t>(last), kPassCount - 1u);
        for (size_t i = lo; i <= hi; ++i) {
            lastTimings.pass_ms[i] = 0.0;
        }
        RecomputeTimingTotals();
    }

    void ZeroAllTimings() {
        lastTimings = StationTimingsMs{};
    }

    void RecomputeTimingTotals() {
        lastTimings.station_ms.fill(0.0);
        lastTimings.total_gpu_ms = 0.0;
        for (size_t i = 0; i < kPassCount; ++i) {
            const int st = GpuPassStation(static_cast<GpuPassId>(i));
            if (st >= 1 && st <= 7) {
                lastTimings.station_ms[static_cast<size_t>(st)] += lastTimings.pass_ms[i];
            }
            lastTimings.total_gpu_ms += lastTimings.pass_ms[i];
        }
    }

    void BeginTimingsBlock() {
        if (!disjointOpen && disjointQuery) {
            ctx->Begin(disjointQuery.Get());
            disjointOpen = true;
            passRecorded.fill(false);
        }
    }

    void MarkPassStart(GpuPassId id) {
        const size_t idx = static_cast<size_t>(id);
        if (disjointOpen && tsStart[idx]) {
            ctx->End(tsStart[idx].Get());
        }
    }

    void MarkPassEnd(GpuPassId id) {
        const size_t idx = static_cast<size_t>(id);
        if (disjointOpen && tsEnd[idx]) {
            ctx->End(tsEnd[idx].Get());
            passRecorded[idx] = true;
        }
    }

    // Resolve the currently closed disjoint/timestamp block into lastTimings.
    // Fails visibly via lastTimings.disjoint_or_error and zeros recorded passes on error/disjoint.
    void EndAndResolveTimings() {
        if (!disjointOpen || !disjointQuery) {
            return;
        }
        ctx->End(disjointQuery.Get());
        disjointOpen = false;

        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        HRESULT hrDj = S_FALSE;
        while ((hrDj = ctx->GetData(disjointQuery.Get(), &dj, sizeof(dj), 0)) == S_FALSE) {
        }
        if (hrDj != S_OK || dj.Disjoint || dj.Frequency == 0) {
            lastTimings.disjoint_or_error = true;
            for (size_t i = 0; i < kPassCount; ++i) {
                if (passRecorded[i]) {
                    lastTimings.pass_ms[i] = 0.0;
                }
            }
            RecomputeTimingTotals();
            return;
        }
        const double ticksToMs = 1000.0 / static_cast<double>(dj.Frequency);
        for (size_t i = 0; i < kPassCount; ++i) {
            if (!passRecorded[i]) {
                continue;
            }
            uint64_t t0 = 0, t1 = 0;
            HRESULT hr0 = S_FALSE;
            HRESULT hr1 = S_FALSE;
            while ((hr0 = ctx->GetData(tsStart[i].Get(), &t0, sizeof(t0), 0)) == S_FALSE) {
            }
            while ((hr1 = ctx->GetData(tsEnd[i].Get(), &t1, sizeof(t1), 0)) == S_FALSE) {
            }
            if (hr0 != S_OK || hr1 != S_OK) {
                lastTimings.disjoint_or_error = true;
                lastTimings.pass_ms[i] = 0.0;
            } else {
                lastTimings.pass_ms[i] = (t1 >= t0) ? (static_cast<double>(t1 - t0) * ticksToMs) : 0.0;
            }
        }
        RecomputeTimingTotals();
    }

    // Resolve a single pass timestamp block without clobbering lastTimings (used by UploadSourceFrame).
    double EndAndResolveSinglePassMs(GpuPassId id, bool* out_disjoint_or_error) {
        if (queryInitFailed || !disjointOpen || !disjointQuery) {
            if (out_disjoint_or_error && queryInitFailed) {
                *out_disjoint_or_error = true;
            }
            return 0.0;
        }
        ctx->End(disjointQuery.Get());
        disjointOpen = false;
        const size_t idx = static_cast<size_t>(id);
        if (!passRecorded[idx]) {
            return 0.0;
        }
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        HRESULT hrDj = S_FALSE;
        while ((hrDj = ctx->GetData(disjointQuery.Get(), &dj, sizeof(dj), 0)) == S_FALSE) {
        }
        if (hrDj != S_OK || dj.Disjoint || dj.Frequency == 0) {
            if (out_disjoint_or_error) *out_disjoint_or_error = true;
            return 0.0;
        }
        uint64_t t0 = 0, t1 = 0;
        HRESULT hr0 = S_FALSE;
        HRESULT hr1 = S_FALSE;
        while ((hr0 = ctx->GetData(tsStart[idx].Get(), &t0, sizeof(t0), 0)) == S_FALSE) {
        }
        while ((hr1 = ctx->GetData(tsEnd[idx].Get(), &t1, sizeof(t1), 0)) == S_FALSE) {
        }
        if (hr0 != S_OK || hr1 != S_OK) {
            if (out_disjoint_or_error) *out_disjoint_or_error = true;
            return 0.0;
        }
        return (t1 >= t0) ? (static_cast<double>(t1 - t0) * (1000.0 / static_cast<double>(dj.Frequency))) : 0.0;
    }

    // Clip-only corner label overlay helper (zero typed UAV loads: snapshots only <= 160x32 corner box).
    void DrawCornerLabelOverlay(const std::string& label) {
        if (label.empty()) {
            return;
        }
        MarkPassStart(GpuPassId::CornerLabelOverlay);
        const uint32_t boxW = std::min<uint32_t>(160u, W4);
        const uint32_t boxH = std::min<uint32_t>(32u, H4);
        const uint32_t boxWC = std::min<uint32_t>(DivUp(boxW, 2u), W);
        const uint32_t boxHC = std::min<uint32_t>(DivUp(boxH, 2u), H);

        D3D11_BOX yBox{ 0u, 0u, 0u, boxW, boxH, 1u };
        D3D11_BOX uvBox{ 0u, 0u, 0u, boxWC, boxHC, 1u };
        ctx->CopySubresourceRegion(snapY.tex.Get(), 0u, 0u, 0u, 0u, ActiveOutYTex(), 0u, &yBox);
        ctx->CopySubresourceRegion(snapUV.tex.Get(), 0u, 0u, 0u, 0u, ActiveOutUVTex(), 0u, &uvBox);

        CbCornerLabel cbl{};
        cbl.W4 = W4;
        cbl.H4 = H4;
        cbl.boxW = boxW;
        cbl.boxH = boxH;
        cbl.scale = 2u;
        const size_t n = std::min<size_t>(label.size(), 16u);
        cbl.charCount = static_cast<uint32_t>(n);
        for (size_t i = 0; i < n; ++i) {
            char ch = label[i];
            if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
            cbl.chars[i] = static_cast<uint32_t>(static_cast<unsigned char>(ch));
        }
        UpdateCb(cbl);
        ID3D11ShaderResourceView* srvs[2] = { snapY.srv.Get(), snapUV.srv.Get() };
        ID3D11UnorderedAccessView* uavs[2] = { ActiveOutYUav(), ActiveOutUVUav() };
        ctx->CSSetShader(csDrawCornerLabel.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0, 2, srvs);
        ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        ctx->Dispatch(DivUp(boxW, 8u), DivUp(boxH, 8u), 1u);
        ClearComputeBindings();
        MarkPassEnd(GpuPassId::CornerLabelOverlay);
    }

    void RunPullPushPyramid(float leastWeight, Tex2DRes* outDest) {
        // Assumes pyrAn[0] is already populated at (W, H) with (v.xyz * w, w).
        const size_t numLevels = pyrAn.size();
        for (size_t lv = 0; lv + 1 < numLevels; ++lv) {
            CbBgMotion cb{};
            cb.W = pyrAn[lv].w;
            cb.H = pyrAn[lv].h;
            cb.DstW = pyrAn[lv + 1].w;
            cb.DstH = pyrAn[lv + 1].h;
            UpdateCb(cb);
            ID3D11ShaderResourceView* srvs[1] = { pyrAn[lv].srv.Get() };
            ID3D11UnorderedAccessView* uavs[1] = { pyrAn[lv + 1].uav.Get() };
            ctx->CSSetShader(csPyramidDown.Get(), nullptr, 0);
            ctx->CSSetShaderResources(4, 1, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(cb.DstW, 8u), DivUp(cb.DstH, 8u), 1u);
            ClearComputeBindings();
        }
        // Coarsest level base.
        {
            const size_t last = numLevels - 1;
            CbBgMotion cb{};
            cb.W = pyrAn[last].w;
            cb.H = pyrAn[last].h;
            UpdateCb(cb);
            ID3D11ShaderResourceView* srvs[1] = { pyrAn[last].srv.Get() };
            ID3D11UnorderedAccessView* uavs[1] = { pyrUp[last].uav.Get() };
            ctx->CSSetShader(csPyramidBase.Get(), nullptr, 0);
            ctx->CSSetShaderResources(4, 1, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(cb.W, 8u), DivUp(cb.H, 8u), 1u);
            ClearComputeBindings();
        }
        // Pull-push upsample back to level 0.
        for (size_t lv = numLevels - 1; lv > 0; --lv) {
            const size_t dstLv = lv - 1;
            CbBgMotion cb{};
            cb.W = pyrUp[lv].w;
            cb.H = pyrUp[lv].h;
            cb.DstW = pyrAn[dstLv].w;
            cb.DstH = pyrAn[dstLv].h;
            cb.least = leastWeight;
            UpdateCb(cb);
            ID3D11ShaderResourceView* srvs[2] = { pyrAn[dstLv].srv.Get(), pyrUp[lv].srv.Get() };
            ID3D11UnorderedAccessView* uavs[1] = { (dstLv == 0 && outDest) ? outDest->uav.Get() : pyrUp[dstLv].uav.Get() };
            ctx->CSSetShader(csPyramidUp.Get(), nullptr, 0);
            ctx->CSSetShaderResources(4, 2, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(cb.DstW, 8u), DivUp(cb.DstH, 8u), 1u);
            ClearComputeBindings();
        }
    }

    void RunBgCalmAndFillForSlot(
        int32_t pairIdx,
        int32_t ringSlot,
        bool hasRepairedA,
        bool hasRepairedB,
        bool lowOtherMotion) {
        // Run calm() + fill() independently for side 0 (ba) and side 1 (bb) into bgFillA / bgFillB.
        const bool applyRepSide[2] = {
            hasRepairedA && !lowOtherMotion,
            hasRepairedB && !lowOtherMotion
        };
        for (uint32_t side = 0u; side < 2u; ++side) {
            const bool applyRep = applyRepSide[side];
            Tex2DRes* fillDst = (side == 0u) ? &bgFillA : &bgFillB;
            if (!applyRep) {
                // 1. Init residual r = v - w, w = bg * (|r| < T * 1.5) -> bgWorkA.
                CbBgMotion cb{};
                cb.W = W;
                cb.H = H;
                cb.side = side;
                cb.apart = 2.0f;
                cb.least = 0.02f;
                cb.weightEps = 1e-6f;
                UpdateCb(cb);
                ID3D11ShaderResourceView* srvs[4] = {
                    waWb[pairIdx].srv.Get(),
                    vaVb[pairIdx].srv.Get(),
                    fgZoneUn[ringSlot].srv.Get(),
                    tMat[pairIdx].srv.Get()
                };
                ID3D11UnorderedAccessView* uavs[1] = { bgWorkA.uav.Get() };
                ctx->CSSetShader(csBgInitResidual.Get(), nullptr, 0);
                ctx->CSSetShaderResources(0, 4, srvs);
                ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                ClearComputeBindings();

                // 2. Two rounds of outlier rejection (sig=4.0, r=10).
                for (int round = 0; round < 2; ++round) {
                    cb.blurRadius = 10u;
                    cb.sigma = 4.0f;
                    cb.blurWeightOnly = 0u;
                    UpdateCb(cb);
                    // H: bgWorkA -> bgWorkB
                    ID3D11ShaderResourceView* sH[1] = { bgWorkA.srv.Get() };
                    ID3D11UnorderedAccessView* uH[1] = { bgWorkB.uav.Get() };
                    ctx->CSSetShader(csWeightedBlurH.Get(), nullptr, 0);
                    ctx->CSSetShaderResources(4, 1, sH);
                    ctx->CSSetUnorderedAccessViews(0, 1, uH, nullptr);
                    ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                    ClearComputeBindings();

                    // V: bgWorkB -> bgWorkC
                    ID3D11ShaderResourceView* sV[1] = { bgWorkB.srv.Get() };
                    ID3D11UnorderedAccessView* uV[1] = { bgWorkC.uav.Get() };
                    ctx->CSSetShader(csWeightedBlurV.Get(), nullptr, 0);
                    ctx->CSSetShaderResources(4, 1, sV);
                    ctx->CSSetUnorderedAccessViews(0, 1, uV, nullptr);
                    ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                    ClearComputeBindings();

                    // Outlier update: bgWorkA + bgWorkC -> bgWorkB, then swap copy to bgWorkA.
                    ID3D11ShaderResourceView* sU[2] = { bgWorkA.srv.Get(), bgWorkC.srv.Get() };
                    ID3D11UnorderedAccessView* uU[1] = { bgWorkB.uav.Get() };
                    ctx->CSSetShader(csCalmOutlierUpdate.Get(), nullptr, 0);
                    ctx->CSSetShaderResources(4, 2, sU);
                    ctx->CSSetUnorderedAccessViews(0, 1, uU, nullptr);
                    ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                    ClearComputeBindings();
                    ctx->CopyResource(bgWorkA.tex.Get(), bgWorkB.tex.Get());
                }

                // 3. Smooth residual r (sig=2.0, r=5): bgWorkA -> bgWorkB -> bgWorkC.
                cb.blurRadius = 5u;
                cb.sigma = 2.0f;
                cb.blurWeightOnly = 0u;
                UpdateCb(cb);
                {
                    ID3D11ShaderResourceView* sH[1] = { bgWorkA.srv.Get() };
                    ID3D11UnorderedAccessView* uH[1] = { bgWorkB.uav.Get() };
                    ctx->CSSetShader(csWeightedBlurH.Get(), nullptr, 0);
                    ctx->CSSetShaderResources(4, 1, sH);
                    ctx->CSSetUnorderedAccessViews(0, 1, uH, nullptr);
                    ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                    ClearComputeBindings();

                    ID3D11ShaderResourceView* sV[1] = { bgWorkB.srv.Get() };
                    ID3D11UnorderedAccessView* uV[1] = { bgWorkC.uav.Get() };
                    ctx->CSSetShader(csWeightedBlurV.Get(), nullptr, 0);
                    ctx->CSSetShaderResources(4, 1, sV);
                    ctx->CSSetUnorderedAccessViews(0, 1, uV, nullptr);
                    ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                    ClearComputeBindings();
                }

                // 4. Smooth weight mask w (sig=2.0, r=5, threshold > 0.05) -> combines with bgWorkC.xy into bgWorkA.
                cb.blurWeightOnly = 1u;
                UpdateCb(cb);
                {
                    ID3D11ShaderResourceView* sH[1] = { bgWorkA.srv.Get() };
                    ID3D11UnorderedAccessView* uH[1] = { bgWorkB.uav.Get() };
                    ctx->CSSetShader(csWeightedBlurH.Get(), nullptr, 0);
                    ctx->CSSetShaderResources(4, 1, sH);
                    ctx->CSSetUnorderedAccessViews(0, 1, uH, nullptr);
                    ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                    ClearComputeBindings();

                    ID3D11ShaderResourceView* sV[2] = { bgWorkB.srv.Get(), bgWorkC.srv.Get() };
                    ID3D11UnorderedAccessView* uV[1] = { bgWorkA.uav.Get() };
                    ctx->CSSetShader(csWeightedBlurV.Get(), nullptr, 0);
                    ctx->CSSetShaderResources(4, 2, sV);
                    ctx->CSSetUnorderedAccessViews(0, 1, uV, nullptr);
                    ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                    ClearComputeBindings();
                }
            }

            // 5. Pyramid init -> level 0 & 9-level pull-push fill.
            {
                CbBgMotion cb{};
                cb.W = W;
                cb.H = H;
                cb.side = side;
                cb.least = 0.02f;
                cb.hasRepaired = applyRep ? 1u : 0u;
                UpdateCb(cb);
                ID3D11ShaderResourceView* srvs[8] = {
                    waWb[pairIdx].srv.Get(),
                    nullptr,
                    fgZoneUn[ringSlot].srv.Get(),
                    nullptr,
                    bgWorkA.srv.Get(),
                    nullptr,
                    (side == 0u) ? repAV[pairIdx].srv.Get() : repBV[pairIdx].srv.Get(),
                    repFlags[ringSlot].srv.Get()
                };
                ID3D11UnorderedAccessView* uavs[1] = { pyrAn[0].uav.Get() };
                ctx->CSSetShader(csPyramidInit.Get(), nullptr, 0);
                ctx->CSSetShaderResources(0, 8, srvs);
                ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                ClearComputeBindings();
            }

            RunPullPushPyramid(0.02f, fillDst);
        }

        // Compose ba (side 0) and bb (side 1) into RGBA32F baBb[pairIdx] in ONE write-only pass
        // (zero typed UAV loads; respects independent per-side repaired gates via 2-bit hasRepaired).
        {
            CbBgMotion cb{};
            cb.W = W;
            cb.H = H;
            cb.side = 0u;
            cb.hasRepaired = (applyRepSide[0] ? 1u : 0u) | (applyRepSide[1] ? 2u : 0u);
            UpdateCb(cb);
            ID3D11ShaderResourceView* srvs[9] = {
                waWb[pairIdx].srv.Get(),
                nullptr,
                fgZoneUn[ringSlot].srv.Get(),
                nullptr,
                bgFillA.srv.Get(),
                bgFillB.srv.Get(),
                repAV[pairIdx].srv.Get(),
                repFlags[ringSlot].srv.Get(),
                repBV[pairIdx].srv.Get()
            };
            ID3D11UnorderedAccessView* uavs[2] = { nullptr, baBb[pairIdx].uav.Get() };
            ctx->CSSetShader(csBgComposeFinal.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 9, srvs);
            ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
            ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
            ClearComputeBindings();
        }
    }

    void RunPrefilterSlot(int32_t ringSlot) {
        if (!sw.part_pixel_luma || ringSlot < 0 || ringSlot >= 4) {
            return;
        }
        // Luma H -> V
        MarkPassStart(GpuPassId::A3_PrefilterLuma);
        {
            CbPrefilter cb{ W4, H4, 0u, 0u };
            UpdateCb(cb);
            ID3D11ShaderResourceView* sH[1] = { srcY[ringSlot].srv.Get() };
            ID3D11UnorderedAccessView* uH[1] = { ActiveScratchFullF2Uav() };
            ctx->CSSetShader(csPrefilterLumaH.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 1, sH);
            ctx->CSSetUnorderedAccessViews(0, 1, uH, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();

            ID3D11ShaderResourceView* sV[1] = { ActiveScratchFullF2Srv() };
            ID3D11UnorderedAccessView* uV[1] = { preY[ringSlot].uav.Get() };
            ctx->CSSetShader(csPrefilterLumaV.Get(), nullptr, 0);
            ctx->CSSetShaderResources(1, 1, sV);
            ctx->CSSetUnorderedAccessViews(0, 1, uV, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();
        }
        MarkPassEnd(GpuPassId::A3_PrefilterLuma);

        // Chroma H -> V
        MarkPassStart(GpuPassId::A3_PrefilterChroma);
        {
            CbPrefilter cb{ W, H, 0u, 0u };
            UpdateCb(cb);
            ID3D11ShaderResourceView* sH[1] = { srcUV[ringSlot].srv.Get() };
            ID3D11UnorderedAccessView* uH[1] = { ActiveScratchHalfF4Uav() };
            ctx->CSSetShader(csPrefilterChromaH.Get(), nullptr, 0);
            ctx->CSSetShaderResources(2, 1, sH);
            ctx->CSSetUnorderedAccessViews(0, 1, uH, nullptr);
            ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
            ClearComputeBindings();

            ID3D11ShaderResourceView* sV[1] = { ActiveScratchHalfF4Srv() };
            ID3D11UnorderedAccessView* uV[1] = { preUV[ringSlot].uav.Get() };
            ctx->CSSetShader(csPrefilterChromaV.Get(), nullptr, 0);
            ctx->CSSetShaderResources(3, 1, sV);
            ctx->CSSetUnorderedAccessViews(0, 1, uV, nullptr);
            ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
            ClearComputeBindings();
        }
        MarkPassEnd(GpuPassId::A3_PrefilterChroma);
        preValid[ringSlot] = true;
    }

    void RunBackgroundAssemblyAndFetch(
        const int32_t slots[4],
        uint32_t availMask,
        float sEff,
        float scMax,
        bool skipA,
        bool usePartPixel,
        Tex2DRes* dstFrIdx,
        Tex2DRes* dstY,
        Tex2DRes* dstUV,
        bool recordStageBTimestamps) {
        // Count active candidates for bg_frame_agreement (> 2).
        uint32_t effMask = availMask & (skipA ? ~1u : 0xFu);
        uint32_t activeCnt = 0u;
        for (uint32_t b = 0u; b < 4u; ++b) {
            if ((effMask & (1u << b)) != 0u) ++activeCnt;
        }
        const bool runAgree = sw.bg_frame_agreement && (activeCnt > 2u);
        if (!skipA) {
            lastBgAgreeRan = runAgree;
        }

        auto slotOrZero = [&](int c) -> int32_t {
            return (slots[c] >= 0 && slots[c] < 4) ? slots[c] : slots[0];
        };
        const int32_t s0 = slotOrZero(0);
        const int32_t s1 = slotOrZero(1);
        const int32_t s2 = slotOrZero(2);
        const int32_t s3 = slotOrZero(3);

        uint32_t preMask = 0u;
        for (uint32_t c = 0u; c < 4u; ++c) {
            if (slots[c] >= 0 && slots[c] < 4 && preValid[slots[c]]) {
                preMask |= (1u << c);
            }
        }

        CbBgFetch cb{};
        cb.W4 = W4;
        cb.H4 = H4;
        cb.W = W;
        cb.H = H;
        cb.sEff = sEff;
        cb.scMax = scMax;
        cb.availMask = availMask;
        cb.skipA = skipA ? 1u : 0u;
        cb.useAgree = runAgree ? 1u : 0u;
        cb.useCoveredBg = sw.bg_covered_stays_bg ? 1u : 0u;
        cb.partPixelLuma = (usePartPixel && sw.part_pixel_luma) ? 1u : 0u;
        cb.prefilterMask = preMask;
        cb.tilesX = tilesX;
        cb.tilesY = tilesY;
        cb.writeP4 = (p4OutAllocated && !skipA) ? 1u : 0u;

        if (runAgree) {
            if (recordStageBTimestamps) MarkPassStart(GpuPassId::B1_BgAgree);
            // Soft3(I_half) for each active candidate.
            UpdateCb(cb);
            for (uint32_t c = 0u; c < 4u; ++c) {
                if ((effMask & (1u << c)) == 0u) continue;
                const int32_t rs = slots[c];
                ID3D11ShaderResourceView* sS[1] = { halfYuv[rs].srv.Get() };
                ID3D11UnorderedAccessView* uS[1] = { softHalfYuv[rs].uav.Get() };
                ctx->CSSetShader(csSoft3Half.Get(), nullptr, 0);
                ctx->CSSetShaderResources(6, 1, sS);
                ctx->CSSetUnorderedAccessViews(0, 1, uS, nullptr);
                ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                ClearComputeBindings();
            }
            // CSBgAgreeSamples
            {
                ID3D11ShaderResourceView* srvs[10] = {
                    baBb[0].srv.Get(), baBb[1].srv.Get(),
                    fgZoneUn[s0].srv.Get(), fgZoneUn[s1].srv.Get(), fgZoneUn[s2].srv.Get(), fgZoneUn[s3].srv.Get(),
                    softHalfYuv[s0].srv.Get(), softHalfYuv[s1].srv.Get(), softHalfYuv[s2].srv.Get(), softHalfYuv[s3].srv.Get()
                };
                ID3D11UnorderedAccessView* uavs[4] = {
                    agreeSamples[0].uav.Get(), agreeSamples[1].uav.Get(),
                    agreeSamples[2].uav.Get(), agreeSamples[3].uav.Get()
                };
                ctx->CSSetShader(csBgAgreeSamples.Get(), nullptr, 0);
                ctx->CSSetShaderResources(0, 10, srvs);
                ctx->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
                ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                ClearComputeBindings();
            }
            // CSBgAgreeVote
            {
                ID3D11ShaderResourceView* srvs[4] = {
                    agreeSamples[0].srv.Get(), agreeSamples[1].srv.Get(),
                    agreeSamples[2].srv.Get(), agreeSamples[3].srv.Get()
                };
                ID3D11UnorderedAccessView* uavs[1] = { agreeBad.uav.Get() };
                ctx->CSSetShader(csBgAgreeVote.Get(), nullptr, 0);
                ctx->CSSetShaderResources(6, 4, srvs);
                ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                ClearComputeBindings();
            }
            if (recordStageBTimestamps) MarkPassEnd(GpuPassId::B1_BgAgree);
        }

        // CSBgAssemble -> frIdxA, fracA, tileUnseenBuf
        if (recordStageBTimestamps) MarkPassStart(GpuPassId::B1_BgAssemble);
        UpdateCb(cb);
        {
            ID3D11ShaderResourceView* srvs[11] = {
                baBb[0].srv.Get(), baBb[1].srv.Get(),
                fgZoneUn[s0].srv.Get(), fgZoneUn[s1].srv.Get(), fgZoneUn[s2].srv.Get(), fgZoneUn[s3].srv.Get(),
                nullptr, nullptr, nullptr, nullptr,
                agreeBad.srv.Get()
            };
            ID3D11UnorderedAccessView* uavs[3] = { frIdxA.uav.Get(), fracA.uav.Get(), tileUnseenBuf.uav.Get() };
            ctx->CSSetShader(csBgAssemble.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 11, srvs);
            ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
            ctx->Dispatch(tilesX, tilesY, 1u);
            ClearComputeBindings();
        }
        if (recordStageBTimestamps) MarkPassEnd(GpuPassId::B1_BgAssemble);

        // CSBgHoleFill: frIdxA -> dstFrIdx, fracA -> fracB
        if (recordStageBTimestamps) MarkPassStart(GpuPassId::B1_BgHoleFill);
        {
            ID3D11ShaderResourceView* srvs[14] = {};
            srvs[0] = baBb[0].srv.Get();
            srvs[11] = frIdxA.srv.Get();
            srvs[12] = fracA.srv.Get();
            srvs[13] = tileUnseenBuf.srv.Get();
            ID3D11UnorderedAccessView* uavs[2] = { dstFrIdx->uav.Get(), fracB.uav.Get() };
            ctx->CSSetShader(csBgHoleFill.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 14, srvs);
            ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
            ctx->Dispatch(tilesX, tilesY, 1u);
            ClearComputeBindings();
        }
        if (recordStageBTimestamps) MarkPassEnd(GpuPassId::B1_BgHoleFill);

        // CSBgFetchLuma & CSBgFetchChroma (strictly 1 source frame per patch)
        if (recordStageBTimestamps) MarkPassStart(GpuPassId::B1_BgFetch);
        {
            ID3D11SamplerState* smp[1] = { linearClampSampler.Get() };
            ctx->CSSetSamplers(0, 1, smp);

            ID3D11ShaderResourceView* srvsY[11] = {
                dstFrIdx->srv.Get(), fracB.srv.Get(), nullptr,
                srcY[s0].srv.Get(), srcY[s1].srv.Get(), srcY[s2].srv.Get(), srcY[s3].srv.Get(),
                preY[s0].srv.Get(), preY[s1].srv.Get(), preY[s2].srv.Get(), preY[s3].srv.Get()
            };
            ctx->CSSetShader(csBgFetchLuma.Get(), nullptr, 0);
            ctx->CSSetShaderResources(11, 11, srvsY);
            if (cb.writeP4 != 0u) {
                ID3D11UnorderedAccessView* uavsY[2] = { dstY->uav.Get(), p4Out.uav.Get() };
                ctx->CSSetUnorderedAccessViews(0, 2, uavsY, nullptr);
            } else {
                ID3D11UnorderedAccessView* uavsY[1] = { dstY->uav.Get() };
                ctx->CSSetUnorderedAccessViews(0, 1, uavsY, nullptr);
            }
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();

            ID3D11ShaderResourceView* srvsC[19] = {};
            srvsC[0] = dstFrIdx->srv.Get();
            srvsC[1] = fracB.srv.Get();
            srvsC[11] = srcUV[s0].srv.Get();
            srvsC[12] = srcUV[s1].srv.Get();
            srvsC[13] = srcUV[s2].srv.Get();
            srvsC[14] = srcUV[s3].srv.Get();
            srvsC[15] = preUV[s0].srv.Get();
            srvsC[16] = preUV[s1].srv.Get();
            srvsC[17] = preUV[s2].srv.Get();
            srvsC[18] = preUV[s3].srv.Get();
            ID3D11UnorderedAccessView* uavsC[1] = { dstUV->uav.Get() };
            ctx->CSSetShader(csBgFetchChroma.Get(), nullptr, 0);
            ctx->CSSetShaderResources(11, 19, srvsC);
            ctx->CSSetUnorderedAccessViews(0, 1, uavsC, nullptr);
            ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
            ClearComputeBindings();
        }
        if (recordStageBTimestamps) MarkPassEnd(GpuPassId::B1_BgFetch);
    }

    void RunOutlinePullForPairSlot(int32_t pairIdx, int32_t ringSlot, float scVal, bool hasFixBg) {
        if (!sw.outline_pull || !hasFixBg) {
            CbCutPrep cb{};
            cb.W4 = W4;
            cb.H4 = H4;
            UpdateCb(cb);
            ID3D11ShaderResourceView* srvs[1] = { fg4Pre[pairIdx].srv.Get() };
            ID3D11UnorderedAccessView* uavs[1] = { fg4Post[pairIdx].uav.Get() };
            ctx->CSSetShader(csCopyFg4Direct.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 1, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();
            return;
        }

        // 1. CSPullMorph (r=3) -> scratchFullF4A (ins, out, G, fg0)
        CbCutPrep cb{};
        cb.W4 = W4;
        cb.H4 = H4;
        cb.W = W;
        cb.H = H;
        cb.radius = 3;
        cb.sc = scVal;
        cb.alongWd = 0.12f;
        UpdateCb(cb);
        {
            ID3D11ShaderResourceView* srvs[1] = { fg4Pre[pairIdx].srv.Get() };
            ID3D11UnorderedAccessView* uavs[1] = { scratchFullF4A.uav.Get() };
            ctx->CSSetShader(csPullMorph.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 1, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();
        }

        // Extract G -> scratchFullF1C (selectStage = 0)
        cb.selectStage = 0u;
        UpdateCb(cb);
        {
            ID3D11ShaderResourceView* srvs[1] = { scratchFullF4A.srv.Get() };
            ID3D11UnorderedAccessView* uavs[1] = { scratchFullF1C.uav.Get() };
            ctx->CSSetShader(csExtractPullFields.Get(), nullptr, 0);
            ctx->CSSetShaderResources(7, 1, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();
        }

        // 2. CSPullBoxH: reads scratchFullF4A (morph) -> writes fgBounds4K (sumIn), fgBounds4KTmp (sumOut)
        {
            ID3D11ShaderResourceView* srvs[8] = {};
            srvs[1] = srcY[ringSlot].srv.Get();
            srvs[2] = srcUV[ringSlot].srv.Get();
            srvs[7] = scratchFullF4A.srv.Get();
            ID3D11UnorderedAccessView* uavs[2] = { fgBounds4K.uav.Get(), fgBounds4KTmp.uav.Get() };
            ctx->CSSetShader(csPullBoxH.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 8, srvs);
            ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();
        }

        // 3. CSPullBoxVAndProject -> scratchFullF4B (e, G, band, 0)
        {
            ID3D11ShaderResourceView* srvs[11] = {};
            srvs[0] = fg4Pre[pairIdx].srv.Get();
            srvs[1] = srcY[ringSlot].srv.Get();
            srvs[2] = srcUV[ringSlot].srv.Get();
            srvs[3] = fixY0[pairIdx].srv.Get();
            srvs[4] = fixC0[pairIdx].srv.Get();
            srvs[7] = fgBounds4K.srv.Get();
            srvs[8] = fgBounds4KTmp.srv.Get();
            srvs[10] = scratchFullF1C.srv.Get();
            ID3D11UnorderedAccessView* uavs[1] = { scratchFullF4B.uav.Get() };
            ctx->CSSetShader(csPullBoxVAndProject.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 11, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();
        }

        // Extract e -> scratchFullF1A (selectStage = 1)
        cb.selectStage = 1u;
        UpdateCb(cb);
        {
            ID3D11ShaderResourceView* srvs[1] = { scratchFullF4B.srv.Get() };
            ID3D11UnorderedAccessView* uavs[1] = { scratchFullF1A.uav.Get() };
            ctx->CSSetShader(csExtractPullFields.Get(), nullptr, 0);
            ctx->CSSetShaderResources(7, 1, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();
        }

        // 4. along(e, G, (1, 2, 4)) ping-ponging scratchFullF1A <-> scratchFullF1B
        const int steps[3] = { 1, 2, 4 };
        Tex2DRes* curIn = &scratchFullF1A;
        Tex2DRes* curOut = &scratchFullF1B;
        for (int st : steps) {
            cb.radius = st;
            UpdateCb(cb);
            ID3D11ShaderResourceView* srvs[2] = { curIn->srv.Get(), scratchFullF1C.srv.Get() };
            ID3D11UnorderedAccessView* uavs[1] = { curOut->uav.Get() };
            ctx->CSSetShader(csAlongStep.Get(), nullptr, 0);
            ctx->CSSetShaderResources(9, 2, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();
            std::swap(curIn, curOut);
        }

        // 5. CSPullFinalize -> fg4Post[pairIdx]
        {
            ID3D11ShaderResourceView* srvs[10] = {};
            srvs[0] = fg4Pre[pairIdx].srv.Get();
            srvs[7] = scratchFullF4B.srv.Get();
            srvs[9] = curIn->srv.Get();
            ID3D11UnorderedAccessView* uavs[1] = { fg4Post[pairIdx].uav.Get() };
            ctx->CSSetShader(csPullFinalize.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 10, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();
        }
    }

    void RunBoxAvg4K(Tex2DRes* srcScalar, Tex2DRes* tmpScalar, Tex2DRes* dstScalar, int radius, bool replicate) {
        CbCutPrep cb{};
        cb.W4 = W4;
        cb.H4 = H4;
        cb.radius = radius;
        cb.replicatePad = replicate ? 1u : 0u;
        UpdateCb(cb);

        ID3D11ShaderResourceView* sH[1] = { srcScalar->srv.Get() };
        ID3D11UnorderedAccessView* uH[1] = { tmpScalar->uav.Get() };
        ctx->CSSetShader(csBoxAvgH.Get(), nullptr, 0);
        ctx->CSSetShaderResources(9, 1, sH);
        ctx->CSSetUnorderedAccessViews(0, 1, uH, nullptr);
        ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
        ClearComputeBindings();

        ID3D11ShaderResourceView* sV[1] = { tmpScalar->srv.Get() };
        ID3D11UnorderedAccessView* uV[1] = { dstScalar->uav.Get() };
        ctx->CSSetShader(csBoxAvgV.Get(), nullptr, 0);
        ctx->CSSetShaderResources(9, 1, sV);
        ctx->CSSetUnorderedAccessViews(0, 1, uV, nullptr);
        ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
        ClearComputeBindings();
    }

    void RunPoolMax2D(uint32_t dimW, uint32_t dimH, int radius, Tex2DRes* src, Tex2DRes* tmp, Tex2DRes* dst) {
        CbCutPrep cb{};
        cb.W4 = dimW;
        cb.H4 = dimH;
        cb.radius = radius;
        UpdateCb(cb);

        ID3D11ShaderResourceView* sH[1] = { src->srv.Get() };
        ID3D11UnorderedAccessView* uH[1] = { tmp->uav.Get() };
        ctx->CSSetShader(csPoolMaxH.Get(), nullptr, 0);
        ctx->CSSetShaderResources(7, 1, sH);
        ctx->CSSetUnorderedAccessViews(0, 1, uH, nullptr);
        ctx->Dispatch(DivUp(dimW, 8u), DivUp(dimH, 8u), 1u);
        ClearComputeBindings();

        ID3D11ShaderResourceView* sV[1] = { tmp->srv.Get() };
        ID3D11UnorderedAccessView* uV[1] = { dst->uav.Get() };
        ctx->CSSetShader(csPoolMaxV.Get(), nullptr, 0);
        ctx->CSSetShaderResources(7, 1, sV);
        ctx->CSSetUnorderedAccessViews(0, 1, uV, nullptr);
        ctx->Dispatch(DivUp(dimW, 8u), DivUp(dimH, 8u), 1u);
        ClearComputeBindings();
    }

    void RunRimPrepForClosestFrame(int32_t slotA, float scA) {
        // 1. Initialize float g4 (scratchFullF1A) and speed width h (rimHMap).
        CbCutPrep cb{};
        cb.W4 = W4;
        cb.H4 = H4;
        cb.W = W;
        cb.H = H;
        cb.sc = scA;
        cb.opt5Scale = sw.opt5_scale;
        cb.alongWd = 0.12f;
        cb.useOpt5 = sw.opt5_rim_limits ? 1u : 0u;
        cb.useSoftShare = sw.soft_share ? 1u : 0u;

        // Write g4 -> scratchFullF1A
        cb.selectStage = 0u;
        UpdateCb(cb);
        {
            ID3D11ShaderResourceView* srvs[7] = {};
            srvs[0] = fg4Post[0].srv.Get();
            srvs[6] = maMb[0].srv.Get();
            ID3D11UnorderedAccessView* uavs[1] = { scratchFullF1A.uav.Get() };
            ctx->CSSetShader(csRimInitFgAndSpeed.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 7, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();
        }
        // Write h -> rimHMap
        cb.selectStage = 1u;
        UpdateCb(cb);
        {
            ID3D11ShaderResourceView* srvs[7] = {};
            srvs[0] = fg4Post[0].srv.Get();
            srvs[6] = maMb[0].srv.Get();
            ID3D11UnorderedAccessView* uavs[1] = { rimHMap.uav.Get() };
            ctx->CSSetShader(csRimInitFgAndSpeed.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 7, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();
        }

        // Run rim half-masks, thin dilation, and speed-adaptive G whenever soft_share OR opt5_rim_limits is ON
        // so rimHalfMasksB and rimGMap are always fresh for opt5 even when soft_share is OFF.
        // Note: executed before the !soft_share boxAvg5 pass so scratchFullF1A (g4) stays intact.
        if (sw.soft_share || sw.opt5_rim_limits) {
            // 2. Half-res interior masks + opt5 thin mask + Tc level-0 init -> pyrAn[0], rimHalfMasksA.
            if (sw.opt5_rim_limits) {
                const UINT zero4[4] = { 0u, 0u, 0u, 0u };
                ctx->ClearUnorderedAccessViewUint(wTcAnyBuf.uav.Get(), zero4);
            }
            UpdateCb(cb);
            {
                ID3D11ShaderResourceView* srvs[12] = {};
                srvs[1] = srcY[slotA].srv.Get();
                srvs[2] = srcUV[slotA].srv.Get();
                srvs[3] = woY0.srv.Get();
                srvs[4] = woC0.srv.Get();
                srvs[5] = fgZoneUn[slotA].srv.Get();
                srvs[11] = woFrIdx.srv.Get();
                ID3D11UnorderedAccessView* uavs[3] = {
                    pyrAn[0].uav.Get(), rimHalfMasksA.uav.Get(), wTcAnyBuf.uav.Get()
                };
                ctx->CSSetShader(csRimHalfMasksAndTcInit.Get(), nullptr, 0);
                ctx->CSSetShaderResources(0, 12, srvs);
                ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
                ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                ClearComputeBindings();
            }
            if (sw.opt5_rim_limits) {
                // Empty w_tc fallback (opt5_rim.py:149-150): populate pyrAn[0] from fg_hf when wTcAny[0] == 0.
                ID3D11ShaderResourceView* srvs[13] = {};
                srvs[1] = srcY[slotA].srv.Get();
                srvs[2] = srcUV[slotA].srv.Get();
                srvs[7] = rimHalfMasksA.srv.Get();
                srvs[12] = wTcAnyBuf.srv.Get();
                ID3D11UnorderedAccessView* uavs[1] = { pyrAn[0].uav.Get() };
                ctx->CSSetShader(csRimTcFallback.Get(), nullptr, 0);
                ctx->CSSetShaderResources(0, 13, srvs);
                ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                ClearComputeBindings();
            }
            // Dilate thin_h (3x3) -> rimHalfMasksB
            {
                ID3D11ShaderResourceView* srvs[1] = { rimHalfMasksA.srv.Get() };
                ID3D11UnorderedAccessView* uavs[1] = { rimHalfMasksB.uav.Get() };
                ctx->CSSetShader(csRimThinDilate.Get(), nullptr, 0);
                ctx->CSSetShaderResources(7, 1, srvs);
                ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                ClearComputeBindings();
            }

            // 3. Pyramid fill -> rimTcHalf (least = 1e-3), only needed for soft_share.
            if (sw.soft_share) {
                RunPullPushPyramid(1e-3f, &rimTcHalf);
            }

            // 4. Speed-adaptive G across r in {2, 4, 8, 16}.
            struct BandSpec { int r; float lo; float hi; };
            const BandSpec bands[4] = {
                { 2, 0.0f, 3.0f }, { 4, 3.0f, 6.0f }, { 8, 6.0f, 12.0f }, { 16, 12.0f, 99.0f }
            };
            for (int bi = 0; bi < 4; ++bi) {
                RunBoxAvg4K(&scratchFullF1A, &scratchFullF1B, &scratchFullF1C, bands[bi].r, true);
                cb.selectStage = (bi == 0) ? 0u : 1u;
                cb.rangeLo = bands[bi].lo;
                cb.rangeHi = bands[bi].hi;
                UpdateCb(cb);
                ID3D11ShaderResourceView* srvs[4] = {
                    rimHalfMasksB.srv.Get(), nullptr, scratchFullF1C.srv.Get(), rimHMap.srv.Get()
                };
                ID3D11UnorderedAccessView* uavs[1] = { rimGMap.uav.Get() };
                ctx->CSSetShader(csRimSelectG.Get(), nullptr, 0);
                ctx->CSSetShaderResources(7, 4, srvs);
                ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
                ClearComputeBindings();
            }
            if (sw.opt5_rim_limits) {
                // thin_zone4 boost with G_thin (r = 1), gated on not_old_bg_4 (opt5_rim.py:164).
                RunBoxAvg4K(&scratchFullF1A, &scratchFullF1B, &scratchFullF1C, 1, true);
                cb.selectStage = 2u;
                UpdateCb(cb);
                ID3D11ShaderResourceView* srvs[12] = {};
                srvs[1] = srcY[slotA].srv.Get();
                srvs[2] = srcUV[slotA].srv.Get();
                srvs[3] = woY0.srv.Get();
                srvs[4] = woC0.srv.Get();
                srvs[7] = rimHalfMasksB.srv.Get();
                srvs[9] = scratchFullF1C.srv.Get();
                srvs[10] = rimHMap.srv.Get();
                srvs[11] = woFrIdx.srv.Get();
                ID3D11UnorderedAccessView* uavs[1] = { rimGMap.uav.Get() };
                ctx->CSSetShader(csRimSelectG.Get(), nullptr, 0);
                ctx->CSSetShaderResources(0, 12, srvs);
                ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
                ClearComputeBindings();
            }
        }

        if (!sw.soft_share) {
            // !soft_share: exact station6_drawing.py:135-138: al = dilate(fg4, 1), a = box5(al).
            {
                UpdateCb(cb);
                ID3D11ShaderResourceView* sD[1] = { scratchFullF1A.srv.Get() };
                ID3D11UnorderedAccessView* uD[1] = { scratchFullF1B.uav.Get() };
                ctx->CSSetShader(csDilateScalar1.Get(), nullptr, 0);
                ctx->CSSetShaderResources(9, 1, sD);
                ctx->CSSetUnorderedAccessViews(0, 1, uD, nullptr);
                ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
                ClearComputeBindings();
            }
            RunBoxAvg4K(&scratchFullF1B, &scratchFullF1A, &scratchFullF1C, 2, false);
            cb.useSoftShare = 0u;
            UpdateCb(cb);
            ID3D11ShaderResourceView* srvs[12] = {};
            srvs[0] = fg4Post[0].srv.Get();
            srvs[9] = scratchFullF1C.srv.Get();
            ID3D11UnorderedAccessView* uavs[1] = { rimAlphaA.uav.Get() };
            ctx->CSSetShader(csRimAlphaFinalize.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 12, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();
        } else {
            // 5. CSRimEstInit -> scratchFullF1A.
            UpdateCb(cb);
            {
                ID3D11ShaderResourceView* srvs[8] = {};
                srvs[1] = srcY[slotA].srv.Get();
                srvs[2] = srcUV[slotA].srv.Get();
                srvs[3] = woY0.srv.Get();
                srvs[4] = woC0.srv.Get();
                srvs[7] = rimTcHalf.srv.Get();
                ID3D11UnorderedAccessView* uavs[1] = { scratchFullF1A.uav.Get() };
                ctx->CSSetShader(csRimEstInit.Get(), nullptr, 0);
                ctx->CSSetShaderResources(0, 8, srvs);
                ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
                ClearComputeBindings();
            }

            // 6. Optional along(est, G, (1, 2, 4)) when outline_smoothing is ON.
            Tex2DRes* estCur = &scratchFullF1A;
            Tex2DRes* estTmp = &scratchFullF1B;
            if (sw.outline_smoothing) {
                const int steps[3] = { 1, 2, 4 };
                for (int st : steps) {
                    cb.radius = st;
                    UpdateCb(cb);
                    ID3D11ShaderResourceView* srvs[2] = { estCur->srv.Get(), rimGMap.srv.Get() };
                    ID3D11UnorderedAccessView* uavs[1] = { estTmp->uav.Get() };
                    ctx->CSSetShader(csAlongStep.Get(), nullptr, 0);
                    ctx->CSSetShaderResources(9, 2, srvs);
                    ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                    ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
                    ClearComputeBindings();
                    std::swap(estCur, estTmp);
                }
            }

            // 7. CSRimAlphaFinalize -> rimAlphaA (R32_FLOAT).
            UpdateCb(cb);
            {
                ID3D11ShaderResourceView* srvs[12] = {};
                srvs[0] = fg4Post[0].srv.Get();
                srvs[3] = woY0.srv.Get();
                srvs[4] = woC0.srv.Get();
                srvs[7] = rimTcHalf.srv.Get();
                srvs[9] = estCur->srv.Get();
                srvs[10] = rimGMap.srv.Get();
                srvs[11] = woFrIdx.srv.Get();
                ID3D11UnorderedAccessView* uavs[1] = { rimAlphaA.uav.Get() };
                ctx->CSSetShader(csRimAlphaFinalize.Get(), nullptr, 0);
                ctx->CSSetShaderResources(0, 12, srvs);
                ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
                ClearComputeBindings();
            }
        }

        // 8. Foreground local min/max bounds for keep (r=3) OR opt5_rim_limits cascaded bounds.
        {
            UpdateCb(cb);
            ID3D11ShaderResourceView* srvs[12] = {};
            srvs[0] = fg4Post[0].srv.Get();
            srvs[1] = srcY[slotA].srv.Get();
            srvs[2] = srcUV[slotA].srv.Get();
            srvs[3] = woY0.srv.Get();
            srvs[4] = woC0.srv.Get();
            srvs[11] = woFrIdx.srv.Get();
            ID3D11UnorderedAccessView* uavs[1] = { fgBounds4K.uav.Get() };
            ctx->CSSetShader(csInitFgBounds4K.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 12, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
            ClearComputeBindings();

            if (!sw.opt5_rim_limits) {
                RunPoolMax2D(W4, H4, 3, &fgBounds4K, &fgBounds4KTmp, &fgBounds4KSel);
            } else {
                const float scale = std::max(sw.opt5_scale, 1e-3f);
                const int r0_4 = 3 + std::max(1, static_cast<int>(std::lround(2.0f * scale)));
                RunPoolMax2D(W4, H4, r0_4, &fgBounds4K, &fgBounds4KTmp, &fgBounds4K);
                ctx->CopyResource(fgBounds4KSel.tex.Get(), fgBounds4K.tex.Get());
                const float thrs[3] = { 3.0f, 6.0f, 12.0f };
                const int dR4[3] = { 2, 4, 8 };
                for (int sIdx = 0; sIdx < 3; ++sIdx) {
                    RunPoolMax2D(W4, H4, dR4[sIdx], &fgBounds4K, &fgBounds4KTmp, &fgBounds4K);
                    CbCutPrep cbs{};
                    cbs.W4 = W4;
                    cbs.H4 = H4;
                    cbs.selectStage = 0u;
                    cbs.rangeLo = thrs[sIdx];
                    UpdateCb(cbs);
                    ID3D11ShaderResourceView* sSel[4] = {
                        fgBounds4K.srv.Get(), fgBounds4KSel.srv.Get(), nullptr, rimHMap.srv.Get()
                    };
                    ID3D11UnorderedAccessView* uSel[1] = { fgBounds4KTmp.uav.Get() };
                    ctx->CSSetShader(csSelectCascadedBounds.Get(), nullptr, 0);
                    ctx->CSSetShaderResources(7, 4, sSel);
                    ctx->CSSetUnorderedAccessViews(0, 1, uSel, nullptr);
                    ctx->Dispatch(DivUp(W4, 8u), DivUp(H4, 8u), 1u);
                    ClearComputeBindings();
                    ctx->CopyResource(fgBounds4KSel.tex.Get(), fgBounds4KTmp.tex.Get());
                }

                // Half-res chroma cascaded bounds for opt5.
                // Restore CbCutPrep dimensions after the preceding sIdx loop zeroed cbs.W/cbs.H.
                {
                    cb.W4 = W4;
                    cb.H4 = H4;
                    cb.W = W;
                    cb.H = H;
                    UpdateCb(cb);
                    ID3D11ShaderResourceView* srvsC[8] = {};
                    srvsC[2] = srcUV[slotA].srv.Get();
                    srvsC[7] = rimHalfMasksB.srv.Get();
                    ID3D11UnorderedAccessView* uavsC[1] = { fgBoundsHalf.uav.Get() };
                    ctx->CSSetShader(csInitFgBoundsHalfUV.Get(), nullptr, 0);
                    ctx->CSSetShaderResources(0, 8, srvsC);
                    ctx->CSSetUnorderedAccessViews(0, 1, uavsC, nullptr);
                    ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                    ClearComputeBindings();
                }
                const int r0_2 = std::max(2, static_cast<int>(std::lround(3.0f * scale)));
                RunPoolMax2D(W, H, r0_2, &fgBoundsHalf, &fgBoundsHalfTmp, &fgBoundsHalf);
                ctx->CopyResource(fgBoundsHalfSel.tex.Get(), fgBoundsHalf.tex.Get());
                const int dR2[3] = { 1, 2, 4 };
                for (int sIdx = 0; sIdx < 3; ++sIdx) {
                    RunPoolMax2D(W, H, dR2[sIdx], &fgBoundsHalf, &fgBoundsHalfTmp, &fgBoundsHalf);
                    CbCutPrep cbs{};
                    cbs.W4 = W;
                    cbs.H4 = H;
                    cbs.selectStage = 1u;
                    cbs.rangeLo = thrs[sIdx];
                    UpdateCb(cbs);
                    ID3D11ShaderResourceView* sSel[4] = {
                        fgBoundsHalf.srv.Get(), fgBoundsHalfSel.srv.Get(), nullptr, rimHMap.srv.Get()
                    };
                    ID3D11UnorderedAccessView* uSel[1] = { fgBoundsHalfTmp.uav.Get() };
                    ctx->CSSetShader(csSelectCascadedBounds.Get(), nullptr, 0);
                    ctx->CSSetShaderResources(7, 4, sSel);
                    ctx->CSSetUnorderedAccessViews(0, 1, uSel, nullptr);
                    ctx->Dispatch(DivUp(W, 8u), DivUp(H, 8u), 1u);
                    ClearComputeBindings();
                    ctx->CopyResource(fgBoundsHalfSel.tex.Get(), fgBoundsHalfTmp.tex.Get());
                }
            }
        }
    }

    void ReleaseConfiguredResources() {
        for (int i = 0; i < 4; ++i) {
            srcY[i].Reset();
            srcUV[i].Reset();
            halfYuv[i].Reset();
            softHalfYuv[i].Reset();
            preY[i].Reset();
            preUV[i].Reset();
            preValid[i] = false;
            cellF[i].Reset();
            cellG[i].Reset();
            cellCam[i].Reset();
            cellValid[i] = false;
            cellFValid[i] = false;
            cellGValid[i] = false;
            fgZoneUn[i].Reset();
            doubtFlags[i].Reset();
            doubtFlagsValid[i] = false;
            repFlags[i].Reset();
            repFlagsValid[i] = false;
            repHasUnMark[i] = false;
            agreeSamples[i].Reset();
        }
        lastBgAgreeRan = false;
        djPackWaWbValid = { false, false };
        packHasRepSide = { { { false, false }, { false, false } } };
        pendingHalfFrameMs = 0.0;
        pendingHalfFrameDisjoint = false;
        stageARanSinceLastStageB = false;
        ZeroAllTimings();
        lastTimings.disjoint_or_error = queryInitFailed;
        for (int i = 0; i < 2; ++i) {
            fg4Pre[i].Reset();
            fg4Post[i].Reset();
            waWb[i].Reset();
            vaVb[i].Reset();
            maMb[i].Reset();
            baBb[i].Reset();
            tMat[i].Reset();
            fixY0[i].Reset();
            fixC0[i].Reset();
            repAV[i].Reset();
            repBV[i].Reset();
        }
        woY0.Reset();
        woC0.Reset();
        woFrIdx.Reset();
        rimAlphaA.Reset();
        rimGMap.Reset();
        rimHMap.Reset();
        rimHalfMasksA.Reset();
        rimHalfMasksB.Reset();
        rimTcHalf.Reset();
        fgBounds4K.Reset();
        fgBounds4KTmp.Reset();
        fgBounds4KSel.Reset();
        fgBoundsHalf.Reset();
        fgBoundsHalfTmp.Reset();
        fgBoundsHalfSel.Reset();
        shownAlphaA.Reset();
        wTcAnyBuf.Reset();
        frIdxA.Reset();
        frIdxB.Reset();
        frIdxBg.Reset();
        fracA.Reset();
        fracB.Reset();
        tileUnseenBuf.Reset();
        agreeBad.Reset();
        bgWorkA.Reset();
        bgWorkB.Reset();
        bgWorkC.Reset();
        bgFillA.Reset();
        bgFillB.Reset();
        pyrAn.clear();
        pyrUp.clear();
        scratchFullF2.Reset();
        scratchHalfF4.Reset();
        scratchFullF4A.Reset();
        scratchFullF4B.Reset();
        scratchFullF1A.Reset();
        scratchFullF1B.Reset();
        scratchFullF1C.Reset();
        bgY.Reset();
        bgUV.Reset();
        outY.Reset();
        outUV.Reset();
        snapY.Reset();
        snapUV.Reset();
        barRefY.Reset();
        barRefUV.Reset();
        hasBarRef = false;
        sidecarOF.Reset();
        sidecarCF.Reset();
        sidecarFrF.Reset();
        sidecarIdxF.Reset();
        countersBuf.Reset();
        countersStaging.Reset();
        readbackYStaging.Reset();
        readbackUVStaging.Reset();
        readbackFrIdxStaging.Reset();
        p4Out.Reset();
        postBFrIdxParity.Reset();
        readbackP4Staging.Reset();
        p4OutAllocated = false;
        vram = VramBudgetBreakdown{};
        configured = false;
    }
};

DjBaseGpuPipeline::DjBaseGpuPipeline() : impl_(new Impl()) {}

DjBaseGpuPipeline::~DjBaseGpuPipeline() {
    Reset();
    delete impl_;
    impl_ = nullptr;
}

void DjBaseGpuPipeline::Reset() {
    if (!impl_) return;
    impl_->ReleaseConfiguredResources();
    impl_->csBuildHalfFrame.Reset();
    impl_->csPassthroughCopy.Reset();
    impl_->csUpsampleCameraHalf.Reset();
    impl_->csBgInitResidual.Reset();
    impl_->csWeightedBlurH.Reset();
    impl_->csWeightedBlurV.Reset();
    impl_->csCalmOutlierUpdate.Reset();
    impl_->csPyramidInit.Reset();
    impl_->csPyramidDown.Reset();
    impl_->csPyramidBase.Reset();
    impl_->csPyramidUp.Reset();
    impl_->csBgComposeFinal.Reset();
    impl_->csSoft3Half.Reset();
    impl_->csBgAgreeSamples.Reset();
    impl_->csBgAgreeVote.Reset();
    impl_->csBgAssemble.Reset();
    impl_->csBgHoleFill.Reset();
    impl_->csBgFetchLuma.Reset();
    impl_->csBgFetchChroma.Reset();
    impl_->csPrefilterLumaH.Reset();
    impl_->csPrefilterLumaV.Reset();
    impl_->csPrefilterChromaH.Reset();
    impl_->csPrefilterChromaV.Reset();
    impl_->csPullMorph.Reset();
    impl_->csPullBoxH.Reset();
    impl_->csPullBoxVAndProject.Reset();
    impl_->csAlongStep.Reset();
    impl_->csPullFinalize.Reset();
    impl_->csCopyFg4Direct.Reset();
    impl_->csExtractPullFields.Reset();
    impl_->csBoxAvgH.Reset();
    impl_->csBoxAvgV.Reset();
    impl_->csDilateScalar1.Reset();
    impl_->csRimInitFgAndSpeed.Reset();
    impl_->csRimSelectG.Reset();
    impl_->csRimHalfMasksAndTcInit.Reset();
    impl_->csRimTcFallback.Reset();
    impl_->csRimThinDilate.Reset();
    impl_->csRimEstInit.Reset();
    impl_->csRimAlphaFinalize.Reset();
    impl_->csInitFgBounds4K.Reset();
    impl_->csInitFgBoundsHalfUV.Reset();
    impl_->csPoolMaxH.Reset();
    impl_->csPoolMaxV.Reset();
    impl_->csSelectCascadedBounds.Reset();
    impl_->csPasteBLuma.Reset();
    impl_->csPasteBChroma.Reset();
    impl_->csPasteALuma.Reset();
    impl_->csPasteAChroma.Reset();
    impl_->csApplyOpt4MaskAndHold.Reset();
    impl_->csApplyOpt3Water.Reset();
    impl_->csBarClampLockLuma.Reset();
    impl_->csBarClampLockChroma.Reset();
    impl_->csReduceUnsureCounters.Reset();
    impl_->csDrawCornerLabel.Reset();
    impl_->disjointQuery.Reset();
    for (size_t i = 0; i < kPassCount; ++i) {
        impl_->tsStart[i].Reset();
        impl_->tsEnd[i].Reset();
    }
    impl_->passRecorded.fill(false);
    impl_->disjointOpen = false;
    impl_->queryInitFailed = false;
    impl_->extOut = ExternalOutputViews{};
    impl_->extScratch = ExternalScratchViews{};
    impl_->useExternalOutput = false;
    impl_->useExternalScratch = false;
    impl_->enableParityP4Dump = false;
    impl_->lastTimings = StationTimingsMs{};
    impl_->lastTelemetry = FallbackTelemetry{};
    impl_->cbGeneric.Reset();
    impl_->linearClampSampler.Reset();
    impl_->ctx.Reset();
    impl_->device.Reset();
    impl_->owns_device = false;
    impl_->shader_dir.clear();
    impl_->adapter_name.clear();
    impl_->adapter_fallback_warnings.clear();
    impl_->W4 = impl_->H4 = impl_->W = impl_->H = impl_->WC = impl_->HC = 0u;
    impl_->tilesX = impl_->tilesY = 0u;
    impl_->sw = DjBaseSwitches{};
    impl_->initialized = false;
}

bool DjBaseGpuPipeline::Initialize(
    ID3D11Device* external_device,
    ID3D11DeviceContext* external_context,
    const std::string& shader_dir,
    bool prefer_warp,
    std::string* out_error) {
    Reset();
    impl_->shader_dir = shader_dir;

    if (external_device && external_context) {
        impl_->device = external_device;
        impl_->ctx = external_context;
        impl_->owns_device = false;
    } else {
        const D3D_FEATURE_LEVEL reqLevels[1] = { D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL gotLevel = D3D_FEATURE_LEVEL_11_0;
        if (prefer_warp) {
            HRESULT hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, reqLevels, 1, D3D11_SDK_VERSION,
                impl_->device.GetAddressOf(), &gotLevel, impl_->ctx.GetAddressOf());
            if (FAILED(hr)) {
                if (out_error) {
                    std::ostringstream ss;
                    ss << "D3D11CreateDevice (WARP) failed (hr=0x" << std::hex << hr << ")";
                    *out_error = ss.str();
                }
                Reset();
                return false;
            }
        } else {
            const auto candidates = EnumerateHighPerfHardwareAdapters();
            std::ostringstream failLog;
            bool created = false;
            for (size_t i = 0; i < candidates.size(); ++i) {
                impl_->ctx.Reset();
                impl_->device.Reset();
                HRESULT hr = D3D11CreateDevice(
                    candidates[i].Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, reqLevels, 1, D3D11_SDK_VERSION,
                    impl_->device.GetAddressOf(), &gotLevel, impl_->ctx.GetAddressOf());
                if (SUCCEEDED(hr) && impl_->device && impl_->ctx) {
                    created = true;
                    break;
                }
                DXGI_ADAPTER_DESC1 desc{};
                const char* sep = (failLog.tellp() > 0) ? "; " : "";
                if (SUCCEEDED(candidates[i]->GetDesc1(&desc))) {
                    failLog << sep << "adapter[" << i << "] '" << WideDescToUtf8(desc.Description)
                            << "' hr=0x" << std::hex << hr << std::dec;
                } else {
                    failLog << sep << "adapter[" << i << "] hr=0x" << std::hex << hr << std::dec;
                }
            }
            if (!created) {
                impl_->ctx.Reset();
                impl_->device.Reset();
                HRESULT hr = D3D11CreateDevice(
                    nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, reqLevels, 1, D3D11_SDK_VERSION,
                    impl_->device.GetAddressOf(), &gotLevel, impl_->ctx.GetAddressOf());
                if (SUCCEEDED(hr) && impl_->device && impl_->ctx) {
                    created = true;
                } else {
                    const char* sep = (failLog.tellp() > 0) ? "; " : "";
                    failLog << sep << "default hardware hr=0x" << std::hex << hr << std::dec;
                }
            }
            if (!created) {
                if (out_error) {
                    *out_error = "D3D11CreateDevice failed on all hardware adapters (no WARP fallback): "
                        + failLog.str();
                }
                Reset();
                return false;
            }
            if (failLog.tellp() > 0) {
                impl_->adapter_fallback_warnings = failLog.str();
            }
        }
        impl_->owns_device = true;
    }
    impl_->adapter_name = QueryDeviceAdapterName(impl_->device.Get());

    // Create linear clamp sampler for B-spline prefilter fetch.
    {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(impl_->device->CreateSamplerState(&sd, impl_->linearClampSampler.GetAddressOf()))) {
            if (out_error) *out_error = "CreateSamplerState failed";
            Reset();
            return false;
        }
    }

    // Create single dynamic 256-byte constant buffer (b0).
    {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 256u;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(impl_->device->CreateBuffer(&bd, nullptr, impl_->cbGeneric.GetAddressOf()))) {
            if (out_error) *out_error = "CreateBuffer (CB) failed";
            Reset();
            return false;
        }
    }

    // Create per-pass timestamp queries (from pass 1, Claude revision #4).
    {
        D3D11_QUERY_DESC qd{};
        qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        if (FAILED(impl_->device->CreateQuery(&qd, impl_->disjointQuery.GetAddressOf()))) {
            impl_->queryInitFailed = true;
        }
        qd.Query = D3D11_QUERY_TIMESTAMP;
        for (size_t i = 0; i < kPassCount; ++i) {
            if (FAILED(impl_->device->CreateQuery(&qd, impl_->tsStart[i].GetAddressOf()))
                || FAILED(impl_->device->CreateQuery(&qd, impl_->tsEnd[i].GetAddressOf()))) {
                impl_->queryInitFailed = true;
            }
        }
        if (impl_->queryInitFailed) {
            impl_->lastTimings.disjoint_or_error = true;
        }
    }

    // Compile all compute shader entry points cleanly.
    auto c = [&](const char* f, const char* e, ComPtr<ID3D11ComputeShader>* dst) -> bool {
        return impl_->CompileCS(f, e, dst, out_error);
    };
    if (!c("Station1_Time.hlsl", "CSBuildHalfFrame", &impl_->csBuildHalfFrame)
        || !c("Station1_Time.hlsl", "CSPassthroughCopy", &impl_->csPassthroughCopy)
        || !c("Station2_MotionIn.hlsl", "CSUpsampleCameraHalf", &impl_->csUpsampleCameraHalf)
        || !c("Station5_BgMotion.hlsl", "CSBgInitResidual", &impl_->csBgInitResidual)
        || !c("Station5_BgMotion.hlsl", "CSWeightedBlurH", &impl_->csWeightedBlurH)
        || !c("Station5_BgMotion.hlsl", "CSWeightedBlurV", &impl_->csWeightedBlurV)
        || !c("Station5_BgMotion.hlsl", "CSCalmOutlierUpdate", &impl_->csCalmOutlierUpdate)
        || !c("Station5_BgMotion.hlsl", "CSPyramidInit", &impl_->csPyramidInit)
        || !c("Station5_BgMotion.hlsl", "CSPyramidDown", &impl_->csPyramidDown)
        || !c("Station5_BgMotion.hlsl", "CSPyramidBase", &impl_->csPyramidBase)
        || !c("Station5_BgMotion.hlsl", "CSPyramidUp", &impl_->csPyramidUp)
        || !c("Station5_BgMotion.hlsl", "CSBgComposeFinal", &impl_->csBgComposeFinal)
        || !c("Station5_BgFetch.hlsl", "CSSoft3Half", &impl_->csSoft3Half)
        || !c("Station5_BgFetch.hlsl", "CSBgAgreeSamples", &impl_->csBgAgreeSamples)
        || !c("Station5_BgFetch.hlsl", "CSBgAgreeVote", &impl_->csBgAgreeVote)
        || !c("Station5_BgFetch.hlsl", "CSBgAssemble", &impl_->csBgAssemble)
        || !c("Station5_BgFetch.hlsl", "CSBgHoleFill", &impl_->csBgHoleFill)
        || !c("Station5_BgFetch.hlsl", "CSBgFetchLuma", &impl_->csBgFetchLuma)
        || !c("Station5_BgFetch.hlsl", "CSBgFetchChroma", &impl_->csBgFetchChroma)
        || !c("Station6_Prefilter.hlsl", "CSPrefilterLumaH", &impl_->csPrefilterLumaH)
        || !c("Station6_Prefilter.hlsl", "CSPrefilterLumaV", &impl_->csPrefilterLumaV)
        || !c("Station6_Prefilter.hlsl", "CSPrefilterChromaH", &impl_->csPrefilterChromaH)
        || !c("Station6_Prefilter.hlsl", "CSPrefilterChromaV", &impl_->csPrefilterChromaV)
        || !c("Station6_CutPrep.hlsl", "CSPullMorph", &impl_->csPullMorph)
        || !c("Station6_CutPrep.hlsl", "CSPullBoxH", &impl_->csPullBoxH)
        || !c("Station6_CutPrep.hlsl", "CSPullBoxVAndProject", &impl_->csPullBoxVAndProject)
        || !c("Station6_CutPrep.hlsl", "CSAlongStep", &impl_->csAlongStep)
        || !c("Station6_CutPrep.hlsl", "CSPullFinalize", &impl_->csPullFinalize)
        || !c("Station6_CutPrep.hlsl", "CSCopyFg4Direct", &impl_->csCopyFg4Direct)
        || !c("Station6_CutPrep.hlsl", "CSExtractPullFields", &impl_->csExtractPullFields)
        || !c("Station6_CutPrep.hlsl", "CSBoxAvgH", &impl_->csBoxAvgH)
        || !c("Station6_CutPrep.hlsl", "CSBoxAvgV", &impl_->csBoxAvgV)
        || !c("Station6_CutPrep.hlsl", "CSDilateScalar1", &impl_->csDilateScalar1)
        || !c("Station6_CutPrep.hlsl", "CSRimInitFgAndSpeed", &impl_->csRimInitFgAndSpeed)
        || !c("Station6_CutPrep.hlsl", "CSRimSelectG", &impl_->csRimSelectG)
        || !c("Station6_CutPrep.hlsl", "CSRimHalfMasksAndTcInit", &impl_->csRimHalfMasksAndTcInit)
        || !c("Station6_CutPrep.hlsl", "CSRimTcFallback", &impl_->csRimTcFallback)
        || !c("Station6_CutPrep.hlsl", "CSRimThinDilate", &impl_->csRimThinDilate)
        || !c("Station6_CutPrep.hlsl", "CSRimEstInit", &impl_->csRimEstInit)
        || !c("Station6_CutPrep.hlsl", "CSRimAlphaFinalize", &impl_->csRimAlphaFinalize)
        || !c("Station6_CutPrep.hlsl", "CSInitFgBounds4K", &impl_->csInitFgBounds4K)
        || !c("Station6_CutPrep.hlsl", "CSInitFgBoundsHalfUV", &impl_->csInitFgBoundsHalfUV)
        || !c("Station6_CutPrep.hlsl", "CSPoolMaxH", &impl_->csPoolMaxH)
        || !c("Station6_CutPrep.hlsl", "CSPoolMaxV", &impl_->csPoolMaxV)
        || !c("Station6_CutPrep.hlsl", "CSSelectCascadedBounds", &impl_->csSelectCascadedBounds)
        || !c("Station6_Draw.hlsl", "CSPasteBLuma", &impl_->csPasteBLuma)
        || !c("Station6_Draw.hlsl", "CSPasteBChroma", &impl_->csPasteBChroma)
        || !c("Station6_Draw.hlsl", "CSPasteALuma", &impl_->csPasteALuma)
        || !c("Station6_Draw.hlsl", "CSPasteAChroma", &impl_->csPasteAChroma)
        || !c("Station6_Draw.hlsl", "CSApplyOpt4MaskAndHold", &impl_->csApplyOpt4MaskAndHold)
        || !c("Station6_Draw.hlsl", "CSApplyOpt3Water", &impl_->csApplyOpt3Water)
        || !c("Station7_LimitsTelemetry.hlsl", "CSBarClampLockLuma", &impl_->csBarClampLockLuma)
        || !c("Station7_LimitsTelemetry.hlsl", "CSBarClampLockChroma", &impl_->csBarClampLockChroma)
        || !c("Station7_LimitsTelemetry.hlsl", "CSReduceUnsureCounters", &impl_->csReduceUnsureCounters)
        || !c("CornerLabel.hlsl", "CSDrawCornerLabel", &impl_->csDrawCornerLabel)) {
        Reset();
        return false;
    }

    impl_->initialized = true;
    return true;
}

bool DjBaseGpuPipeline::Configure(
    uint32_t full_w,
    uint32_t full_h,
    const DjBaseSwitches& switches,
    std::string* out_error) {
    if (!impl_->initialized) {
        if (out_error) *out_error = "DjBaseGpuPipeline::Configure called before Initialize()";
        return false;
    }
    if (!ValidateSwitches(switches, false, "", out_error)) {
        return false;
    }
    if (full_w == 0u || full_h == 0u || (full_w % 8u) != 0u || (full_h % 8u) != 0u) {
        if (out_error) *out_error = "Frame dimensions must be non-zero multiples of 8";
        return false;
    }
    if (static_cast<uint64_t>(full_w) * static_cast<uint64_t>(full_h) >= kMaxIndex23) {
        if (out_error) *out_error = "Frame pixel count exceeds 23-bit fr_idx contract (< 2^23)";
        return false;
    }

    impl_->ReleaseConfiguredResources();
    impl_->W4 = full_w;
    impl_->H4 = full_h;
    impl_->W = full_w / 2u;
    impl_->H = full_h / 2u;
    impl_->WC = impl_->W / 4u;
    impl_->HC = impl_->H / 4u;
    impl_->tilesX = DivUp(full_w, 16u);
    impl_->tilesY = DivUp(full_h, 16u);
    impl_->sw = switches;

    auto& v = impl_->vram;
    auto mk = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, bool uav, Tex2DRes* dst, uint64_t* b) -> bool {
        return impl_->CreateTex2D(w, h, fmt, uav, dst, b, out_error);
    };

    // 4-slot persistent rings.
    for (int i = 0; i < 4; ++i) {
        if (!mk(impl_->W4, impl_->H4, DXGI_FORMAT_R16_UNORM, false, &impl_->srcY[i], &v.source_ring_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R16G16_UNORM, false, &impl_->srcUV[i], &v.source_ring_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R16G16B16A16_UNORM, true, &impl_->halfYuv[i], &v.half_yuv_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R16G16B16A16_UNORM, true, &impl_->softHalfYuv[i], &v.transient_scratch_bytes)
            || !mk(impl_->WC, impl_->HC, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->cellF[i], &v.motion_cells_bytes)
            || !mk(impl_->WC, impl_->HC, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->cellG[i], &v.motion_cells_bytes)
            || !mk(impl_->WC, impl_->HC, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->cellCam[i], &v.motion_cells_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R8_UINT, false, &impl_->fgZoneUn[i], &v.masks_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R8_UINT, true, &impl_->doubtFlags[i], &v.masks_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R8_UINT, true, &impl_->repFlags[i], &v.transient_scratch_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->agreeSamples[i], &v.transient_scratch_bytes)) {
            return false;
        }
        if (switches.part_pixel_luma) {
            if (!mk(impl_->W4, impl_->H4, DXGI_FORMAT_R16G16_SNORM, true, &impl_->preY[i], &v.prefilter_bytes)
                || !mk(impl_->W, impl_->H, DXGI_FORMAT_R16G16B16A16_SNORM, true, &impl_->preUV[i], &v.prefilter_bytes)) {
                return false;
            }
        }
    }

    // 2-slot active pair buffers (fg4Pre has ONLY 2 slots per Design C Section 4!).
    for (int i = 0; i < 2; ++i) {
        if (!mk(impl_->W4, impl_->H4, DXGI_FORMAT_R8_UINT, false, &impl_->fg4Pre[i], &v.masks_bytes)
            || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R8_UINT, true, &impl_->fg4Post[i], &v.masks_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->waWb[i], &v.motion_fields_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &impl_->vaVb[i], &v.motion_fields_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &impl_->maMb[i], &v.motion_fields_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->baBb[i], &v.motion_fields_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32_FLOAT, false, &impl_->tMat[i], &v.transient_scratch_bytes)
            || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R16_UNORM, false, &impl_->fixY0[i], &v.transient_scratch_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R16G16_UNORM, false, &impl_->fixC0[i], &v.transient_scratch_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32_FLOAT, false, &impl_->repAV[i], &v.transient_scratch_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32_FLOAT, false, &impl_->repBV[i], &v.transient_scratch_bytes)) {
            return false;
        }
    }

    // Closest rim prep & bounds.
    if (!mk(impl_->W4, impl_->H4, DXGI_FORMAT_R16_UNORM, true, &impl_->woY0, &v.rim_data_bytes)
        || !mk(impl_->W, impl_->H, DXGI_FORMAT_R16G16_UNORM, true, &impl_->woC0, &v.rim_data_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32_UINT, true, &impl_->woFrIdx, &v.rim_data_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32_FLOAT, true, &impl_->rimAlphaA, &v.rim_data_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32_FLOAT, true, &impl_->rimGMap, &v.rim_data_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32_FLOAT, true, &impl_->rimHMap, &v.rim_data_bytes)
        || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->rimHalfMasksA, &v.transient_scratch_bytes)
        || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->rimHalfMasksB, &v.transient_scratch_bytes)
        || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->rimTcHalf, &v.transient_scratch_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->fgBounds4K, &v.transient_scratch_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->fgBounds4KTmp, &v.transient_scratch_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->fgBounds4KSel, &v.rim_data_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32_FLOAT, true, &impl_->shownAlphaA, &v.transient_scratch_bytes)
        || !impl_->CreateStructBuf(1u, sizeof(uint32_t), &impl_->wTcAnyBuf, &v.transient_scratch_bytes, out_error)) {
        return false;
    }
    if (switches.opt5_rim_limits) {
        if (!mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->fgBoundsHalf, &v.transient_scratch_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->fgBoundsHalfTmp, &v.transient_scratch_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->fgBoundsHalfSel, &v.rim_data_bytes)) {
            return false;
        }
    }

    // Packed fr_idx, subpixel frac, tile unseen buffer, agreement bad mask.
    if (!mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32_UINT, true, &impl_->frIdxA, &v.fr_idx_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32_UINT, true, &impl_->frIdxB, &v.transient_scratch_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32_UINT, true, &impl_->frIdxBg, &v.transient_scratch_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R16G16_UNORM, true, &impl_->fracA, &v.transient_scratch_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R16G16_UNORM, true, &impl_->fracB, &v.transient_scratch_bytes)
        || !impl_->CreateStructBuf(impl_->tilesX * impl_->tilesY, sizeof(uint32_t), &impl_->tileUnseenBuf, &v.transient_scratch_bytes, out_error)
        || !mk(impl_->W, impl_->H, DXGI_FORMAT_R8_UINT, true, &impl_->agreeBad, &v.transient_scratch_bytes)) {
        return false;
    }

    // Half-res bg calm/fill work + pull-push pyramid (while min(w, h) > 4).
    if (!mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->bgWorkA, &v.transient_scratch_bytes)
        || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->bgWorkB, &v.transient_scratch_bytes)
        || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->bgWorkC, &v.transient_scratch_bytes)
        || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->bgFillA, &v.transient_scratch_bytes)
        || !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->bgFillB, &v.transient_scratch_bytes)) {
        return false;
    }
    {
        uint32_t pw = impl_->W;
        uint32_t ph = impl_->H;
        while (true) {
            Tex2DRes lvAn{}, lvUp{};
            if (!mk(pw, ph, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &lvAn, &v.transient_scratch_bytes)
                || !mk(pw, ph, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &lvUp, &v.transient_scratch_bytes)) {
                return false;
            }
            impl_->pyrAn.push_back(std::move(lvAn));
            impl_->pyrUp.push_back(std::move(lvUp));
            if (std::min(pw, ph) <= 4u) {
                break;
            }
            pw = (pw + (pw % 2u)) / 2u;
            ph = (ph + (ph % 2u)) / 2u;
        }
    }

    // 4K transient scratch (prefilter H, outline_pull, along).
    const bool extFullF2Bound = impl_->useExternalScratch && impl_->extScratch.full_f2_srv && impl_->extScratch.full_f2_uav;
    const bool extHalfF4Bound = impl_->useExternalScratch && impl_->extScratch.half_f4_srv && impl_->extScratch.half_f4_uav;
    if ((!extFullF2Bound && !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32G32_FLOAT, true, &impl_->scratchFullF2, &v.transient_scratch_bytes))
        || (!extHalfF4Bound && !mk(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->scratchHalfF4, &v.transient_scratch_bytes))
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->scratchFullF4A, &v.transient_scratch_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->scratchFullF4B, &v.transient_scratch_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32_FLOAT, true, &impl_->scratchFullF1A, &v.transient_scratch_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32_FLOAT, true, &impl_->scratchFullF1B, &v.transient_scratch_bytes)
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32_FLOAT, true, &impl_->scratchFullF1C, &v.transient_scratch_bytes)) {
        return false;
    }

    // Output targets, background plate, snapshot, bar ref (opt2), sidecar (opt3).
    const bool extOutBound = impl_->useExternalOutput
        && impl_->extOut.out_y_tex && impl_->extOut.out_y_uav
        && impl_->extOut.out_uv_tex && impl_->extOut.out_uv_uav;
    if (!mk(impl_->W4, impl_->H4, DXGI_FORMAT_R16_UNORM, true, &impl_->bgY, &v.output_ring_bytes)
        || !mk(impl_->W, impl_->H, DXGI_FORMAT_R16G16_UNORM, true, &impl_->bgUV, &v.output_ring_bytes)
        || (!extOutBound && !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R16_UNORM, true, &impl_->outY, &v.output_ring_bytes))
        || (!extOutBound && !mk(impl_->W, impl_->H, DXGI_FORMAT_R16G16_UNORM, true, &impl_->outUV, &v.output_ring_bytes))
        || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R16_UNORM, false, &impl_->snapY, &v.transient_scratch_bytes)
        || !mk(impl_->W, impl_->H, DXGI_FORMAT_R16G16_UNORM, false, &impl_->snapUV, &v.transient_scratch_bytes)) {
        return false;
    }
    if (switches.opt2_black_bar) {
        if (!mk(impl_->W4, impl_->H4, DXGI_FORMAT_R16_UNORM, false, &impl_->barRefY, &v.transient_scratch_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R16G16_UNORM, false, &impl_->barRefUV, &v.transient_scratch_bytes)) {
            return false;
        }
    }
    if (switches.opt3_water_alone) {
        if (!mk(impl_->W4, impl_->H4, DXGI_FORMAT_R16_UNORM, false, &impl_->sidecarOF, &v.transient_scratch_bytes)
            || !mk(impl_->W, impl_->H, DXGI_FORMAT_R16G16_UNORM, false, &impl_->sidecarCF, &v.transient_scratch_bytes)
            || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R8_UINT, false, &impl_->sidecarFrF, &v.transient_scratch_bytes)
            || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32_UINT, true, &impl_->sidecarIdxF, &v.transient_scratch_bytes)) {
            return false;
        }
    }

    // Telemetry counters + staging readback buffers (12 uint32 = 48 B readback).
    if (!impl_->CreateStructBuf(12u, sizeof(uint32_t), &impl_->countersBuf, &v.transient_scratch_bytes, out_error)) {
        return false;
    }
    {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 12u * sizeof(uint32_t);
        bd.Usage = D3D11_USAGE_STAGING;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(impl_->device->CreateBuffer(&bd, nullptr, impl_->countersStaging.GetAddressOf()))) {
            if (out_error) *out_error = "CreateBuffer (countersStaging) failed";
            return false;
        }
    }

    // Zero-initialize fresh VRAM on doubt/rep/agree flags so no uninitialized VRAM ever leaks.
    {
        const UINT zero4[4] = { 0u, 0u, 0u, 0u };
        for (int i = 0; i < 4; ++i) {
            impl_->ctx->ClearUnorderedAccessViewUint(impl_->doubtFlags[i].uav.Get(), zero4);
            impl_->ctx->ClearUnorderedAccessViewUint(impl_->repFlags[i].uav.Get(), zero4);
        }
        impl_->ctx->ClearUnorderedAccessViewUint(impl_->agreeBad.uav.Get(), zero4);
    }
    auto mkStaging = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, ComPtr<ID3D11Texture2D>* dst, const char* label) -> bool {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        const HRESULT hr = impl_->device->CreateTexture2D(&td, nullptr, dst->GetAddressOf());
        if (FAILED(hr) && out_error) {
            std::ostringstream ss;
            ss << "CreateTexture2D (" << label << ", " << w << "x" << h
               << ", fmt=" << static_cast<uint32_t>(fmt)
               << ", hr=0x" << std::hex << hr << ") failed";
            *out_error = ss.str();
        }
        return SUCCEEDED(hr);
    };
    if (!mkStaging(impl_->W4, impl_->H4, DXGI_FORMAT_R16_UNORM, &impl_->readbackYStaging, "readbackYStaging")
        || !mkStaging(impl_->W, impl_->H, DXGI_FORMAT_R16G16_UNORM, &impl_->readbackUVStaging, "readbackUVStaging")
        || !mkStaging(impl_->W4, impl_->H4, DXGI_FORMAT_R32_UINT, &impl_->readbackFrIdxStaging, "readbackFrIdxStaging")) {
        return false;
    }
    if (impl_->enableParityP4Dump) {
        if (!mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32G32_FLOAT, true, &impl_->p4Out, &v.transient_scratch_bytes)
            || !mk(impl_->W4, impl_->H4, DXGI_FORMAT_R32_UINT, false, &impl_->postBFrIdxParity, &v.transient_scratch_bytes)
            || !mkStaging(impl_->W4, impl_->H4, DXGI_FORMAT_R32G32_FLOAT, &impl_->readbackP4Staging, "readbackP4Staging")) {
            return false;
        }
        impl_->p4OutAllocated = true;
    }

    v.total_standalone_bytes = v.source_ring_bytes + v.half_yuv_bytes + v.prefilter_bytes
        + v.motion_cells_bytes + v.masks_bytes + v.motion_fields_bytes + v.rim_data_bytes
        + v.fr_idx_bytes + v.output_ring_bytes + v.transient_scratch_bytes;
    // Player-added estimate excludes skeleton-owned source_ring (kP13SourceRing) & motion_cells (kP2/kP7).
    v.player_added_estimate_bytes = v.total_standalone_bytes - v.source_ring_bytes - v.motion_cells_bytes;

    impl_->configured = true;
    return true;
}

void DjBaseGpuPipeline::BindExternalOutputTargets(const ExternalOutputViews* external_out) {
    if (!impl_) return;
    if (external_out && external_out->out_y_tex && external_out->out_y_uav
        && external_out->out_uv_tex && external_out->out_uv_uav) {
        impl_->extOut = *external_out;
        impl_->useExternalOutput = true;
    } else {
        impl_->extOut = ExternalOutputViews{};
        impl_->useExternalOutput = false;
        if (impl_->configured && (!impl_->outY.tex || !impl_->outY.uav || !impl_->outUV.tex || !impl_->outUV.uav)) {
            std::string err;
            auto& v = impl_->vram;
            if (!impl_->outY.tex || !impl_->outY.uav) {
                impl_->outY.Reset();
                if (!impl_->CreateTex2D(impl_->W4, impl_->H4, DXGI_FORMAT_R16_UNORM, true, &impl_->outY, &v.output_ring_bytes, &err)) {
                    OutputDebugStringA(("DjBaseGpuPipeline::BindExternalOutputTargets outY fallback failed: " + err + "\n").c_str());
                }
            }
            if (!impl_->outUV.tex || !impl_->outUV.uav) {
                impl_->outUV.Reset();
                if (!impl_->CreateTex2D(impl_->W, impl_->H, DXGI_FORMAT_R16G16_UNORM, true, &impl_->outUV, &v.output_ring_bytes, &err)) {
                    OutputDebugStringA(("DjBaseGpuPipeline::BindExternalOutputTargets outUV fallback failed: " + err + "\n").c_str());
                }
            }
            v.total_standalone_bytes = v.source_ring_bytes + v.half_yuv_bytes + v.prefilter_bytes
                + v.motion_cells_bytes + v.masks_bytes + v.motion_fields_bytes + v.rim_data_bytes
                + v.fr_idx_bytes + v.output_ring_bytes + v.transient_scratch_bytes;
            v.player_added_estimate_bytes = v.total_standalone_bytes - v.source_ring_bytes - v.motion_cells_bytes;
        }
    }
}

void DjBaseGpuPipeline::BindExternalScratchPool(const ExternalScratchViews* external_scratch) {
    if (!impl_) return;
    if (external_scratch) {
        impl_->extScratch = *external_scratch;
        impl_->useExternalScratch = true;
    } else {
        impl_->extScratch = ExternalScratchViews{};
        impl_->useExternalScratch = false;
    }
    if (impl_->configured) {
        const bool needFullF2 = (!impl_->scratchFullF2.tex || !impl_->scratchFullF2.srv || !impl_->scratchFullF2.uav)
            && !(impl_->useExternalScratch && impl_->extScratch.full_f2_srv && impl_->extScratch.full_f2_uav);
        const bool needHalfF4 = (!impl_->scratchHalfF4.tex || !impl_->scratchHalfF4.srv || !impl_->scratchHalfF4.uav)
            && !(impl_->useExternalScratch && impl_->extScratch.half_f4_srv && impl_->extScratch.half_f4_uav);
        if (needFullF2 || needHalfF4) {
            std::string err;
            auto& v = impl_->vram;
            if (needFullF2) {
                impl_->scratchFullF2.Reset();
                if (!impl_->CreateTex2D(impl_->W4, impl_->H4, DXGI_FORMAT_R32G32_FLOAT, true, &impl_->scratchFullF2, &v.transient_scratch_bytes, &err)) {
                    OutputDebugStringA(("DjBaseGpuPipeline::BindExternalScratchPool fullF2 fallback failed: " + err + "\n").c_str());
                }
            }
            if (needHalfF4) {
                impl_->scratchHalfF4.Reset();
                if (!impl_->CreateTex2D(impl_->W, impl_->H, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &impl_->scratchHalfF4, &v.transient_scratch_bytes, &err)) {
                    OutputDebugStringA(("DjBaseGpuPipeline::BindExternalScratchPool halfF4 fallback failed: " + err + "\n").c_str());
                }
            }
            v.total_standalone_bytes = v.source_ring_bytes + v.half_yuv_bytes + v.prefilter_bytes
                + v.motion_cells_bytes + v.masks_bytes + v.motion_fields_bytes + v.rim_data_bytes
                + v.fr_idx_bytes + v.output_ring_bytes + v.transient_scratch_bytes;
            v.player_added_estimate_bytes = v.total_standalone_bytes - v.source_ring_bytes - v.motion_cells_bytes;
        }
    }
}

bool DjBaseGpuPipeline::UploadSourceFrame(
    int32_t ring_slot,
    const HostSourceFrame16& frame,
    std::string* out_error) {
    if (!impl_->configured || ring_slot < 0 || ring_slot >= 4) {
        if (out_error) *out_error = "Invalid ring_slot or unconfigured pipeline in UploadSourceFrame";
        return false;
    }
    if (!frame.y_u16 || !frame.uv_interleaved_u16) {
        if (out_error) *out_error = "Null source plane pointer in UploadSourceFrame";
        return false;
    }
    if ((frame.y_row_stride_u16 != 0u && frame.y_row_stride_u16 < impl_->W4)
        || (frame.uv_row_stride_u16 != 0u && frame.uv_row_stride_u16 < impl_->W * 2u)) {
        if (out_error) *out_error = "Insufficient row stride in UploadSourceFrame";
        return false;
    }

    const uint32_t yRowBytes = (frame.y_row_stride_u16 > 0u ? frame.y_row_stride_u16 : impl_->W4) * sizeof(uint16_t);
    const uint32_t uvRowBytes = (frame.uv_row_stride_u16 > 0u ? frame.uv_row_stride_u16 : (impl_->W * 2u)) * sizeof(uint16_t);
    impl_->ctx->UpdateSubresource(impl_->srcY[ring_slot].tex.Get(), 0, nullptr, frame.y_u16, yRowBytes, 0);
    impl_->ctx->UpdateSubresource(impl_->srcUV[ring_slot].tex.Get(), 0, nullptr, frame.uv_interleaved_u16, uvRowBytes, 0);
    impl_->preValid[ring_slot] = false;
    impl_->cellValid[ring_slot] = false;
    impl_->cellFValid[ring_slot] = false;
    impl_->cellGValid[ring_slot] = false;
    const UINT zero4[4] = { 0u, 0u, 0u, 0u };
    impl_->ctx->ClearUnorderedAccessViewUint(impl_->doubtFlags[ring_slot].uav.Get(), zero4);
    impl_->ctx->ClearUnorderedAccessViewUint(impl_->repFlags[ring_slot].uav.Get(), zero4);
    impl_->doubtFlagsValid[ring_slot] = false;
    impl_->repFlagsValid[ring_slot] = false;
    impl_->repHasUnMark[ring_slot] = false;

    // Build half-res YUV I_half (standalone stand-in for skeleton product kP1HalfLuma)
    // and accumulate A1_HalfFrame GPU timestamp cleanly into pendingHalfFrameMs.
    impl_->BeginTimingsBlock();
    impl_->MarkPassStart(GpuPassId::A1_HalfFrame);
    CbStation1 cb{ impl_->W4, impl_->H4, impl_->W, impl_->H };
    impl_->UpdateCb(cb);
    ID3D11ShaderResourceView* srvs[2] = { impl_->srcY[ring_slot].srv.Get(), impl_->srcUV[ring_slot].srv.Get() };
    ID3D11UnorderedAccessView* uavs[1] = { impl_->halfYuv[ring_slot].uav.Get() };
    impl_->ctx->CSSetShader(impl_->csBuildHalfFrame.Get(), nullptr, 0);
    impl_->ctx->CSSetShaderResources(0, 2, srvs);
    impl_->ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
    impl_->ctx->Dispatch(DivUp(impl_->W, 8u), DivUp(impl_->H, 8u), 1u);
    impl_->ClearComputeBindings();
    impl_->MarkPassEnd(GpuPassId::A1_HalfFrame);
    bool halfDisjoint = false;
    impl_->pendingHalfFrameMs += impl_->EndAndResolveSinglePassMs(GpuPassId::A1_HalfFrame, &halfDisjoint);
    if (halfDisjoint) {
        impl_->pendingHalfFrameDisjoint = true;
    }
    return true;
}

bool DjBaseGpuPipeline::UploadStation2Cells(
    int32_t ring_slot,
    const HostMotionCellInput& cells,
    std::string* out_error) {
    if (!impl_->configured || ring_slot < 0 || ring_slot >= 4) {
        if (out_error) *out_error = "Invalid ring_slot or unconfigured pipeline in UploadStation2Cells";
        return false;
    }
    const uint32_t rowBytes = impl_->WC * 4u * sizeof(float);
    if (cells.f_xye_tf) {
        impl_->ctx->UpdateSubresource(impl_->cellF[ring_slot].tex.Get(), 0, nullptr, cells.f_xye_tf, rowBytes, 0);
        impl_->cellFValid[ring_slot] = true;
    }
    if (cells.g_xye_tg) {
        impl_->ctx->UpdateSubresource(impl_->cellG[ring_slot].tex.Get(), 0, nullptr, cells.g_xye_tg, rowBytes, 0);
        impl_->cellGValid[ring_slot] = true;
    }
    if (cells.cam_wa_wb) {
        impl_->ctx->UpdateSubresource(impl_->cellCam[ring_slot].tex.Get(), 0, nullptr, cells.cam_wa_wb, rowBytes, 0);
        impl_->cellValid[ring_slot] = true;
        // Clear stale .djpack wa_wb flag so RunStageA upsamples the newly uploaded cell camera.
        impl_->djPackWaWbValid = { false, false };
    }
    return true;
}

bool DjBaseGpuPipeline::UploadDjPackFrame(
    int32_t ring_slot,
    int32_t pair_slot,
    const LoadedDjPack& pack,
    std::string* out_error) {
    if (!impl_->configured || ring_slot < 0 || ring_slot >= 4 || pair_slot < -1 || pair_slot > 1) {
        if (out_error) *out_error = "Invalid slot index or unconfigured pipeline in UploadDjPackFrame";
        return false;
    }
    const UINT zero4[4] = { 0u, 0u, 0u, 0u };
    auto failClearFlags = [&]() -> bool {
        impl_->ctx->ClearUnorderedAccessViewUint(impl_->doubtFlags[ring_slot].uav.Get(), zero4);
        impl_->ctx->ClearUnorderedAccessViewUint(impl_->repFlags[ring_slot].uav.Get(), zero4);
        impl_->doubtFlagsValid[ring_slot] = false;
        impl_->repFlagsValid[ring_slot] = false;
        impl_->repHasUnMark[ring_slot] = false;
        if (pair_slot >= 0) {
            impl_->djPackWaWbValid[pair_slot] = false;
            impl_->packHasRepSide[pair_slot] = { false, false };
        }
        return false;
    };

    if (pack.header.W4 != impl_->W4 || pack.header.H4 != impl_->H4) {
        if (out_error) *out_error = ".djpack dimensions do not match configured pipeline dimensions";
        return failClearFlags();
    }

    // Atomic pre-validation pass: validate ALL required and present optional tensors BEFORE
    // mutating any GPU texture or *Valid / packHasRepSide state.
    const DjPackTensorView* tvFgZoneUn = pack.FindTensor("fg_zone_un");
    if (!ValidateDjTensorView(tvFgZoneUn, "fg_zone_un", DjDxgiFormat::kR8_UINT, impl_->W, impl_->H, out_error)) {
        return failClearFlags();
    }

    const DjPackTensorView* tvDoubtFlags = pack.FindTensor("doubt_flags");
    if (tvDoubtFlags != nullptr) {
        if (!ValidateDjTensorView(tvDoubtFlags, "doubt_flags", DjDxgiFormat::kR8_UINT, impl_->W, impl_->H, out_error)) {
            return failClearFlags();
        }
    }

    const bool hasRepaired = (pack.header.flags & DjPackFlags::kHasRepaired) != 0u;
    const DjPackTensorView* tvRepFlags = nullptr;
    if (hasRepaired) {
        tvRepFlags = pack.FindTensor("rep_flags");
        if (!ValidateDjTensorView(tvRepFlags, "rep_flags", DjDxgiFormat::kR8_UINT, impl_->W, impl_->H, out_error)) {
            return failClearFlags();
        }
    }

    const DjPackTensorView* tvFg4Pre = nullptr;
    const DjPackTensorView* tvWaWb = nullptr;
    const DjPackTensorView* tvVaVb = nullptr;
    const DjPackTensorView* tvMaMb = nullptr;
    const DjPackTensorView* tvTMat = nullptr;
    const DjPackTensorView* tvFixY0 = nullptr;
    const DjPackTensorView* tvFixC0 = nullptr;
    const DjPackTensorView* tvRepAV = nullptr;
    const DjPackTensorView* tvRepBV = nullptr;
    const bool hasFixBg = (pack.header.flags & DjPackFlags::kHasFixBg) != 0u;

    if (pair_slot >= 0) {
        tvFg4Pre = pack.FindTensor("fg4_pre_pull");
        tvWaWb = pack.FindTensor("wa_wb");
        tvVaVb = pack.FindTensor("va_vb");
        tvMaMb = pack.FindTensor("ma_mb");
        tvTMat = pack.FindTensor("T_mat");
        if (!ValidateDjTensorView(tvFg4Pre, "fg4_pre_pull", DjDxgiFormat::kR8_UINT, impl_->W4, impl_->H4, out_error)
            || !ValidateDjTensorView(tvWaWb, "wa_wb", DjDxgiFormat::kR32G32B32A32_FLOAT, impl_->W, impl_->H, out_error)
            || !ValidateDjTensorView(tvVaVb, "va_vb", DjDxgiFormat::kR32G32B32A32_FLOAT, impl_->W, impl_->H, out_error)
            || !ValidateDjTensorView(tvMaMb, "ma_mb", DjDxgiFormat::kR32G32B32A32_FLOAT, impl_->W, impl_->H, out_error)
            || !ValidateDjTensorView(tvTMat, "T_mat", DjDxgiFormat::kR32_FLOAT, impl_->W, impl_->H, out_error)) {
            return failClearFlags();
        }
        if (hasFixBg) {
            tvFixY0 = pack.FindTensor("fix_Y0");
            tvFixC0 = pack.FindTensor("fix_C0");
            if (!ValidateDjTensorView(tvFixY0, "fix_Y0", DjDxgiFormat::kR16_UNORM, impl_->W4, impl_->H4, out_error)
                || !ValidateDjTensorView(tvFixC0, "fix_C0", DjDxgiFormat::kR16G16_UNORM, impl_->W, impl_->H, out_error)) {
                return failClearFlags();
            }
        }
        if (hasRepaired) {
            tvRepAV = pack.FindTensor("rep_a_v");
            tvRepBV = pack.FindTensor("rep_b_v");
            if (!ValidateDjTensorView(tvRepAV, "rep_a_v", DjDxgiFormat::kR32G32_FLOAT, impl_->W, impl_->H, out_error)
                || !ValidateDjTensorView(tvRepBV, "rep_b_v", DjDxgiFormat::kR32G32_FLOAT, impl_->W, impl_->H, out_error)) {
                return failClearFlags();
            }
        }
    }

    // All validations passed — commit GPU uploads and state atomically.
    impl_->ctx->UpdateSubresource(impl_->fgZoneUn[ring_slot].tex.Get(), 0, nullptr, tvFgZoneUn->raw_bytes, tvFgZoneUn->row_pitch, 0);

    if (tvDoubtFlags != nullptr) {
        impl_->ctx->UpdateSubresource(impl_->doubtFlags[ring_slot].tex.Get(), 0, nullptr, tvDoubtFlags->raw_bytes, tvDoubtFlags->row_pitch, 0);
        impl_->doubtFlagsValid[ring_slot] = true;
    } else {
        impl_->ctx->ClearUnorderedAccessViewUint(impl_->doubtFlags[ring_slot].uav.Get(), zero4);
        impl_->doubtFlagsValid[ring_slot] = false;
    }

    if (hasRepaired) {
        impl_->ctx->UpdateSubresource(impl_->repFlags[ring_slot].tex.Get(), 0, nullptr, tvRepFlags->raw_bytes, tvRepFlags->row_pitch, 0);
        impl_->repFlagsValid[ring_slot] = true;
        impl_->repHasUnMark[ring_slot] = (pack.header.flags_ext & DjPackFlagsExt::kHasRepUnMark) != 0u;
    } else {
        impl_->ctx->ClearUnorderedAccessViewUint(impl_->repFlags[ring_slot].uav.Get(), zero4);
        impl_->repFlagsValid[ring_slot] = false;
        impl_->repHasUnMark[ring_slot] = false;
    }

    if (pair_slot >= 0) {
        impl_->ctx->UpdateSubresource(impl_->fg4Pre[pair_slot].tex.Get(), 0, nullptr, tvFg4Pre->raw_bytes, tvFg4Pre->row_pitch, 0);
        impl_->ctx->UpdateSubresource(impl_->waWb[pair_slot].tex.Get(), 0, nullptr, tvWaWb->raw_bytes, tvWaWb->row_pitch, 0);
        impl_->ctx->UpdateSubresource(impl_->vaVb[pair_slot].tex.Get(), 0, nullptr, tvVaVb->raw_bytes, tvVaVb->row_pitch, 0);
        impl_->ctx->UpdateSubresource(impl_->maMb[pair_slot].tex.Get(), 0, nullptr, tvMaMb->raw_bytes, tvMaMb->row_pitch, 0);
        impl_->ctx->UpdateSubresource(impl_->tMat[pair_slot].tex.Get(), 0, nullptr, tvTMat->raw_bytes, tvTMat->row_pitch, 0);
        impl_->djPackWaWbValid[pair_slot] = true;

        if (hasFixBg) {
            impl_->ctx->UpdateSubresource(impl_->fixY0[pair_slot].tex.Get(), 0, nullptr, tvFixY0->raw_bytes, tvFixY0->row_pitch, 0);
            impl_->ctx->UpdateSubresource(impl_->fixC0[pair_slot].tex.Get(), 0, nullptr, tvFixC0->raw_bytes, tvFixC0->row_pitch, 0);
        }

        impl_->packHasRepSide[pair_slot] = { false, false };
        if (hasRepaired) {
            impl_->ctx->UpdateSubresource(impl_->repAV[pair_slot].tex.Get(), 0, nullptr, tvRepAV->raw_bytes, tvRepAV->row_pitch, 0);
            impl_->ctx->UpdateSubresource(impl_->repBV[pair_slot].tex.Get(), 0, nullptr, tvRepBV->raw_bytes, tvRepBV->row_pitch, 0);
            const bool extA = (pack.header.flags_ext & DjPackFlagsExt::kHasRepairedA) != 0u;
            const bool extB = (pack.header.flags_ext & DjPackFlagsExt::kHasRepairedB) != 0u;
            if (extA || extB) {
                impl_->packHasRepSide[pair_slot] = { extA, extB };
            } else {
                // Backward-compatible fallback for packs without per-side flags_ext bits: scan rep_flags.
                bool anyA = false;
                bool anyB = false;
                for (uint32_t y = 0; y < tvRepFlags->height && !(anyA && anyB); ++y) {
                    const uint8_t* row = tvRepFlags->raw_bytes + static_cast<size_t>(y) * tvRepFlags->row_pitch;
                    for (uint32_t x = 0; x < tvRepFlags->width; ++x) {
                        if ((row[x] & RepFlagsBits::kOnA) != 0u) anyA = true;
                        if ((row[x] & RepFlagsBits::kOnB) != 0u) anyB = true;
                    }
                }
                impl_->packHasRepSide[pair_slot] = { anyA, anyB };
            }
        }
    }
    return true;
}

bool DjBaseGpuPipeline::UploadDjPairSidecar(const LoadedDjPair& pair_sidecar, std::string* out_error) {
    if (!impl_->configured) {
        if (out_error) *out_error = "Unconfigured pipeline in UploadDjPairSidecar";
        return false;
    }
    if (pair_sidecar.header.W4 != impl_->W4 || pair_sidecar.header.H4 != impl_->H4) {
        if (out_error) *out_error = ".djpair dimensions do not match configured pipeline";
        return false;
    }
    if (!impl_->sw.opt3_water_alone || !impl_->sidecarOF.tex || !impl_->sidecarCF.tex
        || !impl_->sidecarFrF.tex || !impl_->sidecarIdxF.tex) {
        return true;
    }
    if (pair_sidecar.header.water_mode == static_cast<uint32_t>(DjPairWaterMode::BaseF)) {
        const DjPackTensorView* oF = pair_sidecar.FindTensor("O_F");
        const DjPackTensorView* cF = pair_sidecar.FindTensor("C_F");
        const DjPackTensorView* frF = pair_sidecar.FindTensor("fr_F");
        const DjPackTensorView* idxF = pair_sidecar.FindTensor("idx_F");
        if (!ValidateDjTensorView(oF, "O_F", DjDxgiFormat::kR16_UNORM, impl_->W4, impl_->H4, out_error)
            || !ValidateDjTensorView(cF, "C_F", DjDxgiFormat::kR16G16_UNORM, impl_->W, impl_->H, out_error)
            || !ValidateDjTensorView(frF, "fr_F", DjDxgiFormat::kR8_UINT, impl_->W4, impl_->H4, out_error)
            || (idxF && !ValidateDjTensorView(idxF, "idx_F", DjDxgiFormat::kR32_UINT, impl_->W4, impl_->H4, out_error))) {
            return false;
        }
        impl_->ctx->UpdateSubresource(impl_->sidecarOF.tex.Get(), 0, nullptr, oF->raw_bytes, oF->row_pitch, 0);
        impl_->ctx->UpdateSubresource(impl_->sidecarCF.tex.Get(), 0, nullptr, cF->raw_bytes, cF->row_pitch, 0);
        impl_->ctx->UpdateSubresource(impl_->sidecarFrF.tex.Get(), 0, nullptr, frF->raw_bytes, frF->row_pitch, 0);

        if (idxF) {
            impl_->ctx->UpdateSubresource(impl_->sidecarIdxF.tex.Get(), 0, nullptr, idxF->raw_bytes, idxF->row_pitch, 0);
        } else {
            const UINT invalidVal[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
            impl_->ctx->ClearUnorderedAccessViewUint(impl_->sidecarIdxF.uav.Get(), invalidVal);
        }
    } else {
        const UINT invalidVal[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
        impl_->ctx->ClearUnorderedAccessViewUint(impl_->sidecarIdxF.uav.Get(), invalidVal);
    }
    return true;
}

bool DjBaseGpuPipeline::UploadCanonicalBarRef(const HostSourceFrame16& bar_ref, std::string* out_error) {
    if (!impl_->configured || !bar_ref.y_u16 || !bar_ref.uv_interleaved_u16) {
        if (out_error) *out_error = "Invalid bar_ref or unconfigured pipeline in UploadCanonicalBarRef";
        return false;
    }
    if (!impl_->sw.opt2_black_bar) {
        impl_->hasBarRef = false;
        return true;
    }
    if (!impl_->barRefY.tex || !impl_->barRefUV.tex) {
        if (out_error) *out_error = "opt2_black_bar is enabled, but bar_ref textures are not allocated";
        return false;
    }
    if ((bar_ref.y_row_stride_u16 != 0u && bar_ref.y_row_stride_u16 < impl_->W4)
        || (bar_ref.uv_row_stride_u16 != 0u && bar_ref.uv_row_stride_u16 < impl_->W * 2u)) {
        if (out_error) *out_error = "Insufficient row stride in UploadCanonicalBarRef";
        return false;
    }
    const uint32_t yRowBytes = (bar_ref.y_row_stride_u16 > 0u ? bar_ref.y_row_stride_u16 : impl_->W4) * sizeof(uint16_t);
    const uint32_t uvRowBytes = (bar_ref.uv_row_stride_u16 > 0u ? bar_ref.uv_row_stride_u16 : (impl_->W * 2u)) * sizeof(uint16_t);
    impl_->ctx->UpdateSubresource(impl_->barRefY.tex.Get(), 0, nullptr, bar_ref.y_u16, yRowBytes, 0);
    impl_->ctx->UpdateSubresource(impl_->barRefUV.tex.Get(), 0, nullptr, bar_ref.uv_interleaved_u16, uvRowBytes, 0);
    impl_->hasBarRef = true;
    return true;
}

bool DjBaseGpuPipeline::RunStageA(const StageAInputs& inputs, std::string* out_error) {
    if (!impl_->configured) {
        if (out_error) *out_error = "Unconfigured pipeline in RunStageA";
        return false;
    }
    if (inputs.slot_A < 0 || inputs.slot_A >= 4 || inputs.slot_B < 0 || inputs.slot_B >= 4) {
        if (out_error) *out_error = "Invalid slot_A or slot_B in RunStageA";
        return false;
    }
    if (!std::isfinite(inputs.sc_A) || !(inputs.sc_A > 0.0f)
        || !std::isfinite(inputs.sc_B) || !(inputs.sc_B > 0.0f)) {
        if (out_error) *out_error = "sc_A and sc_B must be finite and > 0 in RunStageA";
        return false;
    }

    impl_->ZeroPassRange(GpuPassId::A1_MotionIn, GpuPassId::A5_BlackBarUpdate);
    impl_->lastTimings.disjoint_or_error = impl_->queryInitFailed || impl_->pendingHalfFrameDisjoint;
    impl_->pendingHalfFrameDisjoint = false;
    impl_->lastTimings.pass_ms[static_cast<size_t>(GpuPassId::A1_HalfFrame)] = impl_->pendingHalfFrameMs;
    impl_->pendingHalfFrameMs = 0.0;
    impl_->BeginTimingsBlock();

    // A1: Station 2 cell camera upsample when cell motion was uploaded directly (without .djpack wa_wb).
    if ((impl_->cellValid[inputs.slot_A] && !impl_->djPackWaWbValid[0])
        || (impl_->cellValid[inputs.slot_B] && !impl_->djPackWaWbValid[1])) {
        impl_->MarkPassStart(GpuPassId::A1_MotionIn);
        const int32_t pairRings[2] = { inputs.slot_A, inputs.slot_B };
        for (int p = 0; p < 2; ++p) {
            if (impl_->cellValid[pairRings[p]] && !impl_->djPackWaWbValid[p]) {
                CbStation2 cb2{ impl_->WC, impl_->HC, impl_->W, impl_->H, 0u, 1u, 1u, 0u };
                impl_->UpdateCb(cb2);
                ID3D11ShaderResourceView* srvs[3] = { nullptr, nullptr, impl_->cellCam[pairRings[p]].srv.Get() };
                ID3D11UnorderedAccessView* uavs[1] = { impl_->waWb[p].uav.Get() };
                impl_->ctx->CSSetShader(impl_->csUpsampleCameraHalf.Get(), nullptr, 0);
                impl_->ctx->CSSetShaderResources(0, 3, srvs);
                impl_->ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                impl_->ctx->Dispatch(DivUp(impl_->W, 8u), DivUp(impl_->H, 8u), 1u);
                impl_->ClearComputeBindings();
            }
        }
        impl_->MarkPassEnd(GpuPassId::A1_MotionIn);
    }

    // A2: Station 5 clean bg motion (ba, bb) for pair A (k) and B (k+1), honoring per-side repair flags.
    const bool repAA = inputs.has_repaired_A && inputs.has_repaired_A_a && impl_->packHasRepSide[0][0];
    const bool repAB = inputs.has_repaired_A && inputs.has_repaired_A_b && impl_->packHasRepSide[0][1];
    const bool repBA = inputs.has_repaired_B && inputs.has_repaired_B_a && impl_->packHasRepSide[1][0];
    const bool repBB = inputs.has_repaired_B && inputs.has_repaired_B_b && impl_->packHasRepSide[1][1];

    impl_->MarkPassStart(GpuPassId::A2_BgMotionCalm);
    impl_->RunBgCalmAndFillForSlot(0, inputs.slot_A, repAA, repAB, inputs.low_other_motion_A);
    impl_->MarkPassEnd(GpuPassId::A2_BgMotionCalm);

    impl_->MarkPassStart(GpuPassId::A2_BgMotionFill);
    impl_->RunBgCalmAndFillForSlot(1, inputs.slot_B, repBA, repBB, inputs.low_other_motion_B);
    impl_->MarkPassEnd(GpuPassId::A2_BgMotionFill);

    // A3: Optional 2-copy B-spline prefilter on available stencil slots (part_pixel_luma = true only).
    if (impl_->sw.part_pixel_luma) {
        const int32_t sList[4] = { inputs.slot_A, inputs.slot_B, inputs.slot_K, inputs.slot_N };
        for (int c = 0; c < 4; ++c) {
            if (sList[c] >= 0 && sList[c] < 4 && !impl_->preValid[sList[c]]) {
                impl_->RunPrefilterSlot(sList[c]);
            }
        }
    }

    // A4a: Station 6 outline_pull -> fg4_P (0) and fg4_Q (1).
    impl_->MarkPassStart(GpuPassId::A4_OutlinePull);
    impl_->RunOutlinePullForPairSlot(0, inputs.slot_A, inputs.sc_A, inputs.has_fix_bg_A);
    impl_->RunOutlinePullForPairSlot(1, inputs.slot_B, inputs.sc_B, inputs.has_fix_bg_B);
    impl_->MarkPassEnd(GpuPassId::A4_OutlinePull);

    // A4b: Clean background at frame k's own moment (s=0.0, skipA=true) -> Wo_Y0 / Wo_C0 / Wo_fr_idx.
    impl_->MarkPassStart(GpuPassId::A4_WoAssemble);
    {
        const int32_t slots[4] = { inputs.slot_A, inputs.slot_B, inputs.slot_K, inputs.slot_N };
        uint32_t availMask = 0u;
        for (int c = 0; c < 4; ++c) {
            if (slots[c] >= 0 && slots[c] < 4) availMask |= (1u << static_cast<uint32_t>(c));
        }
        const float scMax = std::max(inputs.sc_A, inputs.sc_B);
        // Wo is fetched in whole-px/cubic space matching Step 1 rim exchange reference.
        impl_->RunBackgroundAssemblyAndFetch(
            slots, availMask, 0.0f, scMax, true, false,
            &impl_->woFrIdx, &impl_->woY0, &impl_->woC0, false);
    }
    impl_->MarkPassEnd(GpuPassId::A4_WoAssemble);

    // A4c: Rim soft-share prep (G, Tc, est, along, a_, local fg bounds) — independent of s!
    impl_->MarkPassStart(GpuPassId::A4_RimPrep);
    impl_->RunRimPrepForClosestFrame(inputs.slot_A, inputs.sc_A);
    impl_->MarkPassEnd(GpuPassId::A4_RimPrep);

    impl_->EndAndResolveTimings();
    impl_->stageARanSinceLastStageB = true;
    return true;
}

bool DjBaseGpuPipeline::RunStageB(const StageBInputs& inputs, std::string* out_error) {
    if (!impl_->configured) {
        if (out_error) *out_error = "Unconfigured pipeline in RunStageB";
        return false;
    }
    if (inputs.slot_A < 0 || inputs.slot_A >= 4 || inputs.slot_B < 0 || inputs.slot_B >= 4) {
        if (out_error) *out_error = "Invalid slot_A or slot_B in RunStageB";
        return false;
    }

    // B0: Station 1 passthrough check — CopyResource exact 0 ULP (0-copy direct display in player).
    // Station 1 mirroring guarantees slot_A always holds the closest untouched source frame.
    // Zero ALL timings first so stale Stage A / B1..B4 durations never pollute a passthrough frame!
    if (inputs.moment.passthrough) {
        impl_->ZeroAllTimings();
        impl_->lastTimings.disjoint_or_error = impl_->queryInitFailed || impl_->pendingHalfFrameDisjoint;
        impl_->pendingHalfFrameDisjoint = false;
        impl_->stageARanSinceLastStageB = false;
        impl_->BeginTimingsBlock();

        const int32_t passSlot = inputs.slot_A;
        impl_->MarkPassStart(GpuPassId::B0_PassthroughCopy);
        impl_->ctx->CopyResource(impl_->ActiveOutYTex(), impl_->srcY[passSlot].tex.Get());
        impl_->ctx->CopyResource(impl_->ActiveOutUVTex(), impl_->srcUV[passSlot].tex.Get());
        impl_->MarkPassEnd(GpuPassId::B0_PassthroughCopy);

        impl_->DrawCornerLabelOverlay(inputs.corner_label);

        if (impl_->p4OutAllocated) {
            const float negOne4[4] = { -1.0f, -1.0f, 0.0f, 0.0f };
            impl_->ctx->ClearUnorderedAccessViewFloat(impl_->p4Out.uav.Get(), negOne4);
        }

        impl_->lastBgAgreeRan = false;
        impl_->lastTelemetry = FallbackTelemetry{};
        impl_->EndAndResolveTimings();
        return true;
    }

    if (!inputs.moment.passthrough
        && (!std::isfinite(inputs.sc_A) || !(inputs.sc_A > 0.0f)
            || !std::isfinite(inputs.sc_B) || !(inputs.sc_B > 0.0f))) {
        if (out_error) *out_error = "sc_A and sc_B must be finite and > 0 in RunStageB";
        return false;
    }

    // Synthesized frame: clear stale Stage A timings if Stage A was reused (not run for this picture),
    // and always clear B0..CornerLabel before recording fresh Stage B timestamps.
    if (!impl_->stageARanSinceLastStageB) {
        impl_->ZeroPassRange(GpuPassId::A1_MotionIn, GpuPassId::A5_BlackBarUpdate);
        impl_->lastTimings.disjoint_or_error = impl_->queryInitFailed || impl_->pendingHalfFrameDisjoint;
        impl_->pendingHalfFrameDisjoint = false;
    }
    impl_->ZeroPassRange(GpuPassId::B0_PassthroughCopy, GpuPassId::CornerLabelOverlay);
    impl_->stageARanSinceLastStageB = false;
    impl_->BeginTimingsBlock();

    // B1: Station 5 background assembly + hole fill + fetch (clean 4 -> 3 -> 2 step-down).
    const int32_t slots[4] = { inputs.slot_A, inputs.slot_B, inputs.slot_K, inputs.slot_N };
    uint32_t availMask = 0u;
    for (int c = 0; c < 4; ++c) {
        if (slots[c] >= 0 && slots[c] < 4) availMask |= (1u << static_cast<uint32_t>(c));
    }
    if (inputs.moment.avail_mask != 0u) {
        availMask &= inputs.moment.avail_mask;
    }
    const float sEff = static_cast<float>(inputs.moment.s_eff);
    const float scMax = std::max(inputs.sc_A, inputs.sc_B);

    if (impl_->p4OutAllocated) {
        const float negOne4[4] = { -1.0f, -1.0f, 0.0f, 0.0f };
        impl_->ctx->ClearUnorderedAccessViewFloat(impl_->p4Out.uav.Get(), negOne4);
    }

    impl_->RunBackgroundAssemblyAndFetch(
        slots, availMask, sEff, scMax, false, impl_->sw.part_pixel_luma,
        &impl_->frIdxBg, &impl_->bgY, &impl_->bgUV, true);

    // Seed output buffers with clean background plate before pasting things.
    impl_->ctx->CopyResource(impl_->ActiveOutYTex(), impl_->bgY.tex.Get());
    impl_->ctx->CopyResource(impl_->ActiveOutUVTex(), impl_->bgUV.tex.Get());
    impl_->ctx->CopyResource(impl_->frIdxB.tex.Get(), impl_->frIdxBg.tex.Get());

    CbDraw cbd{};
    cbd.W4 = impl_->W4;
    cbd.H4 = impl_->H4;
    cbd.W = impl_->W;
    cbd.H = impl_->H;
    cbd.sEff = sEff;
    cbd.useSoftShare = impl_->sw.soft_share ? 1u : 0u;
    cbd.useOpt5 = impl_->sw.opt5_rim_limits ? 1u : 0u;
    cbd.useKeep = 1u;
    cbd.partPixelLuma = impl_->sw.part_pixel_luma ? 1u : 0u;
    cbd.hasPrefilterA = impl_->preValid[inputs.slot_A] ? 1u : 0u;
    cbd.hasPrefilterB = impl_->preValid[inputs.slot_B] ? 1u : 0u;
    cbd.hasWo = 1u;
    cbd.opt4Hold = impl_->sw.opt4_hold ? 1u : 0u;
    cbd.waterMode = (impl_->sw.opt3_water_alone && inputs.has_water)
        ? (inputs.water_hold_film ? 2u : 1u) : 0u;
    cbd.writeP4 = impl_->p4OutAllocated ? 1u : 0u;

    ID3D11SamplerState* smp[1] = { impl_->linearClampSampler.Get() };
    impl_->ctx->CSSetSamplers(0, 1, smp);

    // B2: Paste B things (other frame Q, n_src=1, out_q | hid_q, Wo=None).
    impl_->MarkPassStart(GpuPassId::B2_PasteB);
    impl_->UpdateCb(cbd);
    {
        ID3D11ShaderResourceView* srvs[12] = {};
        srvs[4] = impl_->srcY[inputs.slot_B].srv.Get();
        srvs[5] = impl_->srcUV[inputs.slot_B].srv.Get();
        srvs[6] = impl_->preY[inputs.slot_B].srv.Get();
        srvs[7] = impl_->preUV[inputs.slot_B].srv.Get();
        srvs[8] = impl_->fg4Post[0].srv.Get();
        srvs[9] = impl_->fg4Post[1].srv.Get();
        srvs[11] = impl_->maMb[1].srv.Get();
        impl_->ctx->CSSetShader(impl_->csPasteBLuma.Get(), nullptr, 0);
        impl_->ctx->CSSetShaderResources(0, 12, srvs);
        if (impl_->p4OutAllocated) {
            ID3D11UnorderedAccessView* uavsL[5] = {
                impl_->ActiveOutYUav(), impl_->ActiveOutUVUav(), impl_->frIdxB.uav.Get(), nullptr, impl_->p4Out.uav.Get()
            };
            impl_->ctx->CSSetUnorderedAccessViews(0, 5, uavsL, nullptr);
        } else {
            ID3D11UnorderedAccessView* uavsL[3] = {
                impl_->ActiveOutYUav(), impl_->ActiveOutUVUav(), impl_->frIdxB.uav.Get()
            };
            impl_->ctx->CSSetUnorderedAccessViews(0, 3, uavsL, nullptr);
        }
        impl_->ctx->Dispatch(DivUp(impl_->W4, 8u), DivUp(impl_->H4, 8u), 1u);

        if (impl_->p4OutAllocated) {
            ID3D11UnorderedAccessView* nullUav = nullptr;
            impl_->ctx->CSSetUnorderedAccessViews(4, 1, &nullUav, nullptr);
        }
        impl_->ctx->CSSetShader(impl_->csPasteBChroma.Get(), nullptr, 0);
        impl_->ctx->Dispatch(DivUp(impl_->W, 8u), DivUp(impl_->H, 8u), 1u);
        impl_->ClearComputeBindings();
    }
    impl_->MarkPassEnd(GpuPassId::B2_PasteB);

    // Snapshot O/C after Paste B so Paste A reads race-free local background envelope!
    impl_->ctx->CopyResource(impl_->snapY.tex.Get(), impl_->ActiveOutYTex());
    impl_->ctx->CopyResource(impl_->snapUV.tex.Get(), impl_->ActiveOutUVTex());
    if (impl_->p4OutAllocated && impl_->postBFrIdxParity.tex) {
        impl_->ctx->CopyResource(impl_->postBFrIdxParity.tex.Get(), impl_->frIdxB.tex.Get());
    }

    // B3: Paste A things on top with Wo rim exchange + keep OR opt5_rim_limits.
    impl_->MarkPassStart(GpuPassId::B3_PasteA);
    impl_->UpdateCb(cbd);
    {
        ID3D11ShaderResourceView* srvsL[21] = {};
        srvsL[0] = impl_->srcY[inputs.slot_A].srv.Get();
        srvsL[2] = impl_->preY[inputs.slot_A].srv.Get();
        srvsL[8] = impl_->fg4Post[0].srv.Get();
        srvsL[10] = impl_->maMb[0].srv.Get();
        srvsL[12] = impl_->woY0.srv.Get();
        srvsL[14] = impl_->woFrIdx.srv.Get();
        srvsL[15] = impl_->rimAlphaA.srv.Get();
        srvsL[16] = impl_->fgBounds4KSel.srv.Get();
        srvsL[17] = impl_->rimGMap.srv.Get();
        srvsL[19] = impl_->snapY.srv.Get();
        impl_->ctx->CSSetShader(impl_->csPasteALuma.Get(), nullptr, 0);
        impl_->ctx->CSSetShaderResources(0, 21, srvsL);
        if (impl_->p4OutAllocated) {
            ID3D11UnorderedAccessView* uavsL[5] = {
                impl_->ActiveOutYUav(), nullptr, impl_->frIdxB.uav.Get(), impl_->shownAlphaA.uav.Get(), impl_->p4Out.uav.Get()
            };
            impl_->ctx->CSSetUnorderedAccessViews(0, 5, uavsL, nullptr);
        } else {
            ID3D11UnorderedAccessView* uavsL[4] = {
                impl_->ActiveOutYUav(), nullptr, impl_->frIdxB.uav.Get(), impl_->shownAlphaA.uav.Get()
            };
            impl_->ctx->CSSetUnorderedAccessViews(0, 4, uavsL, nullptr);
        }
        impl_->ctx->Dispatch(DivUp(impl_->W4, 8u), DivUp(impl_->H4, 8u), 1u);
        impl_->ClearComputeBindings();

        ID3D11ShaderResourceView* srvsC[28] = {};
        srvsC[1] = impl_->srcUV[inputs.slot_A].srv.Get();
        srvsC[3] = impl_->preUV[inputs.slot_A].srv.Get();
        srvsC[8] = impl_->fg4Post[0].srv.Get();
        srvsC[10] = impl_->maMb[0].srv.Get();
        srvsC[13] = impl_->woC0.srv.Get();
        srvsC[14] = impl_->woFrIdx.srv.Get();
        srvsC[15] = impl_->rimAlphaA.srv.Get();
        srvsC[16] = impl_->fgBoundsHalfSel.srv ? impl_->fgBoundsHalfSel.srv.Get() : nullptr;
        srvsC[18] = impl_->rimHalfMasksB.srv.Get();
        srvsC[20] = impl_->snapUV.srv.Get();
        srvsC[27] = impl_->shownAlphaA.srv.Get();
        ID3D11UnorderedAccessView* uavsC[2] = { nullptr, impl_->ActiveOutUVUav() };
        impl_->ctx->CSSetShader(impl_->csPasteAChroma.Get(), nullptr, 0);
        impl_->ctx->CSSetShaderResources(0, 28, srvsC);
        impl_->ctx->CSSetUnorderedAccessViews(0, 2, uavsC, nullptr);
        impl_->ctx->Dispatch(DivUp(impl_->W, 8u), DivUp(impl_->H, 8u), 1u);
        impl_->ClearComputeBindings();
    }
    impl_->MarkPassEnd(GpuPassId::B3_PasteA);

    // B3b: Optional opt4 unconfirmed mark/hold and opt3 water binary replacement.
    if ((impl_->sw.opt4_unsure_no_vote && inputs.has_opt4) || cbd.waterMode != 0u) {
        impl_->MarkPassStart(GpuPassId::B3_Opt4Opt3);
        impl_->UpdateCb(cbd);
        if (impl_->sw.opt4_unsure_no_vote && inputs.has_opt4) {
            ID3D11ShaderResourceView* srvs4[22] = {};
            srvs4[0] = impl_->srcY[inputs.slot_A].srv.Get();
            srvs4[1] = impl_->srcUV[inputs.slot_A].srv.Get();
            srvs4[8] = impl_->fg4Post[0].srv.Get();
            srvs4[9] = impl_->fg4Post[1].srv.Get();
            srvs4[10] = impl_->maMb[0].srv.Get();
            srvs4[11] = impl_->maMb[1].srv.Get();
            srvs4[19] = impl_->bgY.srv.Get();
            srvs4[20] = impl_->bgUV.srv.Get();
            srvs4[21] = impl_->frIdxBg.srv.Get();
            if (impl_->p4OutAllocated) {
                ID3D11UnorderedAccessView* uavs4[5] = {
                    impl_->ActiveOutYUav(), impl_->ActiveOutUVUav(), impl_->frIdxB.uav.Get(), nullptr, impl_->p4Out.uav.Get()
                };
                impl_->ctx->CSSetShader(impl_->csApplyOpt4MaskAndHold.Get(), nullptr, 0);
                impl_->ctx->CSSetShaderResources(0, 22, srvs4);
                impl_->ctx->CSSetUnorderedAccessViews(0, 5, uavs4, nullptr);
            } else {
                ID3D11UnorderedAccessView* uavs4[3] = {
                    impl_->ActiveOutYUav(), impl_->ActiveOutUVUav(), impl_->frIdxB.uav.Get()
                };
                impl_->ctx->CSSetShader(impl_->csApplyOpt4MaskAndHold.Get(), nullptr, 0);
                impl_->ctx->CSSetShaderResources(0, 22, srvs4);
                impl_->ctx->CSSetUnorderedAccessViews(0, 3, uavs4, nullptr);
            }
            impl_->ctx->Dispatch(DivUp(impl_->W4, 8u), DivUp(impl_->H4, 8u), 1u);
            impl_->ClearComputeBindings();
        }
        if (cbd.waterMode != 0u) {
            ID3D11ShaderResourceView* srvs3[27] = {};
            srvs3[0] = impl_->srcY[inputs.slot_A].srv.Get();
            srvs3[1] = impl_->srcUV[inputs.slot_A].srv.Get();
            srvs3[22] = impl_->fgZoneUn[inputs.slot_A].srv.Get();
            srvs3[23] = impl_->sidecarOF.srv.Get();
            srvs3[24] = impl_->sidecarCF.srv.Get();
            srvs3[25] = impl_->sidecarFrF.srv.Get();
            srvs3[26] = impl_->sidecarIdxF.srv.Get();
            if (impl_->p4OutAllocated) {
                ID3D11UnorderedAccessView* uavs3[5] = {
                    impl_->ActiveOutYUav(), impl_->ActiveOutUVUav(), impl_->frIdxB.uav.Get(), nullptr, impl_->p4Out.uav.Get()
                };
                impl_->ctx->CSSetShader(impl_->csApplyOpt3Water.Get(), nullptr, 0);
                impl_->ctx->CSSetShaderResources(0, 27, srvs3);
                impl_->ctx->CSSetUnorderedAccessViews(0, 5, uavs3, nullptr);
            } else {
                ID3D11UnorderedAccessView* uavs3[3] = {
                    impl_->ActiveOutYUav(), impl_->ActiveOutUVUav(), impl_->frIdxB.uav.Get()
                };
                impl_->ctx->CSSetShader(impl_->csApplyOpt3Water.Get(), nullptr, 0);
                impl_->ctx->CSSetShaderResources(0, 27, srvs3);
                impl_->ctx->CSSetUnorderedAccessViews(0, 3, uavs3, nullptr);
            }
            impl_->ctx->Dispatch(DivUp(impl_->W4, 8u), DivUp(impl_->H4, 8u), 1u);
            impl_->ClearComputeBindings();
        }
        impl_->MarkPassEnd(GpuPassId::B3_Opt4Opt3);
    }

    // B4a: Station 7 black-bar clamp & lock (opt2_black_bar or L12 barp > 0).
    const int32_t s0 = inputs.slot_A;
    const int32_t s1 = inputs.slot_B;
    const int32_t s2 = (inputs.slot_K >= 0 && inputs.slot_K < 4) ? inputs.slot_K : s0;
    const int32_t s3 = (inputs.slot_N >= 0 && inputs.slot_N < 4) ? inputs.slot_N : s0;
    const int32_t boundSlots[4] = { s0, s1, s2, s3 };

    uint32_t repValidMask = 0u;
    uint32_t repHasUnMarkMask = 0u;
    uint32_t doubtValidMask = 0u;
    for (uint32_t c = 0u; c < 4u; ++c) {
        if ((availMask & (1u << c)) != 0u) {
            if (impl_->repFlagsValid[boundSlots[c]]) {
                repValidMask |= (1u << c);
                if (impl_->repHasUnMark[boundSlots[c]]) {
                    repHasUnMarkMask |= (1u << c);
                }
            }
            if (impl_->doubtFlagsValid[boundSlots[c]]) {
                doubtValidMask |= (1u << c);
            }
        }
    }
    uint32_t cellTrustMask = 0u;
    if (((availMask & (1u << 0u)) != 0u) && impl_->cellFValid[s0]) cellTrustMask |= (1u << 0u);
    if (((availMask & (1u << 1u)) != 0u) && impl_->cellGValid[s1]) cellTrustMask |= (1u << 1u);
    if (((availMask & (1u << 2u)) != 0u) && impl_->cellFValid[s2]) cellTrustMask |= (1u << 2u);
    if (((availMask & (1u << 3u)) != 0u) && impl_->cellGValid[s3]) cellTrustMask |= (1u << 3u);

    CbStation7 cb7{};
    cb7.W4 = impl_->W4;
    cb7.H4 = impl_->H4;
    cb7.W = impl_->W;
    cb7.H = impl_->H;
    cb7.useOpt2 = (impl_->sw.opt2_black_bar && inputs.has_bar_box) ? 1u : 0u;
    cb7.hasL12Bar = (!impl_->sw.opt2_black_bar && inputs.barp_A > 0.0f) ? 1u : 0u;
    cb7.availMask = availMask;
    cb7.hasAgreeBad = impl_->lastBgAgreeRan ? 1u : 0u;
    cb7.barBox4[0] = inputs.has_bar_box ? inputs.bar_box4.x0 : 0;
    cb7.barBox4[1] = inputs.has_bar_box ? inputs.bar_box4.y0 : 0;
    cb7.barBox4[2] = inputs.has_bar_box ? inputs.bar_box4.x1 : static_cast<int32_t>(impl_->W4);
    cb7.barBox4[3] = inputs.has_bar_box ? inputs.bar_box4.y1 : static_cast<int32_t>(impl_->H4);
    cb7.useRepaired = (impl_->sw.motion_source == MotionSourceKind::Repaired) ? 1u : 0u;
    cb7.repValidMask = repValidMask;
    cb7.cellTrustMask = cellTrustMask;
    cb7.waterHoldFilm = (impl_->sw.opt3_water_alone && inputs.has_water && inputs.water_hold_film) ? 1u : 0u;
    cb7.WC = impl_->WC;
    cb7.HC = impl_->HC;
    cb7.repHasUnMarkMask = repHasUnMarkMask;
    cb7.doubtValidMask = doubtValidMask;
    cb7.writeP4 = impl_->p4OutAllocated ? 1u : 0u;

    if (cb7.useOpt2 != 0u || cb7.hasL12Bar != 0u) {
        if (cb7.useOpt2 != 0u && !impl_->hasBarRef) {
            impl_->EndAndResolveTimings();
            if (out_error) {
                *out_error = "opt2_black_bar is active with bar_box4, but UploadCanonicalBarRef() was never called "
                             "(refusing silent live-frame-A bar substitution)";
            }
            return false;
        }
        impl_->MarkPassStart(GpuPassId::B4_BarClampLock);
        impl_->UpdateCb(cb7);
        {
            ID3D11ShaderResourceView* srvsL[6] = {
                impl_->srcY[s0].srv.Get(), impl_->srcY[s1].srv.Get(),
                impl_->srcY[s2].srv.Get(), impl_->srcY[s3].srv.Get(),
                impl_->hasBarRef ? impl_->barRefY.srv.Get() : impl_->srcY[s0].srv.Get(),
                impl_->fgZoneUn[s0].srv.Get()
            };
            impl_->ctx->CSSetShader(impl_->csBarClampLockLuma.Get(), nullptr, 0);
            impl_->ctx->CSSetShaderResources(0, 6, srvsL);
            if (impl_->p4OutAllocated) {
                ID3D11UnorderedAccessView* uavsL[3] = {
                    impl_->ActiveOutYUav(), impl_->frIdxB.uav.Get(), impl_->p4Out.uav.Get()
                };
                impl_->ctx->CSSetUnorderedAccessViews(0, 3, uavsL, nullptr);
            } else {
                ID3D11UnorderedAccessView* uavsL[2] = { impl_->ActiveOutYUav(), impl_->frIdxB.uav.Get() };
                impl_->ctx->CSSetUnorderedAccessViews(0, 2, uavsL, nullptr);
            }
            impl_->ctx->Dispatch(DivUp(impl_->W4, 8u), DivUp(impl_->H4, 8u), 1u);
            impl_->ClearComputeBindings();
        }
        {
            impl_->ctx->CopyResource(impl_->snapUV.tex.Get(), impl_->ActiveOutUVTex());
            ID3D11ShaderResourceView* srvsC[17] = {};
            srvsC[5] = impl_->fgZoneUn[s0].srv.Get();
            srvsC[10] = impl_->frIdxB.srv.Get();
            srvsC[11] = impl_->srcUV[s0].srv.Get();
            srvsC[12] = impl_->srcUV[s1].srv.Get();
            srvsC[13] = impl_->srcUV[s2].srv.Get();
            srvsC[14] = impl_->srcUV[s3].srv.Get();
            srvsC[15] = impl_->hasBarRef ? impl_->barRefUV.srv.Get() : impl_->srcUV[s0].srv.Get();
            srvsC[16] = impl_->snapUV.srv.Get();
            ID3D11UnorderedAccessView* uavsC[1] = { impl_->ActiveOutUVUav() };
            impl_->ctx->CSSetShader(impl_->csBarClampLockChroma.Get(), nullptr, 0);
            impl_->ctx->CSSetShaderResources(0, 17, srvsC);
            impl_->ctx->CSSetUnorderedAccessViews(0, 1, uavsC, nullptr);
            impl_->ctx->Dispatch(DivUp(impl_->W, 8u), DivUp(impl_->H, 8u), 1u);
            impl_->ClearComputeBindings();
        }
        impl_->MarkPassEnd(GpuPassId::B4_BarClampLock);
    }

    // B4b: Station 7 parallel-reduced post-decision unsure telemetry (12 uint32 counters = 48 B readback).
    impl_->MarkPassStart(GpuPassId::B4_TelemetryReduce);
    {
        const UINT zero4[4] = { 0u, 0u, 0u, 0u };
        impl_->ctx->ClearUnorderedAccessViewUint(impl_->countersBuf.uav.Get(), zero4);
        impl_->UpdateCb(cb7);
        ID3D11ShaderResourceView* srvsT[30] = {};
        srvsT[5]  = impl_->fgZoneUn[s0].srv.Get();
        srvsT[6]  = impl_->fgZoneUn[s1].srv.Get();
        srvsT[7]  = impl_->fgZoneUn[s2].srv.Get();
        srvsT[8]  = impl_->fgZoneUn[s3].srv.Get();
        srvsT[9]  = impl_->fg4Pre[0].srv.Get();
        srvsT[10] = impl_->frIdxB.srv.Get();
        srvsT[17] = impl_->agreeBad.srv.Get();
        srvsT[18] = impl_->doubtFlags[s0].srv.Get();
        srvsT[19] = impl_->doubtFlags[s1].srv.Get();
        srvsT[20] = impl_->doubtFlags[s2].srv.Get();
        srvsT[21] = impl_->doubtFlags[s3].srv.Get();
        srvsT[22] = impl_->repFlags[s0].srv.Get();
        srvsT[23] = impl_->repFlags[s1].srv.Get();
        srvsT[24] = impl_->repFlags[s2].srv.Get();
        srvsT[25] = impl_->repFlags[s3].srv.Get();
        srvsT[26] = impl_->cellF[s0].srv.Get();
        srvsT[27] = impl_->cellG[s1].srv.Get();
        srvsT[28] = impl_->cellF[s2].srv.Get();
        srvsT[29] = impl_->cellG[s3].srv.Get();
        ID3D11UnorderedAccessView* uavsT[1] = { impl_->countersBuf.uav.Get() };
        impl_->ctx->CSSetShader(impl_->csReduceUnsureCounters.Get(), nullptr, 0);
        impl_->ctx->CSSetShaderResources(0, 30, srvsT);
        impl_->ctx->CSSetUnorderedAccessViews(0, 1, uavsT, nullptr);
        impl_->ctx->Dispatch(impl_->tilesX, impl_->tilesY, 1u);
        impl_->ClearComputeBindings();
        impl_->ctx->CopyResource(impl_->countersStaging.Get(), impl_->countersBuf.buf.Get());
    }
    impl_->MarkPassEnd(GpuPassId::B4_TelemetryReduce);

    // Optional clip-only top-left corner label (NEVER runs during parity when corner_label is empty!).
    impl_->DrawCornerLabelOverlay(inputs.corner_label);

    // Readback 48-byte telemetry counters (10 unified doubt sources + union).
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hrMap = impl_->ctx->Map(impl_->countersStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hrMap)) {
            impl_->lastTelemetry = FallbackTelemetry{};
            impl_->EndAndResolveTimings();
            if (out_error) {
                std::ostringstream ss;
                ss << "Map failed on countersStaging (hr=0x" << std::hex << hrMap << ")";
                *out_error = ss.str();
            }
            return false;
        }
        {
            uint32_t c[12] = {};
            std::memcpy(c, mapped.pData, sizeof(c));
            impl_->ctx->Unmap(impl_->countersStaging.Get(), 0);
            FallbackTelemetry t{};
            t.active_px = c[0];
            t.unsure_union_px = c[1];
            t.bg_unseen_px = c[2];
            t.bg_un_used_px = c[3];
            t.fg_unk_used_px = c[4];
            t.opt4_unconf_px = c[5];
            t.hook_unsure_px = c[6];
            t.opt3_water_unsure_px = c[7];
            t.matcher_trust_low_px = c[8];
            t.odd_frame_disagree_px = c[9];
            t.undecided_order_px = c[10];
            t.repaired_unknown_px = c[11];
            const double denom = std::max(1.0, static_cast<double>(t.active_px));
            t.would_need_fallback_pct = 100.0 * static_cast<double>(t.unsure_union_px) / denom;
            t.bg_unseen_pct = 100.0 * static_cast<double>(t.bg_unseen_px) / denom;
            t.bg_un_pct = 100.0 * static_cast<double>(t.bg_un_used_px) / denom;
            t.fg_unk_pct = 100.0 * static_cast<double>(t.fg_unk_used_px) / denom;
            t.opt4_unconf_pct = 100.0 * static_cast<double>(t.opt4_unconf_px) / denom;
            t.hook_unsure_pct = 100.0 * static_cast<double>(t.hook_unsure_px) / denom;
            t.opt3_water_unsure_pct = 100.0 * static_cast<double>(t.opt3_water_unsure_px) / denom;
            t.matcher_trust_low_pct = 100.0 * static_cast<double>(t.matcher_trust_low_px) / denom;
            t.odd_frame_disagree_pct = 100.0 * static_cast<double>(t.odd_frame_disagree_px) / denom;
            t.undecided_order_pct = 100.0 * static_cast<double>(t.undecided_order_px) / denom;
            t.repaired_unknown_pct = 100.0 * static_cast<double>(t.repaired_unknown_px) / denom;
            impl_->lastTelemetry = t;
        }
    }

    impl_->EndAndResolveTimings();
    return true;
}

bool DjBaseGpuPipeline::ReadbackFrame(
    std::vector<uint16_t>* out_y_u16,
    std::vector<uint16_t>* out_uv_interleaved_u16,
    std::string* out_error) {
    if (!impl_->configured || !out_y_u16 || !out_uv_interleaved_u16) {
        if (out_error) *out_error = "Invalid state or null output buffers in ReadbackFrame";
        return false;
    }

    impl_->ctx->CopyResource(impl_->readbackYStaging.Get(), impl_->ActiveOutYTex());
    impl_->ctx->CopyResource(impl_->readbackUVStaging.Get(), impl_->ActiveOutUVTex());

    D3D11_MAPPED_SUBRESOURCE mapY{};
    if (FAILED(impl_->ctx->Map(impl_->readbackYStaging.Get(), 0, D3D11_MAP_READ, 0, &mapY))) {
        if (out_error) *out_error = "Map failed on readbackYStaging";
        return false;
    }
    out_y_u16->resize(static_cast<size_t>(impl_->W4) * static_cast<size_t>(impl_->H4));
    const auto* srcYBytes = static_cast<const uint8_t*>(mapY.pData);
    for (uint32_t y = 0; y < impl_->H4; ++y) {
        std::memcpy(
            out_y_u16->data() + static_cast<size_t>(y) * impl_->W4,
            srcYBytes + static_cast<size_t>(y) * mapY.RowPitch,
            static_cast<size_t>(impl_->W4) * sizeof(uint16_t));
    }
    impl_->ctx->Unmap(impl_->readbackYStaging.Get(), 0);

    D3D11_MAPPED_SUBRESOURCE mapUV{};
    if (FAILED(impl_->ctx->Map(impl_->readbackUVStaging.Get(), 0, D3D11_MAP_READ, 0, &mapUV))) {
        if (out_error) *out_error = "Map failed on readbackUVStaging";
        return false;
    }
    out_uv_interleaved_u16->resize(static_cast<size_t>(impl_->W) * static_cast<size_t>(impl_->H) * 2u);
    const auto* srcUVBytes = static_cast<const uint8_t*>(mapUV.pData);
    for (uint32_t y = 0; y < impl_->H; ++y) {
        std::memcpy(
            out_uv_interleaved_u16->data() + static_cast<size_t>(y) * impl_->W * 2u,
            srcUVBytes + static_cast<size_t>(y) * mapUV.RowPitch,
            static_cast<size_t>(impl_->W) * 2u * sizeof(uint16_t));
    }
    impl_->ctx->Unmap(impl_->readbackUVStaging.Get(), 0);
    return true;
}

bool DjBaseGpuPipeline::ReadbackFrIdx(std::vector<uint32_t>* out_fr_idx, std::string* out_error) {
    if (!impl_->configured || !out_fr_idx) {
        if (out_error) *out_error = "Invalid state or null output in ReadbackFrIdx";
        return false;
    }
    impl_->ctx->CopyResource(impl_->readbackFrIdxStaging.Get(), impl_->frIdxB.tex.Get());
    D3D11_MAPPED_SUBRESOURCE mapF{};
    if (FAILED(impl_->ctx->Map(impl_->readbackFrIdxStaging.Get(), 0, D3D11_MAP_READ, 0, &mapF))) {
        if (out_error) *out_error = "Map failed on readbackFrIdxStaging";
        return false;
    }
    out_fr_idx->resize(static_cast<size_t>(impl_->W4) * static_cast<size_t>(impl_->H4));
    const auto* rawBytes = static_cast<const uint8_t*>(mapF.pData);
    for (uint32_t y = 0; y < impl_->H4; ++y) {
        std::memcpy(
            out_fr_idx->data() + static_cast<size_t>(y) * impl_->W4,
            rawBytes + static_cast<size_t>(y) * mapF.RowPitch,
            static_cast<size_t>(impl_->W4) * sizeof(uint32_t));
    }
    impl_->ctx->Unmap(impl_->readbackFrIdxStaging.Get(), 0);
    return true;
}

bool DjBaseGpuPipeline::ReadbackBackgroundPlate(
    std::vector<uint16_t>* out_y_bg_u16,
    std::vector<uint16_t>* out_uv_bg_u16,
    std::string* out_error) {
    if (!impl_->configured || !out_y_bg_u16 || !out_uv_bg_u16) {
        if (out_error) *out_error = "Invalid state or null output in ReadbackBackgroundPlate";
        return false;
    }
    impl_->ctx->CopyResource(impl_->readbackYStaging.Get(), impl_->bgY.tex.Get());
    impl_->ctx->CopyResource(impl_->readbackUVStaging.Get(), impl_->bgUV.tex.Get());

    D3D11_MAPPED_SUBRESOURCE mapY{};
    if (FAILED(impl_->ctx->Map(impl_->readbackYStaging.Get(), 0, D3D11_MAP_READ, 0, &mapY))) {
        if (out_error) *out_error = "Map failed on readbackYStaging (bg)";
        return false;
    }
    out_y_bg_u16->resize(static_cast<size_t>(impl_->W4) * static_cast<size_t>(impl_->H4));
    const auto* rawY = static_cast<const uint8_t*>(mapY.pData);
    for (uint32_t y = 0; y < impl_->H4; ++y) {
        std::memcpy(
            out_y_bg_u16->data() + static_cast<size_t>(y) * impl_->W4,
            rawY + static_cast<size_t>(y) * mapY.RowPitch,
            static_cast<size_t>(impl_->W4) * sizeof(uint16_t));
    }
    impl_->ctx->Unmap(impl_->readbackYStaging.Get(), 0);

    D3D11_MAPPED_SUBRESOURCE mapUV{};
    if (FAILED(impl_->ctx->Map(impl_->readbackUVStaging.Get(), 0, D3D11_MAP_READ, 0, &mapUV))) {
        if (out_error) *out_error = "Map failed on readbackUVStaging (bg)";
        return false;
    }
    out_uv_bg_u16->resize(static_cast<size_t>(impl_->W) * static_cast<size_t>(impl_->H) * 2u);
    const auto* rawUV = static_cast<const uint8_t*>(mapUV.pData);
    for (uint32_t y = 0; y < impl_->H; ++y) {
        std::memcpy(
            out_uv_bg_u16->data() + static_cast<size_t>(y) * impl_->W * 2u,
            rawUV + static_cast<size_t>(y) * mapUV.RowPitch,
            static_cast<size_t>(impl_->W) * 2u * sizeof(uint16_t));
    }
    impl_->ctx->Unmap(impl_->readbackUVStaging.Get(), 0);
    return true;
}

void DjBaseGpuPipeline::SetEnableParityP4Dump(bool enable) {
    if (!impl_) return;
    if (enable && impl_->configured && !impl_->p4OutAllocated) {
        impl_->enableParityP4Dump = false;
        OutputDebugStringA(
            "DjBaseGpuPipeline::SetEnableParityP4Dump(true) ignored after Configure(): "
            "p4Out is not allocated; call before Configure().\n");
        return;
    }
    impl_->enableParityP4Dump = enable;
    if (!enable) {
        if (impl_->p4OutAllocated) {
            const uint64_t auxBytes = impl_->p4Out.bytes + impl_->postBFrIdxParity.bytes;
            impl_->vram.transient_scratch_bytes =
                (impl_->vram.transient_scratch_bytes >= auxBytes)
                ? (impl_->vram.transient_scratch_bytes - auxBytes)
                : 0u;
            impl_->vram.total_standalone_bytes =
                (impl_->vram.total_standalone_bytes >= auxBytes)
                ? (impl_->vram.total_standalone_bytes - auxBytes)
                : 0u;
            impl_->vram.player_added_estimate_bytes =
                (impl_->vram.player_added_estimate_bytes >= auxBytes)
                ? (impl_->vram.player_added_estimate_bytes - auxBytes)
                : 0u;
        }
        impl_->p4Out.Reset();
        impl_->postBFrIdxParity.Reset();
        impl_->readbackP4Staging.Reset();
        impl_->p4OutAllocated = false;
    }
}

bool DjBaseGpuPipeline::ReadbackP4Out(std::vector<float>* out_p4_xy, std::string* out_error) {
    if (!impl_->configured || !impl_->p4OutAllocated || !out_p4_xy) {
        if (out_error) {
            *out_error = "Invalid state, p4 dump disabled, or null output in ReadbackP4Out";
        }
        return false;
    }
    impl_->ctx->CopyResource(impl_->readbackP4Staging.Get(), impl_->p4Out.tex.Get());
    D3D11_MAPPED_SUBRESOURCE mapP4{};
    if (FAILED(impl_->ctx->Map(impl_->readbackP4Staging.Get(), 0, D3D11_MAP_READ, 0, &mapP4))) {
        if (out_error) *out_error = "Map failed on readbackP4Staging";
        return false;
    }
    out_p4_xy->resize(static_cast<size_t>(impl_->W4) * static_cast<size_t>(impl_->H4) * 2u);
    const auto* rawBytes = static_cast<const uint8_t*>(mapP4.pData);
    const size_t rowBytes = static_cast<size_t>(impl_->W4) * 2u * sizeof(float);
    for (uint32_t y = 0; y < impl_->H4; ++y) {
        std::memcpy(
            out_p4_xy->data() + static_cast<size_t>(y) * impl_->W4 * 2u,
            rawBytes + static_cast<size_t>(y) * mapP4.RowPitch,
            rowBytes);
    }
    impl_->ctx->Unmap(impl_->readbackP4Staging.Get(), 0);
    return true;
}

bool DjBaseGpuPipeline::ReadbackParityWoFrIdx(std::vector<uint32_t>* out_fr_idx, std::string* out_error) {
    if (!impl_->configured || !impl_->p4OutAllocated || !out_fr_idx || !impl_->woFrIdx.tex) {
        if (out_error) {
            *out_error = "Invalid state, parity dump disabled, or null output in ReadbackParityWoFrIdx";
        }
        return false;
    }
    impl_->ctx->CopyResource(impl_->readbackFrIdxStaging.Get(), impl_->woFrIdx.tex.Get());
    D3D11_MAPPED_SUBRESOURCE mapF{};
    if (FAILED(impl_->ctx->Map(impl_->readbackFrIdxStaging.Get(), 0, D3D11_MAP_READ, 0, &mapF))) {
        if (out_error) *out_error = "Map failed on readbackFrIdxStaging (woFrIdx)";
        return false;
    }
    out_fr_idx->resize(static_cast<size_t>(impl_->W4) * static_cast<size_t>(impl_->H4));
    const auto* rawBytes = static_cast<const uint8_t*>(mapF.pData);
    const size_t rowBytes = static_cast<size_t>(impl_->W4) * sizeof(uint32_t);
    for (uint32_t y = 0; y < impl_->H4; ++y) {
        std::memcpy(
            out_fr_idx->data() + static_cast<size_t>(y) * impl_->W4,
            rawBytes + static_cast<size_t>(y) * mapF.RowPitch,
            rowBytes);
    }
    impl_->ctx->Unmap(impl_->readbackFrIdxStaging.Get(), 0);
    return true;
}

bool DjBaseGpuPipeline::ReadbackParityPostBFrIdx(std::vector<uint32_t>* out_fr_idx, std::string* out_error) {
    if (!impl_->configured || !impl_->p4OutAllocated || !out_fr_idx || !impl_->postBFrIdxParity.tex) {
        if (out_error) {
            *out_error = "Invalid state, parity dump disabled, or null output in ReadbackParityPostBFrIdx";
        }
        return false;
    }
    impl_->ctx->CopyResource(impl_->readbackFrIdxStaging.Get(), impl_->postBFrIdxParity.tex.Get());
    D3D11_MAPPED_SUBRESOURCE mapF{};
    if (FAILED(impl_->ctx->Map(impl_->readbackFrIdxStaging.Get(), 0, D3D11_MAP_READ, 0, &mapF))) {
        if (out_error) *out_error = "Map failed on readbackFrIdxStaging (postBFrIdxParity)";
        return false;
    }
    out_fr_idx->resize(static_cast<size_t>(impl_->W4) * static_cast<size_t>(impl_->H4));
    const auto* rawBytes = static_cast<const uint8_t*>(mapF.pData);
    const size_t rowBytes = static_cast<size_t>(impl_->W4) * sizeof(uint32_t);
    for (uint32_t y = 0; y < impl_->H4; ++y) {
        std::memcpy(
            out_fr_idx->data() + static_cast<size_t>(y) * impl_->W4,
            rawBytes + static_cast<size_t>(y) * mapF.RowPitch,
            rowBytes);
    }
    impl_->ctx->Unmap(impl_->readbackFrIdxStaging.Get(), 0);
    return true;
}

StationTimingsMs DjBaseGpuPipeline::GetStationTimingsMs() const {
    return impl_->lastTimings;
}

FallbackTelemetry DjBaseGpuPipeline::GetFallbackTelemetry() const {
    return impl_->lastTelemetry;
}

uint64_t DjBaseGpuPipeline::GetAllocatedVramBytes() const {
    return impl_->vram.total_standalone_bytes;
}

VramBudgetBreakdown DjBaseGpuPipeline::GetVramBudgetBreakdown() const {
    return impl_->vram;
}

std::string DjBaseGpuPipeline::GetAdapterName() const {
    return impl_ ? impl_->adapter_name : std::string();
}

std::string DjBaseGpuPipeline::GetAdapterFallbackWarnings() const {
    return impl_ ? impl_->adapter_fallback_warnings : std::string();
}

uint32_t DjBaseGpuPipeline::GetDoubtFlagsValidMask() const {
    if (!impl_) return 0u;
    uint32_t mask = 0u;
    for (uint32_t s = 0u; s < 4u; ++s) {
        if (impl_->doubtFlagsValid[s]) {
            mask |= (1u << s);
        }
    }
    return mask;
}

uint32_t DjBaseGpuPipeline::FullW() const { return impl_->W4; }
uint32_t DjBaseGpuPipeline::FullH() const { return impl_->H4; }
uint32_t DjBaseGpuPipeline::HalfW() const { return impl_->W; }
uint32_t DjBaseGpuPipeline::HalfH() const { return impl_->H; }
const DjBaseSwitches& DjBaseGpuPipeline::Switches() const { return impl_->sw; }

ID3D11Texture2D* DjBaseGpuPipeline::OutputYTexture() const { return impl_->ActiveOutYTex(); }
ID3D11Texture2D* DjBaseGpuPipeline::OutputUVTexture() const { return impl_->ActiveOutUVTex(); }

} // namespace VpV::DejudderBaseGpu
