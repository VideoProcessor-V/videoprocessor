// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// dejudder_base_gpu_tests.cpp — Independent Adversarial Test Suite (Red Team) for
// Design C: Step 2 Common-Base De-Judder on D3D11 Compute.
//
// Suites:
//   A — Station 1 Arbitrary-Rate Clock Proofs (Added 10:25 + Added 11:10 + Negative Controls)
//   B — TestZeroPixelOffsetContract (Design C Section 7 + soft.hlsl PROD 4-px & int2 Neg Controls)
//   C — Station 6 B-Spline Prefilter Range & 0-ULP Whole-Shift Proof (+ g.hlsl +/-2.0 Neg Control)
//   D — Station 7 Bar Clamping, Unsure-Share Telemetry, CornerLabel Invariance & Governance
//   E — .djpack / .djpair Binary Contract, Fail-Closed Loader & Partial-Repair GPU Round-Trip
//   F — Access.hlsli Exchangeability Static Audit & Passthrough/Disjoint GPU Timestamp Hygiene
//   G — Added 11:40 Shared FrameFetchContract (C++ Arbitrary Mapping & GPU FetchFramePlace Proof)

#include "../include/DjBaseConfig.h"
#include "../include/DjBaseGpuPipeline.h"
#include "../include/DjPackFormat.h"
#include "../include/DjPackLoader.h"
#include "../include/FrameFetchContract.h"
#include "../include/Station1Clock.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace VpV::DejudderBaseGpu;

// =============================================================================
// Compile-Time Binary Layout Assertions (Suite E1)
// =============================================================================
static_assert(sizeof(DjPackHeader) == 128, "DjPackHeader must be exactly 128 bytes");
static_assert(sizeof(DjPackTensorEntry) == 48, "DjPackTensorEntry must be exactly 48 bytes");
static_assert(sizeof(DjPairHeader) == 64, "DjPairHeader must be exactly 64 bytes");
static_assert(offsetof(DjPackHeader, switch_hash_s1_s4) == 80, "switch_hash_s1_s4 offset must be 80");
static_assert(offsetof(DjPackHeader, layer2_reserved) == 88, "layer2_reserved offset must be 88");
static_assert(sizeof(DjPackHeader::layer2_reserved) == 16, "layer2_reserved must be uint32_t[4] (16 B)");
static_assert(offsetof(DjPackHeader, header_crc32) == 124, "DjPackHeader CRC offset must be 124");
static_assert(offsetof(DjPairHeader, header_crc32) == 60, "DjPairHeader CRC offset must be 60");

namespace {

// =============================================================================
// Test Harness Accounting & Assertions
// =============================================================================
struct TestCounters {
    int passed = 0;
    int failed = 0;
    std::vector<std::string> failure_notes;

    void Check(bool cond, const std::string& label, const std::string& detail = "") {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            std::string msg = "[FAIL] " + label;
            if (!detail.empty()) {
                msg += " (" + detail + ")";
            }
            failure_notes.push_back(msg);
            std::cerr << msg << "\n";
        }
    }
};

struct TestCli {
    std::string shader_dir;
    std::string test_shader_dir;
    std::string suite_filter = "ALL";
    bool prefer_warp = false;
    bool cpu_only = false;
};

bool DirectoryExists(const std::string& p) {
    std::error_code ec;
    return std::filesystem::is_directory(p, ec);
}

bool FileExists(const std::string& p) {
    std::error_code ec;
    return std::filesystem::is_regular_file(p, ec);
}

std::string ResolveDefaultDir(const std::vector<std::string>& candidates, const std::string& probe_file) {
    for (const auto& dir : candidates) {
        if (DirectoryExists(dir) && FileExists(dir + "\\" + probe_file)) {
            return dir;
        }
    }
    return candidates.empty() ? "." : candidates.front();
}

std::string ExecutableDir() {
    char buf[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) {
        return ".";
    }
    std::filesystem::path p(buf);
    return p.parent_path().string();
}

bool ParseArgs(int argc, char** argv, TestCli* cli) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto needVal = [&](std::string* dst) -> bool {
            if (i + 1 >= argc) {
                std::cerr << "Missing value after " << a << "\n";
                return false;
            }
            *dst = argv[++i];
            return true;
        };
        if (a == "--shader-dir") {
            if (!needVal(&cli->shader_dir)) return false;
        } else if (a == "--test-shader-dir") {
            if (!needVal(&cli->test_shader_dir)) return false;
        } else if (a == "--suite") {
            if (!needVal(&cli->suite_filter)) return false;
            for (char& ch : cli->suite_filter) {
                if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
            }
        } else if (a == "--warp") {
            cli->prefer_warp = true;
        } else if (a == "--cpu-only") {
            cli->cpu_only = true;
        } else if (a == "--help" || a == "-h") {
            std::cout
                << "Usage: dejudder_base_gpu_tests.exe [options]\n"
                << "  --shader-dir <dir>       Production HLSL folder (Coord.hlsli, Access.hlsli, Station*.hlsl)\n"
                << "  --test-shader-dir <dir>  Test HLSL folder (test_adversarial_kernels.hlsl)\n"
                << "  --suite <ALL|A|B|C|D|E|F|G>\n"
                << "  --warp                   Use D3D11 WARP adapter (default: hardware GPU)\n"
                << "  --cpu-only               Run CPU-only suites (A, D4-config, E1-E2, F1-static, G1-contract)\n";
            return false;
        } else {
            std::cerr << "Unknown option: " << a << "\n";
            return false;
        }
    }

    const std::string exe_dir = ExecutableDir();
    if (cli->shader_dir.empty()) {
        cli->shader_dir = ResolveDefaultDir({
            "src\\VP-V\\modules\\motion\\dejudder_base_gpu\\shaders",
            "..\\shaders",
            exe_dir + "\\..\\..\\..\\src\\VP-V\\modules\\motion\\dejudder_base_gpu\\shaders",
            "shaders"
        }, "Coord.hlsli");
    }
    if (cli->test_shader_dir.empty()) {
        cli->test_shader_dir = ResolveDefaultDir({
            "src\\VP-V\\modules\\motion\\dejudder_base_gpu\\tests",
            ".",
            exe_dir + "\\..\\..\\..\\src\\VP-V\\modules\\motion\\dejudder_base_gpu\\tests",
            "tests"
        }, "test_adversarial_kernels.hlsl");
    }
    return true;
}

bool WantSuite(const TestCli& cli, const char* id) {
    return cli.suite_filter == "ALL" || cli.suite_filter == id;
}

// =============================================================================
// RAII Temporary File Helper (Zero Test Artifacts Leaked)
// =============================================================================
class TempFileGuard {
public:
    explicit TempFileGuard(const std::string& tag) {
        std::error_code ec;
        auto base = std::filesystem::temp_directory_path(ec);
        static uint64_t s_seq = 0u;
        ++s_seq;
        std::ostringstream ss;
        ss << "vpv_djbase_test_" << GetCurrentProcessId() << "_" << s_seq << "_" << tag;
        path_ = (base / ss.str()).string();
    }
    ~TempFileGuard() {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }
    TempFileGuard(const TempFileGuard&) = delete;
    TempFileGuard& operator=(const TempFileGuard&) = delete;
    const std::string& Path() const { return path_; }

private:
    std::string path_;
};

bool WriteBytesFile(const std::string& path, const std::vector<uint8_t>& raw_bytes) {
    std::ofstream fh(path, std::ios::binary);
    if (!fh) return false;
    fh.write(reinterpret_cast<const char*>(raw_bytes.data()), static_cast<std::streamsize>(raw_bytes.size()));
    return static_cast<bool>(fh);
}

// =============================================================================
// In-Test Binary .djpack / .djpair Builder (for Suites B, C, D, E, F)
// =============================================================================
struct SyntheticTensorSpec {
    std::string name;
    uint32_t dxgi_format = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t row_pitch = 0u;
    uint64_t dep_switch_mask = 0u;
    std::vector<uint8_t> raw_bytes;
};

size_t AlignUp64(size_t n) {
    return (n + 63u) & ~static_cast<size_t>(63u);
}

std::vector<uint8_t> SerializeDjPack(
    DjPackHeader hdr,
    const std::vector<SyntheticTensorSpec>& tensors,
    bool recompute_crc = true) {
    hdr.tensor_count = static_cast<uint32_t>(tensors.size());
    if (recompute_crc) {
        hdr.header_crc32 = ComputeCrc32(&hdr, offsetof(DjPackHeader, header_crc32));
    }

    const size_t dir_end = sizeof(DjPackHeader) + tensors.size() * sizeof(DjPackTensorEntry);
    size_t cur_off = AlignUp64(dir_end);

    std::vector<DjPackTensorEntry> entries(tensors.size());
    for (size_t i = 0; i < tensors.size(); ++i) {
        DjPackTensorEntry ent{};
        const size_t nlen = std::min<size_t>(tensors[i].name.size(), sizeof(ent.name) - 1u);
        std::memcpy(ent.name, tensors[i].name.data(), nlen);
        ent.name[nlen] = '\0';
        ent.dxgi_format = tensors[i].dxgi_format;
        ent.width = tensors[i].width;
        ent.height = tensors[i].height;
        ent.row_pitch = tensors[i].row_pitch;
        ent.dep_switch_mask = tensors[i].dep_switch_mask;
        ent.byte_offset = static_cast<uint64_t>(cur_off);
        entries[i] = ent;
        cur_off = AlignUp64(cur_off + tensors[i].raw_bytes.size());
    }

    std::vector<uint8_t> file_bytes(cur_off, 0u);
    std::memcpy(file_bytes.data(), &hdr, sizeof(DjPackHeader));
    for (size_t i = 0; i < entries.size(); ++i) {
        std::memcpy(
            file_bytes.data() + sizeof(DjPackHeader) + i * sizeof(DjPackTensorEntry),
            &entries[i],
            sizeof(DjPackTensorEntry));
        std::memcpy(
            file_bytes.data() + static_cast<size_t>(entries[i].byte_offset),
            tensors[i].raw_bytes.data(),
            tensors[i].raw_bytes.size());
    }
    return file_bytes;
}

std::vector<uint8_t> SerializeDjPair(
    DjPairHeader hdr,
    const std::vector<SyntheticTensorSpec>& tensors,
    bool recompute_crc = true) {
    hdr.tensor_count = static_cast<uint32_t>(tensors.size());
    if (recompute_crc) {
        hdr.header_crc32 = ComputeCrc32(&hdr, offsetof(DjPairHeader, header_crc32));
    }

    const size_t dir_end = sizeof(DjPairHeader) + tensors.size() * sizeof(DjPackTensorEntry);
    size_t cur_off = AlignUp64(dir_end);

    std::vector<DjPackTensorEntry> entries(tensors.size());
    for (size_t i = 0; i < tensors.size(); ++i) {
        DjPackTensorEntry ent{};
        const size_t nlen = std::min<size_t>(tensors[i].name.size(), sizeof(ent.name) - 1u);
        std::memcpy(ent.name, tensors[i].name.data(), nlen);
        ent.name[nlen] = '\0';
        ent.dxgi_format = tensors[i].dxgi_format;
        ent.width = tensors[i].width;
        ent.height = tensors[i].height;
        ent.row_pitch = tensors[i].row_pitch;
        ent.dep_switch_mask = tensors[i].dep_switch_mask;
        ent.byte_offset = static_cast<uint64_t>(cur_off);
        entries[i] = ent;
        cur_off = AlignUp64(cur_off + tensors[i].raw_bytes.size());
    }

    std::vector<uint8_t> file_bytes(cur_off, 0u);
    std::memcpy(file_bytes.data(), &hdr, sizeof(DjPairHeader));
    for (size_t i = 0; i < entries.size(); ++i) {
        std::memcpy(
            file_bytes.data() + sizeof(DjPairHeader) + i * sizeof(DjPackTensorEntry),
            &entries[i],
            sizeof(DjPackTensorEntry));
        std::memcpy(
            file_bytes.data() + static_cast<size_t>(entries[i].byte_offset),
            tensors[i].raw_bytes.data(),
            tensors[i].raw_bytes.size());
    }
    return file_bytes;
}

template <typename T>
SyntheticTensorSpec MakeTensorSpec(
    const std::string& name,
    uint32_t dxgi_fmt,
    uint32_t w,
    uint32_t h,
    uint64_t dep_mask,
    const std::vector<T>& elems) {
    SyntheticTensorSpec sp{};
    sp.name = name;
    sp.dxgi_format = dxgi_fmt;
    sp.width = w;
    sp.height = h;
    sp.row_pitch = w * BytesPerTexelForDjFormat(dxgi_fmt);
    sp.dep_switch_mask = dep_mask;
    sp.raw_bytes.resize(elems.size() * sizeof(T));
    if (!sp.raw_bytes.empty()) {
        std::memcpy(sp.raw_bytes.data(), elems.data(), sp.raw_bytes.size());
    }
    return sp;
}

DjPackHeader MakeBasePackHeader(
    uint32_t full_w,
    uint32_t full_h,
    uint64_t switch_hash,
    DjPackStage stage,
    uint32_t flags = 0u,
    uint32_t flags_ext = 0u) {
    DjPackHeader hdr{};
    std::memcpy(hdr.magic, kDjPackMagic, sizeof(kDjPackMagic));
    hdr.version = kDjPackVersion;
    hdr.frame_idx = 0;
    hdr.pair_k = 0;
    hdr.stage = static_cast<uint32_t>(stage);
    hdr.dir = static_cast<uint32_t>(DjPackDirection::Forward);
    hdr.flags = flags;
    hdr.W4 = full_w;
    hdr.H4 = full_h;
    hdr.W = full_w / 2u;
    hdr.H = full_h / 2u;
    hdr.WC = hdr.W / 4u;
    hdr.HC = hdr.H / 4u;
    hdr.sc = 4.0f;
    hdr.barp = 0.0f;
    hdr.bar_box4[0] = 0;
    hdr.bar_box4[1] = 0;
    hdr.bar_box4[2] = static_cast<int32_t>(full_w);
    hdr.bar_box4[3] = static_cast<int32_t>(full_h);
    hdr.switch_hash_s1_s4 = switch_hash;
    hdr.flags_ext = flags_ext;
    return hdr;
}

struct SyntheticFramePackData {
    std::vector<uint8_t> fg_zone_un;   // W * H
    std::vector<uint8_t> fg4_pre_pull; // W4 * H4
    std::vector<float> wa_wb;          // W * H * 4
    std::vector<float> va_vb;          // W * H * 4
    std::vector<float> ma_mb;          // W * H * 4
    std::vector<float> t_mat;          // W * H
    bool has_repaired = false;
    uint32_t flags_ext = 0u;
    std::vector<float> rep_a_v;        // W * H * 2
    std::vector<float> rep_b_v;        // W * H * 2
    std::vector<uint8_t> rep_flags;    // W * H
};

SyntheticFramePackData MakeUniformPackData(
    uint32_t full_w,
    uint32_t full_h,
    float bg_ax, float bg_ay,
    float bg_bx, float bg_by,
    float fg_ax, float fg_ay,
    float fg_bx, float fg_by) {
    const uint32_t half_w = full_w / 2u;
    const uint32_t half_h = full_h / 2u;
    const size_t n_half = static_cast<size_t>(half_w) * static_cast<size_t>(half_h);
    const size_t n_full = static_cast<size_t>(full_w) * static_cast<size_t>(full_h);

    SyntheticFramePackData d{};
    d.fg_zone_un.assign(n_half, 0u);
    d.fg4_pre_pull.assign(n_full, 0u);
    d.wa_wb.resize(n_half * 4u);
    d.va_vb.resize(n_half * 4u);
    d.ma_mb.resize(n_half * 4u);
    d.t_mat.assign(n_half, 10.0f);
    for (size_t i = 0; i < n_half; ++i) {
        d.wa_wb[i * 4u + 0u] = bg_ax;
        d.wa_wb[i * 4u + 1u] = bg_ay;
        d.wa_wb[i * 4u + 2u] = bg_bx;
        d.wa_wb[i * 4u + 3u] = bg_by;
        d.va_vb[i * 4u + 0u] = bg_ax;
        d.va_vb[i * 4u + 1u] = bg_ay;
        d.va_vb[i * 4u + 2u] = bg_bx;
        d.va_vb[i * 4u + 3u] = bg_by;
        d.ma_mb[i * 4u + 0u] = fg_ax;
        d.ma_mb[i * 4u + 1u] = fg_ay;
        d.ma_mb[i * 4u + 2u] = fg_bx;
        d.ma_mb[i * 4u + 3u] = fg_by;
    }
    return d;
}

bool LoadSyntheticPackIntoPipeline(
    DjBaseGpuPipeline* pipe,
    int32_t ring_slot,
    int32_t pair_slot,
    uint32_t full_w,
    uint32_t full_h,
    uint64_t switch_hash,
    DjPackStage stage,
    const SyntheticFramePackData& d,
    std::string* err) {
    const uint32_t half_w = full_w / 2u;
    const uint32_t half_h = full_h / 2u;
    uint32_t flags = d.has_repaired ? DjPackFlags::kHasRepaired : 0u;
    DjPackHeader hdr = MakeBasePackHeader(full_w, full_h, switch_hash, stage, flags, d.flags_ext);

    std::vector<SyntheticTensorSpec> tensors;
    tensors.push_back(MakeTensorSpec("fg_zone_un", DjDxgiFormat::kR8_UINT, half_w, half_h, DjSwitchDepMask::kStation3CutAll, d.fg_zone_un));
    tensors.push_back(MakeTensorSpec("wa_wb", DjDxgiFormat::kR32G32B32A32_FLOAT, half_w, half_h, DjSwitchDepMask::kStation2All, d.wa_wb));
    tensors.push_back(MakeTensorSpec("va_vb", DjDxgiFormat::kR32G32B32A32_FLOAT, half_w, half_h, DjSwitchDepMask::kStation2All, d.va_vb));
    tensors.push_back(MakeTensorSpec("T_mat", DjDxgiFormat::kR32_FLOAT, half_w, half_h, DjSwitchDepMask::kStation2All, d.t_mat));
    if (stage == DjPackStage::Final) {
        tensors.push_back(MakeTensorSpec("fg4_pre_pull", DjDxgiFormat::kR8_UINT, full_w, full_h, DjSwitchDepMask::kStation3CutAll, d.fg4_pre_pull));
        tensors.push_back(MakeTensorSpec("ma_mb", DjDxgiFormat::kR32G32B32A32_FLOAT, half_w, half_h, DjSwitchDepMask::kStation4All, d.ma_mb));
    }
    if (d.has_repaired) {
        tensors.push_back(MakeTensorSpec("rep_a_v", DjDxgiFormat::kR32G32_FLOAT, half_w, half_h, DjSwitchDepMask::kMotionSource, d.rep_a_v));
        tensors.push_back(MakeTensorSpec("rep_b_v", DjDxgiFormat::kR32G32_FLOAT, half_w, half_h, DjSwitchDepMask::kMotionSource, d.rep_b_v));
        tensors.push_back(MakeTensorSpec("rep_flags", DjDxgiFormat::kR8_UINT, half_w, half_h, DjSwitchDepMask::kMotionSource, d.rep_flags));
    }

    TempFileGuard tmp("pack.djpack");
    const auto raw_bytes = SerializeDjPack(hdr, tensors, true);
    if (!WriteBytesFile(tmp.Path(), raw_bytes)) {
        if (err) *err = "WriteBytesFile failed for synthetic .djpack";
        return false;
    }
    LoadedDjPack loaded{};
    if (!LoadDjPackFile(tmp.Path(), switch_hash, true, &loaded, err)) {
        return false;
    }
    return pipe->UploadDjPackFrame(ring_slot, pair_slot, loaded, err);
}

// =============================================================================
// Host 10-bit MSB-Aligned Frame Helpers (Exact 0 ULP with R16_UNORM / R16G16_UNORM)
// =============================================================================
uint16_t Code10ToMsb16(uint32_t code10) {
    return static_cast<uint16_t>(std::min<uint32_t>(1023u, code10) * 64u);
}

double Msb16ToCode10(uint16_t raw_u16) {
    return static_cast<double>(raw_u16) / 64.0;
}

struct HostFrameBuf {
    uint32_t full_w = 0u;
    uint32_t full_h = 0u;
    std::vector<uint16_t> y_msb;
    std::vector<uint16_t> uv_msb;

    HostSourceFrame16 View() const {
        return HostSourceFrame16{ y_msb.data(), full_w, uv_msb.data(), full_w };
    }
};

HostFrameBuf MakeSolidFrame(uint32_t full_w, uint32_t full_h, uint32_t y_code, uint32_t u_code, uint32_t v_code) {
    HostFrameBuf f{};
    f.full_w = full_w;
    f.full_h = full_h;
    f.y_msb.assign(static_cast<size_t>(full_w) * static_cast<size_t>(full_h), Code10ToMsb16(y_code));
    const uint32_t half_w = full_w / 2u;
    const uint32_t half_h = full_h / 2u;
    f.uv_msb.resize(static_cast<size_t>(half_w) * static_cast<size_t>(half_h) * 2u);
    const uint16_t u16 = Code10ToMsb16(u_code);
    const uint16_t v16 = Code10ToMsb16(v_code);
    for (size_t i = 0; i < static_cast<size_t>(half_w) * static_cast<size_t>(half_h); ++i) {
        f.uv_msb[2u * i + 0u] = u16;
        f.uv_msb[2u * i + 1u] = v16;
    }
    return f;
}

void DrawCrosshair1Px(HostFrameBuf* f, int32_t cx, int32_t cy, int32_t arm_len, uint32_t fg_code) {
    const uint16_t val = Code10ToMsb16(fg_code);
    auto setPx = [&](int32_t x, int32_t y) {
        if (x >= 0 && x < static_cast<int32_t>(f->full_w) && y >= 0 && y < static_cast<int32_t>(f->full_h)) {
            f->y_msb[static_cast<size_t>(y) * f->full_w + static_cast<size_t>(x)] = val;
        }
    };
    for (int32_t d = -arm_len; d <= arm_len; ++d) {
        setPx(cx + d, cy);
        setPx(cx, cy + d);
    }
}

bool ComputeCrosshairCentroid(
    const std::vector<uint16_t>& y_msb,
    uint32_t full_w,
    uint32_t full_h,
    double expected_x,
    double expected_y,
    int32_t window_radius,
    double bg_code,
    double* out_cx,
    double* out_cy) {
    const int32_t x0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(expected_x)) - window_radius);
    const int32_t x1 = std::min<int32_t>(static_cast<int32_t>(full_w) - 1, static_cast<int32_t>(std::ceil(expected_x)) + window_radius);
    const int32_t y0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(expected_y)) - window_radius);
    const int32_t y1 = std::min<int32_t>(static_cast<int32_t>(full_h) - 1, static_cast<int32_t>(std::ceil(expected_y)) + window_radius);

    double sum_w = 0.0;
    double sum_wx = 0.0;
    double sum_wy = 0.0;
    for (int32_t y = y0; y <= y1; ++y) {
        for (int32_t x = x0; x <= x1; ++x) {
            const double wt = Msb16ToCode10(y_msb[static_cast<size_t>(y) * full_w + static_cast<size_t>(x)]) - bg_code;
            sum_w += wt;
            sum_wx += wt * static_cast<double>(x);
            sum_wy += wt * static_cast<double>(y);
        }
    }
    if (std::fabs(sum_w) < 1.0) {
        return false;
    }
    *out_cx = sum_wx / sum_w;
    *out_cy = sum_wy / sum_w;
    return true;
}

// =============================================================================
// Direct D3D11 Helper Utilities for Test Kernels (Suites B & C)
// =============================================================================
struct TestGpuCtx {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11SamplerState> linear_clamp;
    ComPtr<ID3D11Buffer> cb_generic;
};

struct alignas(16) CbTestKernel {
    uint32_t W, H, SrcW, SrcH;
    float ShiftX, ShiftY;
    uint32_t Mode, Pad0;
};

struct alignas(16) CbStation2Test {
    uint32_t WC, HC, W, H;
    uint32_t mirrorSwap, hasCamFwd, hasCamBwd, pad0;
};

struct alignas(16) CbPrefilterTest {
    uint32_t W, H, Pad0, Pad1;
};

struct alignas(16) CbTestFetchFramePlace {
    uint32_t W4, H4, W, H;
    int32_t FrameIdx, AnchorIdx;
    uint32_t FrameAvail, ThingId;
    float Moment;
    uint32_t UsePartPixel, HasPrefilter, Pad0;
};
static_assert(sizeof(CbTestFetchFramePlace) == 48, "CbTestFetchFramePlace must match HLSL b1 48-byte layout");

bool InitTestGpuCtx(bool prefer_warp, TestGpuCtx* out, std::string* err) {
    const D3D_DRIVER_TYPE drv = prefer_warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE;
    const D3D_FEATURE_LEVEL req[1] = { D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr, drv, nullptr, 0, req, 1, D3D11_SDK_VERSION,
        out->device.GetAddressOf(), &got, out->ctx.GetAddressOf());
    if (FAILED(hr)) {
        if (err) *err = "D3D11CreateDevice failed in test harness";
        return false;
    }
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(out->device->CreateSamplerState(&sd, out->linear_clamp.GetAddressOf()))) {
        if (err) *err = "CreateSamplerState failed";
        return false;
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 256u;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(out->device->CreateBuffer(&bd, nullptr, out->cb_generic.GetAddressOf()))) {
        if (err) *err = "CreateBuffer failed";
        return false;
    }
    return true;
}

bool CompileTestCS(
    ID3D11Device* dev,
    const std::string& path,
    const char* entry,
    ComPtr<ID3D11ComputeShader>* out_cs,
    std::string* err) {
    std::wstring wpath(path.begin(), path.end());
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> msgs;
    const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
    HRESULT hr = D3DCompileFromFile(
        wpath.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
        entry, "cs_5_0", flags, 0, &code, &msgs);
    if (FAILED(hr)) {
        if (err) {
            std::ostringstream ss;
            ss << "Compile failed (" << path << "::" << entry << "): ";
            if (msgs && msgs->GetBufferPointer()) ss << static_cast<const char*>(msgs->GetBufferPointer());
            *err = ss.str();
        }
        return false;
    }
    hr = dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, out_cs->ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        if (err) *err = "CreateComputeShader failed";
        return false;
    }
    return true;
}

template <typename T>
void UploadCbSlot(const TestGpuCtx& g, UINT slot, const T& val) {
    D3D11_MAPPED_SUBRESOURCE mp{};
    if (SUCCEEDED(g.ctx->Map(g.cb_generic.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
        std::memcpy(mp.pData, &val, sizeof(T));
        g.ctx->Unmap(g.cb_generic.Get(), 0);
    }
    ID3D11Buffer* cbs[1] = { g.cb_generic.Get() };
    g.ctx->CSSetConstantBuffers(slot, 1, cbs);
}

template <typename T>
void UploadCb(const TestGpuCtx& g, const T& val) {
    UploadCbSlot(g, 0u, val);
}

void ClearCs(ID3D11DeviceContext* ctx) {
    static ID3D11ShaderResourceView* const kNullS[16] = {};
    static ID3D11UnorderedAccessView* const kNullU[4] = {};
    ctx->CSSetShaderResources(0, 16, kNullS);
    ctx->CSSetUnorderedAccessViews(0, 4, kNullU, nullptr);
}

struct SimpleTex {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    uint32_t w = 0u;
    uint32_t h = 0u;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
};

bool CreateSimpleTex(ID3D11Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt, bool uav, SimpleTex* out) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
    if (FAILED(dev->CreateTexture2D(&td, nullptr, out->tex.ReleaseAndGetAddressOf()))) return false;
    if (FAILED(dev->CreateShaderResourceView(out->tex.Get(), nullptr, out->srv.ReleaseAndGetAddressOf()))) return false;
    if (uav) {
        if (FAILED(dev->CreateUnorderedAccessView(out->tex.Get(), nullptr, out->uav.ReleaseAndGetAddressOf()))) return false;
    }
    out->w = w;
    out->h = h;
    out->fmt = fmt;
    return true;
}

template <typename ElemT>
bool ReadbackSimpleTex(const TestGpuCtx& g, const SimpleTex& t, uint32_t elems_per_texel, std::vector<ElemT>* out) {
    D3D11_TEXTURE2D_DESC td{};
    t.tex->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0u;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(g.device->CreateTexture2D(&td, nullptr, staging.GetAddressOf()))) return false;
    g.ctx->CopyResource(staging.Get(), t.tex.Get());
    D3D11_MAPPED_SUBRESOURCE mp{};
    if (FAILED(g.ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mp))) return false;
    out->resize(static_cast<size_t>(t.w) * static_cast<size_t>(t.h) * elems_per_texel);
    const auto* raw_bytes = static_cast<const uint8_t*>(mp.pData);
    const size_t row_bytes = static_cast<size_t>(t.w) * elems_per_texel * sizeof(ElemT);
    for (uint32_t y = 0; y < t.h; ++y) {
        std::memcpy(
            reinterpret_cast<uint8_t*>(out->data()) + static_cast<size_t>(y) * row_bytes,
            raw_bytes + static_cast<size_t>(y) * mp.RowPitch,
            row_bytes);
    }
    g.ctx->Unmap(staging.Get(), 0);
    return true;
}

// =============================================================================
// SUITE A — Station 1 Arbitrary-Rate Clock Proofs (Added 10:25 + Added 11:10)
// =============================================================================
// Local legacy pre-10:55 clock simulator reproducing the exact uncapped fixed-4ms
// fault from the 10:55 audit (mandatory negative control for A4).
struct LegacyUncappedClock {
    double film_hz = 0.0;
    double display_hz = 0.0;
    double ideal = 0.0;
    bool has_grid = false;
    int32_t grid_num = 0;
    double tol_ms = 4.0;
    bool has_pos = false;
    double pos = 0.0;
    int64_t last_n = 0;

    LegacyUncappedClock(double f_hz, double d_hz, double tolerance_ms)
        : film_hz(f_hz), display_hz(d_hz), ideal(f_hz / d_hz), tol_ms(tolerance_ms) {
        const double r = 1.0 / ideal;
        for (int32_t q = 1; q <= 12; ++q) {
            const int32_t num = static_cast<int32_t>(std::llround(r * static_cast<double>(q)));
            if (num > 0 && std::fabs((static_cast<double>(num) / static_cast<double>(q)) / r - 1.0) < 2.5e-3) {
                has_grid = true;
                grid_num = num;
                break;
            }
        }
    }

    std::pair<int32_t, double> Show(int64_t n) {
        const double true_pos = static_cast<double>(n) * ideal;
        double p = true_pos;
        if (has_grid && tol_ms > 0.0) {
            const double h = 1.0 / static_cast<double>(grid_num);
            const double target = std::round(true_pos / h) * h;
            p = target;
        }
        has_pos = true;
        pos = p;
        last_n = n;
        const int32_t k = static_cast<int32_t>(std::floor(p + 1e-9));
        const double s = p - static_cast<double>(k);
        // Legacy bug: uncapped tol_frames = (4 ms / 1000) * film_hz > 1 / grid_num!
        const double tol_frames = (tol_ms / 1000.0) * film_hz;
        if (s <= tol_frames) return { k, 0.0 };
        if ((1.0 - s) <= tol_frames) return { k + 1, 0.0 };
        return { k, (s < 1e-7 ? 0.0 : s) };
    }
};

// Local pre-11:10 (Added 10:55 / clockchk.py fix=True) clock simulator:
// applies quarter-step cap min(tol_ms, 0.25 / grid_num) whenever a grid exists — EVEN while
// drifting — and leaves no-rhythm (!has_grid) uncapped at raw tol_ms.
// Mandatory in-test negative control proving Added 10:55 pulls drifting/no-rhythm moments
// onto film frames on the exact same inputs where Added 11:10 stays smooth.
struct LegacyAdded1055Clock {
    double film_hz = 0.0;
    double display_hz = 0.0;
    double quick = 0.01;
    double px = 0.5;
    double ideal = 0.0;
    bool has_grid = false;
    int32_t grid_num = 0;
    double tol_ms = 4.0;
    bool has_pos = false;
    double pos = 0.0;
    int64_t last_n = 0;

    LegacyAdded1055Clock(
        double f_hz,
        double d_hz,
        double quick_in = 0.01,
        double px_in = 0.5,
        int32_t most = 12,
        double near = 2.5e-3,
        double tolerance_ms = 4.0)
        : film_hz(f_hz), display_hz(d_hz), quick(quick_in), px(px_in), tol_ms(tolerance_ms) {
        if (film_hz > 0.0 && display_hz > 0.0) {
            ideal = film_hz / display_hz;
            const double r = 1.0 / ideal;
            for (int32_t q = 1; q <= most; ++q) {
                const int32_t num = static_cast<int32_t>(std::llround(r * static_cast<double>(q)));
                if (num > 0 && std::fabs((static_cast<double>(num) / static_cast<double>(q)) / r - 1.0) < near) {
                    has_grid = true;
                    grid_num = num;
                    break;
                }
            }
        }
    }

    std::pair<int32_t, double> Show(int64_t refresh_n, double offset_sec = 0.0, double motion_px = 0.0) {
        const double true_pos = static_cast<double>(refresh_n) * ideal + offset_sec * film_hz;
        double p = true_pos;
        const double raw_tol_frames = (tol_ms / 1000.0) * film_hz;
        if (has_grid && tol_ms > 0.0) {
            const double h = 1.0 / static_cast<double>(grid_num);
            double target = std::round(true_pos / h) * h;
            if (std::fabs(true_pos - target) > std::max(raw_tol_frames, 0.5 * h + 1e-12)) {
                target = true_pos;
            }
            if (!has_pos || refresh_n <= last_n) {
                p = target;
            } else {
                const double a = pos + static_cast<double>(refresh_n - last_n) * ideal;
                const double soft = quick * ideal;
                const double hard = px / std::max(motion_px, 1e-9);
                const double lim = std::min(soft, hard);
                const double d = target - a;
                p = (std::fabs(d) <= lim) ? target : (a + std::copysign(lim, d));
            }
        }
        has_pos = true;
        pos = p;
        last_n = refresh_n;

        const int32_t k = static_cast<int32_t>(std::floor(p + 1e-9));
        const double s = p - static_cast<double>(k);
        if (tol_ms > 0.0 && film_hz > 0.0) {
            const double tol_1055 = has_grid
                ? std::min(raw_tol_frames, 0.25 / static_cast<double>(grid_num))
                : raw_tol_frames;
            if (s <= tol_1055) return { k, 0.0 };
            if ((1.0 - s) <= tol_1055) return { k + 1, 0.0 };
        }
        return { k, (s < 1e-7 ? 0.0 : s) };
    }
};

// Explicit legacy uncapped fixed-4ms direct-mode snap helper (negative control for A2).
bool LegacyUncappedDirectSnap(double s_requested, double tol_ms, double film_hz) {
    if (s_requested <= 1e-7 || s_requested >= 1.0 - 1e-7) return true;
    if (tol_ms <= 0.0 || film_hz <= 0.0) return false;
    const double tol_frames = (tol_ms / 1000.0) * film_hz;
    return (s_requested <= tol_frames) || ((1.0 - s_requested) <= tol_frames);
}

// Deterministic SplitMix64 PRNG for Suite A8 36,000-refresh jitter injection.
struct DeterministicRng {
    uint64_t state = 1u;
    explicit DeterministicRng(uint64_t seed) : state(seed) {}

    double UniformUnit() {
        state += 0x9E3779B97F4A7C15ULL;
        uint64_t z = state;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z ^= (z >> 31);
        return static_cast<double>(z >> 11) * (1.0 / 9007199254740992.0);
    }

    double UniformSymmetric(double half_range) {
        return (half_range > 0.0) ? ((2.0 * UniformUnit() - 1.0) * half_range) : 0.0;
    }
};

void RunSuiteA(TestCounters* tc) {
    // GENERAL-REF: Design C section timestamps 10:25 + 11:10 in test suite banner
    std::cout << "\n=== Suite A: Station 1 Arbitrary-Rate Clock Proofs (Added 10:25 + 11:10) ===\n";

    struct RateCase {
        const char* name;
        double src_hz;
        double disp_hz;
        int32_t expect_num;
        int32_t expect_den;
        bool expect_legacy_4ms_broken;
        double legacy_min_adv_upper;
        double legacy_max_adv_lower;
    };

    // Exact rate pairs required by Design C Added 10:25, Added 10:55, and O10 29.97->59.94.
    const std::vector<RateCase> cases = {
        // GENERAL-REF: Design C Added 10:25 & 10:55 clock test matrix (measured rate pairs)
        { "24->60",        24.0,             60.0,             5,  2, false, 0.0,  0.0  },
        // GENERAL-REF: Design C Added 10:55 clock test matrix
        { "24->120",       24.0,             120.0,            5,  1, false, 0.0,  0.0  },
        // GENERAL-REF: Design C Added 10:55 clock test matrix
        { "24->144",       24.0,             144.0,            6,  1, false, 0.0,  0.0  },
        // GENERAL-REF: Design C Added 10:55 clock test matrix
        { "30->60",        30.0,             60.0,             2,  1, false, 0.0,  0.0  },
        // GENERAL-REF: Design C Added 10:25 & 10:55 clock test matrix
        { "60->120",       60.0,             120.0,            2,  1, false, 0.0,  0.0  },
        // GENERAL-REF: Design C Added 10:25 & 10:55 NTSC film/display pair
        { "23.976->59.94", 24000.0 / 1001.0, 60000.0 / 1001.0, 5,  2, false, 0.0,  0.0  },
        // GENERAL-REF: Design C O10 clip rate pair (exact .5 cadence)
        { "29.97->59.94",  30000.0 / 1001.0, 60000.0 / 1001.0, 2,  1, false, 0.0,  0.0  },
        // GENERAL-REF: Design C Added 10:25 & 10:55 PAL 25->60 fault pair
        { "25->60",        25.0,             60.0,             12, 5, true,  0.34, 0.49 },
        // GENERAL-REF: Design C Added 10:25 & 10:55 PAL 50->60 fault pair
        { "50->60",        50.0,             60.0,             6,  5, true,  0.68, 0.99 },
        // GENERAL-REF: Design C Added 10:55 24->50 fault pair
        { "24->50",        24.0,             50.0,             25, 12, true, 0.41, 0.55 },
        // GENERAL-REF: Design C Added 10:55 24->100 fault pair
        { "24->100",       24.0,             100.0,            25, 6, true,  0.17, 0.31 },
        // GENERAL-REF: Design C Added 10:55 50->120 fault pair
        { "50->120",       50.0,             120.0,            12, 5, true,  0.26, 0.57 },
    };

    constexpr int64_t kRefreshes600 = 600;
    constexpr int64_t kRefreshes1200 = 1200;

    for (const auto& rc : cases) {
        Station1Clock clk(rc.src_hz, rc.disp_hz, 0.01, 0.5, 12, 2.5e-3, 4.0);
        tc->Check(clk.HasGrid(), std::string("A1 HasGrid ") + rc.name);
        tc->Check(
            clk.GridNum() == rc.expect_num && clk.GridDen() == rc.expect_den,
            std::string("A1 Grid fraction ") + rc.name,
            "got " + std::to_string(clk.GridNum()) + "/" + std::to_string(clk.GridDen()));

        const double ideal_adv = rc.src_hz / rc.disp_hz;
        double max_adv_err_600 = 0.0;
        double prev_pos = 0.0;
        int32_t untouched_600 = 0;
        int32_t double_snap_bugs = 0;
        int32_t mirror_bugs = 0;

        for (int64_t n = 0; n < kRefreshes1200; ++n) {
            const auto tk = clk.Show(n);
            const double cur_pos = static_cast<double>(tk.film_frame_k) + tk.shift_s;
            if (n > 0 && n < kRefreshes600) {
                const double adv = cur_pos - prev_pos;
                max_adv_err_600 = std::max(max_adv_err_600, std::fabs(adv - ideal_adv));
            }
            if (n < kRefreshes600) {
                const bool is_zero = (tk.shift_s <= 1e-7);
                if (is_zero) {
                    ++untouched_600;
                }
                const auto td = ResolveStation1Time(
                    0, 2000, tk.film_frame_k, tk.shift_s, 4.0, rc.src_hz, 1, tk.state, clk.GridNum(), rc.disp_hz);
                if (td.passthrough != is_zero) {
                    ++double_snap_bugs;
                }
                const bool expect_mir = (tk.shift_s > 0.5);
                const double expect_seff = expect_mir ? (1.0 - tk.shift_s) : tk.shift_s;
                const int32_t expect_base = expect_mir ? (tk.film_frame_k + 1) : tk.film_frame_k;
                if (td.mirrored != expect_mir
                    || std::fabs(td.s_eff - expect_seff) > 1e-12
                    || td.base_frame_idx != expect_base
                    || td.s_eff < 0.0 || td.s_eff > 0.5 + 1e-12) {
                    ++mirror_bugs;
                }
            }
            prev_pos = cur_pos;
        }

        const int32_t expect_untouched_600 = static_cast<int32_t>(kRefreshes600) / rc.expect_num;
        const double drift_1200 = std::fabs(prev_pos - static_cast<double>(kRefreshes1200 - 1) * ideal_adv);

        std::ostringstream info;
        info << "max_adv_err=" << max_adv_err_600 << " untouched=" << untouched_600
             << "/" << expect_untouched_600 << " drift_1200=" << drift_1200;
        tc->Check(max_adv_err_600 <= 0.001, std::string("A1 Constant advance <= 0.001 over 600 ") + rc.name, info.str());
        tc->Check(untouched_600 == expect_untouched_600, std::string("A1 Exact untouched count ") + rc.name, info.str());
        tc->Check(drift_1200 <= 0.001, std::string("A1 Zero drift over 1200 refreshes ") + rc.name, info.str());
        tc->Check(double_snap_bugs == 0, std::string("A2 ResolveStation1Time zero double-snap ") + rc.name);
        tc->Check(mirror_bugs == 0, std::string("A2 Exact s_eff & mirroring ") + rc.name);

        // Mandatory In-Test Negative Control #1 (Added 10:55): prove old fixed 4 ms tolerance FAILS RED!
        if (rc.expect_legacy_4ms_broken) {
            LegacyUncappedClock legacy(rc.src_hz, rc.disp_hz, 4.0);
            double min_adv = 1e9;
            double max_adv = -1e9;
            double prev_p = 0.0;
            int32_t legacy_untouched = 0;
            for (int64_t n = 0; n < kRefreshes600; ++n) {
                const auto tk = legacy.Show(n);
                const double p = static_cast<double>(tk.first) + tk.second;
                if (tk.second <= 1e-7) ++legacy_untouched;
                if (n > 0) {
                    const double adv = p - prev_p;
                    min_adv = std::min(min_adv, adv);
                    max_adv = std::max(max_adv, adv);
                }
                prev_p = p;
            }
            const double legacy_max_err = std::max(std::fabs(min_adv - ideal_adv), std::fabs(max_adv - ideal_adv));
            std::ostringstream ninfo;
            ninfo << "legacy_adv=[" << min_adv << ".." << max_adv << "] legacy_untouched=" << legacy_untouched
                  << " vs true=" << expect_untouched_600;
            tc->Check(
                legacy_max_err > 0.05
                && min_adv <= rc.legacy_min_adv_upper
                && max_adv >= rc.legacy_max_adv_lower
                && legacy_untouched > expect_untouched_600,
                std::string("A4 NegControl legacy fixed-4ms FAILS on ") + rc.name,
                ninfo.str());
        }
    }

    // Specific 23.976->59.94 check: 20% untouched across every >= 10 consecutive refreshes.
    {
        // GENERAL-REF: Design C 23.976->59.94 20% untouched across >= 10 refreshes
        Station1Clock clk(24000.0 / 1001.0, 60000.0 / 1001.0, 0.01, 0.5, 12, 2.5e-3, 4.0);
        bool all_10_windows_exact_20pct = true;
        for (int64_t w = 0; w < 20; ++w) {
            int hits = 0;
            for (int64_t i = 0; i < 10; ++i) {
                const auto tk = clk.Show(w * 10 + i);
                if (tk.shift_s <= 1e-7) ++hits;
            }
            if (hits != 2) all_10_windows_exact_20pct = false;
        }
        tc->Check(all_10_windows_exact_20pct, "A1 23.976->59.94 exact 20% untouched in every 10-refresh window");
    }

    // Specific O10 29.97->59.94 check: strictly {0.0, 0.5} alternating cadence.
    {
        // GENERAL-REF: Design C O10 29.97->59.94 strict 0.5 cadence check
        Station1Clock clk(30000.0 / 1001.0, 60000.0 / 1001.0, 0.01, 0.5, 12, 2.5e-3, 4.0);
        bool exact_half_cadence = true;
        for (int64_t n = 0; n < 40; ++n) {
            const auto tk = clk.Show(n);
            const double want_s = ((n & 1) == 0) ? 0.0 : 0.5;
            if (std::fabs(tk.shift_s - want_s) > 1e-7) exact_half_cadence = false;
        }
        tc->Check(exact_half_cadence, "A1 O10 29.97->59.94 strict {0.0, 0.5} cadence");
    }

    // A2 (Added 11:10): EffectiveClockToleranceFrames & ResolveStation1Time direct-mode,
    // single-decision-point, and fail-closed display_hz == 0 checks + legacy negative controls.
    {
        // GENERAL-REF: Design C Added 11:10 tolerance contract checks on 24/25/50 -> 60 Hz
        const double hz_24 = 24.0;
        // GENERAL-REF: Design C Added 11:10 tolerance contract checks on 25 Hz
        const double hz_25 = 25.0;
        // GENERAL-REF: Design C Added 11:10 tolerance contract checks on 50 Hz
        const double hz_50 = 50.0;
        // GENERAL-REF: Design C Added 11:10 tolerance contract checks on 60 Hz display
        const double hz_60 = 60.0;

        // Locked on grid: min(tol_ms * film_hz / 1000, 0.25 / grid_num)
        const double tol_locked_24_4ms = EffectiveClockToleranceFrames(4.0, hz_24, 5, hz_60, true);
        const double tol_locked_24_1ms = EffectiveClockToleranceFrames(1.0, hz_24, 5, hz_60, true);
        const double tol_locked_25_4ms = EffectiveClockToleranceFrames(4.0, hz_25, 12, hz_60, true);
        tc->Check(
            std::fabs(tol_locked_24_4ms - 0.05) < 1e-12
            && std::fabs(tol_locked_24_1ms - 0.024) < 1e-12
            && std::fabs(tol_locked_25_4ms - (0.25 / 12.0)) < 1e-12,
            "A2 EffectiveClockToleranceFrames locked-on-grid uses min(tol_ms, 0.25 / grid_num)");

        // Drifting / off-grid / no-rhythm: min(tol_ms * film_hz / 1000, 0.02 * ideal)
        const double tol_drift_24_4ms = EffectiveClockToleranceFrames(4.0, hz_24, 5, hz_60, false);
        const double tol_drift_24_01ms = EffectiveClockToleranceFrames(0.1, hz_24, 0, hz_60, false);
        const double tol_drift_50_4ms = EffectiveClockToleranceFrames(4.0, hz_50, 6, hz_60, false);
        tc->Check(
            std::fabs(tol_drift_24_4ms - (0.02 * (hz_24 / hz_60))) < 1e-12
            && std::fabs(tol_drift_24_01ms - (0.0001 * hz_24)) < 1e-12
            && std::fabs(tol_drift_50_4ms - (0.02 * (hz_50 / hz_60))) < 1e-12,
            "A2 EffectiveClockToleranceFrames drifting/off-grid uses min(tol_ms, 0.02 * ideal)");

        // Fail-closed when display_hz <= 0 (not locked on grid) or tolerance_ms <= 0
        tc->Check(
            EffectiveClockToleranceFrames(4.0, hz_25, 0, 0.0, false) == 0.0
            && EffectiveClockToleranceFrames(4.0, hz_24, 5, 0.0, false) == 0.0
            && EffectiveClockToleranceFrames(0.0, hz_24, 5, hz_60, true) == 0.0,
            "A2 EffectiveClockToleranceFrames fails closed (0.0) when display_hz <= 0 or tol_ms <= 0");

        // Single-decision-point: clock-driven states NEVER snap a second time in ResolveStation1Time
        const double s_grid_25 = 1.0 / 12.0;
        const auto td_locked = ResolveStation1Time(0, 100, 10, s_grid_25, 4.0, hz_25, 1, "locked", 12, hz_60);
        const auto td_drifting = ResolveStation1Time(0, 100, 10, 0.005, 4.0, hz_24, 1, "drifting", 5, hz_60);
        const auto td_unlocked = ResolveStation1Time(0, 100, 10, 0.005, 4.0, hz_24, 1, "unlocked", 5, hz_60);
        const auto td_norhythm = ResolveStation1Time(0, 100, 10, 0.005, 4.0, hz_24, 1, "no rhythm", 0, 53.0);
        tc->Check(
            !td_locked.passthrough && !td_drifting.passthrough && !td_unlocked.passthrough && !td_norhythm.passthrough,
            "A2 Single-decision-point: non-direct clock states NEVER re-snap in ResolveStation1Time");

        // Direct mode on-grid: uses min(tol_ms, 0.25 / grid_num) so s = 1/12 on 25->60 does NOT snap
        const auto td_direct_ongrid = ResolveStation1Time(0, 100, 10, s_grid_25, 4.0, hz_25, 1, "direct", 12, hz_60);
        tc->Check(!td_direct_ongrid.passthrough, "A2 Direct mode on-grid (1/12) respects 0.25/grid_num (no snap)");

        // Direct mode off-grid with display_hz: uses min(tol_ms, 0.02 * ideal) = 0.008 on 24->60
        // s = 0.02 sits inside 0.25/5 (0.05) and 4 ms (0.096) but OUTSIDE 0.02*ideal (0.008) -> NO snap!
        const double s_offgrid_mid = 0.02;
        const double s_offgrid_tiny = 0.005;
        const auto td_direct_off_mid = ResolveStation1Time(0, 100, 10, s_offgrid_mid, 4.0, hz_24, 1, "direct", 5, hz_60);
        const auto td_direct_off_lo = ResolveStation1Time(0, 100, 10, s_offgrid_tiny, 4.0, hz_24, 1, "direct", 5, hz_60);
        const auto td_direct_off_hi = ResolveStation1Time(0, 100, 10, 1.0 - s_offgrid_tiny, 4.0, hz_24, 1, "direct", 5, hz_60);
        tc->Check(
            !td_direct_off_mid.passthrough
            && td_direct_off_lo.passthrough && td_direct_off_lo.passthrough_frame_idx == 10
            && td_direct_off_hi.passthrough && td_direct_off_hi.passthrough_frame_idx == 11,
            "A2 Direct mode off-grid uses min(tol_ms, 0.02 * ideal): keeps 0.02, snaps 0.005 & 0.995");

        // Direct mode fail-closed when display_hz == 0 and not locked on grid (never falls back to uncapped 4 ms)
        const auto td_direct_failclosed_25 = ResolveStation1Time(0, 100, 10, s_grid_25, 4.0, hz_25, 1, "direct", 0, 0.0);
        const auto td_direct_failclosed_tiny = ResolveStation1Time(0, 100, 10, s_offgrid_tiny, 4.0, hz_24, 1, "direct", 0, 0.0);
        const auto td_direct_exact_zero = ResolveStation1Time(0, 100, 10, 0.0, 4.0, hz_24, 1, "direct", 0, 0.0);
        tc->Check(
            !td_direct_failclosed_25.passthrough
            && !td_direct_failclosed_tiny.passthrough
            && td_direct_exact_zero.passthrough && td_direct_exact_zero.passthrough_frame_idx == 10,
            "A2 Direct mode with display_hz=0 fails closed (zero pulling; exact 0 still passes through)");

        // Negative control: legacy uncapped 4 ms helper WOULD wrongly snap 1/12 on 25 Hz and 0.02 on 24 Hz,
        // and Added 10:55 quarter-step (0.05) WOULD wrongly snap off-grid 0.02 on 24->60!
        tc->Check(
            LegacyUncappedDirectSnap(s_grid_25, 4.0, hz_25)
            && LegacyUncappedDirectSnap(s_offgrid_mid, 4.0, hz_24)
            && (s_offgrid_mid <= tol_locked_24_4ms),
            "A2 NegControl: legacy uncapped 4 ms & 10:55 quarter-step wrongly snap 1/12 and off-grid 0.02");
    }

    // Mandatory In-Test Negative Control #2: broken 0 ms tolerance vs 4 ms tolerance changes passthrough count!
    {
        // GENERAL-REF: Design C 23.976->59.94 tolerance 0 ms vs 4 ms negative control
        const double src_hz = 24000.0 / 1001.0;
        const double disp_hz = 60000.0 / 1001.0;
        const double phase_offset_sec = 0.0015; // 1.5 ms (< quarter step 2.085 ms and < 4.0 ms)
        Station1Clock clk_4ms(src_hz, disp_hz, 0.01, 0.5, 12, 2.5e-3, 4.0);
        Station1Clock clk_0ms(src_hz, disp_hz, 0.01, 0.5, 12, 2.5e-3, 0.0);
        int pass_4ms = 0;
        int pass_0ms = 0;
        for (int64_t n = 0; n < kRefreshes600; ++n) {
            if (clk_4ms.Show(n, phase_offset_sec).shift_s <= 1e-7) ++pass_4ms;
            if (clk_0ms.Show(n, phase_offset_sec).shift_s <= 1e-7) ++pass_0ms;
        }
        std::ostringstream ss;
        ss << "pass_4ms=" << pass_4ms << " pass_0ms=" << pass_0ms;
        tc->Check(pass_4ms == 120, "A5 4 ms tolerance yields 20% (120/600) passthroughs under 1.5 ms phase offset", ss.str());
        tc->Check(pass_0ms == 0 && pass_0ms != pass_4ms, "A5 NegControl 0 ms tolerance drops passthroughs to 0", ss.str());
    }

    // A6 (Advisory): Non-zero offset_sec jitter test across the 5 fine-step rate pairs
    // (25->60, 50->60, 24->50, 24->100, 50->120). A 0.25 ms jitter sits strictly inside
    // 0.25 / grid_num for every pair (smallest quarter-step is 0.01 fr @ 24 Hz = 0.417 ms),
    // so constant advance <= 0.001 and exact untouched counts MUST hold under jitter!
    {
        for (const auto& rc : cases) {
            if (!rc.expect_legacy_4ms_broken) {
                continue;
            }
            Station1Clock clk_jit(rc.src_hz, rc.disp_hz, 0.01, 0.5, 12, 2.5e-3, 4.0);
            const double ideal_adv = rc.src_hz / rc.disp_hz;
            double max_adv_err = 0.0;
            double prev_pos = 0.0;
            int32_t untouched = 0;
            for (int64_t n = 0; n < kRefreshes600; ++n) {
                // Bounded +/-0.25 ms timing jitter well inside the quarter-step lock band.
                const double jitter_sec = (static_cast<double>((n % 3) - 1)) * 0.00025;
                const auto tk = clk_jit.Show(n, jitter_sec);
                const double cur_pos = static_cast<double>(tk.film_frame_k) + tk.shift_s;
                if (tk.shift_s <= 1e-7) ++untouched;
                if (n > 0) {
                    max_adv_err = std::max(max_adv_err, std::fabs((cur_pos - prev_pos) - ideal_adv));
                }
                prev_pos = cur_pos;
            }
            const int32_t expect_untouched = static_cast<int32_t>(kRefreshes600) / rc.expect_num;
            std::ostringstream jinfo;
            jinfo << "max_adv_err=" << max_adv_err << " untouched=" << untouched << "/" << expect_untouched;
            tc->Check(
                max_adv_err <= 0.001 && untouched == expect_untouched,
                std::string("A6 Fine-step +/-0.25ms offset_sec jitter stays locked & constant ") + rc.name,
                jinfo.str());
        }
    }

    // A7 (Added 11:10 + Drifting Pixel-Motion Veto Headroom):
    // Under the final Added 11:10 rule, drifting snaps ONLY within min(tol_ms, 0.02 * ideal)
    // AND when motion_px > 0 is additionally capped by max(0, hard - lim) so lim + snap <= px / motion_px.
    // Every step MUST stay <= 0.02 frame (and <= px / motion_px when motion_px > 0), with VetoedCount() > 0
    // when hard < soft, while pre-fix Added 10:55 quarter-step-while-drifting FAILS on the exact same inputs!
    {
        struct DriftCase {
            const char* name;
            double src_hz;
            double disp_hz;
            double jump_offset_sec;
            double motion_px;
        };
        const std::vector<DriftCase> drift_cases = {
            // GENERAL-REF: Added 11:10 drifting pixel-motion veto test on 24->60 at motion=100
            { "24->60_m100", 24.0, 60.0, 0.015, 100.0 },
            // GENERAL-REF: Added 11:10 drifting pixel-motion veto test on 25->60 at motion=100
            { "25->60_m100", 25.0, 60.0, 0.015, 100.0 },
            // GENERAL-REF: Added 11:10 drifting pixel-motion veto hard-cap test on 24->60 at motion=200
            { "24->60_m200", 24.0, 60.0, 0.015, 200.0 },
            // GENERAL-REF: Added 11:10 drifting pixel-motion veto hard-cap test on 25->60 at motion=200
            { "25->60_m200", 25.0, 60.0, 0.015, 200.0 },
            // GENERAL-REF: Added 11:10 drifting moderate-motion 0.02*ideal cap test on 24->60 at motion=20
            { "24->60_m20",  24.0, 60.0, 0.015, 20.0 },
            // GENERAL-REF: Added 11:10 drifting zero-motion 0.02*ideal cap test on 24->60 at motion=0
            { "24->60_m0",   24.0, 60.0, 0.015, 0.0 },
        };

        for (const auto& dc : drift_cases) {
            constexpr double kQuick = 0.01;
            constexpr double kPxLimit = 0.5;
            Station1Clock clk(dc.src_hz, dc.disp_hz, kQuick, kPxLimit, 12, 2.5e-3, 4.0);
            LegacyAdded1055Clock legacy_1055(dc.src_hz, dc.disp_hz, kQuick, kPxLimit, 12, 2.5e-3, 4.0);
            const double ideal_adv = dc.src_hz / dc.disp_hz;
            const double soft_lim = kQuick * ideal_adv;
            const double hard_lim = (dc.motion_px > 0.0) ? (kPxLimit / dc.motion_px) : 1e9;
            const double tol_1055 = EffectiveClockToleranceFrames(4.0, dc.src_hz, clk.GridNum(), dc.disp_hz, true);
            const double tol_drift_base = EffectiveClockToleranceFrames(4.0, dc.src_hz, 0, dc.disp_hz, false);
            const double max_allowed_err_fr = (dc.motion_px > 0.0)
                ? std::min(0.02, std::min(hard_lim, soft_lim + tol_drift_base))
                : std::min(0.02, soft_lim + tol_drift_base);

            double max_step_err_frames = 0.0;
            double max_step_err_px = 0.0;
            double neg_max_step_err_frames = 0.0;
            double neg_max_step_err_px = 0.0;
            double prev_pos = 0.0;
            double prev_neg_pos = 0.0;
            int drifting_ticks = 0;
            int drifting_in_1055_band_kept = 0;

            for (int64_t n = 0; n < 120; ++n) {
                const double off_sec = (n >= 5) ? dc.jump_offset_sec : 0.0;
                const auto tk = clk.Show(n, off_sec, dc.motion_px);
                const double cur_pos = static_cast<double>(tk.film_frame_k) + tk.shift_s;

                // Honest in-test negative control: run pre-fix Added 10:55 clock (quarter-step cap
                // even while drifting) on the EXACT same (n, off_sec, motion_px) stream.
                const auto neg_tk = legacy_1055.Show(n, off_sec, dc.motion_px);
                const double neg_pos = static_cast<double>(neg_tk.first) + neg_tk.second;

                if (tk.state == "drifting") {
                    ++drifting_ticks;
                    if (tk.shift_s > 1e-7 && (tk.shift_s <= tol_1055 || (1.0 - tk.shift_s) <= tol_1055)) {
                        ++drifting_in_1055_band_kept;
                    }
                }

                if (n > 0) {
                    const double err_fr = std::fabs((cur_pos - prev_pos) - ideal_adv);
                    max_step_err_frames = std::max(max_step_err_frames, err_fr);
                    max_step_err_px = std::max(max_step_err_px, err_fr * dc.motion_px);

                    const double neg_err_fr = std::fabs((neg_pos - prev_neg_pos) - ideal_adv);
                    neg_max_step_err_frames = std::max(neg_max_step_err_frames, neg_err_fr);
                    neg_max_step_err_px = std::max(neg_max_step_err_px, neg_err_fr * dc.motion_px);
                }
                prev_pos = cur_pos;
                prev_neg_pos = neg_pos;
            }

            const bool expect_veto = (dc.motion_px > 0.0) && (hard_lim < soft_lim);
            std::ostringstream dinfo;
            dinfo << std::fixed << std::setprecision(5)
                  << "drifting=" << drifting_ticks
                  << " kept_in_1055_band=" << drifting_in_1055_band_kept
                  << " max_err_fr=" << max_step_err_frames
                  << " (bound=" << max_allowed_err_fr << ")"
                  << " max_err_px=" << max_step_err_px
                  << " vetoed=" << clk.VetoedCount()
                  << " | neg_1055_err_fr=" << neg_max_step_err_frames
                  << " neg_1055_err_px=" << neg_max_step_err_px;
            tc->Check(
                drifting_ticks > 20
                && drifting_in_1055_band_kept > 0
                && max_step_err_frames <= 0.02
                && max_step_err_frames <= max_allowed_err_fr + 1e-9
                && (!expect_veto || clk.VetoedCount() > 0),
                std::string("A7 Added 11:10 drifting cap & motion veto hold ") + dc.name,
                dinfo.str());
            tc->Check(
                neg_max_step_err_frames > 0.02
                && (dc.motion_px <= 0.0 || neg_max_step_err_px > kPxLimit * 2.0),
                std::string("A7 NegControl Added 10:55 quarter-step-while-drifting FAILS ") + dc.name,
                dinfo.str());
        }
    }

    // A8 (Added 11:10 — Mandatory 10-Minute / 36,000-Refresh Drifting, Jitter, Unlocked & No-Rhythm Proofs):
    // Exact drift/jitter driver matching clockchk2.py:
    //   off = n / rd * (rs / sf) - n / sd + uniform(-jit, jit) / 1000.0
    // over N = 36,000 refreshes (10 minutes at 60 Hz), tol_ms = 4.0, motion = 0.0.
    {
        constexpr int64_t kRefreshes36k = 36000;
        constexpr double kQuick = 0.01;

        struct SoakStats {
            double ideal = 0.0;
            double min_step = 1e9;
            double max_step = -1e9;
            double max_dev = 0.0;
            int32_t bad_gt_002 = 0;
            double untouched_pct = 0.0;
            int32_t drifting_ticks = 0;
            int32_t double_snap_bugs = 0;
            bool has_grid = false;
            bool all_expected_state = true;
        };

        auto runSoak36k = [&](
            double sf,
            double sd,
            double rs,
            double rd,
            double jit_ms,
            double tol_ms,
            uint64_t seed,
            const std::string& expect_only_state = "") -> SoakStats {
            Station1Clock clk(sf, sd, kQuick, 0.5, 12, 2.5e-3, tol_ms);
            DeterministicRng rng(seed);
            SoakStats st{};
            st.ideal = sf / sd;
            st.has_grid = clk.HasGrid();
            double prev_pos = 0.0;
            int32_t untouched = 0;

            for (int64_t n = 0; n < kRefreshes36k; ++n) {
                const double jitter_ms = rng.UniformSymmetric(jit_ms);
                const double off_sec = (static_cast<double>(n) / rd) * (rs / sf)
                    - (static_cast<double>(n) / sd)
                    + jitter_ms / 1000.0;
                const auto tk = clk.Show(n, off_sec, 0.0);
                const double cur_pos = static_cast<double>(tk.film_frame_k) + tk.shift_s;
                const bool is_zero = (tk.shift_s <= 1e-7);
                if (is_zero) {
                    ++untouched;
                }
                if (tk.state == "drifting") {
                    ++st.drifting_ticks;
                }
                if (!expect_only_state.empty() && tk.state != expect_only_state) {
                    st.all_expected_state = false;
                }

                // Single-decision-point verification on every tick of the 10-minute run.
                const auto td = ResolveStation1Time(
                    0, 100000, tk.film_frame_k, tk.shift_s, tol_ms, sf, 1, tk.state, clk.GridNum(), sd);
                if (td.passthrough != is_zero) {
                    ++st.double_snap_bugs;
                }

                if (n > 0) {
                    const double step = cur_pos - prev_pos;
                    st.min_step = std::min(st.min_step, step);
                    st.max_step = std::max(st.max_step, step);
                    const double dev = std::fabs(step - st.ideal);
                    st.max_dev = std::max(st.max_dev, dev);
                    if (dev > 0.02) {
                        ++st.bad_gt_002;
                    }
                }
                prev_pos = cur_pos;
            }
            st.untouched_pct = 100.0 * static_cast<double>(untouched) / static_cast<double>(kRefreshes36k);
            return st;
        };

        auto runLegacy1055Soak36k = [&](
            double sf,
            double sd,
            double rs,
            double rd,
            double jit_ms,
            double tol_ms,
            uint64_t seed) -> SoakStats {
            LegacyAdded1055Clock legacy(sf, sd, kQuick, 0.5, 12, 2.5e-3, tol_ms);
            DeterministicRng rng(seed);
            SoakStats st{};
            st.ideal = sf / sd;
            st.has_grid = legacy.has_grid;
            double prev_pos = 0.0;
            int32_t untouched = 0;

            for (int64_t n = 0; n < kRefreshes36k; ++n) {
                const double jitter_ms = rng.UniformSymmetric(jit_ms);
                const double off_sec = (static_cast<double>(n) / rd) * (rs / sf)
                    - (static_cast<double>(n) / sd)
                    + jitter_ms / 1000.0;
                const auto tk = legacy.Show(n, off_sec, 0.0);
                const double cur_pos = static_cast<double>(tk.first) + tk.second;
                if (tk.second <= 1e-7) {
                    ++untouched;
                }
                if (n > 0) {
                    const double step = cur_pos - prev_pos;
                    st.min_step = std::min(st.min_step, step);
                    st.max_step = std::max(st.max_step, step);
                    const double dev = std::fabs(step - st.ideal);
                    st.max_dev = std::max(st.max_dev, dev);
                    if (dev > 0.02) {
                        ++st.bad_gt_002;
                    }
                }
                prev_pos = cur_pos;
            }
            st.untouched_pct = 100.0 * static_cast<double>(untouched) / static_cast<double>(kRefreshes36k);
            return st;
        };

        auto fmtSoak = [](const SoakStats& s) -> std::string {
            std::ostringstream ss;
            ss << std::fixed << std::setprecision(4)
               << "ideal=" << s.ideal
               << " step=[" << s.min_step << ".." << s.max_step << "]"
               << " max_dev=" << s.max_dev
               << " bad>.02=" << s.bad_gt_002
               << " un=" << std::setprecision(2) << s.untouched_pct << "%"
               << " drift=" << s.drifting_ticks
               << " dsnap=" << s.double_snap_bugs;
            return ss.str();
        };

        // --- A8a: 10-minute drifting cases (tol = 4.0 ms, motion = 0.0) ---
        // 1. 23.976 on 60 (clockchk2.py literal + exact 24000/1001)
        {
            // GENERAL-REF: Design C Added 11:10 10-min drifting test (23.976 on 60)
            const double sf = 23.976;
            // GENERAL-REF: Design C Added 11:10 10-min drifting test (60 Hz nominal display)
            const double sd = 60.0;
            const auto st = runSoak36k(sf, sd, sf, sd, 0.0, 4.0, 1u);
            tc->Check(
                st.drifting_ticks > 0
                && st.double_snap_bugs == 0
                && st.max_dev <= 0.02
                && st.bad_gt_002 == 0
                && st.untouched_pct >= 17.5 && st.untouched_pct <= 19.5,
                // GENERAL-REF: Design C Added 11:10 10-min drifting test label (23.976 on 60)
                "A8a Drifting 36k 23.976 on 60: <=0.02 frame, 0 bad, ~18.3% untouched",
                fmtSoak(st));

            // Exact NTSC rational 24000/1001 on 60
            // GENERAL-REF: Design C Added 11:10 exact 24000/1001 on 60 drifting check
            const double sf_exact = 24000.0 / 1001.0;
            const auto st_exact = runSoak36k(sf_exact, sd, sf_exact, sd, 0.0, 4.0, 1u);
            tc->Check(
                st_exact.drifting_ticks > 0
                && st_exact.double_snap_bugs == 0
                && st_exact.max_dev <= 0.02
                && st_exact.bad_gt_002 == 0
                && st_exact.untouched_pct >= 17.5 && st_exact.untouched_pct <= 19.5,
                // GENERAL-REF: Design C Added 11:10 exact 24000/1001 on 60 label
                "A8a Drifting 36k 24000/1001 on 60: <=0.02 frame, 0 bad, ~18.3% untouched",
                fmtSoak(st_exact));

            // Mandatory In-Test Negative Control (Added 10:55 vs Added 11:10 on 23.976 on 60):
            // Pre-fix quarter-step cap even while drifting pulls steps to ~0.347..0.444 (dev > 0.04)!
            const auto neg = runLegacy1055Soak36k(sf, sd, sf, sd, 0.0, 4.0, 1u);
            tc->Check(
                neg.min_step <= 0.355
                && neg.max_step >= 0.435
                && neg.max_dev > 0.04
                && neg.bad_gt_002 > 300,
                // GENERAL-REF: Design C Added 11:10 negative control (Added 10:55 on 23.976 on 60)
                "A8d NegControl Added 10:55 FAILS on 23.976 on 60 (0.347..0.444, dev > 0.04)",
                fmtSoak(neg));
        }

        // 2. 24 on 60.003 (real display 60.003 Hz)
        {
            // GENERAL-REF: Design C Added 11:10 10-min drifting test (24 on 60.003)
            const double sf = 24.0;
            // GENERAL-REF: Design C Added 11:10 nominal 60 Hz / real 60.003 Hz display
            const double sd = 60.0;
            const double rd = 60.003;
            const auto st = runSoak36k(sf, sd, sf, rd, 0.0, 4.0, 1u);
            tc->Check(
                st.drifting_ticks > 0
                && st.double_snap_bugs == 0
                && st.max_dev <= 0.02
                && st.max_dev <= (kQuick + 0.02) * st.ideal + 1e-9
                && st.bad_gt_002 == 0,
                // GENERAL-REF: Design C Added 11:10 24 on 60.003 test label
                "A8a Drifting 36k 24 on 60.003: <=0.02 frame (.388..404), 0 bad",
                fmtSoak(st));

            const auto neg = runLegacy1055Soak36k(sf, sd, sf, rd, 0.0, 4.0, 1u);
            tc->Check(
                neg.max_dev > 0.04 && neg.bad_gt_002 >= 20,
                // GENERAL-REF: Design C Added 11:10 negative control on 24 on 60.003
                "A8d NegControl Added 10:55 FAILS on 24 on 60.003 (dev > 0.04)",
                fmtSoak(neg));
        }

        // 3. 50 on 60.003 (real display 60.003 Hz):
        // Exact analytical single-step drift+snap ceiling under Added 11:10 is:
        //   (quick + 0.02) * ideal = 0.03 * (50 / 60) = 0.025 frame (clockchk2.py: .808..842,
        //   with 1/35,999 = 0.0028% step at 0.8083 = ideal - 0.025, rounding to 0.0% in clockchk2.py),
        // whereas Added 10:55 degrades 2x to .783..867 (max_dev = 0.050, 17 steps > 0.02).
        {
            // GENERAL-REF: Design C Added 11:10 10-min drifting test (50 on 60.003)
            const double sf = 50.0;
            // GENERAL-REF: Design C Added 11:10 nominal 60 Hz / real 60.003 Hz display
            const double sd = 60.0;
            const double rd = 60.003;
            const auto st = runSoak36k(sf, sd, sf, rd, 0.0, 4.0, 1u);
            const double analytical_max_dev = (kQuick + 0.02) * st.ideal; // 0.03 * (50/60) = 0.025
            tc->Check(
                st.drifting_ticks > 0
                && st.double_snap_bugs == 0
                && st.max_dev <= analytical_max_dev + 1e-9
                && st.min_step >= 0.808 && st.max_step <= 0.842
                && st.bad_gt_002 <= 1
                && st.untouched_pct >= 16.0 && st.untouched_pct <= 17.5,
                // GENERAL-REF: Design C Added 11:10 50 on 60.003 test label
                "A8a Drifting 36k 50 on 60.003: matches clockchk2 (.808..842, <= 0.03*ideal)",
                fmtSoak(st));

            const auto neg = runLegacy1055Soak36k(sf, sd, sf, rd, 0.0, 4.0, 1u);
            tc->Check(
                neg.max_dev > 0.045 && neg.bad_gt_002 >= 15,
                // GENERAL-REF: Design C Added 11:10 negative control on 50 on 60.003
                "A8d NegControl Added 10:55 FAILS on 50 on 60.003 (.783..867, dev=0.050)",
                fmtSoak(neg));
        }

        // 4. 50 on 59.94 (clockchk2.py: .832..853, max_dev = 0.01902 <= 0.02, 0 bad steps)
        {
            // GENERAL-REF: Design C Added 11:10 10-min drifting test (50 on 59.94)
            const double sf = 50.0;
            // GENERAL-REF: Design C Added 11:10 10-min drifting test (59.94 Hz display)
            const double sd = 59.94;
            const auto st = runSoak36k(sf, sd, sf, sd, 0.0, 4.0, 1u);
            tc->Check(
                st.drifting_ticks > 0
                && st.double_snap_bugs == 0
                && st.max_dev <= 0.02
                && st.bad_gt_002 == 0
                && st.min_step >= 0.830 && st.max_step <= 0.855,
                // GENERAL-REF: Design C Added 11:10 50 on 59.94 test label
                "A8a Drifting 36k 50 on 59.94: <=0.02 frame (.832..853), 0 bad",
                fmtSoak(st));

            const auto neg = runLegacy1055Soak36k(sf, sd, sf, sd, 0.0, 4.0, 1u);
            tc->Check(
                neg.max_dev > 0.04 && neg.bad_gt_002 > 200,
                // GENERAL-REF: Design C Added 11:10 negative control on 50 on 59.94
                "A8d NegControl Added 10:55 FAILS on 50 on 59.94 (dev > 0.04)",
                fmtSoak(neg));
        }

        // --- A8b: 10-minute jitter cases (36,000 refreshes, tol = 4.0 ms) ---
        {
            // GENERAL-REF: Design C Added 11:10 jitter test on 24 on 60
            const double sf24 = 24.0, sf25 = 25.0, sf50 = 50.0, sd60 = 60.0;

            const auto j24_05 = runSoak36k(sf24, sd60, sf24, sd60, 0.5, 4.0, 1u);
            tc->Check(
                j24_05.drifting_ticks == 0
                && j24_05.double_snap_bugs == 0
                && j24_05.max_dev <= 0.001
                && std::fabs(j24_05.min_step - 0.4) <= 0.001
                && std::fabs(j24_05.max_step - 0.4) <= 0.001
                && std::fabs(j24_05.untouched_pct - 20.0) < 0.05,
                // GENERAL-REF: Design C Added 11:10 24 on 60 jitter 0.5 ms label
                "A8b Jitter 36k 24 on 60 +/-0.5 ms: locked rhythm unmoved (0.400, 20.0% untouched)",
                fmtSoak(j24_05));

            const auto j24_30 = runSoak36k(sf24, sd60, sf24, sd60, 3.0, 4.0, 1u);
            tc->Check(
                j24_30.drifting_ticks == 0
                && j24_30.double_snap_bugs == 0
                && j24_30.max_dev <= 0.001
                && std::fabs(j24_30.min_step - 0.4) <= 0.001
                && std::fabs(j24_30.max_step - 0.4) <= 0.001
                && std::fabs(j24_30.untouched_pct - 20.0) < 0.05,
                // GENERAL-REF: Design C Added 11:10 24 on 60 jitter 3.0 ms label
                "A8b Jitter 36k 24 on 60 +/-3.0 ms: locked rhythm unmoved (0.400, 20.0% untouched)",
                fmtSoak(j24_30));

            const auto j25_05 = runSoak36k(sf25, sd60, sf25, sd60, 0.5, 4.0, 1u);
            tc->Check(
                j25_05.double_snap_bugs == 0 && j25_05.max_dev <= 0.02 && j25_05.bad_gt_002 == 0,
                // GENERAL-REF: Design C Added 11:10 25 on 60 jitter 0.5 ms label
                "A8b Jitter 36k 25 on 60 +/-0.5 ms: advance within <=0.02 frame (0 bad)",
                fmtSoak(j25_05));

            const auto j50_05 = runSoak36k(sf50, sd60, sf50, sd60, 0.5, 4.0, 1u);
            tc->Check(
                j50_05.double_snap_bugs == 0 && j50_05.max_dev <= 0.02 && j50_05.bad_gt_002 == 0,
                // GENERAL-REF: Design C Added 11:10 50 on 60 jitter 0.5 ms label
                "A8b Jitter 36k 50 on 60 +/-0.5 ms: advance within <=0.02 frame (0 bad)",
                fmtSoak(j50_05));
        }

        // --- A8c: Unlocked (tolerance_ms == 0) & True No-Rhythm (!HasGrid()) (36,000 refreshes) ---
        {
            // Unlocked (tolerance_ms == 0.0): exact ideal advance, zero pulling
            // GENERAL-REF: Design C Added 11:10 unlocked clock check (23.976 on 60)
            const auto unl_ntsc = runSoak36k(23.976, 60.0, 23.976, 60.0, 0.0, 0.0, 1u, "unlocked");
            tc->Check(
                unl_ntsc.has_grid
                && unl_ntsc.all_expected_state
                && unl_ntsc.double_snap_bugs == 0
                && unl_ntsc.max_dev <= 1e-6
                && unl_ntsc.bad_gt_002 == 0,
                // GENERAL-REF: Design C Added 11:10 unlocked clock label (23.976 on 60)
                "A8c Unlocked (tol=0ms) 36k 23.976 on 60: state='unlocked', zero pulling",
                fmtSoak(unl_ntsc));

            // GENERAL-REF: Design C Added 11:10 unlocked clock check (24 on 60)
            const auto unl_24 = runSoak36k(24.0, 60.0, 24.0, 60.0, 0.0, 0.0, 1u, "unlocked");
            tc->Check(
                unl_24.has_grid
                && unl_24.all_expected_state
                && unl_24.double_snap_bugs == 0
                && unl_24.max_dev <= 1e-6
                && std::fabs(unl_24.untouched_pct - 20.0) < 0.05,
                // GENERAL-REF: Design C Added 11:10 unlocked clock label (24 on 60)
                "A8c Unlocked (tol=0ms) 36k 24 on 60: state='unlocked', exact 20% natural hits",
                fmtSoak(unl_24));

            // True No-Rhythm (!HasGrid() under most=12, near=2.5e-3):
            // Note: 29.97/75 matches 5/2 and 24/61 matches 28/11 within 2.5e-3, so we use
            // genuinely gridless pairs (29.97/73, 24/53, 50/73) and assert !HasGrid().
            struct NoRhythmCase {
                const char* name;
                double sf;
                double sd;
            };
            const std::vector<NoRhythmCase> nr_cases = {
                // GENERAL-REF: Design C Added 11:10 true no-rhythm test pair (29.97 on 73)
                { "29.97->73", 29.97, 73.0 },
                // GENERAL-REF: Design C Added 11:10 true no-rhythm test pair (24 on 53)
                { "24->53",    24.0,  53.0 },
                // GENERAL-REF: Design C Added 11:10 true no-rhythm test pair (50 on 73)
                { "50->73",    50.0,  73.0 },
            };
            for (const auto& nr : nr_cases) {
                const auto st = runSoak36k(nr.sf, nr.sd, nr.sf, nr.sd, 0.0, 4.0, 1u, "no rhythm");
                const double tol_nr = EffectiveClockToleranceFrames(4.0, nr.sf, 0, nr.sd, false);
                tc->Check(
                    !st.has_grid
                    && st.all_expected_state
                    && st.double_snap_bugs == 0
                    && std::fabs(tol_nr - std::min((4.0 / 1000.0) * nr.sf, 0.02 * st.ideal)) < 1e-12
                    && st.max_dev <= tol_nr + 1e-9
                    && st.max_dev <= 0.02
                    && st.bad_gt_002 == 0,
                    std::string("A8c No-rhythm 36k ") + nr.name + ": uses min(tol_ms, 0.02*ideal), <=0.02 frame",
                    fmtSoak(st));

                const auto neg = runLegacy1055Soak36k(nr.sf, nr.sd, nr.sf, nr.sd, 0.0, 4.0, 1u);
                tc->Check(
                    !neg.has_grid && neg.max_dev > 0.08 && neg.bad_gt_002 > 10000,
                    std::string("A8c NegControl uncapped 4 ms no-rhythm FAILS ") + nr.name,
                    fmtSoak(neg));
            }
        }
    }

    // A3: Graceful 4 -> 3 -> 2 step-down when k+2 (or k-1) is absent (no render-thread wait!).
    {
        // GENERAL-REF: Design C Station 1 4->3->2 queue step-down proof
        const double f_hz = 24.0;
        // Forward (s = 0.4, pair_k = 4, source [0..10])
        const auto fwd4 = ResolveStation1Time(0, 10, 4, 0.4, 4.0, f_hz, 1, "locked");
        const auto fwd3 = ResolveStation1Time(0, 10, 4, 0.4, 4.0, f_hz, 2, "locked");
        const auto fwd2 = ResolveStation1Time(0, 10, 4, 0.4, 4.0, f_hz, 3, "locked");
        tc->Check(fwd4.active_frame_count == 4 && fwd4.avail_mask == 0xFu
            && fwd4.phys_frame_indices[0] == 4 && fwd4.phys_frame_indices[1] == 5
            && fwd4.phys_frame_indices[2] == 3 && fwd4.phys_frame_indices[3] == 6,
            "A3 Step-down forward step=1 (4 frames {4,5,3,6})");
        tc->Check(fwd3.active_frame_count == 3 && fwd3.avail_mask == 0x7u
            && fwd3.phys_frame_indices[0] == 4 && fwd3.phys_frame_indices[1] == 5
            && fwd3.phys_frame_indices[2] == 3 && fwd3.phys_frame_indices[3] == -1,
            "A3 Step-down forward step=2 (3 frames {4,5,3}, k+2 absent)");
        tc->Check(fwd2.active_frame_count == 2 && fwd2.avail_mask == 0x3u
            && fwd2.phys_frame_indices[0] == 4 && fwd2.phys_frame_indices[1] == 5,
            "A3 Step-down forward step=3 (2 frames {4,5})");

        // Mirrored (s = 0.6, pair_k = 4, source [0..10])
        const auto mir4 = ResolveStation1Time(0, 10, 4, 0.6, 4.0, f_hz, 1, "locked");
        const auto mir3 = ResolveStation1Time(0, 10, 4, 0.6, 4.0, f_hz, 2, "locked");
        const auto mir2 = ResolveStation1Time(0, 10, 4, 0.6, 4.0, f_hz, 3, "locked");
        tc->Check(mir4.mirrored && mir4.active_frame_count == 4 && mir4.avail_mask == 0xFu
            && mir4.phys_frame_indices[0] == 5 && mir4.phys_frame_indices[1] == 4
            && mir4.phys_frame_indices[2] == 6 && mir4.phys_frame_indices[3] == 3,
            "A3 Step-down mirrored step=1 (4 frames {5,4,6,3})");
        tc->Check(mir3.mirrored && mir3.active_frame_count == 3 && mir3.avail_mask == 0xBu
            && mir3.phys_frame_indices[0] == 5 && mir3.phys_frame_indices[1] == 4
            && mir3.phys_frame_indices[2] == -1 && mir3.phys_frame_indices[3] == 3,
            "A3 Step-down mirrored step=2 (3 frames {5,4,3}, phys k+2=6 absent)");
        tc->Check(mir2.mirrored && mir2.active_frame_count == 2 && mir2.avail_mask == 0x3u
            && mir2.phys_frame_indices[0] == 5 && mir2.phys_frame_indices[1] == 4,
            "A3 Step-down mirrored step=3 (2 frames {5,4})");

        // Natural end-of-clip boundary where source_hi == pair_k + 1 (k+2 absent even at step=1)
        const auto end3 = ResolveStation1Time(0, 5, 4, 0.4, 4.0, f_hz, 1, "locked");
        tc->Check(end3.active_frame_count == 3 && end3.avail_mask == 0x7u && end3.phys_frame_indices[3] == -1,
            "A3 Boundary source_hi == pair_k+1 cleanly steps down to 3 frames");
    }
}

// =============================================================================
// SUITE B — TestZeroPixelOffsetContract (Design C Section 7)
// =============================================================================
void RunSuiteB(const TestCli& cli, const TestGpuCtx& gpu, TestCounters* tc) {
    std::cout << "\n=== Suite B: TestZeroPixelOffsetContract (Design C Section 7) ===\n";

    constexpr uint32_t kW4 = 256u;
    constexpr uint32_t kH4 = 256u;
    constexpr uint32_t kW = kW4 / 2u;
    constexpr uint32_t kH = kH4 / 2u;
    constexpr uint32_t kWC = kW / 4u;
    constexpr uint32_t kHC = kH / 4u;

    // -------------------------------------------------------------------------
    // B1 + B2: Full Pipeline (Stations 2 -> 5 -> 6) Crosshair Impulse + Step Motion
    //          across s in {0.0, 0.2, 0.4, 0.6, 0.8, 1.0} for whole-px AND part-px!
    // -------------------------------------------------------------------------
    const double s_list[6] = { 0.0, 0.2, 0.4, 0.6, 0.8, 1.0 };

    auto runPipelineCrosshairSweep = [&](
        const char* tag,
        bool part_px,
        uint32_t bg_code,
        uint32_t fg_code,
        float bg_vx_h, float bg_vy_h,
        float fg_vx_h, float fg_vy_h,
        double max_allowed_err_px,
        std::vector<uint16_t>* capture_s08_y,
        std::vector<uint16_t>* capture_s08_uv) {
        DjBaseSwitches sw = MakeL12Switches(part_px);
        sw.outline_pull = false;
        sw.bg_frame_agreement = false;
        const uint64_t sw_hash = ComputeSwitchHashS1ToS4(sw);

        DjBaseGpuPipeline pipe;
        std::string err;
        if (!pipe.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err)
            || !pipe.Configure(kW4, kH4, sw, &err)) {
            tc->Check(false, std::string("B Pipeline init/configure ") + tag, err);
            return;
        }

        // Base centers at frame t=0 (A): well separated so bg & fg never overlap.
        const int32_t bg_cx0 = 64, bg_cy0 = 64;
        const int32_t fg_cx0 = 176, fg_cy0 = 152;
        const int32_t fg_half_box = 24;

        // Build 4 source frames: phys 0=K (t=-1), 1=A (t=0), 2=B (t=+1), 3=N (t=+2).
        std::array<HostFrameBuf, 4> frames;
        for (int phys = 0; phys < 4; ++phys) {
            const int t = phys - 1;
            frames[phys] = MakeSolidFrame(kW4, kH4, bg_code, 512u, 512u);
            const int32_t bcx = bg_cx0 + static_cast<int32_t>(std::llround(2.0 * bg_vx_h * t));
            const int32_t bcy = bg_cy0 + static_cast<int32_t>(std::llround(2.0 * bg_vy_h * t));
            DrawCrosshair1Px(&frames[phys], bcx, bcy, 4, fg_code);

            const int32_t fcx = fg_cx0 + static_cast<int32_t>(std::llround(2.0 * fg_vx_h * t));
            const int32_t fcy = fg_cy0 + static_cast<int32_t>(std::llround(2.0 * fg_vy_h * t));
            DrawCrosshair1Px(&frames[phys], fcx, fcy, 4, fg_code);
            if (!pipe.UploadSourceFrame(phys, frames[phys].View(), &err)) {
                tc->Check(false, std::string("B UploadSourceFrame ") + tag, err);
                return;
            }
        }

        auto makePackForPhys = [&](int phys, bool mirrored) -> SyntheticFramePackData {
            const float sgn = mirrored ? -1.0f : 1.0f;
            SyntheticFramePackData d = MakeUniformPackData(
                kW4, kH4,
                sgn * bg_vx_h, sgn * bg_vy_h,
                -sgn * bg_vx_h, -sgn * bg_vy_h,
                sgn * fg_vx_h, sgn * fg_vy_h,
                -sgn * fg_vx_h, -sgn * fg_vy_h);

            const int t = phys - 1;
            const int32_t fcx = fg_cx0 + static_cast<int32_t>(std::llround(2.0 * fg_vx_h * t));
            const int32_t fcy = fg_cy0 + static_cast<int32_t>(std::llround(2.0 * fg_vy_h * t));
            for (int32_t y4 = fcy - fg_half_box; y4 <= fcy + fg_half_box; ++y4) {
                for (int32_t x4 = fcx - fg_half_box; x4 <= fcx + fg_half_box; ++x4) {
                    if (x4 >= 0 && x4 < static_cast<int32_t>(kW4) && y4 >= 0 && y4 < static_cast<int32_t>(kH4)) {
                        d.fg4_pre_pull[static_cast<size_t>(y4) * kW4 + static_cast<size_t>(x4)] = Fg4PrePullBits::kFg4PrePull;
                        const size_t hidx = static_cast<size_t>(y4 / 2) * kW + static_cast<size_t>(x4 / 2);
                        d.fg_zone_un[hidx] = FgZoneUnBits::kFg | FgZoneUnBits::kZone;
                    }
                }
            }
            return d;
        };

        // Upload Station 2 cell camera too (exercises Station 2 -> Station 5 -> Station 6!).
        auto uploadCellsForDir = [&](bool mirrored, int32_t slotA, int32_t slotB) -> bool {
            const float sgn = mirrored ? -1.0f : 1.0f;
            std::vector<float> cam(static_cast<size_t>(kWC) * kHC * 4u, 0.0f);
            for (size_t i = 0; i < static_cast<size_t>(kWC) * kHC; ++i) {
                cam[i * 4u + 0u] = sgn * bg_vx_h;
                cam[i * 4u + 1u] = sgn * bg_vy_h;
                cam[i * 4u + 2u] = -sgn * bg_vx_h;
                cam[i * 4u + 3u] = -sgn * bg_vy_h;
            }
            HostMotionCellInput cells{ nullptr, nullptr, cam.data() };
            return pipe.UploadStation2Cells(slotA, cells, &err) && pipe.UploadStation2Cells(slotB, cells, &err);
        };

        for (double s_req : s_list) {
            const bool mirrored = (s_req > 0.5);
            const double s_eff = mirrored ? (1.0 - s_req) : s_req;
            const int32_t slotA = mirrored ? 2 : 1;
            const int32_t slotB = mirrored ? 1 : 2;
            const int32_t slotK = mirrored ? 3 : 0;
            const int32_t slotN = mirrored ? 0 : 3;

            bool ok = LoadSyntheticPackIntoPipeline(&pipe, slotA, 0, kW4, kH4, sw_hash, DjPackStage::Final, makePackForPhys(slotA, mirrored), &err)
                && LoadSyntheticPackIntoPipeline(&pipe, slotB, 1, kW4, kH4, sw_hash, DjPackStage::Final, makePackForPhys(slotB, mirrored), &err)
                && LoadSyntheticPackIntoPipeline(&pipe, slotK, -1, kW4, kH4, sw_hash, DjPackStage::Round0, makePackForPhys(slotK, mirrored), &err)
                && LoadSyntheticPackIntoPipeline(&pipe, slotN, -1, kW4, kH4, sw_hash, DjPackStage::Round0, makePackForPhys(slotN, mirrored), &err)
                && uploadCellsForDir(mirrored, slotA, slotB);
            if (!ok) {
                tc->Check(false, std::string("B Pack/cell upload ") + tag, err);
                return;
            }

            StageAInputs sA{};
            sA.slot_A = slotA;
            sA.slot_B = slotB;
            sA.slot_K = slotK;
            sA.slot_N = slotN;
            if (!pipe.RunStageA(sA, &err)) {
                tc->Check(false, std::string("B RunStageA ") + tag, err);
                return;
            }

            // Exercise the full Station 5+6 fetch path (passthrough=false even at s=0/1 so s=0 and s=1
            // verify the shader coordinate contract directly, plus separate passthrough check at s=0/1).
            StageBInputs sB{};
            sB.moment.s_eff = s_eff;
            sB.moment.mirrored = mirrored;
            sB.moment.passthrough = false;
            sB.moment.avail_mask = 0xFu;
            sB.moment.active_frame_count = 4;
            sB.slot_A = slotA;
            sB.slot_B = slotB;
            sB.slot_K = slotK;
            sB.slot_N = slotN;

            std::vector<uint16_t> outY, outUV;
            if (!pipe.RunStageB(sB, &err) || !pipe.ReadbackFrame(&outY, &outUV, &err)) {
                tc->Check(false, std::string("B RunStageB/Readback ") + tag, err);
                return;
            }

            if (std::fabs(s_req - 0.8) < 1e-6 && capture_s08_y && capture_s08_uv) {
                *capture_s08_y = outY;
                *capture_s08_uv = outUV;
            }

            const double exp_bg_x = static_cast<double>(bg_cx0) + 2.0 * bg_vx_h * s_req;
            const double exp_bg_y = static_cast<double>(bg_cy0) + 2.0 * bg_vy_h * s_req;
            const double exp_fg_x = static_cast<double>(fg_cx0) + 2.0 * fg_vx_h * s_req;
            const double exp_fg_y = static_cast<double>(fg_cy0) + 2.0 * fg_vy_h * s_req;

            double got_bg_x = 0.0, got_bg_y = 0.0, got_fg_x = 0.0, got_fg_y = 0.0;
            const bool ok_bg = ComputeCrosshairCentroid(outY, kW4, kH4, exp_bg_x, exp_bg_y, 12, static_cast<double>(bg_code), &got_bg_x, &got_bg_y);
            const bool ok_fg = ComputeCrosshairCentroid(outY, kW4, kH4, exp_fg_x, exp_fg_y, 12, static_cast<double>(bg_code), &got_fg_x, &got_fg_y);

            const double bg_err = std::hypot(got_bg_x - exp_bg_x, got_bg_y - exp_bg_y);
            const double fg_err = std::hypot(got_fg_x - exp_fg_x, got_fg_y - exp_fg_y);

            std::ostringstream detail;
            detail << std::fixed << std::setprecision(5)
                   << "s=" << s_req << " bg_err=" << bg_err << " fg_err=" << fg_err
                   << " (got_bg=" << got_bg_x << "," << got_bg_y << " want=" << exp_bg_x << "," << exp_bg_y
                   << "; got_fg=" << got_fg_x << "," << got_fg_y << " want=" << exp_fg_x << "," << exp_fg_y << ")";
            tc->Check(
                ok_bg && ok_fg && bg_err <= max_allowed_err_px && fg_err <= max_allowed_err_px,
                std::string("B ZeroOffset ") + tag + " s=" + std::to_string(s_req),
                detail.str());
        }
    };

    // B1: Whole-px mode (part_pixel_luma = false) on 940-on-64 1-px crosshair -> EXACT 0.00 px!
    std::vector<uint16_t> whole_ab_s08_y, whole_ab_s08_uv;
    runPipelineCrosshairSweep(
        "WholePx_940on64", false, 64u, 940u,
        5.0f, 2.5f, -5.0f, 5.0f,
        1e-6, &whole_ab_s08_y, &whole_ab_s08_uv);

    // B2a: Part-px B-spline mode on 940-on-64 1-px crosshair (integer shifts -> 0.00 px <= 0.02 px).
    std::vector<uint16_t> part_ab_s08_y, part_ab_s08_uv;
    runPipelineCrosshairSweep(
        "PartPx_940on64_Exact", true, 64u, 940u,
        5.0f, 2.5f, -5.0f, 5.0f,
        0.02, &part_ab_s08_y, &part_ab_s08_uv);

    // B2b: Part-px B-spline mode on arbitrary non-dyadic fractional shifts (1.4, 0.6), (2.8, 1.2),
    //      (4.2, 1.8), (5.6, 2.4) px across s in {0, 0.2, 0.4, 0.6, 0.8, 1.0} -> <= 0.02 px!
    //      (Pedestal 256 / 768 avoids UNORM 0/1023 sidelobe rail-clipping so true B-spline centroid is measured.)
    runPipelineCrosshairSweep(
        "PartPx_FractionalShifts", true, 256u, 768u,
        3.5f, 1.5f, -3.5f, 2.5f,
        0.02, nullptr, nullptr);

    // B3: Exact bit-for-bit mirror symmetry: s = 0.8 on (A, B) == s = 0.2 on (B, A)!
    auto verifyMirrorSymmetry = [&](
        const char* tag,
        bool part_px,
        const std::vector<uint16_t>& ref_s08_y,
        const std::vector<uint16_t>& ref_s08_uv) {
        DjBaseSwitches sw = MakeL12Switches(part_px);
        sw.outline_pull = false;
        sw.bg_frame_agreement = false;
        const uint64_t sw_hash = ComputeSwitchHashS1ToS4(sw);

        DjBaseGpuPipeline pipe;
        std::string err;
        if (!pipe.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err)
            || !pipe.Configure(kW4, kH4, sw, &err)) {
            tc->Check(false, std::string("B3 MirrorSym init ") + tag, err);
            return;
        }

        // Reversed sequence (B, A) = {F(+2), F(+1), F(0), F(-1)} run forward at s = 0.2!
        const int32_t bg_cx0 = 64, bg_cy0 = 64;
        const int32_t fg_cx0 = 176, fg_cy0 = 152;
        const int32_t fg_half_box = 24;
        const float bg_vx_h = 5.0f, bg_vy_h = 2.5f;
        const float fg_vx_h = -5.0f, fg_vy_h = 5.0f;

        // Forward slots on reversed sequence: slot0=F(+2)(K_rev), slot1=F(+1)(A_rev), slot2=F(0)(B_rev), slot3=F(-1)(N_rev).
        const int orig_t[4] = { 2, 1, 0, -1 };
        for (int slot = 0; slot < 4; ++slot) {
            HostFrameBuf f = MakeSolidFrame(kW4, kH4, 64u, 512u, 512u);
            const int t = orig_t[slot];
            DrawCrosshair1Px(&f, bg_cx0 + static_cast<int32_t>(std::llround(2.0 * bg_vx_h * t)),
                bg_cy0 + static_cast<int32_t>(std::llround(2.0 * bg_vy_h * t)), 4, 940u);
            DrawCrosshair1Px(&f, fg_cx0 + static_cast<int32_t>(std::llround(2.0 * fg_vx_h * t)),
                fg_cy0 + static_cast<int32_t>(std::llround(2.0 * fg_vy_h * t)), 4, 940u);
            if (!pipe.UploadSourceFrame(slot, f.View(), &err)) {
                tc->Check(false, std::string("B3 UploadSourceFrame ") + tag, err);
                return;
            }
        }

        auto makeRevPack = [&](int slot) -> SyntheticFramePackData {
            SyntheticFramePackData d = MakeUniformPackData(
                kW4, kH4,
                -bg_vx_h, -bg_vy_h, bg_vx_h, bg_vy_h,
                -fg_vx_h, -fg_vy_h, fg_vx_h, fg_vy_h);
            const int t = orig_t[slot];
            const int32_t fcx = fg_cx0 + static_cast<int32_t>(std::llround(2.0 * fg_vx_h * t));
            const int32_t fcy = fg_cy0 + static_cast<int32_t>(std::llround(2.0 * fg_vy_h * t));
            for (int32_t y4 = fcy - fg_half_box; y4 <= fcy + fg_half_box; ++y4) {
                for (int32_t x4 = fcx - fg_half_box; x4 <= fcx + fg_half_box; ++x4) {
                    if (x4 >= 0 && x4 < static_cast<int32_t>(kW4) && y4 >= 0 && y4 < static_cast<int32_t>(kH4)) {
                        d.fg4_pre_pull[static_cast<size_t>(y4) * kW4 + static_cast<size_t>(x4)] = Fg4PrePullBits::kFg4PrePull;
                        d.fg_zone_un[static_cast<size_t>(y4 / 2) * kW + static_cast<size_t>(x4 / 2)] = FgZoneUnBits::kFg | FgZoneUnBits::kZone;
                    }
                }
            }
            return d;
        };

        std::vector<float> cam_rev(static_cast<size_t>(kWC) * kHC * 4u, 0.0f);
        for (size_t i = 0; i < static_cast<size_t>(kWC) * kHC; ++i) {
            cam_rev[i * 4u + 0u] = -bg_vx_h;
            cam_rev[i * 4u + 1u] = -bg_vy_h;
            cam_rev[i * 4u + 2u] = bg_vx_h;
            cam_rev[i * 4u + 3u] = bg_vy_h;
        }
        HostMotionCellInput cells{ nullptr, nullptr, cam_rev.data() };

        bool ok = LoadSyntheticPackIntoPipeline(&pipe, 1, 0, kW4, kH4, sw_hash, DjPackStage::Final, makeRevPack(1), &err)
            && LoadSyntheticPackIntoPipeline(&pipe, 2, 1, kW4, kH4, sw_hash, DjPackStage::Final, makeRevPack(2), &err)
            && LoadSyntheticPackIntoPipeline(&pipe, 0, -1, kW4, kH4, sw_hash, DjPackStage::Round0, makeRevPack(0), &err)
            && LoadSyntheticPackIntoPipeline(&pipe, 3, -1, kW4, kH4, sw_hash, DjPackStage::Round0, makeRevPack(3), &err)
            && pipe.UploadStation2Cells(1, cells, &err)
            && pipe.UploadStation2Cells(2, cells, &err);
        if (!ok) {
            tc->Check(false, std::string("B3 Upload ") + tag, err);
            return;
        }

        StageAInputs sA{};
        sA.slot_A = 1; sA.slot_B = 2; sA.slot_K = 0; sA.slot_N = 3;
        StageBInputs sB{};
        sB.moment.s_eff = 0.2;
        sB.moment.mirrored = false;
        sB.moment.passthrough = false;
        sB.moment.avail_mask = 0xFu;
        sB.moment.active_frame_count = 4;
        sB.slot_A = 1; sB.slot_B = 2; sB.slot_K = 0; sB.slot_N = 3;

        std::vector<uint16_t> ba_s02_y, ba_s02_uv;
        if (!pipe.RunStageA(sA, &err) || !pipe.RunStageB(sB, &err) || !pipe.ReadbackFrame(&ba_s02_y, &ba_s02_uv, &err)) {
            tc->Check(false, std::string("B3 Run/Readback ") + tag, err);
            return;
        }

        const bool y_exact = (ba_s02_y == ref_s08_y) && !ref_s08_y.empty();
        const bool uv_exact = (ba_s02_uv == ref_s08_uv) && !ref_s08_uv.empty();
        tc->Check(y_exact && uv_exact, std::string("B3 Mirror symmetry bit-for-bit s=0.8(A,B)==s=0.2(B,A) ") + tag);
    };
    verifyMirrorSymmetry("WholePx", false, whole_ab_s08_y, whole_ab_s08_uv);
    verifyMirrorSymmetry("PartPx", true, part_ab_s08_y, part_ab_s08_uv);

    // -------------------------------------------------------------------------
    // B4: Mandatory In-Test Negative Control — soft.hlsl PROD `id.xy * k` 4.0-px
    //     offset bug + `int2(coord)` truncation trap vs production Coord.hlsli!
    // -------------------------------------------------------------------------
    {
        ComPtr<ID3D11ComputeShader> cs_prod_upsample, cs_neg_crossgrid, cs_trunc;
        std::string err;
        const std::string st2_path = cli.shader_dir + "\\Station2_MotionIn.hlsl";
        const std::string test_path = cli.test_shader_dir + "\\test_adversarial_kernels.hlsl";
        if (!CompileTestCS(gpu.device.Get(), st2_path, "CSUpsampleCameraHalf", &cs_prod_upsample, &err)
            || !CompileTestCS(gpu.device.Get(), test_path, "CSNegControlProdCrossGridBias", &cs_neg_crossgrid, &err)
            || !CompileTestCS(gpu.device.Get(), test_path, "CSTestCoordTruncationNegControl", &cs_trunc, &err)) {
            tc->Check(false, "B4 Compile Station2 + NegControl shaders", err);
            return;
        }

        // Cell grid storing exact 4K cell center coordinates ((xc+0.5)*8, (yc+0.5)*8) in .xy
        // and a step field (0 for xc < 15, 10 for xc >= 15) in .z!
        SimpleTex cell_tex, out_prod, out_bad;
        const bool ok_tex = CreateSimpleTex(gpu.device.Get(), kWC, kHC, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &cell_tex)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &out_prod)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &out_bad);
        if (!ok_tex) {
            tc->Check(false, "B4 CreateSimpleTex");
            return;
        }

        std::vector<float> cell_data(static_cast<size_t>(kWC) * kHC * 4u, 0.0f);
        for (uint32_t yc = 0; yc < kHC; ++yc) {
            for (uint32_t xc = 0; xc < kWC; ++xc) {
                const size_t idx = (static_cast<size_t>(yc) * kWC + xc) * 4u;
                cell_data[idx + 0u] = (static_cast<float>(xc) + 0.5f) * 8.0f; // 4K X center
                cell_data[idx + 1u] = (static_cast<float>(yc) + 0.5f) * 8.0f; // 4K Y center
                cell_data[idx + 2u] = (xc >= 15u) ? 10.0f : 0.0f;            // Odd-cell step edge at x4=120
                cell_data[idx + 3u] = (yc >= 15u) ? 10.0f : 0.0f;            // Odd-cell step edge at y4=120
            }
        }
        gpu.ctx->UpdateSubresource(cell_tex.tex.Get(), 0, nullptr, cell_data.data(), kWC * 16u, 0);

        // Dispatch production Station2_MotionIn.hlsl::CSUpsampleCameraHalf (t2 = tCellCam, u0 = uHalfWaWb)
        {
            CbStation2Test cb2{ kWC, kHC, kW, kH, 0u, 1u, 1u, 0u };
            UploadCb(gpu, cb2);
            ID3D11ShaderResourceView* srvs[3] = { nullptr, nullptr, cell_tex.srv.Get() };
            ID3D11UnorderedAccessView* uavs[1] = { out_prod.uav.Get() };
            gpu.ctx->CSSetShader(cs_prod_upsample.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(0, 3, srvs);
            gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            gpu.ctx->Dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());
        }

        // Dispatch negative control CSNegControlProdCrossGridBias (soft.hlsl `id.xy * k` bug)
        {
            CbTestKernel cbk{ kW, kH, kWC, kHC, 0.0f, 0.0f, 0u, 0u };
            UploadCb(gpu, cbk);
            ID3D11ShaderResourceView* srvs[1] = { cell_tex.srv.Get() };
            ID3D11UnorderedAccessView* uavs[1] = { out_bad.uav.Get() };
            gpu.ctx->CSSetShader(cs_neg_crossgrid.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(0, 1, srvs);
            gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            gpu.ctx->Dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());
        }

        std::vector<float> prod_vals, bad_vals;
        if (!ReadbackSimpleTex(gpu, out_prod, 4u, &prod_vals)
            || !ReadbackSimpleTex(gpu, out_bad, 4u, &bad_vals)) {
            tc->Check(false, "B4 ReadbackSimpleTex");
            return;
        }

        // Measure per-block center bias in 4K pixels across all interior P=8 half-px (=16 4K px) blocks.
        double max_prod_bias_x = 0.0, max_prod_bias_y = 0.0;
        double sum_bad_bias_x = 0.0, sum_bad_bias_y = 0.0;
        int blk_cnt = 0;
        const uint32_t num_blks_x = kW / 8u;
        const uint32_t num_blks_y = kH / 8u;
        for (uint32_t by = 1; by + 1 < num_blks_y; ++by) {
            for (uint32_t bx = 1; bx + 1 < num_blks_x; ++bx) {
                const double c0_4k_x = (static_cast<double>(bx) + 0.5) * 16.0;
                const double c0_4k_y = (static_cast<double>(by) + 0.5) * 16.0;
                double mean_px = 0.0, mean_py = 0.0, mean_bx = 0.0, mean_by = 0.0;
                for (uint32_t dy = 0; dy < 8u; ++dy) {
                    for (uint32_t dx = 0; dx < 8u; ++dx) {
                        const size_t i = (static_cast<size_t>(by * 8u + dy) * kW + (bx * 8u + dx)) * 4u;
                        mean_px += prod_vals[i + 0u];
                        mean_py += prod_vals[i + 1u];
                        mean_bx += bad_vals[i + 0u];
                        mean_by += bad_vals[i + 1u];
                    }
                }
                mean_px /= 64.0; mean_py /= 64.0;
                mean_bx /= 64.0; mean_by /= 64.0;
                max_prod_bias_x = std::max(max_prod_bias_x, std::fabs(mean_px - c0_4k_x));
                max_prod_bias_y = std::max(max_prod_bias_y, std::fabs(mean_py - c0_4k_y));
                sum_bad_bias_x += (mean_bx - c0_4k_x);
                sum_bad_bias_y += (mean_by - c0_4k_y);
                ++blk_cnt;
            }
        }
        const double mean_bad_bias_x = sum_bad_bias_x / std::max(1, blk_cnt);
        const double mean_bad_bias_y = sum_bad_bias_y / std::max(1, blk_cnt);

        std::ostringstream binfo;
        binfo << std::fixed << std::setprecision(4)
              << "prod_max_bias=(" << max_prod_bias_x << "," << max_prod_bias_y << ") px, "
              << "bad_PROD_bias=(" << mean_bad_bias_x << "," << mean_bad_bias_y << ") px";
        tc->Check(
            max_prod_bias_x < 1e-4 && max_prod_bias_y < 1e-4,
            "B4 Production CSUpsampleCameraHalf achieves 0.00 px coordinate bias",
            binfo.str());
        tc->Check(
            std::fabs(std::fabs(mean_bad_bias_x) - 4.0) < 0.05
            && std::fabs(std::fabs(mean_bad_bias_y) - 4.0) < 0.05,
            "B4 NegControl soft.hlsl PROD `id.xy * k` FAILS with exact 4.0 px offset in X & Y",
            binfo.str());

        // Also assert the odd-cell step edge stored in cell_data.zw (step at xc>=15 / yc>=15 -> x4=120.0, y4=120.0):
        // Production bilinear upsample crosses exact 5.0 symmetrically at x4=120.0 (mean of xh=59 & xh=60),
        // while soft.hlsl PROD `blk * 2` skips odd cell 15 completely and stays 0.0 until xh=64 (x4=128.0, +8 px error)!
        {
            const uint32_t mid_y = kH / 2u;
            const uint32_t mid_x = kW / 2u;
            const double prod_z_59 = prod_vals[(static_cast<size_t>(mid_y) * kW + 59u) * 4u + 2u];
            const double prod_z_60 = prod_vals[(static_cast<size_t>(mid_y) * kW + 60u) * 4u + 2u];
            const double prod_w_59 = prod_vals[(static_cast<size_t>(59u) * kW + mid_x) * 4u + 3u];
            const double prod_w_60 = prod_vals[(static_cast<size_t>(60u) * kW + mid_x) * 4u + 3u];
            const double bad_z_63 = bad_vals[(static_cast<size_t>(mid_y) * kW + 63u) * 4u + 2u];
            const double bad_z_64 = bad_vals[(static_cast<size_t>(mid_y) * kW + 64u) * 4u + 2u];
            const double bad_w_63 = bad_vals[(static_cast<size_t>(63u) * kW + mid_x) * 4u + 3u];
            const double bad_w_64 = bad_vals[(static_cast<size_t>(64u) * kW + mid_x) * 4u + 3u];
            std::ostringstream einfo;
            einfo << std::fixed << std::setprecision(3)
                  << "prod_z(59,60)=(" << prod_z_59 << "," << prod_z_60 << ") "
                  << "bad_z(63,64)=(" << bad_z_63 << "," << bad_z_64 << ")";
            tc->Check(
                std::fabs(0.5 * (prod_z_59 + prod_z_60) - 5.0) < 1e-3
                && std::fabs(0.5 * (prod_w_59 + prod_w_60) - 5.0) < 1e-3
                && prod_z_59 < 5.0 && prod_z_60 > 5.0,
                "B4 Production CSUpsampleCameraHalf places odd-cell step edge (.zw) at exact 120.0 px",
                einfo.str());
            tc->Check(
                bad_z_63 < 0.1 && bad_z_64 > 9.9 && bad_w_63 < 0.1 && bad_w_64 > 9.9,
                "B4 NegControl PROD `id.xy * k` skips odd cell 15 and shifts step edge (.zw) to 128.0 px (+8 px)",
                einfo.str());
        }

        // Sibling trap negative control: floor() (CoordToIndexClamped) vs broken int2() truncation.
        SimpleTex trunc_tex;
        if (CreateSimpleTex(gpu.device.Get(), 24u, 1u, DXGI_FORMAT_R32G32_SINT, true, &trunc_tex)) {
            std::vector<int32_t> good_i2, bad_i2;
            bool rb_ok = true;
            for (uint32_t mode = 0u; mode < 2u; ++mode) {
                CbTestKernel cbk{ 24u, 1u, kW4, kH4, 0.0f, 0.0f, mode, 0u };
                UploadCb(gpu, cbk);
                ID3D11UnorderedAccessView* uavs[1] = { trunc_tex.uav.Get() };
                gpu.ctx->CSSetShader(cs_trunc.Get(), nullptr, 0);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                gpu.ctx->Dispatch(3u, 1u, 1u);
                ClearCs(gpu.ctx.Get());
                rb_ok = rb_ok && ReadbackSimpleTex(gpu, trunc_tex, 2u, (mode == 0u) ? &good_i2 : &bad_i2);
            }
            tc->Check(rb_ok && good_i2.size() == 48u && bad_i2.size() == 48u, "B4 Truncation neg-control readback");
            if (rb_ok && good_i2.size() == 48u && bad_i2.size() == 48u) {
                // Index 9 probes c = (9 - 11)*0.25 = -0.50: floor(-0.5) == -1, while int(-0.5) == 0!
                // Index 7 probes c = -1.00, index 8 probes c = -0.75: floor(-0.75) == -1, int(-0.75) == 0!
                const bool floor_ok = (good_i2[9 * 2 + 0] == -1 && good_i2[9 * 2 + 1] == 0 && good_i2[8 * 2 + 0] == -1);
                const bool trunc_bug_caught = (bad_i2[9 * 2 + 0] == 0 && bad_i2[8 * 2 + 0] == 0);
                tc->Check(floor_ok && trunc_bug_caught, "B4 NegControl int2() truncation caught vs CoordToIndexClamped floor()");
            }
        }
    }
}

// =============================================================================
// SUITE C — Station 6 B-Spline Prefilter Range & 0-ULP Whole-Shift Proof
// =============================================================================
// Independent pure-CPU FP64 2-copy B-spline evaluator (derived from z = sqrt(3)-2, a = 0.1)
// for Suite C unbypassed preY.y (lifted T), preUV, and fractional-shift (0.5, 0.5) verification.
struct CpuBSpline2CopyFp64 {
    std::array<double, 17> w{};
    std::array<double, 17> t{};

    CpuBSpline2CopyFp64() {
        const double z = std::sqrt(3.0) - 2.0;
        const double n0 = std::sqrt(3.0);
        double sw = 0.0;
        for (int m = -7; m <= 7; ++m) {
            w[static_cast<size_t>(m + 8)] = n0 * std::pow(z, std::abs(m));
            sw += w[static_cast<size_t>(m + 8)];
        }
        for (double& v : w) v /= sw;

        double st = 0.0;
        for (int k = 0; k < 17; ++k) {
            const double wp = (k > 0) ? w[static_cast<size_t>(k - 1)] : 0.0;
            const double wn = (k + 1 < 17) ? w[static_cast<size_t>(k + 1)] : 0.0;
            t[static_cast<size_t>(k)] = 1.2 * w[static_cast<size_t>(k)] - 0.1 * (wp + wn);
            st += t[static_cast<size_t>(k)];
        }
        for (double& v : t) v /= st;
    }

    static std::vector<double> ConvolveSepReplicate(
        const std::vector<double>& img, uint32_t width, uint32_t height, const std::array<double, 17>& taps) {
        std::vector<double> tmp(static_cast<size_t>(width) * height, 0.0);
        std::vector<double> out(static_cast<size_t>(width) * height, 0.0);
        const int max_x = static_cast<int>(width) - 1;
        const int max_y = static_cast<int>(height) - 1;
        for (int y = 0; y <= max_y; ++y) {
            for (int x = 0; x <= max_x; ++x) {
                double acc = 0.0;
                for (int k = 0; k < 17; ++k) {
                    const int sx = std::clamp(x + (k - 8), 0, max_x);
                    acc += img[static_cast<size_t>(y) * width + static_cast<size_t>(sx)] * taps[static_cast<size_t>(k)];
                }
                tmp[static_cast<size_t>(y) * width + static_cast<size_t>(x)] = acc;
            }
        }
        for (int y = 0; y <= max_y; ++y) {
            for (int x = 0; x <= max_x; ++x) {
                double acc = 0.0;
                for (int k = 0; k < 17; ++k) {
                    const int sy = std::clamp(y + (k - 8), 0, max_y);
                    acc += tmp[static_cast<size_t>(sy) * width + static_cast<size_t>(x)] * taps[static_cast<size_t>(k)];
                }
                out[static_cast<size_t>(y) * width + static_cast<size_t>(x)] = acc;
            }
        }
        return out;
    }

    static double EvalCubic1D(const std::vector<double>& plane, uint32_t width, uint32_t height, double pos_x, double pos_y) {
        const double fl_x = std::floor(pos_x);
        const double fl_y = std::floor(pos_y);
        const double fx = pos_x - fl_x;
        const double fy = pos_y - fl_y;
        auto weights = [](double f) -> std::array<double, 4> {
            const double g = 1.0 - f;
            const double w0 = (g * g * g) / 6.0;
            const double w1 = 0.5 * f * f * f - f * f + (2.0 / 3.0);
            const double w3 = (f * f * f) / 6.0;
            return { w0, w1, 1.0 - w0 - w1 - w3, w3 };
        };
        const auto wx = weights(fx);
        const auto wy = weights(fy);
        const int ix0 = static_cast<int>(fl_x);
        const int iy0 = static_cast<int>(fl_y);
        const int max_x = static_cast<int>(width) - 1;
        const int max_y = static_cast<int>(height) - 1;
        double acc = 0.0;
        for (int j = 0; j < 4; ++j) {
            const int sy = std::clamp(iy0 + j - 1, 0, max_y);
            double row = 0.0;
            for (int i = 0; i < 4; ++i) {
                const int sx = std::clamp(ix0 + i - 1, 0, max_x);
                row += plane[static_cast<size_t>(sy) * width + static_cast<size_t>(sx)] * wx[static_cast<size_t>(i)];
            }
            acc += row * wy[static_cast<size_t>(j)];
        }
        return acc;
    }

    static double Sample2Copy(
        const std::vector<double>& pre_w,
        const std::vector<double>& pre_t,
        uint32_t width,
        uint32_t height,
        double pos_x,
        double pos_y) {
        const double fx = pos_x - std::floor(pos_x);
        const double fy = pos_y - std::floor(pos_y);
        const double rw = EvalCubic1D(pre_w, width, height, pos_x, pos_y);
        const double rt = EvalCubic1D(pre_t, width, height, pos_x, pos_y);
        double hx = 4.0 * fx * (1.0 - fx);
        double hy = 4.0 * fy * (1.0 - fy);
        hx *= std::sqrt(std::max(hx, 0.0));
        hy *= std::sqrt(std::max(hy, 0.0));
        const double k = 0.45 * (hx + hy);
        return std::clamp((1.0 - k) * rw + k * rt, 0.0, 65535.0 / 64.0);
    }
};

void RunSuiteC(const TestCli& cli, const TestGpuCtx& gpu, TestCounters* tc) {
    std::cout << "\n=== Suite C: Station 6 B-Spline Prefilter Range & 0-ULP Whole-Shift ===\n";

    constexpr uint32_t kW4 = 128u;
    constexpr uint32_t kH4 = 128u;
    constexpr uint32_t kW = kW4 / 2u;
    constexpr uint32_t kH = kH4 / 2u;

    ComPtr<ID3D11ComputeShader> cs_pre_yh, cs_pre_yv, cs_pre_ch, cs_pre_cv;
    ComPtr<ID3D11ComputeShader> cs_samp_y, cs_samp_uv, cs_lattice, cs_lattice_uv, cs_neg_half_v;
    std::string err;
    const std::string pre_path = cli.shader_dir + "\\Station6_Prefilter.hlsl";
    const std::string test_path = cli.test_shader_dir + "\\test_adversarial_kernels.hlsl";

    if (!CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterLumaH", &cs_pre_yh, &err)
        || !CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterLumaV", &cs_pre_yv, &err)
        || !CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterChromaH", &cs_pre_ch, &err)
        || !CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterChromaV", &cs_pre_cv, &err)
        || !CompileTestCS(gpu.device.Get(), test_path, "CSTestBSplineSampleY", &cs_samp_y, &err)
        || !CompileTestCS(gpu.device.Get(), test_path, "CSTestBSplineSampleUV", &cs_samp_uv, &err)
        || !CompileTestCS(gpu.device.Get(), test_path, "CSTestBSplineLatticeDirect", &cs_lattice, &err)
        || !CompileTestCS(gpu.device.Get(), test_path, "CSTestBSplineLatticeDirectUV", &cs_lattice_uv, &err)
        || !CompileTestCS(gpu.device.Get(), test_path, "CSNegControlPrefilterHalfScaleV", &cs_neg_half_v, &err)) {
        tc->Check(false, "C Compile prefilter & test shaders", err);
        return;
    }

    const CpuBSpline2CopyFp64 cpu_bspline;

    // Build maximum-contrast 1-px checkerboards: (64 vs 940) AND full-range (0 vs 1023).
    auto runCheckerboardTest = [&](const char* tag, uint32_t lo_code, uint32_t hi_code, bool run_neg_control) {
        SimpleTex raw_y, scratch_y, pre_y, pre_y_bad, out_y;
        SimpleTex raw_uv, scratch_uv, pre_uv, out_uv;
        const bool ok_t = CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R16_UNORM, false, &raw_y)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R32G32_FLOAT, true, &scratch_y)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R16G16_SNORM, true, &pre_y)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R16G16_SNORM, true, &pre_y_bad)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R16_UNORM, true, &out_y)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R16G16_UNORM, false, &raw_uv)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &scratch_uv)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R16G16B16A16_SNORM, true, &pre_uv)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R16G16_UNORM, true, &out_uv);
        if (!ok_t) {
            tc->Check(false, std::string("C CreateSimpleTex ") + tag);
            return;
        }

        std::vector<uint16_t> y_in(static_cast<size_t>(kW4) * kH4);
        for (uint32_t y = 0; y < kH4; ++y) {
            for (uint32_t x = 0; x < kW4; ++x) {
                y_in[static_cast<size_t>(y) * kW4 + x] = Code10ToMsb16(((x + y) & 1u) == 0u ? hi_code : lo_code);
            }
        }
        std::vector<uint16_t> uv_in(static_cast<size_t>(kW) * kH * 2u);
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                const bool even = ((x + y) & 1u) == 0u;
                uv_in[(static_cast<size_t>(y) * kW + x) * 2u + 0u] = Code10ToMsb16(even ? hi_code : lo_code);
                uv_in[(static_cast<size_t>(y) * kW + x) * 2u + 1u] = Code10ToMsb16(even ? lo_code : hi_code);
            }
        }
        gpu.ctx->UpdateSubresource(raw_y.tex.Get(), 0, nullptr, y_in.data(), kW4 * 2u, 0);
        gpu.ctx->UpdateSubresource(raw_uv.tex.Get(), 0, nullptr, uv_in.data(), kW * 4u, 0);

        // Run production CSPrefilterLumaH -> CSPrefilterLumaV.
        {
            CbPrefilterTest cbp{ kW4, kH4, 0u, 0u };
            UploadCb(gpu, cbp);
            ID3D11ShaderResourceView* sH[1] = { raw_y.srv.Get() };
            ID3D11UnorderedAccessView* uH[1] = { scratch_y.uav.Get() };
            gpu.ctx->CSSetShader(cs_pre_yh.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(0, 1, sH);
            gpu.ctx->CSSetUnorderedAccessViews(0, 1, uH, nullptr);
            gpu.ctx->Dispatch((kW4 + 7u) / 8u, (kH4 + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());

            ID3D11ShaderResourceView* sV[1] = { scratch_y.srv.Get() };
            ID3D11UnorderedAccessView* uV[1] = { pre_y.uav.Get() };
            gpu.ctx->CSSetShader(cs_pre_yv.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(1, 1, sV);
            gpu.ctx->CSSetUnorderedAccessViews(0, 1, uV, nullptr);
            gpu.ctx->Dispatch((kW4 + 7u) / 8u, (kH4 + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());
        }

        // Run production CSPrefilterChromaH -> CSPrefilterChromaV.
        {
            CbPrefilterTest cbp{ kW, kH, 0u, 0u };
            UploadCb(gpu, cbp);
            ID3D11ShaderResourceView* sH[1] = { raw_uv.srv.Get() };
            ID3D11UnorderedAccessView* uH[1] = { scratch_uv.uav.Get() };
            gpu.ctx->CSSetShader(cs_pre_ch.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(2, 1, sH);
            gpu.ctx->CSSetUnorderedAccessViews(0, 1, uH, nullptr);
            gpu.ctx->Dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());

            ID3D11ShaderResourceView* sV[1] = { scratch_uv.srv.Get() };
            ID3D11UnorderedAccessView* uV[1] = { pre_uv.uav.Get() };
            gpu.ctx->CSSetShader(cs_pre_cv.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(3, 1, sV);
            gpu.ctx->CSSetUnorderedAccessViews(0, 1, uV, nullptr);
            gpu.ctx->Dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());
        }

        // C1: Inspect R16G16_SNORM & R16G16B16A16_SNORM directly — assert ZERO rail clipping!
        std::vector<int16_t> pre_y_s16, pre_uv_s16;
        if (!ReadbackSimpleTex(gpu, pre_y, 2u, &pre_y_s16)
            || !ReadbackSimpleTex(gpu, pre_uv, 4u, &pre_uv_s16)) {
            tc->Check(false, std::string("C1 ReadbackSimpleTex pre_y/pre_uv ") + tag);
            return;
        }

        int32_t max_abs_y = 0, clipped_y = 0;
        for (int16_t v : pre_y_s16) {
            const int32_t av = std::abs(static_cast<int32_t>(v));
            max_abs_y = std::max(max_abs_y, av);
            if (av >= 32767) ++clipped_y;
        }
        int32_t max_abs_uv = 0, clipped_uv = 0;
        for (int16_t v : pre_uv_s16) {
            const int32_t av = std::abs(static_cast<int32_t>(v));
            max_abs_uv = std::max(max_abs_uv, av);
            if (av >= 32767) ++clipped_uv;
        }
        const double peak_norm_y = static_cast<double>(max_abs_y) / 32767.0;
        const double peak_norm_uv = static_cast<double>(max_abs_uv) / 32767.0;
        std::ostringstream rinfo;
        rinfo << std::fixed << std::setprecision(4)
              << "peak_snorm_y=" << peak_norm_y << " clipped_y=" << clipped_y
              << " peak_snorm_uv=" << peak_norm_uv << " clipped_uv=" << clipped_uv;
        tc->Check(
            clipped_y == 0 && clipped_uv == 0 && peak_norm_y > 0.70 && peak_norm_y < 0.92 && peak_norm_uv < 0.92,
            std::string("C1 Zero SNORM clipping on max-contrast checkerboard ") + tag,
            rinfo.str());

        // C2a: Exact 0-ULP whole-shift reconstruction through SamplePartPixelBSplineYUnorm & UVUnorm!
        ID3D11SamplerState* smps[1] = { gpu.linear_clamp.Get() };
        gpu.ctx->CSSetSamplers(0, 1, smps);
        const std::array<std::pair<int32_t, int32_t>, 3> shifts = { { {0, 0}, {4, -2}, {-6, 4} } };
        for (const auto& sh : shifts) {
            CbTestKernel cbk{ kW4, kH4, kW4, kH4, static_cast<float>(sh.first), static_cast<float>(sh.second), 0u, 0u };
            UploadCb(gpu, cbk);
            ID3D11ShaderResourceView* srvs[3] = { nullptr, raw_y.srv.Get(), pre_y.srv.Get() };
            ID3D11UnorderedAccessView* uavs[1] = { out_y.uav.Get() };
            gpu.ctx->CSSetShader(cs_samp_y.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(0, 3, srvs);
            gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            gpu.ctx->Dispatch((kW4 + 7u) / 8u, (kH4 + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());

            std::vector<uint16_t> got_y;
            if (!ReadbackSimpleTex(gpu, out_y, 1u, &got_y)) {
                tc->Check(false, std::string("C2a ReadbackSimpleTex whole-shift luma ") + tag);
                return;
            }
            uint32_t max_ulp_y = 0u;
            for (uint32_t y = 16; y + 16 < kH4; ++y) {
                for (uint32_t x = 16; x + 16 < kW4; ++x) {
                    const uint32_t sx = static_cast<uint32_t>(static_cast<int32_t>(x) - sh.first);
                    const uint32_t sy = static_cast<uint32_t>(static_cast<int32_t>(y) - sh.second);
                    const uint16_t want = y_in[static_cast<size_t>(sy) * kW4 + sx];
                    const uint16_t got = got_y[static_cast<size_t>(y) * kW4 + x];
                    const uint32_t d = (got > want) ? (got - want) : (want - got);
                    max_ulp_y = std::max(max_ulp_y, d);
                }
            }
            tc->Check(
                max_ulp_y == 0u,
                std::string("C2a 0-ULP whole-shift luma ") + tag + " shift=(" + std::to_string(sh.first) + "," + std::to_string(sh.second) + ")",
                "max_ulp=" + std::to_string(max_ulp_y));

            // Even full-res shift -> whole chroma shift -> 0-ULP chroma!
            CbTestKernel cbc{ kW, kH, kW, kH, static_cast<float>(sh.first), static_cast<float>(sh.second), 0u, 0u };
            UploadCb(gpu, cbc);
            ID3D11ShaderResourceView* srvsC[5] = { nullptr, nullptr, nullptr, raw_uv.srv.Get(), pre_uv.srv.Get() };
            ID3D11UnorderedAccessView* uavsC[1] = { out_uv.uav.Get() };
            gpu.ctx->CSSetShader(cs_samp_uv.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(0, 5, srvsC);
            gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavsC, nullptr);
            gpu.ctx->Dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());

            std::vector<uint16_t> got_uv;
            if (!ReadbackSimpleTex(gpu, out_uv, 2u, &got_uv)) {
                tc->Check(false, std::string("C2a ReadbackSimpleTex whole-shift chroma ") + tag);
                return;
            }
            uint32_t max_ulp_uv = 0u;
            for (uint32_t y = 8; y + 8 < kH; ++y) {
                for (uint32_t x = 8; x + 8 < kW; ++x) {
                    const uint32_t sx = static_cast<uint32_t>(static_cast<int32_t>(x) - sh.first / 2);
                    const uint32_t sy = static_cast<uint32_t>(static_cast<int32_t>(y) - sh.second / 2);
                    for (uint32_t ch = 0u; ch < 2u; ++ch) {
                        const uint16_t want = uv_in[(static_cast<size_t>(sy) * kW + sx) * 2u + ch];
                        const uint16_t got = got_uv[(static_cast<size_t>(y) * kW + x) * 2u + ch];
                        max_ulp_uv = std::max(max_ulp_uv, (got > want) ? static_cast<uint32_t>(got - want) : static_cast<uint32_t>(want - got));
                    }
                }
            }
            tc->Check(
                max_ulp_uv == 0u,
                std::string("C2a 0-ULP whole-shift chroma ") + tag + " shift=(" + std::to_string(sh.first) + "," + std::to_string(sh.second) + ")",
                "max_ulp=" + std::to_string(max_ulp_uv));
        }

        // C2b: Direct unbypassed B-spline lattice reconstruction (proving SNORM decode accuracy
        //      WITHOUT relying on the f < 1e-3 raw bypass) + Mandatory Negative Control (g.hlsl +/-2.0 scale)!
        if (run_neg_control) {
            // Production (val - 0.5) / 10.0 decode:
            {
                CbTestKernel cbk{ kW4, kH4, kW4, kH4, 0.0f, 0.0f, 0u, 0u };
                UploadCb(gpu, cbk);
                ID3D11ShaderResourceView* srvs[3] = { nullptr, nullptr, pre_y.srv.Get() };
                ID3D11UnorderedAccessView* uavs[1] = { out_y.uav.Get() };
                gpu.ctx->CSSetShader(cs_lattice.Get(), nullptr, 0);
                gpu.ctx->CSSetShaderResources(0, 3, srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                gpu.ctx->Dispatch((kW4 + 7u) / 8u, (kH4 + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<uint16_t> recon_prod;
                if (!ReadbackSimpleTex(gpu, out_y, 1u, &recon_prod)) {
                    tc->Check(false, std::string("C2b ReadbackSimpleTex preY.x ") + tag);
                    return;
                }
                double max_err_codes = 0.0;
                for (uint32_t y = 16; y + 16 < kH4; ++y) {
                    for (uint32_t x = 16; x + 16 < kW4; ++x) {
                        const double want = Msb16ToCode10(y_in[static_cast<size_t>(y) * kW4 + x]);
                        const double got = Msb16ToCode10(recon_prod[static_cast<size_t>(y) * kW4 + x]);
                        max_err_codes = std::max(max_err_codes, std::fabs(got - want));
                    }
                }
                std::ostringstream ss;
                ss << std::fixed << std::setprecision(4) << "max_err_10bit_codes=" << max_err_codes;
                tc->Check(max_err_codes <= 0.25, std::string("C2b Unbypassed SNORM 1/10 prefilter decode <= 0.25 code ") + tag, ss.str());
            }

            // Also verify unbypassed preUV (.xy W channel) reconstruction on the exact same checkerboard!
            {
                CbTestKernel cbc{ kW, kH, kW, kH, 0.0f, 0.0f, 0u, 0u };
                UploadCb(gpu, cbc);
                ID3D11ShaderResourceView* srvs[5] = { nullptr, nullptr, nullptr, nullptr, pre_uv.srv.Get() };
                ID3D11UnorderedAccessView* uavs[1] = { out_uv.uav.Get() };
                gpu.ctx->CSSetShader(cs_lattice_uv.Get(), nullptr, 0);
                gpu.ctx->CSSetShaderResources(0, 5, srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                gpu.ctx->Dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<uint16_t> recon_uv;
                if (!ReadbackSimpleTex(gpu, out_uv, 2u, &recon_uv)) {
                    tc->Check(false, std::string("C2b ReadbackSimpleTex preUV.xy ") + tag);
                    return;
                }
                double max_err_uv = 0.0;
                for (uint32_t y = 8; y + 8 < kH; ++y) {
                    for (uint32_t x = 8; x + 8 < kW; ++x) {
                        for (uint32_t ch = 0u; ch < 2u; ++ch) {
                            const size_t idx = (static_cast<size_t>(y) * kW + x) * 2u + ch;
                            max_err_uv = std::max(max_err_uv, std::fabs(Msb16ToCode10(recon_uv[idx]) - Msb16ToCode10(uv_in[idx])));
                        }
                    }
                }
                std::ostringstream ss;
                ss << std::fixed << std::setprecision(4) << "max_err_uv_codes=" << max_err_uv;
                tc->Check(max_err_uv <= 0.25, std::string("C2b Unbypassed SNORM preUV.xy decode <= 0.25 code ") + tag, ss.str());
            }

            // Negative Control: g.hlsl 0.5x (+/-2.0) SNORM scale (both raw*0.5 and (raw-0.5)*0.5)
            // MUST clip heavily (> 100 10-bit codes error)!
            for (uint32_t bad_mode = 1u; bad_mode <= 2u; ++bad_mode) {
                CbTestKernel cbv{ kW4, kH4, kW4, kH4, 0.0f, 0.0f, bad_mode, 0u };
                UploadCb(gpu, cbv);
                ID3D11ShaderResourceView* srvsV[6] = { nullptr, nullptr, nullptr, nullptr, nullptr, scratch_y.srv.Get() };
                ID3D11UnorderedAccessView* uavsV[1] = { pre_y_bad.uav.Get() };
                gpu.ctx->CSSetShader(cs_neg_half_v.Get(), nullptr, 0);
                gpu.ctx->CSSetShaderResources(0, 6, srvsV);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavsV, nullptr);
                gpu.ctx->Dispatch((kW4 + 7u) / 8u, (kH4 + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                ID3D11ShaderResourceView* srvsR[3] = { nullptr, nullptr, pre_y_bad.srv.Get() };
                ID3D11UnorderedAccessView* uavsR[1] = { out_y.uav.Get() };
                gpu.ctx->CSSetShader(cs_lattice.Get(), nullptr, 0);
                gpu.ctx->CSSetShaderResources(0, 3, srvsR);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavsR, nullptr);
                gpu.ctx->Dispatch((kW4 + 7u) / 8u, (kH4 + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<uint16_t> recon_bad;
                if (!ReadbackSimpleTex(gpu, out_y, 1u, &recon_bad)) {
                    tc->Check(false, std::string("C3 ReadbackSimpleTex g.hlsl neg control ") + tag);
                    return;
                }
                double max_bad_err = 0.0;
                for (uint32_t y = 16; y + 16 < kH4; ++y) {
                    for (uint32_t x = 16; x + 16 < kW4; ++x) {
                        const double want = Msb16ToCode10(y_in[static_cast<size_t>(y) * kW4 + x]);
                        const double got = Msb16ToCode10(recon_bad[static_cast<size_t>(y) * kW4 + x]);
                        max_bad_err = std::max(max_bad_err, std::fabs(got - want));
                    }
                }
                std::ostringstream ss;
                ss << std::fixed << std::setprecision(2) << "g.hlsl_bad_mode=" << bad_mode << " max_err_codes=" << max_bad_err;
                tc->Check(
                    max_bad_err > 100.0,
                    std::string("C3 NegControl g.hlsl +/-2.0 scale clips >100 10-bit codes ") + tag + " m" + std::to_string(bad_mode),
                    ss.str());
            }
        }
    };

    runCheckerboardTest("Studio_64_940", 64u, 940u, true);
    runCheckerboardTest("Full_0_1023", 0u, 1023u, true);

    // C4 (Advisory): Unbypassed lifted T channel (preY.y and preUV.zw) AND fractional shift (0.5, 0.5)
    // against an independent CPU FP64 2-copy B-spline evaluator (<= 0.61 code Design C Section 8 limit)!
    {
        SimpleTex raw_y, scratch_y, pre_y, out_y;
        SimpleTex raw_uv, scratch_uv, pre_uv, out_uv;
        const bool ok_t = CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R16_UNORM, false, &raw_y)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R32G32_FLOAT, true, &scratch_y)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R16G16_SNORM, true, &pre_y)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R16_UNORM, true, &out_y)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R16G16_UNORM, false, &raw_uv)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &scratch_uv)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R16G16B16A16_SNORM, true, &pre_uv)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R16G16_UNORM, true, &out_uv);
        if (ok_t) {
            // Combined pattern: mid-range checkerboard (256 vs 768 -> lifted L_2D stays in [10..1014], zero clip!)
            // on left half + smooth sinusoidal ramp on right half so both high-freq lift & smooth shift are tested.
            std::vector<uint16_t> y_in(static_cast<size_t>(kW4) * kH4);
            std::vector<double> y_f64(static_cast<size_t>(kW4) * kH4);
            for (uint32_t y = 0; y < kH4; ++y) {
                for (uint32_t x = 0; x < kW4; ++x) {
                    uint32_t c = 0u;
                    if (x < kW4 / 2u) {
                        c = (((x + y) & 1u) == 0u) ? 768u : 256u;
                    } else {
                        const double v = 512.0 + 300.0 * std::sin(static_cast<double>(x) * 0.27) * std::cos(static_cast<double>(y) * 0.19);
                        c = static_cast<uint32_t>(std::clamp(std::llround(v), 64LL, 940LL));
                    }
                    y_in[static_cast<size_t>(y) * kW4 + x] = Code10ToMsb16(c);
                    y_f64[static_cast<size_t>(y) * kW4 + x] = static_cast<double>(c);
                }
            }
            std::vector<uint16_t> uv_in(static_cast<size_t>(kW) * kH * 2u);
            std::vector<double> u_f64(static_cast<size_t>(kW) * kH), v_f64(static_cast<size_t>(kW) * kH);
            for (uint32_t y = 0; y < kH; ++y) {
                for (uint32_t x = 0; x < kW; ++x) {
                    uint32_t cu = 0u, cv = 0u;
                    if (x < kW / 2u) {
                        const bool even = ((x + y) & 1u) == 0u;
                        cu = even ? 768u : 256u;
                        cv = even ? 256u : 768u;
                    } else {
                        const double du = 512.0 + 260.0 * std::cos(static_cast<double>(x) * 0.31 + static_cast<double>(y) * 0.23);
                        const double dv = 512.0 + 260.0 * std::sin(static_cast<double>(x) * 0.17 - static_cast<double>(y) * 0.29);
                        cu = static_cast<uint32_t>(std::clamp(std::llround(du), 128LL, 896LL));
                        cv = static_cast<uint32_t>(std::clamp(std::llround(dv), 128LL, 896LL));
                    }
                    uv_in[(static_cast<size_t>(y) * kW + x) * 2u + 0u] = Code10ToMsb16(cu);
                    uv_in[(static_cast<size_t>(y) * kW + x) * 2u + 1u] = Code10ToMsb16(cv);
                    u_f64[static_cast<size_t>(y) * kW + x] = static_cast<double>(cu);
                    v_f64[static_cast<size_t>(y) * kW + x] = static_cast<double>(cv);
                }
            }
            gpu.ctx->UpdateSubresource(raw_y.tex.Get(), 0, nullptr, y_in.data(), kW4 * 2u, 0);
            gpu.ctx->UpdateSubresource(raw_uv.tex.Get(), 0, nullptr, uv_in.data(), kW * 4u, 0);

            // Run production prefilter passes (Y and UV).
            {
                CbPrefilterTest cbp{ kW4, kH4, 0u, 0u };
                UploadCb(gpu, cbp);
                ID3D11ShaderResourceView* sH[1] = { raw_y.srv.Get() };
                ID3D11UnorderedAccessView* uH[1] = { scratch_y.uav.Get() };
                gpu.ctx->CSSetShader(cs_pre_yh.Get(), nullptr, 0);
                gpu.ctx->CSSetShaderResources(0, 1, sH);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, uH, nullptr);
                gpu.ctx->Dispatch((kW4 + 7u) / 8u, (kH4 + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                ID3D11ShaderResourceView* sV[1] = { scratch_y.srv.Get() };
                ID3D11UnorderedAccessView* uV[1] = { pre_y.uav.Get() };
                gpu.ctx->CSSetShader(cs_pre_yv.Get(), nullptr, 0);
                gpu.ctx->CSSetShaderResources(1, 1, sV);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, uV, nullptr);
                gpu.ctx->Dispatch((kW4 + 7u) / 8u, (kH4 + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                CbPrefilterTest cbpc{ kW, kH, 0u, 0u };
                UploadCb(gpu, cbpc);
                ID3D11ShaderResourceView* scH[1] = { raw_uv.srv.Get() };
                ID3D11UnorderedAccessView* ucH[1] = { scratch_uv.uav.Get() };
                gpu.ctx->CSSetShader(cs_pre_ch.Get(), nullptr, 0);
                gpu.ctx->CSSetShaderResources(2, 1, scH);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, ucH, nullptr);
                gpu.ctx->Dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                ID3D11ShaderResourceView* scV[1] = { scratch_uv.srv.Get() };
                ID3D11UnorderedAccessView* ucV[1] = { pre_uv.uav.Get() };
                gpu.ctx->CSSetShader(cs_pre_cv.Get(), nullptr, 0);
                gpu.ctx->CSSetShaderResources(3, 1, scV);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, ucV, nullptr);
                gpu.ctx->Dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());
            }

            // Compute pure-CPU FP64 prefilter planes (W and lifted T) for Y, U, V.
            const auto cpu_yw = CpuBSpline2CopyFp64::ConvolveSepReplicate(y_f64, kW4, kH4, cpu_bspline.w);
            const auto cpu_yt = CpuBSpline2CopyFp64::ConvolveSepReplicate(y_f64, kW4, kH4, cpu_bspline.t);
            const auto cpu_uw = CpuBSpline2CopyFp64::ConvolveSepReplicate(u_f64, kW, kH, cpu_bspline.w);
            const auto cpu_ut = CpuBSpline2CopyFp64::ConvolveSepReplicate(u_f64, kW, kH, cpu_bspline.t);
            const auto cpu_vw = CpuBSpline2CopyFp64::ConvolveSepReplicate(v_f64, kW, kH, cpu_bspline.w);
            const auto cpu_vt = CpuBSpline2CopyFp64::ConvolveSepReplicate(v_f64, kW, kH, cpu_bspline.t);

            // C4a: Unbypassed lifted-T channel reconstruction (preY.y and preUV.zw) via gMode == 3!
            {
                CbTestKernel cby{ kW4, kH4, kW4, kH4, 0.0f, 0.0f, 3u, 0u };
                UploadCb(gpu, cby);
                ID3D11ShaderResourceView* srvsY[3] = { nullptr, nullptr, pre_y.srv.Get() };
                ID3D11UnorderedAccessView* uavsY[1] = { out_y.uav.Get() };
                gpu.ctx->CSSetShader(cs_lattice.Get(), nullptr, 0);
                gpu.ctx->CSSetShaderResources(0, 3, srvsY);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavsY, nullptr);
                gpu.ctx->Dispatch((kW4 + 7u) / 8u, (kH4 + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                CbTestKernel cbc{ kW, kH, kW, kH, 0.0f, 0.0f, 3u, 0u };
                UploadCb(gpu, cbc);
                ID3D11ShaderResourceView* srvsC[5] = { nullptr, nullptr, nullptr, nullptr, pre_uv.srv.Get() };
                ID3D11UnorderedAccessView* uavsC[1] = { out_uv.uav.Get() };
                gpu.ctx->CSSetShader(cs_lattice_uv.Get(), nullptr, 0);
                gpu.ctx->CSSetShaderResources(0, 5, srvsC);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavsC, nullptr);
                gpu.ctx->Dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<uint16_t> got_yt, got_uvt;
                if (!ReadbackSimpleTex(gpu, out_y, 1u, &got_yt)
                    || !ReadbackSimpleTex(gpu, out_uv, 2u, &got_uvt)) {
                    tc->Check(false, "C4a ReadbackSimpleTex lifted-T Y/UV");
                } else {
                    double max_err_yt = 0.0, max_err_uvt = 0.0;
                    for (uint32_t y = 16; y + 16 < kH4; ++y) {
                        for (uint32_t x = 16; x + 16 < kW4; ++x) {
                            const double want = std::clamp(
                                CpuBSpline2CopyFp64::EvalCubic1D(cpu_yt, kW4, kH4, static_cast<double>(x), static_cast<double>(y)),
                                0.0, 65535.0 / 64.0);
                            max_err_yt = std::max(max_err_yt, std::fabs(Msb16ToCode10(got_yt[static_cast<size_t>(y) * kW4 + x]) - want));
                        }
                    }
                    for (uint32_t y = 8; y + 8 < kH; ++y) {
                        for (uint32_t x = 8; x + 8 < kW; ++x) {
                            const double want_u = std::clamp(
                                CpuBSpline2CopyFp64::EvalCubic1D(cpu_ut, kW, kH, static_cast<double>(x), static_cast<double>(y)),
                                0.0, 65535.0 / 64.0);
                            const double want_v = std::clamp(
                                CpuBSpline2CopyFp64::EvalCubic1D(cpu_vt, kW, kH, static_cast<double>(x), static_cast<double>(y)),
                                0.0, 65535.0 / 64.0);
                            const size_t idx = (static_cast<size_t>(y) * kW + x) * 2u;
                            max_err_uvt = std::max(max_err_uvt, std::fabs(Msb16ToCode10(got_uvt[idx + 0u]) - want_u));
                            max_err_uvt = std::max(max_err_uvt, std::fabs(Msb16ToCode10(got_uvt[idx + 1u]) - want_v));
                        }
                    }
                    std::ostringstream ss;
                    ss << std::fixed << std::setprecision(4) << "preY.y_err=" << max_err_yt << " preUV.zw_err=" << max_err_uvt;
                    tc->Check(
                        max_err_yt <= 0.25 && max_err_uvt <= 0.25,
                        "C4a Unbypassed lifted-T channel (preY.y & preUV.zw) matches CPU FP64 <= 0.25 code",
                        ss.str());
                }
            }

            // C4b: Fractional shift (0.5, 0.5) luma & (1.0, 1.0) full-res = (0.5, 0.5) half-res chroma
            // through SamplePartPixelBSplineYUnorm & UVUnorm vs pure CPU FP64 2-copy B-spline (<= 0.61 code)!
            {
                ID3D11SamplerState* smps[1] = { gpu.linear_clamp.Get() };
                gpu.ctx->CSSetSamplers(0, 1, smps);

                CbTestKernel cby{ kW4, kH4, kW4, kH4, 0.5f, 0.5f, 0u, 0u };
                UploadCb(gpu, cby);
                ID3D11ShaderResourceView* srvsY[3] = { nullptr, raw_y.srv.Get(), pre_y.srv.Get() };
                ID3D11UnorderedAccessView* uavsY[1] = { out_y.uav.Get() };
                gpu.ctx->CSSetShader(cs_samp_y.Get(), nullptr, 0);
                gpu.ctx->CSSetShaderResources(0, 3, srvsY);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavsY, nullptr);
                gpu.ctx->Dispatch((kW4 + 7u) / 8u, (kH4 + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                // Full-res shift (1.0, 1.0) -> pos_c = (2*xh - 1.0) * 0.5 = xh - 0.5 -> exact (0.5, 0.5) half-res!
                CbTestKernel cbc{ kW, kH, kW, kH, 1.0f, 1.0f, 0u, 0u };
                UploadCb(gpu, cbc);
                ID3D11ShaderResourceView* srvsC[5] = { nullptr, nullptr, nullptr, raw_uv.srv.Get(), pre_uv.srv.Get() };
                ID3D11UnorderedAccessView* uavsC[1] = { out_uv.uav.Get() };
                gpu.ctx->CSSetShader(cs_samp_uv.Get(), nullptr, 0);
                gpu.ctx->CSSetShaderResources(0, 5, srvsC);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavsC, nullptr);
                gpu.ctx->Dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<uint16_t> got_yf, got_uvf;
                if (!ReadbackSimpleTex(gpu, out_y, 1u, &got_yf)
                    || !ReadbackSimpleTex(gpu, out_uv, 2u, &got_uvf)) {
                    tc->Check(false, "C4b ReadbackSimpleTex fractional (0.5,0.5) Y/UV");
                } else {
                    double max_err_yf = 0.0, max_delta_raw_y = 0.0;
                    for (uint32_t y = 16; y + 16 < kH4; ++y) {
                        for (uint32_t x = 16; x + 16 < kW4; ++x) {
                            const double want = CpuBSpline2CopyFp64::Sample2Copy(
                                cpu_yw, cpu_yt, kW4, kH4, static_cast<double>(x) - 0.5, static_cast<double>(y) - 0.5);
                            const double got = Msb16ToCode10(got_yf[static_cast<size_t>(y) * kW4 + x]);
                            max_err_yf = std::max(max_err_yf, std::fabs(got - want));
                            max_delta_raw_y = std::max(max_delta_raw_y, std::fabs(got - y_f64[static_cast<size_t>(y) * kW4 + x]));
                        }
                    }
                    double max_err_uvf = 0.0, max_delta_raw_uv = 0.0;
                    for (uint32_t y = 8; y + 8 < kH; ++y) {
                        for (uint32_t x = 8; x + 8 < kW; ++x) {
                            const double want_u = CpuBSpline2CopyFp64::Sample2Copy(
                                cpu_uw, cpu_ut, kW, kH, static_cast<double>(x) - 0.5, static_cast<double>(y) - 0.5);
                            const double want_v = CpuBSpline2CopyFp64::Sample2Copy(
                                cpu_vw, cpu_vt, kW, kH, static_cast<double>(x) - 0.5, static_cast<double>(y) - 0.5);
                            const size_t idx = (static_cast<size_t>(y) * kW + x) * 2u;
                            const double gu = Msb16ToCode10(got_uvf[idx + 0u]);
                            const double gv = Msb16ToCode10(got_uvf[idx + 1u]);
                            max_err_uvf = std::max(max_err_uvf, std::max(std::fabs(gu - want_u), std::fabs(gv - want_v)));
                            max_delta_raw_uv = std::max(max_delta_raw_uv, std::fabs(gu - u_f64[static_cast<size_t>(y) * kW + x]));
                        }
                    }
                    std::ostringstream ss;
                    ss << std::fixed << std::setprecision(4)
                       << "frac05_y_err=" << max_err_yf << " (raw_delta=" << max_delta_raw_y << ") "
                       << "frac05_uv_err=" << max_err_uvf << " (raw_delta=" << max_delta_raw_uv << ")";
                    tc->Check(
                        max_err_yf <= 0.61 && max_err_uvf <= 0.61 && max_delta_raw_y > 20.0 && max_delta_raw_uv > 20.0,
                        "C4b Fractional (0.5,0.5) 2-copy B-spline luma & chroma match CPU FP64 <= 0.61 code",
                        ss.str());
                }
            }
        }
    }
}

// =============================================================================
// SUITE D — Station 7 Bar Clamping, Unsure Telemetry, CornerLabel & Governance
// =============================================================================
void RunSuiteDGovernanceOnly(TestCounters* tc) {
    // D4: DjBaseConfig governance enforcement (CPU-only, always runs).
    std::string err;

    // 1. opt6_v5c_check_a stays 'out' (zero active code; MUST be rejected).
    {
        DjBaseSwitches sw = MakeBestSwitches(true);
        sw.opt6_v5c_check_a = true;
        tc->Check(!ValidateSwitches(sw, false, "BEST", &err) && !err.empty(), "D4 ValidateSwitches rejects opt6_v5c_check_a=true");

        DjBaseSwitches sw2 = MakeL12Switches(false);
        tc->Check(!ApplySwitchOverrides(&sw2, { {"opt6_v5c_check_a", "true"} }, false, "L12", &err),
            "D4 ApplySwitchOverrides rejects opt6_v5c_check_a=true");
    }

    // 2. fallback hard-blocked in BEST, rule comparisons, and general runs.
    {
        DjBaseSwitches sw = MakeBestSwitches(true);
        sw.fallback = true;
        tc->Check(!ValidateSwitches(sw, false, "BEST", &err) && err.find("BEST") != std::string::npos,
            "D4 ValidateSwitches hard-blocks fallback=true in BEST");
        tc->Check(!ValidateSwitches(sw, true, "L12", &err) && err.find("rule comparison") != std::string::npos,
            "D4 ValidateSwitches hard-blocks fallback=true in rule comparisons");
        tc->Check(!ValidateSwitches(sw, false, "L12", &err),
            "D4 ValidateSwitches rejects planned fallback=true");

        DjBaseSwitches sw2 = MakeBestSwitches(true);
        tc->Check(!ApplySwitchOverrides(&sw2, { {"fallback", "1"} }, true, "BEST", &err),
            "D4 ApplySwitchOverrides hard-blocks fallback=1");
    }

    // 3. Valid presets, scale/unknown rejections, and S1..S4 hash boundary.
    {
        DjBaseSwitches l12 = MakeL12Switches(false);
        DjBaseSwitches best = MakeBestSwitches(true);
        DjBaseSwitches all_off = MakeAllOffSwitches(false);
        tc->Check(ValidateSwitches(l12, false, "L12", &err), "D4 MakeL12Switches valid");
        tc->Check(ValidateSwitches(best, false, "BEST", &err) && best.part_pixel_luma, "D4 MakeBestSwitches valid & part_pixel_luma=true");
        tc->Check(ValidateSwitches(all_off, false, "ALL_OFF", &err) && !all_off.soft_share && !all_off.bg_frame_agreement, "D4 MakeAllOffSwitches valid");

        DjBaseSwitches bad_scale = MakeL12Switches(false);
        bad_scale.opt5_scale = 0.0f;
        tc->Check(!ValidateSwitches(bad_scale, false, "L12", &err), "D4 Rejects non-positive scale");
        bad_scale.opt5_scale = std::numeric_limits<float>::quiet_NaN();
        tc->Check(!ValidateSwitches(bad_scale, false, "L12", &err), "D4 Rejects NaN scale");

        DjBaseSwitches unk = MakeL12Switches(false);
        tc->Check(!ApplySwitchOverrides(&unk, { {"nonexistent_switch_xyz", "true"} }, false, "L12", &err), "D4 Rejects unknown switch");

        // Hash depends ONLY on Stations 1..4 (invariant to Stations 5..7 & part_pixel_luma).
        const uint64_t h_l12 = ComputeSwitchHashS1ToS4(l12);
        const uint64_t h_best = ComputeSwitchHashS1ToS4(best);
        DjBaseSwitches s6_changed = l12;
        s6_changed.soft_share = false;
        s6_changed.opt5_rim_limits = true;
        s6_changed.opt2_black_bar = true;
        tc->Check(h_l12 == h_best && h_l12 == ComputeSwitchHashS1ToS4(s6_changed),
            "D4 switch_hash_s1_s4 invariant to Station 5..7 & part_pixel_luma switches");

        DjBaseSwitches s3_changed = l12;
        s3_changed.opt6b_piece_checks = true;
        tc->Check(ComputeSwitchHashS1ToS4(s3_changed) != h_l12, "D4 switch_hash_s1_s4 changes on Station 3 switch");

        DjBaseSwitches fut_changed = l12;
        fut_changed.future_s1_s4_switches["see_through"] = "on";
        tc->Check(ComputeSwitchHashS1ToS4(fut_changed) != h_l12, "D4 switch_hash_s1_s4 hashes future see_through switch");
    }

    // 4 (Advisory): Direct LoadPresetFromSettingsJson() tests (inheritance, overrides, governance, fail-closed)!
    {
        const std::string valid_json = R"JSON({
            "rules": [
                { "name": "time_tolerance_ms", "default": 4.0 },
                { "name": "soft_share", "default": true },
                { "name": "opt5_rim_limits", "default": false },
                { "name": "opt2_black_bar", "default": false }
            ],
            "presets": {
                "L12": {
                    "engine": "dj_base",
                    "switches": {
                        "opt5_rim_limits": false,
                        "opt2_black_bar": false
                    }
                },
                "BEST": {
                    "inherits": "L12",
                    "switches": {
                        "opt5_rim_limits": true
                    }
                },
                "BAD_OPT6": {
                    "inherits": "L12",
                    "switches": {
                        "opt6_v5c_check_a": true
                    }
                },
                "BAD_FB": {
                    "inherits": "BEST",
                    "switches": {
                        "fallback": true
                    }
                }
            }
        })JSON";
        TempFileGuard tf_ok("settings_valid.json");
        const std::vector<uint8_t> raw_ok(valid_json.begin(), valid_json.end());
        WriteBytesFile(tf_ok.Path(), raw_ok);

        const auto res_l12 = LoadPresetFromSettingsJson(tf_ok.Path(), "L12", {}, false, false);
        tc->Check(
            res_l12.ok && res_l12.engine == "dj_base" && !res_l12.switches.opt5_rim_limits && !res_l12.switches.part_pixel_luma,
            "D4 LoadPresetFromSettingsJson loads L12 cleanly", res_l12.error);

        const auto res_best = LoadPresetFromSettingsJson(tf_ok.Path(), "BEST", { {"opt2_black_bar", "true"} }, false, true);
        tc->Check(
            res_best.ok && res_best.switches.opt5_rim_limits && res_best.switches.opt2_black_bar && res_best.switches.part_pixel_luma,
            "D4 LoadPresetFromSettingsJson resolves BEST inheritance + valid override", res_best.error);

        const auto res_bad_opt6 = LoadPresetFromSettingsJson(tf_ok.Path(), "BAD_OPT6", {}, false, true);
        tc->Check(!res_bad_opt6.ok && !res_bad_opt6.error.empty(),
            "D4 LoadPresetFromSettingsJson rejects preset enabling opt6_v5c_check_a");

        const auto res_bad_fb = LoadPresetFromSettingsJson(tf_ok.Path(), "BEST", { {"fallback", "true"} }, false, true);
        tc->Check(!res_bad_fb.ok && !res_bad_fb.error.empty(),
            "D4 LoadPresetFromSettingsJson hard-blocks fallback=true override on BEST");

        const auto res_bad_fb_p = LoadPresetFromSettingsJson(tf_ok.Path(), "BAD_FB", {}, true, true);
        tc->Check(!res_bad_fb_p.ok && !res_bad_fb_p.error.empty(),
            "D4 LoadPresetFromSettingsJson hard-blocks fallback=true preset in rule comparisons");

        const auto res_unk = LoadPresetFromSettingsJson(tf_ok.Path(), "NO_SUCH_PRESET", {}, false, true);
        tc->Check(!res_unk.ok && !res_unk.error.empty(),
            "D4 LoadPresetFromSettingsJson rejects unknown preset name");

        TempFileGuard tf_bad("settings_malformed.json");
        const std::string bad_json = "{ \"rules\": [ broken }";
        WriteBytesFile(tf_bad.Path(), std::vector<uint8_t>(bad_json.begin(), bad_json.end()));
        const auto res_mal = LoadPresetFromSettingsJson(tf_bad.Path(), "L12", {}, false, false);
        tc->Check(!res_mal.ok && !res_mal.error.empty(),
            "D4 LoadPresetFromSettingsJson rejects malformed JSON");
    }
}

void RunSuiteD(const TestCli& cli, const TestGpuCtx& gpu, TestCounters* tc) {
    std::cout << "\n=== Suite D: Station 7 Bar Clamping, Telemetry, CornerLabel & Governance ===\n";

    RunSuiteDGovernanceOnly(tc);
    if (cli.cpu_only) {
        return;
    }

    constexpr uint32_t kW4 = 256u;
    constexpr uint32_t kH4 = 128u;
    constexpr uint32_t kW = kW4 / 2u;
    constexpr uint32_t kH = kH4 / 2u;
    constexpr int32_t kBarH4 = 24; // 24 top + 24 bottom full-res px (= 12 half-res rows each)
    const ActiveBarBox4 kActiveBox{ 0, kBarH4, static_cast<int32_t>(kW4), static_cast<int32_t>(kH4) - kBarH4 };

    // Governance gate inside DjBaseGpuPipeline::Configure itself!
    {
        DjBaseGpuPipeline pipe;
        std::string err;
        if (pipe.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err)) {
            DjBaseSwitches sw_out = MakeBestSwitches(true);
            sw_out.opt6_v5c_check_a = true;
            tc->Check(!pipe.Configure(kW4, kH4, sw_out, &err), "D4 Pipeline::Configure fails closed on opt6_v5c_check_a=true");

            DjBaseSwitches sw_fb = MakeBestSwitches(true);
            sw_fb.fallback = true;
            tc->Check(!pipe.Configure(kW4, kH4, sw_fb, &err), "D4 Pipeline::Configure fails closed on fallback=true");
        }
    }

    // Build canonical bar reference (studio black Y=64, neutral UV=512, plus watermark Y=66 at (10,4))
    HostFrameBuf bar_ref = MakeSolidFrame(kW4, kH4, 64u, 512u, 512u);
    bar_ref.y_msb[4u * kW4 + 10u] = Code10ToMsb16(66u);

    // Build source frames A & B:
    //   - Active region y4 in [24..103]: vivid uniform Y=700, U=200, V=820
    //   - Bar strips y4 < 24 or y4 >= 104: POISONED chroma (U=900, V=120) & Y=64
    //   - Downward background motion vy_half = +4.0 (+8 full-res px/frame -> at s=0.5, active
    //     pixels near top bar border y4 in [24..27] look back into y4 in [20..23] inside the bar!).
    auto makeBarredSource = [&]() -> HostFrameBuf {
        HostFrameBuf f = MakeSolidFrame(kW4, kH4, 700u, 200u, 820u);
        for (uint32_t y4 = 0; y4 < kH4; ++y4) {
            if (static_cast<int32_t>(y4) < kBarH4 || static_cast<int32_t>(y4) >= static_cast<int32_t>(kH4) - kBarH4) {
                for (uint32_t x4 = 0; x4 < kW4; ++x4) {
                    f.y_msb[static_cast<size_t>(y4) * kW4 + x4] = Code10ToMsb16(64u);
                }
            }
        }
        const uint32_t bar_h_half = static_cast<uint32_t>(kBarH4) / 2u;
        for (uint32_t yh = 0; yh < kH; ++yh) {
            if (yh < bar_h_half || yh >= kH - bar_h_half) {
                for (uint32_t xh = 0; xh < kW; ++xh) {
                    f.uv_msb[(static_cast<size_t>(yh) * kW + xh) * 2u + 0u] = Code10ToMsb16(900u);
                    f.uv_msb[(static_cast<size_t>(yh) * kW + xh) * 2u + 1u] = Code10ToMsb16(120u);
                }
            }
        }
        return f;
    };

    HostFrameBuf srcA = makeBarredSource();
    HostFrameBuf srcB = makeBarredSource();

    // Known unsure patches:
    //   - 16x16 = 256 hook_unsure4 pixels INSIDE active box [48..63, 32..47]
    //   - 16x16 = 256 hook_unsure4 pixels INSIDE top bar   [0..15,  32..47]
    //   - 8x8 half-res (= 16x16 = 256 4K px) bg kBitUn INSIDE active box [48..63, 64..79]
    //   - 8x8 half-res (= 16x16 = 256 4K px) bg kBitUn INSIDE bottom bar [108..123, 64..79]
    // Note: With vy_half = +4.0 and s = 0.5, dst y4 maps to src_A p0.y = y4/2 - 2 and src_B p1.y = p0.y + 4,
    // so both slot A (at p0) and slot B (at p1) carry kBitUn for the exact same destination patch.
    auto makeBarTestPack = [&](bool set_un_in_bar, int32_t slot_shift_yh) -> SyntheticFramePackData {
        SyntheticFramePackData d = MakeUniformPackData(kW4, kH4, 0.0f, 4.0f, 0.0f, -4.0f, 0.0f, 4.0f, 0.0f, -4.0f);
        for (uint32_t y4 = 48; y4 < 64; ++y4) {
            for (uint32_t x4 = 32; x4 < 48; ++x4) {
                d.fg4_pre_pull[static_cast<size_t>(y4) * kW4 + x4] |= Fg4PrePullBits::kHookUnsure4;
            }
        }
        if (set_un_in_bar) {
            for (uint32_t y4 = 0; y4 < 16; ++y4) {
                for (uint32_t x4 = 32; x4 < 48; ++x4) {
                    d.fg4_pre_pull[static_cast<size_t>(y4) * kW4 + x4] |= Fg4PrePullBits::kHookUnsure4;
                }
            }
        }
        // Active kBitUn: dst y4 in [48..63] -> src_A yh in [22..29], src_B yh in [26..33].
        for (int32_t yh = 22 + slot_shift_yh; yh < 30 + slot_shift_yh; ++yh) {
            if (yh < 0 || yh >= static_cast<int32_t>(kH)) continue;
            for (uint32_t xh = 32; xh < 40; ++xh) {
                d.fg_zone_un[static_cast<size_t>(yh) * kW + xh] |= FgZoneUnBits::kUn;
            }
        }
        if (set_un_in_bar) {
            // Bottom-bar kBitUn: dst y4 in [108..123] (all >= 104 bar) -> src_A yh in [52..59], src_B yh in [56..63].
            for (int32_t yh = 52 + slot_shift_yh; yh < 60 + slot_shift_yh; ++yh) {
                if (yh < 0 || yh >= static_cast<int32_t>(kH)) continue;
                for (uint32_t xh = 32; xh < 40; ++xh) {
                    d.fg_zone_un[static_cast<size_t>(yh) * kW + xh] |= FgZoneUnBits::kUn;
                }
            }
        }
        return d;
    };

    auto runBarCase = [&](
        bool opt2_on,
        bool set_un_in_bar,
        const std::string& corner_label,
        std::vector<uint16_t>* outY,
        std::vector<uint16_t>* outUV,
        FallbackTelemetry* outTel,
        StationTimingsMs* outTm) -> bool {
        DjBaseSwitches sw = MakeL12Switches(false);
        sw.opt2_black_bar = opt2_on;
        sw.outline_pull = false;
        sw.bg_frame_agreement = false;
        const uint64_t sw_hash = ComputeSwitchHashS1ToS4(sw);

        DjBaseGpuPipeline pipe;
        std::string err;
        if (!pipe.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err)
            || !pipe.Configure(kW4, kH4, sw, &err)) {
            tc->Check(false, "D Pipeline init/configure", err);
            return false;
        }
        if (!pipe.UploadSourceFrame(0, srcA.View(), &err)
            || !pipe.UploadSourceFrame(1, srcB.View(), &err)
            || !pipe.UploadCanonicalBarRef(bar_ref.View(), &err)) {
            tc->Check(false, "D Upload source/barRef", err);
            return false;
        }
        SyntheticFramePackData pkA = makeBarTestPack(set_un_in_bar, 0);
        SyntheticFramePackData pkB = makeBarTestPack(set_un_in_bar, 4);
        if (!LoadSyntheticPackIntoPipeline(&pipe, 0, 0, kW4, kH4, sw_hash, DjPackStage::Final, pkA, &err)
            || !LoadSyntheticPackIntoPipeline(&pipe, 1, 1, kW4, kH4, sw_hash, DjPackStage::Final, pkB, &err)) {
            tc->Check(false, "D Upload pack", err);
            return false;
        }
        StageAInputs sA{};
        sA.slot_A = 0; sA.slot_B = 1;
        sA.has_bar_box = opt2_on;
        sA.bar_box4 = kActiveBox;
        StageBInputs sB{};
        sB.moment.s_eff = 0.5;
        sB.moment.mirrored = false;
        sB.moment.passthrough = false;
        sB.moment.avail_mask = 0x3u;
        sB.moment.active_frame_count = 2;
        sB.slot_A = 0; sB.slot_B = 1;
        sB.has_bar_box = opt2_on;
        sB.bar_box4 = kActiveBox;
        sB.corner_label = corner_label;

        if (!pipe.RunStageA(sA, &err) || !pipe.RunStageB(sB, &err) || !pipe.ReadbackFrame(outY, outUV, &err)) {
            tc->Check(false, "D Run/Readback", err);
            return false;
        }
        if (outTel) *outTel = pipe.GetFallbackTelemetry();
        if (outTm) *outTm = pipe.GetStationTimingsMs();
        return true;
    };

    // D1 + D2: Protected run (opt2_black_bar = true) vs Negative Control (opt2_black_bar = false)!
    std::vector<uint16_t> y_bar, uv_bar, y_unbar, uv_unbar;
    FallbackTelemetry tel_bar{}, tel_unbar{}, tel_active_only_bar{}, tel_active_only_unbar{};
    StationTimingsMs tm_clean{};

    if (runBarCase(true, true, "", &y_bar, &uv_bar, &tel_bar, &tm_clean)
        && runBarCase(false, true, "", &y_unbar, &uv_unbar, &tel_unbar, nullptr)) {
        // Check 0 ULP locked bar strips (luma & chroma).
        uint32_t bar_y_ulp = 0u;
        uint32_t bar_uv_ulp = 0u;
        double max_active_y_bleed = 0.0;
        double max_active_uv_bleed = 0.0;

        for (uint32_t y4 = 0; y4 < kH4; ++y4) {
            const bool in_bar = (static_cast<int32_t>(y4) < kBarH4 || static_cast<int32_t>(y4) >= static_cast<int32_t>(kH4) - kBarH4);
            for (uint32_t x4 = 0; x4 < kW4; ++x4) {
                const size_t i = static_cast<size_t>(y4) * kW4 + x4;
                if (in_bar) {
                    const uint32_t d = (y_bar[i] > bar_ref.y_msb[i]) ? (y_bar[i] - bar_ref.y_msb[i]) : (bar_ref.y_msb[i] - y_bar[i]);
                    bar_y_ulp = std::max(bar_y_ulp, d);
                } else {
                    max_active_y_bleed = std::max(max_active_y_bleed, std::fabs(Msb16ToCode10(y_bar[i]) - 700.0));
                }
            }
        }
        const uint32_t bar_hh = static_cast<uint32_t>(kBarH4) / 2u;
        for (uint32_t yh = 0; yh < kH; ++yh) {
            const bool in_bar = (yh < bar_hh || yh >= kH - bar_hh);
            for (uint32_t xh = 0; xh < kW; ++xh) {
                const size_t i = (static_cast<size_t>(yh) * kW + xh) * 2u;
                if (in_bar) {
                    for (size_t c = 0; c < 2u; ++c) {
                        const uint32_t d = (uv_bar[i + c] > bar_ref.uv_msb[i + c])
                            ? (uv_bar[i + c] - bar_ref.uv_msb[i + c]) : (bar_ref.uv_msb[i + c] - uv_bar[i + c]);
                        bar_uv_ulp = std::max(bar_uv_ulp, d);
                    }
                } else {
                    max_active_uv_bleed = std::max(max_active_uv_bleed, std::fabs(Msb16ToCode10(uv_bar[i + 0u]) - 200.0));
                    max_active_uv_bleed = std::max(max_active_uv_bleed, std::fabs(Msb16ToCode10(uv_bar[i + 1u]) - 820.0));
                }
            }
        }

        // Negative control measurements on opt2_black_bar = false:
        double neg_y_bleed = 0.0, neg_uv_bleed = 0.0;
        for (uint32_t y4 = static_cast<uint32_t>(kBarH4); y4 < static_cast<uint32_t>(kBarH4) + 4u; ++y4) {
            for (uint32_t x4 = 8; x4 + 8 < kW4; ++x4) {
                neg_y_bleed = std::max(neg_y_bleed, std::fabs(Msb16ToCode10(y_unbar[static_cast<size_t>(y4) * kW4 + x4]) - 700.0));
            }
        }
        for (uint32_t yh = bar_hh; yh < bar_hh + 2u; ++yh) {
            for (uint32_t xh = 4; xh + 4 < kW; ++xh) {
                const size_t i = (static_cast<size_t>(yh) * kW + xh) * 2u;
                neg_uv_bleed = std::max(neg_uv_bleed, std::fabs(Msb16ToCode10(uv_unbar[i + 0u]) - 200.0));
            }
        }

        tc->Check(bar_y_ulp == 0u && bar_uv_ulp == 0u, "D1 Bar strips locked at exact 0 ULP (luma + chroma)",
            "y_ulp=" + std::to_string(bar_y_ulp) + " uv_ulp=" + std::to_string(bar_uv_ulp));
        tc->Check(max_active_y_bleed < 1e-3 && max_active_uv_bleed <= 1.0,
            "D1 Zero luma/chroma bleed across bar border with opt2_black_bar=true",
            "y_bleed=" + std::to_string(max_active_y_bleed) + " uv_bleed=" + std::to_string(max_active_uv_bleed));
        tc->Check(neg_y_bleed > 500.0 && neg_uv_bleed > 500.0,
            "D1 NegControl opt2_black_bar=false bleeds bar luma & chroma into active region",
            "neg_y_bleed=" + std::to_string(neg_y_bleed) + " neg_uv_bleed=" + std::to_string(neg_uv_bleed));

        // D2: Telemetry excludes black bars from BOTH numerator and denominator!
        const uint32_t expect_active_px = kW4 * (kH4 - 2u * static_cast<uint32_t>(kBarH4)); // 256 * 80 = 20480
        const double expect_pct = 100.0 * 512.0 / static_cast<double>(expect_active_px);    // 2.5000%
        std::ostringstream tinfo;
        tinfo << std::fixed << std::setprecision(4)
              << "bar_active=" << tel_bar.active_px << " bar_hook=" << tel_bar.hook_unsure_px
              << " bar_un=" << tel_bar.bg_un_used_px << " bar_pct=" << tel_bar.would_need_fallback_pct
              << "% | unbar_active=" << tel_unbar.active_px << " unbar_hook=" << tel_unbar.hook_unsure_px
              << " unbar_pct=" << tel_unbar.would_need_fallback_pct << "%";
        tc->Check(
            tel_bar.active_px == expect_active_px
            && tel_bar.hook_unsure_px == 256u
            && tel_bar.bg_un_used_px == 256u
            && tel_bar.unsure_union_px == 512u
            && std::fabs(tel_bar.would_need_fallback_pct - expect_pct) < 1e-6,
            "D2 would_need_fallback_pct excludes black bars from numerator & denominator",
            tinfo.str());
        tc->Check(
            tel_unbar.active_px == kW4 * kH4 && tel_unbar.hook_unsure_px == 512u && tel_unbar.bg_un_used_px == 512u
            && std::fabs(tel_unbar.would_need_fallback_pct - tel_bar.would_need_fallback_pct) > 0.5,
            "D2 NegControl unbarred telemetry includes bar pixels in numerator & denominator",
            tinfo.str());
    }

    // D2b: Denominator-only isolation (unsure pixels ONLY in active area -> barred=2.50% vs unbarred=1.5625%).
    {
        std::vector<uint16_t> tmpY, tmpUV;
        if (runBarCase(true, false, "", &tmpY, &tmpUV, &tel_active_only_bar, nullptr)
            && runBarCase(false, false, "", &tmpY, &tmpUV, &tel_active_only_unbar, nullptr)) {
            const double expect_bar = 100.0 * 512.0 / static_cast<double>(kW4 * (kH4 - 2u * static_cast<uint32_t>(kBarH4)));
            const double expect_unbar = 100.0 * 512.0 / static_cast<double>(kW4 * kH4);
            tc->Check(
                std::fabs(tel_active_only_bar.would_need_fallback_pct - expect_bar) < 1e-6
                && std::fabs(tel_active_only_unbar.would_need_fallback_pct - expect_unbar) < 1e-6
                && tel_active_only_bar.would_need_fallback_pct > tel_active_only_unbar.would_need_fallback_pct + 0.8,
                "D2b NegControl unbarred denominator dilutes active unsure percentage (2.50% vs 1.5625%)");
        }
    }

    // D1b (Rule-2 Letterbox-Only Chroma Check):
    // Letterbox-only bar_box4 = {0, 24, 256, 104} (x0==0, x1==W4, y0==24, y1==H4-24) with
    // part_pixel_luma = true, vx_half = +0.5 (fractional X shift), vy_half = +19.0 (large downward
    // motion so deep-interior dst y4=44 / yh=22 taps srcY=25 < y0+4=28 near top bar!):
    //   (a) Bar-free left/right edges (xh=1, xh=kW-2 at yh=32) MUST NOT be clobbered to integer cubic
    //       (exact 0 ULP match vs opt2_black_bar=false B-spline chroma, differing > 80 codes from raw 200!).
    //   (b) Deep-interior destination yh=22 (20 px below top bar, NOT near dst border!) whose source tap
    //       lands at srcY=25 (within 4 px of top bar) MUST be clamped cleanly (0 bleed vs poisoned bar),
    //       while opt2_black_bar=false negative control bleeds heavily (> 25 codes) from the poisoned bar!
    {
        HostFrameBuf lbSrc = makeBarredSource();
        // Paint distinct vivid chroma on bar-free left/right edge columns (xh=0 and xh=kW-1) in active rows.
        const uint32_t bar_hh = static_cast<uint32_t>(kBarH4) / 2u;
        for (uint32_t yh = bar_hh; yh < kH - bar_hh; ++yh) {
            const size_t iL = (static_cast<size_t>(yh) * kW + 0u) * 2u;
            const size_t iR = (static_cast<size_t>(yh) * kW + (kW - 1u)) * 2u;
            lbSrc.uv_msb[iL + 0u] = Code10ToMsb16(800u);
            lbSrc.uv_msb[iL + 1u] = Code10ToMsb16(200u);
            lbSrc.uv_msb[iR + 0u] = Code10ToMsb16(800u);
            lbSrc.uv_msb[iR + 1u] = Code10ToMsb16(200u);
        }

        auto runLetterboxCase = [&](bool opt2_on, std::vector<uint16_t>* outUV) -> bool {
            DjBaseSwitches sw = MakeL12Switches(true); // part_pixel_luma=true so B-spline vs cubic clobber is visible!
            sw.opt2_black_bar = opt2_on;
            sw.outline_pull = false;
            sw.bg_frame_agreement = false;
            const uint64_t sw_hash = ComputeSwitchHashS1ToS4(sw);

            DjBaseGpuPipeline pipe;
            std::string err;
            if (!pipe.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err)
                || !pipe.Configure(kW4, kH4, sw, &err)) {
                tc->Check(false, "D1b Letterbox pipeline init", err);
                return false;
            }
            if (!pipe.UploadSourceFrame(0, lbSrc.View(), &err)
                || !pipe.UploadSourceFrame(1, lbSrc.View(), &err)
                || !pipe.UploadCanonicalBarRef(bar_ref.View(), &err)) {
                tc->Check(false, "D1b Letterbox upload", err);
                return false;
            }
            SyntheticFramePackData pk = MakeUniformPackData(kW4, kH4, 0.5f, 19.0f, -0.5f, -19.0f, 0.5f, 19.0f, -0.5f, -19.0f);
            if (!LoadSyntheticPackIntoPipeline(&pipe, 0, 0, kW4, kH4, sw_hash, DjPackStage::Final, pk, &err)
                || !LoadSyntheticPackIntoPipeline(&pipe, 1, 1, kW4, kH4, sw_hash, DjPackStage::Final, pk, &err)) {
                tc->Check(false, "D1b Letterbox load pack", err);
                return false;
            }
            StageAInputs sA{};
            sA.slot_A = 0; sA.slot_B = 1;
            sA.has_bar_box = opt2_on;
            sA.bar_box4 = kActiveBox; // {0, 24, 256, 104}: letterbox-only!
            StageBInputs sB{};
            sB.moment.s_eff = 0.5;
            sB.moment.avail_mask = 0x3u;
            sB.moment.active_frame_count = 2;
            sB.slot_A = 0; sB.slot_B = 1;
            sB.has_bar_box = opt2_on;
            sB.bar_box4 = kActiveBox;

            std::vector<uint16_t> outY;
            if (!pipe.RunStageA(sA, &err) || !pipe.RunStageB(sB, &err) || !pipe.ReadbackFrame(&outY, outUV, &err)) {
                tc->Check(false, "D1b Letterbox run/readback", err);
                return false;
            }
            return true;
        };

        std::vector<uint16_t> uv_lb_on, uv_lb_off;
        if (runLetterboxCase(true, &uv_lb_on) && runLetterboxCase(false, &uv_lb_off)) {
            // (a) Bar-free left/right edges at middle active row yh=32 (srcY=45, well clear of top/bottom bars):
            //     xh=1 (srcX=2 < 4) and xh=kW-1 (srcX=254 >= 252) MUST match opt2=false at 0 ULP!
            const uint32_t mid_yh = 32u;
            uint32_t edge_ulp_diff = 0u;
            for (uint32_t xh : { 0u, 1u, kW - 2u, kW - 1u }) {
                const size_t idx = (static_cast<size_t>(mid_yh) * kW + xh) * 2u;
                for (size_t c = 0; c < 2u; ++c) {
                    const uint32_t d = (uv_lb_on[idx + c] > uv_lb_off[idx + c])
                        ? (uv_lb_on[idx + c] - uv_lb_off[idx + c])
                        : (uv_lb_off[idx + c] - uv_lb_on[idx + c]);
                    edge_ulp_diff = std::max(edge_ulp_diff, d);
                }
            }
            // Confirm xh=1 genuinely carries subpixel B-spline blend (distinct from raw integer xh=1 U=200)!
            const double left_edge_u = Msb16ToCode10(uv_lb_on[(static_cast<size_t>(mid_yh) * kW + 1u) * 2u + 0u]);
            std::ostringstream linfo;
            linfo << std::fixed << std::setprecision(2)
                  << "edge_ulp_diff=" << edge_ulp_diff << " xh1_u=" << left_edge_u;
            tc->Check(
                edge_ulp_diff == 0u && std::fabs(left_edge_u - 200.0) > 60.0,
                "D1b Letterbox-only (x0=0,x1=W4) preserves bar-free left/right edge chroma (0 ULP, unclobbered)",
                linfo.str());

            // (b) Deep-interior destination row yh=22 (y4=44, 20 px below top bar!) whose source tap lands at
            //     srcY=25 (< y0+4=28): opt2=true clamps cleanly (<= 1.0 code from U=200, V=820), while
            //     opt2=false negative control bleeds from poisoned bar (yh=11, U=900, V=120)!
            const uint32_t deep_yh = 22u;
            double max_bleed_on = 0.0, max_bleed_off = 0.0;
            for (uint32_t xh = 16u; xh + 16u < kW; ++xh) {
                const size_t idx = (static_cast<size_t>(deep_yh) * kW + xh) * 2u;
                max_bleed_on = std::max(max_bleed_on, std::fabs(Msb16ToCode10(uv_lb_on[idx + 0u]) - 200.0));
                max_bleed_on = std::max(max_bleed_on, std::fabs(Msb16ToCode10(uv_lb_on[idx + 1u]) - 820.0));
                max_bleed_off = std::max(max_bleed_off, std::fabs(Msb16ToCode10(uv_lb_off[idx + 0u]) - 200.0));
                max_bleed_off = std::max(max_bleed_off, std::fabs(Msb16ToCode10(uv_lb_off[idx + 1u]) - 820.0));
            }
            std::ostringstream dinfo;
            dinfo << std::fixed << std::setprecision(2)
                  << "deep_yh22_bleed_opt2_on=" << max_bleed_on << " bleed_opt2_off=" << max_bleed_off;
            tc->Check(
                max_bleed_on <= 1.0,
                "D1b Deep-interior dst (y4=44) whose src tap (srcY=25) is within 4px of top bar clamps cleanly",
                dinfo.str());
            tc->Check(
                max_bleed_off > 25.0,
                "D1b NegControl opt2=false leaks poisoned bar chroma into deep-interior dst (y4=44)",
                dinfo.str());
        }
    }

    // D3: CornerLabel invariance — zero modification when empty, strictly bounded <=160x32 (luma) / <=80x16 (chroma)!
    {
        std::vector<uint16_t> y_labeled, uv_labeled, y_empty_again, uv_empty_again;
        if (runBarCase(true, true, "BEST", &y_labeled, &uv_labeled, nullptr, nullptr)
            && runBarCase(true, true, "", &y_empty_again, &uv_empty_again, nullptr, nullptr)) {
            tc->Check(
                y_empty_again == y_bar && uv_empty_again == uv_bar
                && tm_clean.pass_ms[static_cast<size_t>(GpuPassId::CornerLabelOverlay)] == 0.0,
                "D3 Empty corner_label produces 0 ULP unchanged output & 0.0 ms overlay pass");

            size_t diff_in_corner = 0u;
            size_t diff_outside_corner = 0u;
            for (uint32_t y4 = 0; y4 < kH4; ++y4) {
                for (uint32_t x4 = 0; x4 < kW4; ++x4) {
                    const size_t i = static_cast<size_t>(y4) * kW4 + x4;
                    if (y_labeled[i] != y_bar[i]) {
                        if (x4 < 160u && y4 < 32u) ++diff_in_corner;
                        else ++diff_outside_corner;
                    }
                }
            }
            size_t diff_uv_in_corner = 0u;
            size_t diff_uv_outside_corner = 0u;
            for (uint32_t yh = 0; yh < kH; ++yh) {
                for (uint32_t xh = 0; xh < kW; ++xh) {
                    const size_t i = (static_cast<size_t>(yh) * kW + xh) * 2u;
                    if (uv_labeled[i + 0u] != uv_bar[i + 0u] || uv_labeled[i + 1u] != uv_bar[i + 1u]) {
                        if (xh < 80u && yh < 16u) ++diff_uv_in_corner;
                        else ++diff_uv_outside_corner;
                    }
                }
            }
            tc->Check(
                diff_in_corner > 50u && diff_outside_corner == 0u
                && diff_uv_in_corner > 10u && diff_uv_outside_corner == 0u,
                "D3 NegControl non-empty corner_label modifies ONLY top-left <=160x32 luma & <=80x16 chroma box",
                "y_in=" + std::to_string(diff_in_corner) + " y_out=" + std::to_string(diff_outside_corner)
                + " uv_in=" + std::to_string(diff_uv_in_corner) + " uv_out=" + std::to_string(diff_uv_outside_corner));
        }
    }
}

// =============================================================================
// SUITE E — .djpack / .djpair Binary Contract, Fail-Closed Loader & Partial Repair
// =============================================================================
void RunSuiteE(const TestCli& cli, const TestGpuCtx& gpu, TestCounters* tc) {
    std::cout << "\n=== Suite E: .djpack/.djpair Binary Contract, Fail-Closed Loader & Partial Repair ===\n";

    constexpr uint32_t kW4 = 64u;
    constexpr uint32_t kH4 = 64u;
    constexpr uint32_t kW = kW4 / 2u;
    constexpr uint32_t kH = kH4 / 2u;
    const DjBaseSwitches sw = MakeL12Switches(false);
    const uint64_t valid_hash = ComputeSwitchHashS1ToS4(sw);

    auto makeValidFinalTensors = [&]() -> std::vector<SyntheticTensorSpec> {
        const SyntheticFramePackData d = MakeUniformPackData(kW4, kH4, 1.0f, 0.0f, -1.0f, 0.0f, 2.0f, 0.0f, -2.0f, 0.0f);
        return {
            MakeTensorSpec("fg_zone_un", DjDxgiFormat::kR8_UINT, kW, kH, DjSwitchDepMask::kStation3CutAll, d.fg_zone_un),
            MakeTensorSpec("wa_wb", DjDxgiFormat::kR32G32B32A32_FLOAT, kW, kH, DjSwitchDepMask::kStation2All, d.wa_wb),
            MakeTensorSpec("va_vb", DjDxgiFormat::kR32G32B32A32_FLOAT, kW, kH, DjSwitchDepMask::kStation2All, d.va_vb),
            MakeTensorSpec("T_mat", DjDxgiFormat::kR32_FLOAT, kW, kH, DjSwitchDepMask::kStation2All, d.t_mat),
            MakeTensorSpec("fg4_pre_pull", DjDxgiFormat::kR8_UINT, kW4, kH4, DjSwitchDepMask::kStation3CutAll, d.fg4_pre_pull),
            MakeTensorSpec("ma_mb", DjDxgiFormat::kR32G32B32A32_FLOAT, kW, kH, DjSwitchDepMask::kStation4All, d.ma_mb),
        };
    };

    // E1/E2: Valid .djpack round-trip + fail-closed negative controls.
    {
        const DjPackHeader base_hdr = MakeBasePackHeader(kW4, kH4, valid_hash, DjPackStage::Final);
        const auto valid_tensors = makeValidFinalTensors();
        const auto valid_bytes = SerializeDjPack(base_hdr, valid_tensors, true);

        TempFileGuard f_ok("valid.djpack");
        WriteBytesFile(f_ok.Path(), valid_bytes);
        LoadedDjPack loaded{};
        std::string err;
        tc->Check(LoadDjPackFile(f_ok.Path(), valid_hash, true, &loaded, &err), "E2 Valid .djpack loads cleanly", err);
        tc->Check(
            loaded.header.layer2_reserved[0] == 0u && loaded.header.layer2_reserved[1] == 0u
            && loaded.header.layer2_reserved[2] == 0u && loaded.header.layer2_reserved[3] == 0u,
            "E1 layer2_reserved[4] == 0");

        // Neg 1: Corrupt magic
        {
            auto bad = valid_bytes;
            bad[0] = 'X';
            TempFileGuard f("bad_magic.djpack");
            WriteBytesFile(f.Path(), bad);
            tc->Check(!LoadDjPackFile(f.Path(), valid_hash, true, &loaded, &err) && !err.empty(), "E2 NegControl rejects corrupt magic");
        }
        // Neg 2: Bad CRC-32 (1-bit flip in header without updating CRC)
        {
            auto bad = valid_bytes;
            bad[12] ^= 0x01u;
            TempFileGuard f("bad_crc.djpack");
            WriteBytesFile(f.Path(), bad);
            tc->Check(!LoadDjPackFile(f.Path(), valid_hash, true, &loaded, &err) && !err.empty(), "E2 NegControl rejects bad header CRC-32");
        }
        // Neg 3: Mismatched switch_hash_s1_s4
        {
            tc->Check(!LoadDjPackFile(f_ok.Path(), valid_hash ^ 1ULL, true, &loaded, &err) && !err.empty(),
                "E2 NegControl rejects mismatched switch_hash_s1_s4");
        }
        // Neg 4: Non-zero layer2_reserved[0] AND kReservedLayer2SeeThrough flag bit (with valid recomputed CRC!)
        {
            DjPackHeader h_res = base_hdr;
            h_res.layer2_reserved[0] = 1u;
            TempFileGuard f("bad_layer2_res.djpack");
            WriteBytesFile(f.Path(), SerializeDjPack(h_res, valid_tensors, true));
            tc->Check(!LoadDjPackFile(f.Path(), valid_hash, true, &loaded, &err) && !err.empty(),
                "E2 NegControl rejects non-zero layer2_reserved[0]");

            DjPackHeader h_res_flag = base_hdr;
            h_res_flag.flags |= DjPackFlags::kReservedLayer2SeeThrough;
            TempFileGuard f_flag("bad_layer2_flag.djpack");
            WriteBytesFile(f_flag.Path(), SerializeDjPack(h_res_flag, valid_tensors, true));
            tc->Check(!LoadDjPackFile(f_flag.Path(), valid_hash, true, &loaded, &err) && !err.empty(),
                "E2 NegControl rejects DjPackFlags::kReservedLayer2SeeThrough flag bit");
        }
        // Neg 5: Overlapping directory payload intervals (both 64-B aligned & valid CRC!)
        {
            auto bad = valid_bytes;
            DjPackTensorEntry ent0{}, ent1{};
            std::memcpy(&ent0, bad.data() + sizeof(DjPackHeader), sizeof(DjPackTensorEntry));
            std::memcpy(&ent1, bad.data() + sizeof(DjPackHeader) + sizeof(DjPackTensorEntry), sizeof(DjPackTensorEntry));
            ent1.byte_offset = ent0.byte_offset; // exact overlap on 64-B boundary!
            std::memcpy(bad.data() + sizeof(DjPackHeader) + sizeof(DjPackTensorEntry), &ent1, sizeof(DjPackTensorEntry));
            TempFileGuard f("bad_overlap.djpack");
            WriteBytesFile(f.Path(), bad);
            tc->Check(!LoadDjPackFile(f.Path(), valid_hash, true, &loaded, &err) && !err.empty(),
                "E2 NegControl rejects overlapping tensor payload intervals");
        }
        // Neg 6: Unaligned tensor payload offset (not 64-B aligned)
        {
            auto bad = valid_bytes;
            DjPackTensorEntry ent0{};
            std::memcpy(&ent0, bad.data() + sizeof(DjPackHeader), sizeof(DjPackTensorEntry));
            ent0.byte_offset += 16u;
            std::memcpy(bad.data() + sizeof(DjPackHeader), &ent0, sizeof(DjPackTensorEntry));
            TempFileGuard f("bad_align.djpack");
            WriteBytesFile(f.Path(), bad);
            tc->Check(!LoadDjPackFile(f.Path(), valid_hash, true, &loaded, &err) && !err.empty(),
                "E2 NegControl rejects non-64B-aligned tensor offset");
        }
        // Neg 7: Sub-12-bit / non-whitelisted DXGI format numeric code (28) in directory
        {
            auto bad = valid_bytes;
            DjPackTensorEntry ent0{};
            std::memcpy(&ent0, bad.data() + sizeof(DjPackHeader), sizeof(DjPackTensorEntry));
            ent0.dxgi_format = 28u;
            std::memcpy(bad.data() + sizeof(DjPackHeader), &ent0, sizeof(DjPackTensorEntry));
            TempFileGuard f("bad_fmt.djpack");
            WriteBytesFile(f.Path(), bad);
            tc->Check(!LoadDjPackFile(f.Path(), valid_hash, true, &loaded, &err) && !err.empty(),
                "E2 NegControl rejects non-whitelisted sub-12-bit DXGI format");
        }
        // Neg 8: Missing required tensors (ma_mb omitted on Final; fix_Y0 omitted with kHasFixBg; rep_flags omitted with kHasRepaired)
        {
            auto missing_ma = valid_tensors;
            missing_ma.pop_back(); // removes ma_mb
            TempFileGuard f1("missing_ma.djpack");
            WriteBytesFile(f1.Path(), SerializeDjPack(base_hdr, missing_ma, true));
            tc->Check(!LoadDjPackFile(f1.Path(), valid_hash, true, &loaded, &err),
                "E2 NegControl rejects missing required ma_mb on Final .djpack");

            DjPackHeader h_fix = base_hdr;
            h_fix.flags |= DjPackFlags::kHasFixBg;
            TempFileGuard f2("missing_fix.djpack");
            WriteBytesFile(f2.Path(), SerializeDjPack(h_fix, valid_tensors, true));
            tc->Check(!LoadDjPackFile(f2.Path(), valid_hash, true, &loaded, &err),
                "E2 NegControl rejects missing fix_Y0/fix_C0 when kHasFixBg is set");

            DjPackHeader h_rep = base_hdr;
            h_rep.flags |= DjPackFlags::kHasRepaired;
            TempFileGuard f3("missing_rep.djpack");
            WriteBytesFile(f3.Path(), SerializeDjPack(h_rep, valid_tensors, true));
            tc->Check(!LoadDjPackFile(f3.Path(), valid_hash, true, &loaded, &err),
                "E2 NegControl rejects missing rep_a_v/rep_b_v/rep_flags when kHasRepaired is set");
        }
    }

    // Valid & invalid .djpair sidecar tests.
    {
        DjPairHeader ph{};
        std::memcpy(ph.magic, kDjPairMagic, sizeof(kDjPairMagic));
        ph.version = kDjPairVersion;
        ph.pair_k = 2;
        ph.s_milli = 400;
        ph.water_mode = static_cast<uint32_t>(DjPairWaterMode::BaseF);
        ph.W4 = kW4; ph.H4 = kH4; ph.W = kW; ph.H = kH;
        ph.switch_hash_s1_s4 = valid_hash;
        ph.flags = DjPairFlags::kHasWaterUnsure | DjPairFlags::kHasIdxF;

        std::vector<uint16_t> of_u16(static_cast<size_t>(kW4) * kH4, Code10ToMsb16(512u));
        std::vector<uint16_t> cf_u16(static_cast<size_t>(kW) * kH * 2u, Code10ToMsb16(512u));
        std::vector<uint8_t> frf_u8(static_cast<size_t>(kW4) * kH4, 0u);
        std::vector<uint32_t> idxf_u32(static_cast<size_t>(kW4) * kH4, 0u);
        std::vector<SyntheticTensorSpec> pt = {
            MakeTensorSpec("O_F", DjDxgiFormat::kR16_UNORM, kW4, kH4, DjSwitchDepMask::kStation3WaterAll, of_u16),
            MakeTensorSpec("C_F", DjDxgiFormat::kR16G16_UNORM, kW, kH, DjSwitchDepMask::kStation3WaterAll, cf_u16),
            MakeTensorSpec("fr_F", DjDxgiFormat::kR8_UINT, kW4, kH4, DjSwitchDepMask::kStation3WaterAll, frf_u8),
            MakeTensorSpec("idx_F", DjDxgiFormat::kR32_UINT, kW4, kH4, DjSwitchDepMask::kStation3WaterAll, idxf_u32),
        };
        const auto valid_pair = SerializeDjPair(ph, pt, true);
        TempFileGuard fp("valid.djpair");
        WriteBytesFile(fp.Path(), valid_pair);
        LoadedDjPair lp{};
        std::string err;
        tc->Check(LoadDjPairFile(fp.Path(), valid_hash, true, &lp, &err), "E2 Valid .djpair loads cleanly", err);
        tc->Check(!LoadDjPairFile(fp.Path(), valid_hash ^ 7ULL, true, &lp, &err), "E2 NegControl .djpair rejects hash mismatch");

        auto bad_pair = valid_pair;
        bad_pair[0] = 'Z';
        TempFileGuard fp_bad("bad_magic.djpair");
        WriteBytesFile(fp_bad.Path(), bad_pair);
        tc->Check(!LoadDjPairFile(fp_bad.Path(), valid_hash, true, &lp, &err), "E2 NegControl .djpair rejects corrupt magic");

        std::vector<SyntheticTensorSpec> pt_missing = { pt[1], pt[2] }; // O_F omitted
        TempFileGuard fp_miss("missing_of.djpair");
        WriteBytesFile(fp_miss.Path(), SerializeDjPair(ph, pt_missing, true));
        tc->Check(!LoadDjPairFile(fp_miss.Path(), valid_hash, true, &lp, &err), "E2 NegControl .djpair rejects missing O_F");

        // Advisory: .djpair fail-closed checks for bad CRC-32, non-64B alignment, and overlapping intervals!
        {
            auto bad_crc = valid_pair;
            bad_crc[12] ^= 0x01u;
            TempFileGuard fp_crc("bad_crc.djpair");
            WriteBytesFile(fp_crc.Path(), bad_crc);
            tc->Check(!LoadDjPairFile(fp_crc.Path(), valid_hash, true, &lp, &err) && !err.empty(),
                "E2 NegControl .djpair rejects bad header CRC-32");

            auto bad_align = valid_pair;
            DjPackTensorEntry pe0{};
            std::memcpy(&pe0, bad_align.data() + sizeof(DjPairHeader), sizeof(DjPackTensorEntry));
            pe0.byte_offset += 16u;
            std::memcpy(bad_align.data() + sizeof(DjPairHeader), &pe0, sizeof(DjPackTensorEntry));
            TempFileGuard fp_align("bad_align.djpair");
            WriteBytesFile(fp_align.Path(), bad_align);
            tc->Check(!LoadDjPairFile(fp_align.Path(), valid_hash, true, &lp, &err) && !err.empty(),
                "E2 NegControl .djpair rejects non-64B-aligned tensor offset");

            auto bad_ov = valid_pair;
            DjPackTensorEntry pe_a{}, pe_b{};
            std::memcpy(&pe_a, bad_ov.data() + sizeof(DjPairHeader), sizeof(DjPackTensorEntry));
            std::memcpy(&pe_b, bad_ov.data() + sizeof(DjPairHeader) + sizeof(DjPackTensorEntry), sizeof(DjPackTensorEntry));
            pe_b.byte_offset = pe_a.byte_offset;
            std::memcpy(bad_ov.data() + sizeof(DjPairHeader) + sizeof(DjPackTensorEntry), &pe_b, sizeof(DjPackTensorEntry));
            TempFileGuard fp_ov("bad_overlap.djpair");
            WriteBytesFile(fp_ov.Path(), bad_ov);
            tc->Check(!LoadDjPairFile(fp_ov.Path(), valid_hash, true, &lp, &err) && !err.empty(),
                "E2 NegControl .djpair rejects overlapping tensor payload intervals");
        }
    }

    if (cli.cpu_only) {
        return;
    }

    // E3: Partial-Repair Round-Trip (kHasRepairedA only vs kHasRepairedB only) on real D3D11 pipeline!
    // Proves unrepaired side keeps calm() ((+3, 0) for ba, (-3, 0) for bb) instead of zeroing out,
    // while repaired side switches to rep_a_v=(+7, 0) or rep_b_v=(-7, 0)!
    {
        constexpr uint32_t kRW4 = 128u;
        constexpr uint32_t kRH4 = 128u;
        constexpr uint32_t kRW = kRW4 / 2u;
        constexpr uint32_t kRH = kRH4 / 2u;

        auto probePartialRepair = [&](uint32_t rep_ext_flag, bool probe_side_b, double* out_peak_x) -> bool {
            DjBaseSwitches sw_r = MakeL12Switches(false);
            sw_r.motion_source = MotionSourceKind::Repaired;
            sw_r.bg_frame_agreement = false;
            sw_r.outline_pull = false;
            const uint64_t rhash = ComputeSwitchHashS1ToS4(sw_r);

            DjBaseGpuPipeline pipe;
            std::string err;
            if (!pipe.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err)
                || !pipe.Configure(kRW4, kRH4, sw_r, &err)) {
                tc->Check(false, "E3 PartialRepair pipeline init", err);
                return false;
            }

            HostFrameBuf fA = MakeSolidFrame(kRW4, kRH4, 64u, 512u, 512u);
            HostFrameBuf fB = MakeSolidFrame(kRW4, kRH4, 64u, 512u, 512u);
            HostFrameBuf fK = MakeSolidFrame(kRW4, kRH4, 64u, 512u, 512u);
            // Put crisp 1-px crosshair at (40, 64) in A (for probing ba) and at (64, 64) in K (for probing bb).
            DrawCrosshair1Px(&fA, 40, 64, 3, 940u);
            DrawCrosshair1Px(&fK, 64, 64, 3, 940u);

            if (!pipe.UploadSourceFrame(0, fA.View(), &err)
                || !pipe.UploadSourceFrame(1, fB.View(), &err)
                || !pipe.UploadSourceFrame(2, fK.View(), &err)) {
                tc->Check(false, "E3 PartialRepair UploadSourceFrame", err);
                return false;
            }

            // Pack A: camera wa=(1,0), wb=(-1,0); owner va=(3,0), vb=(-3,0) -> calm() gives ba=(3,0), bb=(-3,0)!
            // Repaired: if kHasRepairedA -> rep_a_v=(7,0), rep_b_v=(0,0) POISONED!
            //           if kHasRepairedB -> rep_a_v=(0,0) POISONED, rep_b_v=(-7,0)!
            SyntheticFramePackData pA = MakeUniformPackData(kRW4, kRH4, 1.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            const size_t n_half = static_cast<size_t>(kRW) * kRH;
            for (size_t i = 0; i < n_half; ++i) {
                pA.va_vb[i * 4u + 0u] = 3.0f;
                pA.va_vb[i * 4u + 2u] = -3.0f;
            }
            pA.has_repaired = true;
            pA.flags_ext = rep_ext_flag;
            pA.rep_a_v.assign(n_half * 2u, 0.0f);
            pA.rep_b_v.assign(n_half * 2u, 0.0f);
            pA.rep_flags.assign(n_half, RepFlagsBits::kThingIs0);
            const bool has_a = (rep_ext_flag & DjPackFlagsExt::kHasRepairedA) != 0u;
            const bool has_b = (rep_ext_flag & DjPackFlagsExt::kHasRepairedB) != 0u;
            for (size_t i = 0; i < n_half; ++i) {
                if (has_a) {
                    pA.rep_a_v[i * 2u + 0u] = 7.0f;
                    pA.rep_flags[i] |= RepFlagsBits::kOnA;
                }
                if (has_b) {
                    pA.rep_b_v[i * 2u + 0u] = -7.0f;
                    pA.rep_flags[i] |= RepFlagsBits::kOnB;
                }
            }
            // Note: When probing side B (via K lookup p2 = p0 + bb), we still want pA's zone=0 during A2
            // calm/fill, then we mark A and B occluded ONLY in B1? Even cleaner: keep zone=0 on A for A2,
            // and for probing side B set `kBitUn` on A and B while K has zone=0, un=0 -> CSBgAssemble picks
            // unoccluded K (VAL priority 1) over `un` A & B (LAST priority 2) while A2 calm() ignores `un`!
            SyntheticFramePackData pB = MakeUniformPackData(kRW4, kRH4, 1.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            SyntheticFramePackData pK = MakeUniformPackData(kRW4, kRH4, 1.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            if (probe_side_b) {
                std::fill(pA.fg_zone_un.begin(), pA.fg_zone_un.end(), FgZoneUnBits::kUn);
                std::fill(pB.fg_zone_un.begin(), pB.fg_zone_un.end(), FgZoneUnBits::kUn);
            } else {
                std::fill(pB.fg_zone_un.begin(), pB.fg_zone_un.end(), FgZoneUnBits::kZone);
            }

            if (!LoadSyntheticPackIntoPipeline(&pipe, 0, 0, kRW4, kRH4, rhash, DjPackStage::Final, pA, &err)
                || !LoadSyntheticPackIntoPipeline(&pipe, 1, 1, kRW4, kRH4, rhash, DjPackStage::Final, pB, &err)
                || !LoadSyntheticPackIntoPipeline(&pipe, 2, -1, kRW4, kRH4, rhash, DjPackStage::Round0, pK, &err)) {
                tc->Check(false, "E3 PartialRepair LoadPack", err);
                return false;
            }

            StageAInputs sA{};
            sA.slot_A = 0; sA.slot_B = 1; sA.slot_K = 2; sA.slot_N = -1;
            sA.has_repaired_A = true; // per-side gates default true -> .djpack flags_ext governs!
            StageBInputs sB{};
            sB.moment.s_eff = probe_side_b ? 0.0 : 0.5;
            sB.moment.mirrored = false;
            sB.moment.passthrough = false;
            sB.moment.avail_mask = probe_side_b ? 0x7u : 0x3u;
            sB.moment.active_frame_count = probe_side_b ? 3 : 2;
            sB.slot_A = 0; sB.slot_B = 1; sB.slot_K = 2; sB.slot_N = -1;

            std::vector<uint16_t> outY, outUV;
            if (!pipe.RunStageA(sA, &err) || !pipe.RunStageB(sB, &err) || !pipe.ReadbackFrame(&outY, &outUV, &err)) {
                tc->Check(false, "E3 PartialRepair Run/Readback", err);
                return false;
            }

            // Locate centroid of the single crosshair along row y=64 (window covers full horizontal range [20..108]).
            double cx = 0.0, cy = 0.0;
            if (!ComputeCrosshairCentroid(outY, kRW4, kRH4, 64.0, 64.0, 44, 64.0, &cx, &cy)) {
                return false;
            }
            *out_peak_x = cx;
            return true;
        };

        double x_ba_repA = 0.0, x_ba_repB = 0.0, x_bb_repA = 0.0, x_bb_repB = 0.0;
        const bool ok_all = probePartialRepair(DjPackFlagsExt::kHasRepairedA, false, &x_ba_repA)
            && probePartialRepair(DjPackFlagsExt::kHasRepairedB, false, &x_ba_repB)
            && probePartialRepair(DjPackFlagsExt::kHasRepairedA, true, &x_bb_repA)
            && probePartialRepair(DjPackFlagsExt::kHasRepairedB, true, &x_bb_repB);

        std::ostringstream ss;
        ss << std::fixed << std::setprecision(2)
           << "ba(repA)=" << x_ba_repA << " (want 47) | ba(repB_unrepaired_calm)=" << x_ba_repB << " (want 43, not 40) | "
           << "bb(repA_unrepaired_calm)=" << x_bb_repA << " (want 70, not 64) | bb(repB)=" << x_bb_repB << " (want 78)";
        tc->Check(
            ok_all
            && std::fabs(x_ba_repA - 47.0) < 0.1
            && std::fabs(x_ba_repB - 43.0) < 0.1
            && std::fabs(x_bb_repA - 70.0) < 0.1
            && std::fabs(x_bb_repB - 78.0) < 0.1,
            "E3 Partial-repair round-trip: unrepaired side keeps calm() instead of zeroing out",
            ss.str());
    }
}

// =============================================================================
// SUITE F — Access.hlsli Exchangeability & Disjoint/Timestamp Hygiene
// =============================================================================
std::string StripHlslComments(const std::string& src) {
    std::string out;
    out.reserve(src.size());
    bool in_line = false;
    bool in_block = false;
    for (size_t i = 0; i < src.size(); ++i) {
        if (in_line) {
            if (src[i] == '\n') {
                in_line = false;
                out.push_back('\n');
            }
            continue;
        }
        if (in_block) {
            if (src[i] == '*' && i + 1 < src.size() && src[i + 1] == '/') {
                in_block = false;
                ++i;
            } else if (src[i] == '\n') {
                out.push_back('\n');
            }
            continue;
        }
        if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '/') {
            in_line = true;
            ++i;
            continue;
        }
        if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '*') {
            in_block = true;
            ++i;
            continue;
        }
        out.push_back(src[i]);
    }
    return out;
}

std::vector<std::string> ScanForDirectAccessBypasses(const std::string& filename, const std::string& raw_hlsl) {
    const std::string code = StripHlslComments(raw_hlsl);
    // Forbidden direct SRV reads on ALL motion, prefilter, or rim backing textures outside Access.hlsli!
    const std::unordered_set<std::string> guarded_srvs = {
        "tBaBbA", "tBaBbB", "tMaMb", "tMaMbP", "tMaMbQ", "tWaWb", "tVaVb",
        "tRepV", "tRepVB",
        "tPreY0", "tPreY1", "tPreY2", "tPreY3", "tPreYA", "tPreYB",
        "tPreUV0", "tPreUV1", "tPreUV2", "tPreUV3", "tPreUVA", "tPreUVB",
        "tWoY0", "tWoC0", "tWoFrIdx", "tFixY0", "tFixC0",
        "tAlphaA", "tShownAlphaA", "tFgBounds", "tGMap", "tHalfMasks",
        "anchorMotionTex", "nextMotionTex", "preY", "preUV", "targetPreY", "targetPreUV"
    };
    const std::unordered_set<std::string> direct_methods = {
        "Load", "Sample", "SampleLevel", "SampleGrad", "SampleBias",
        "SampleCmp", "SampleCmpLevelZero",
        "Gather", "GatherRed", "GatherGreen", "GatherBlue", "GatherAlpha"
    };

    auto isIdentStart = [](unsigned char c) { return std::isalpha(c) != 0 || c == '_'; };
    auto isIdentChar = [](unsigned char c) { return std::isalnum(c) != 0 || c == '_'; };

    std::vector<std::string> hits;
    const size_t n = code.size();
    int line_no = 1;
    size_t i = 0;

    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(code[i]);
        if (c == '\n') {
            ++line_no;
            ++i;
            continue;
        }
        if (isIdentStart(c)) {
            const size_t start = i;
            const int ident_line = line_no;
            while (i < n && isIdentChar(static_cast<unsigned char>(code[i]))) {
                ++i;
            }
            const std::string ident = code.substr(start, i - start);
            if (guarded_srvs.find(ident) != guarded_srvs.end()) {
                // Whitespace/newline-tolerant lookahead for `.Op(` or `[`.
                size_t j = i;
                while (j < n && std::isspace(static_cast<unsigned char>(code[j]))) {
                    ++j;
                }
                if (j < n && code[j] == '[') {
                    hits.push_back(filename + ":" + std::to_string(ident_line)
                        + " bypasses Access.hlsli via " + ident + "[");
                } else if (j < n && code[j] == '.') {
                    ++j;
                    while (j < n && std::isspace(static_cast<unsigned char>(code[j]))) {
                        ++j;
                    }
                    const size_t op_start = j;
                    while (j < n && isIdentChar(static_cast<unsigned char>(code[j]))) {
                        ++j;
                    }
                    const std::string op = code.substr(op_start, j - op_start);
                    while (j < n && std::isspace(static_cast<unsigned char>(code[j]))) {
                        ++j;
                    }
                    if (direct_methods.find(op) != direct_methods.end() && j < n && code[j] == '(') {
                        hits.push_back(filename + ":" + std::to_string(ident_line)
                            + " bypasses Access.hlsli via " + ident + "." + op + "(");
                    }
                }
            }
            continue;
        }
        ++i;
    }
    return hits;
}

void RunSuiteF(const TestCli& cli, const TestGpuCtx* gpu_opt, TestCounters* tc) {
    std::cout << "\n=== Suite F: Access.hlsli Exchangeability & Disjoint/Timestamp Hygiene ===\n";

    // F1: Static source audit of Station 5, 6, 7 shaders + Mandatory Negative Control!
    {
        const std::vector<std::string> st567_shaders = {
            "FrameFetchContract.hlsli",
            "Station5_BgMotion.hlsl",
            "Station5_BgFetch.hlsl",
            "Station6_CutPrep.hlsl",
            "Station6_Draw.hlsl",
            "Station7_LimitsTelemetry.hlsl",
        };
        for (const auto& sh : st567_shaders) {
            std::ifstream fh(cli.shader_dir + "\\" + sh);
            if (!fh) {
                tc->Check(false, "F1 Read shader " + sh, "file not found in " + cli.shader_dir);
                continue;
            }
            std::ostringstream ss;
            ss << fh.rdbuf();
            const std::string text = ss.str();
            const std::string stripped = StripHlslComments(text);

            tc->Check(stripped.find("#include \"Access.hlsli\"") != std::string::npos,
                "F1 " + sh + " includes Access.hlsli");
            const auto bypasses = ScanForDirectAccessBypasses(sh, text);
            tc->Check(bypasses.empty(),
                "F1 " + sh + " has ZERO direct motion/prefilter/rim backing SRV bypasses",
                bypasses.empty() ? "" : bypasses.front());
        }

        // Verify Station 5 & 6 shaders genuinely route through Access.hlsli functions.
        auto fileContains = [&](const std::string& sh, const std::string& tok) -> bool {
            std::ifstream fh(cli.shader_dir + "\\" + sh);
            std::ostringstream ss;
            ss << fh.rdbuf();
            return StripHlslComments(ss.str()).find(tok) != std::string::npos;
        };
        tc->Check(fileContains("Station5_BgMotion.hlsl", "LoadCameraMotionHalf(")
            && fileContains("Station5_BgFetch.hlsl", "BackLookbackBg5(")
            && fileContains("Station5_BgFetch.hlsl", "LocateFramePlaceAt(")
            && fileContains("Station5_BgFetch.hlsl", "SampleFramePlaceLuma(")
            && fileContains("Station5_BgFetch.hlsl", "SampleFramePlaceChroma(")
            && fileContains("FrameFetchContract.hlsli", "BackLookbackBg5(")
            && fileContains("FrameFetchContract.hlsli", "BackLookbackThing5(")
            && fileContains("FrameFetchContract.hlsli", "SampleBgMotion(")
            && fileContains("FrameFetchContract.hlsli", "SamplePrefilterY(")
            && fileContains("FrameFetchContract.hlsli", "SamplePrefilterUV(")
            && fileContains("Station6_Draw.hlsl", "BackLookbackThing5(")
            && fileContains("Station6_Draw.hlsl", "LoadRimAlpha(")
            && fileContains("Station6_Draw.hlsl", "LoadRimWoYCode10("),
            "F1 Station 5/6 & FrameFetchContract shaders actively invoke Access.hlsli exchange accessors");

        // Mandatory In-Test Negative Controls: prove scanner catches single-line, multiline/whitespace,
        // .Gather*/.SampleGrad/.SampleBias/.SampleCmp*, guarded tFixY0/tFixC0/tRepV/tRepVB, AND
        // FrameFetchContract.hlsli parameter bypasses (anchorMotionTex/nextMotionTex/targetPreY/targetPreUV)!
        const std::string bad_motion = "float4 m = tBaBbA.Load(int3(0, 0, 0));\n";
        const std::string bad_prefilter = "float2 p = tPreY0.SampleLevel(sLinearClamp, uv, 0.0f);\n";
        const std::string bad_rim = "float a = tAlphaA.Load(int3(xy, 0));\n";
        const std::string bad_rim2 = "float g = tGMap[id.xy];\n";
        const std::string bad_multiline = "float2 p = tPreY0\n  .SampleLevel(sLinearClamp, uv, 0.0f);\n";
        const std::string bad_spaced = "float4 m = tBaBbA \n . \t Load (int3(0, 0, 0));\n";
        const std::string bad_gather = "float4 g = tPreUV0.GatherRed(sLinearClamp, uv);\n";
        const std::string bad_sgrad = "float2 s = tPreY1.SampleGrad(sLinearClamp, uv, ddx_v, ddy_v);\n";
        const std::string bad_sbias = "float2 s = tPreY2.SampleBias(sLinearClamp, uv, 0.0f);\n";
        const std::string bad_scmp = "float s = tPreY3.SampleCmpLevelZero(sCmp, uv, 0.5f);\n";
        const std::string bad_fix_rep = "float y = tFixY0.Load(int3(0,0,0)); float2 c = tFixC0.Gather(s, uv); float2 rv = tRepV.Load(p).xy; float2 rvb = tRepVB [id.xy].xy;\n";
        const std::string bad_fetch_contract = "float4 am = anchorMotionTex.Load(int3(0,0,0)); float4 nm = nextMotionTex[xy]; float2 py = targetPreY.SampleLevel(s, uv, 0.0f); float4 puv = targetPreUV.Gather(s, uv);\n";
        const std::string clean_comment_and_accessor =
            "// tPreY0.Load(0)\n/* tRepV.Load(p) anchorMotionTex.Load(0) */\nfloat y = SamplePrefilterY(tSrcY0, tPreY0, sLinearClamp, xy, p4, dim, true, true);\n";
        tc->Check(!ScanForDirectAccessBypasses("neg_motion.hlsl", bad_motion).empty()
            && !ScanForDirectAccessBypasses("neg_pre.hlsl", bad_prefilter).empty()
            && !ScanForDirectAccessBypasses("neg_rim.hlsl", bad_rim).empty()
            && !ScanForDirectAccessBypasses("neg_rim2.hlsl", bad_rim2).empty()
            && !ScanForDirectAccessBypasses("neg_multiline.hlsl", bad_multiline).empty()
            && !ScanForDirectAccessBypasses("neg_spaced.hlsl", bad_spaced).empty()
            && !ScanForDirectAccessBypasses("neg_gather.hlsl", bad_gather).empty()
            && !ScanForDirectAccessBypasses("neg_sgrad.hlsl", bad_sgrad).empty()
            && !ScanForDirectAccessBypasses("neg_sbias.hlsl", bad_sbias).empty()
            && !ScanForDirectAccessBypasses("neg_scmp.hlsl", bad_scmp).empty()
            && ScanForDirectAccessBypasses("neg_fix_rep.hlsl", bad_fix_rep).size() == 4u
            && ScanForDirectAccessBypasses("neg_fetch_contract.hlsli", bad_fetch_contract).size() == 4u
            && ScanForDirectAccessBypasses("pos_clean.hlsl", clean_comment_and_accessor).empty(),
            "F1 NegControl bypass scanner catches single/multiline/Gather/SampleGrad/tFix/tRepV/FrameFetchContract bypasses with zero false positives");
    }

    if (cli.cpu_only || !gpu_opt) {
        return;
    }

    // F2: Passthrough frame timing hygiene & disjoint_or_error preservation on real D3D11 pipeline!
    {
        constexpr uint32_t kW4 = 128u;
        constexpr uint32_t kH4 = 128u;
        DjBaseSwitches sw = MakeBestSwitches(true);
        sw.outline_pull = false;
        const uint64_t sw_hash = ComputeSwitchHashS1ToS4(sw);

        DjBaseGpuPipeline pipe;
        std::string err;
        if (!pipe.Initialize(gpu_opt->device.Get(), gpu_opt->ctx.Get(), cli.shader_dir, cli.prefer_warp, &err)
            || !pipe.Configure(kW4, kH4, sw, &err)) {
            tc->Check(false, "F2 Pipeline init/configure", err);
            return;
        }

        HostFrameBuf fA = MakeSolidFrame(kW4, kH4, 320u, 480u, 540u);
        DrawCrosshair1Px(&fA, 64, 64, 5, 900u);
        HostFrameBuf fB = MakeSolidFrame(kW4, kH4, 600u, 520u, 490u);
        if (!pipe.UploadSourceFrame(0, fA.View(), &err) || !pipe.UploadSourceFrame(1, fB.View(), &err)) {
            tc->Check(false, "F2 UploadSourceFrame", err);
            return;
        }
        SyntheticFramePackData pk = MakeUniformPackData(kW4, kH4, 2.0f, 0.0f, -2.0f, 0.0f, 2.0f, 0.0f, -2.0f, 0.0f);
        if (!LoadSyntheticPackIntoPipeline(&pipe, 0, 0, kW4, kH4, sw_hash, DjPackStage::Final, pk, &err)
            || !LoadSyntheticPackIntoPipeline(&pipe, 1, 1, kW4, kH4, sw_hash, DjPackStage::Final, pk, &err)) {
            tc->Check(false, "F2 UploadPack", err);
            return;
        }
        // Upload Station 2 cell camera AFTER LoadSyntheticPackIntoPipeline (matching Suite B) so
        // djPackWaWbValid is cleared and RunStageA genuinely executes A1_MotionIn (station_ms[2] > 0)
        // on Step 1 — proving both non-vacuous Station 2 timing and its exact zeroing on Steps 2 & 3!
        {
            const uint32_t kWC = (kW4 / 2u) / 4u;
            const uint32_t kHC = (kH4 / 2u) / 4u;
            std::vector<float> cam_cells(static_cast<size_t>(kWC) * kHC * 4u, 0.0f);
            for (size_t i = 0; i < static_cast<size_t>(kWC) * kHC; ++i) {
                cam_cells[i * 4u + 0u] = 2.0f;
                cam_cells[i * 4u + 1u] = 0.0f;
                cam_cells[i * 4u + 2u] = -2.0f;
                cam_cells[i * 4u + 3u] = 0.0f;
            }
            HostMotionCellInput cells{ nullptr, nullptr, cam_cells.data() };
            if (!pipe.UploadStation2Cells(0, cells, &err) || !pipe.UploadStation2Cells(1, cells, &err)) {
                tc->Check(false, "F2 UploadStation2Cells", err);
                return;
            }
        }

        // Step 1: Full Stage A + synthesized Stage B (populates A1..A4 and B1..B4).
        StageAInputs sA{};
        sA.slot_A = 0; sA.slot_B = 1;
        StageBInputs sB_synth{};
        sB_synth.moment.s_eff = 0.4;
        sB_synth.moment.mirrored = false;
        sB_synth.moment.passthrough = false;
        sB_synth.moment.avail_mask = 0x3u;
        sB_synth.moment.active_frame_count = 2;
        sB_synth.slot_A = 0; sB_synth.slot_B = 1;

        if (!pipe.RunStageA(sA, &err) || !pipe.RunStageB(sB_synth, &err)) {
            tc->Check(false, "F2 Synthesized frame run", err);
            return;
        }
        const StationTimingsMs tm_synth = pipe.GetStationTimingsMs();

        auto allFiniteNonNeg = [](const StationTimingsMs& tm) -> bool {
            if (!std::isfinite(tm.total_gpu_ms) || tm.total_gpu_ms < 0.0) return false;
            for (double v : tm.station_ms) {
                if (!std::isfinite(v) || v < 0.0) return false;
            }
            for (double v : tm.pass_ms) {
                if (!std::isfinite(v) || v < 0.0) return false;
            }
            return true;
        };
        tc->Check(allFiniteNonNeg(tm_synth), "F2 Synthesized timings finite & non-negative");
        tc->Check(tm_synth.pass_ms[static_cast<size_t>(GpuPassId::B0_PassthroughCopy)] == 0.0,
            "F2 Synthesized frame has B0_PassthroughCopy == 0.0 ms");
        // Non-vacuity guard (MUST-FIX #5): when GPU timestamp queries are not disjoint, prove
        // synthesized Stage A + Stage B actually recorded strictly positive durations so Step 2
        // zeroing assertions cannot pass vacuously on all-zero timestamps!
        if (!tm_synth.disjoint_or_error) {
            const double stage_b_ms = tm_synth.station_ms[5] + tm_synth.station_ms[6] + tm_synth.station_ms[7];
            const double a1_motion_ms = tm_synth.pass_ms[static_cast<size_t>(GpuPassId::A1_MotionIn)];
            const double stage_a_core_ms = tm_synth.pass_ms[static_cast<size_t>(GpuPassId::A2_BgMotionCalm)]
                + tm_synth.pass_ms[static_cast<size_t>(GpuPassId::A3_PrefilterLuma)]
                + tm_synth.pass_ms[static_cast<size_t>(GpuPassId::A4_RimPrep)];
            std::ostringstream tms;
            tms << std::fixed << std::setprecision(4)
                << "total=" << tm_synth.total_gpu_ms << " a1=" << a1_motion_ms
                << " st2=" << tm_synth.station_ms[2]
                << " stA_core=" << stage_a_core_ms << " stB_567=" << stage_b_ms;
            tc->Check(
                tm_synth.total_gpu_ms > 0.0
                && a1_motion_ms > 0.0
                && tm_synth.station_ms[2] > 0.0
                && stage_a_core_ms > 0.0
                && stage_b_ms > 0.0,
                "F2 Non-vacuity: non-disjoint synthesized frame records strictly positive Stage A (incl. A1_MotionIn) & Stage B GPU ms",
                tms.str());
        }

        // Step 2: Immediately run a Stage B PASSTHROUGH frame without resetting!
        // MUST zero A1..A5 and B1..B4 (zero leakage from prior synthesized frame!) and copy slot_A at 0 ULP.
        StageBInputs sB_pass = sB_synth;
        sB_pass.moment.s_eff = 0.0;
        sB_pass.moment.passthrough = true;
        std::vector<uint16_t> passY, passUV;
        if (!pipe.RunStageB(sB_pass, &err) || !pipe.ReadbackFrame(&passY, &passUV, &err)) {
            tc->Check(false, "F2 Passthrough frame run/readback", err);
            return;
        }
        const StationTimingsMs tm_pass = pipe.GetStationTimingsMs();

        bool all_non_b0_zero = true;
        for (size_t i = 0; i < static_cast<size_t>(GpuPassId::Count); ++i) {
            if (i == static_cast<size_t>(GpuPassId::B0_PassthroughCopy)) continue;
            if (tm_pass.pass_ms[i] != 0.0) {
                all_non_b0_zero = false;
            }
        }
        const double b0_ms = tm_pass.pass_ms[static_cast<size_t>(GpuPassId::B0_PassthroughCopy)];
        tc->Check(allFiniteNonNeg(tm_pass), "F2 Passthrough timings finite & non-negative");
        tc->Check(all_non_b0_zero, "F2 Passthrough frame zeros ALL A1..A5 & B1..B4 timings (zero prior-frame leakage)");
        tc->Check(
            std::fabs(tm_pass.station_ms[1] - b0_ms) <= 1e-9
            && tm_pass.station_ms[2] == 0.0 && tm_pass.station_ms[3] == 0.0
            && tm_pass.station_ms[4] == 0.0 && tm_pass.station_ms[5] == 0.0
            && tm_pass.station_ms[6] == 0.0 && tm_pass.station_ms[7] == 0.0
            && std::fabs(tm_pass.total_gpu_ms - b0_ms) <= 1e-9,
            "F2 Passthrough station_ms[1] == B0, station_ms[2..7] == 0, and total_gpu_ms == B0_PassthroughCopy");
        tc->Check(passY == fA.y_msb && passUV == fA.uv_msb,
            "F2 Passthrough B0_PassthroughCopy produces exact 0 ULP copy of slot_A");

        // If disjoint_or_error fired (e.g. under WARP or frequency step), recorded pass must be 0.0 cleanly.
        if (tm_pass.disjoint_or_error) {
            tc->Check(b0_ms == 0.0, "F2 Disjoint passthrough zeros B0 cleanly while preserving disjoint_or_error=true");
        }

        // Step 3: Second synthesized Stage B WITHOUT re-running Stage A (Stage A reuse).
        // MUST zero A1..A5 timings so stale Stage A durations are never double-counted!
        StageBInputs sB_reuse = sB_synth;
        sB_reuse.moment.s_eff = 0.2;
        if (!pipe.RunStageB(sB_reuse, &err)) {
            tc->Check(false, "F2 Stage-A-reused synthesized frame run", err);
            return;
        }
        const StationTimingsMs tm_reuse = pipe.GetStationTimingsMs();
        bool stage_a_zero = true;
        for (size_t i = static_cast<size_t>(GpuPassId::A1_MotionIn);
             i <= static_cast<size_t>(GpuPassId::A5_BlackBarUpdate); ++i) {
            if (tm_reuse.pass_ms[i] != 0.0) stage_a_zero = false;
        }
        tc->Check(
            stage_a_zero && tm_reuse.pass_ms[static_cast<size_t>(GpuPassId::B0_PassthroughCopy)] == 0.0,
            "F2 Stage-A-reused synthesized frame zeros A1..A5 & B0 timings");
    }
}

// =============================================================================
// SUITE G — Added 11:40 Shared FrameFetchContract (C++ & GPU End-to-End Proof)
// =============================================================================
static_assert(static_cast<uint32_t>(FrameFetchVisibility::Visible) == 0u, "FrameFetchVisibility::Visible must be 0");
static_assert(static_cast<uint32_t>(FrameFetchVisibility::Hidden) == 1u, "FrameFetchVisibility::Hidden must be 1");
static_assert(static_cast<uint32_t>(FrameFetchVisibility::Outside) == 2u, "FrameFetchVisibility::Outside must be 2");
static_assert(kFrameFetchThingBackground == 0u, "kFrameFetchThingBackground must be 0");
static_assert(FrameFetchActiveWindowSlot(10, 10) == 0, "k -> slot 0");
static_assert(FrameFetchActiveWindowSlot(11, 10) == 1, "k+1 -> slot 1");
static_assert(FrameFetchActiveWindowSlot(9, 10) == 2, "k-1 -> slot 2");
static_assert(FrameFetchActiveWindowSlot(12, 10) == 3, "k+2 -> slot 3");
static_assert(FrameFetchActiveWindowSlot(5, 10) == -1, "k-5 -> -1");
static_assert(FrameFetchActiveWindowSlot(110, 10) == -1, "k+100 -> -1");

void RunSuiteG(const TestCli& cli, const TestGpuCtx* gpu_opt, TestCounters* tc) {
    std::cout << "\n=== Suite G: Added 11:40 Shared FrameFetchContract ===\n";

    // G1: C++ Contract Types, Fail-Closed Defaults & Arbitrary Frame Mapping
    {
        const FrameFetchRequest def_req{};
        const FrameFetchResult def_res{};
        tc->Check(
            def_req.frame_idx == 0
            && def_req.anchor_frame_idx == 0
            && def_req.place_x4 == 0.0f
            && def_req.place_y4 == 0.0f
            && def_req.thing_id == kFrameFetchThingBackground
            && def_req.moment == 0.0f
            && def_req.part_pixel,
            "G1 FrameFetchRequest defaults match Added 11:40 contract (bg, part_pixel=true)");

        tc->Check(
            def_res.visibility == FrameFetchVisibility::Outside
            && def_res.trust == 0.0f
            && def_res.pos_x4 == 0.0f
            && def_res.pos_y4 == 0.0f
            && def_res.luma_unorm == 0.0f
            && def_res.chroma_u_unorm == 0.0f
            && def_res.chroma_v_unorm == 0.0f,
            "G1 FrameFetchResult defaults fail closed to Outside / trust=0.0");

        // Verify arbitrary anchor offsets (negative, zero, positive) for active {k-1, k, k+1, k+2}
        // AND arbitrary out-of-window frames {k-100, k-5, k-3, k-2, k+3, k+5, k+100} -> -1.
        const std::array<int32_t, 4> anchors = { -10, 0, 17, 1000 };
        bool map_ok = true;
        std::ostringstream map_err;
        for (int32_t k : anchors) {
            if (FrameFetchActiveWindowSlot(k, k) != 0
                || FrameFetchActiveWindowSlot(k + 1, k) != 1
                || FrameFetchActiveWindowSlot(k - 1, k) != 2
                || FrameFetchActiveWindowSlot(k + 2, k) != 3) {
                map_ok = false;
                map_err << "active mismatch at k=" << k << "; ";
            }
            const std::array<int32_t, 7> outside_deltas = { -100, -5, -3, -2, 3, 5, 100 };
            for (int32_t d : outside_deltas) {
                const int32_t got = FrameFetchActiveWindowSlot(k + d, k);
                if (got != -1) {
                    map_ok = false;
                    map_err << "outside mismatch at k=" << k << " d=" << d << " got=" << got << "; ";
                }
            }
        }
        tc->Check(map_ok,
            "G1 FrameFetchActiveWindowSlot maps {k,k+1,k-1,k+2}->{0,1,2,3} and arbitrary outside frames->-1",
            map_err.str());
    }

    if (cli.cpu_only || !gpu_opt) {
        return;
    }

    // G2: GPU FetchFramePlace End-to-End Contract Proof via CSTestFetchFramePlace
    {
        const TestGpuCtx& gpu = *gpu_opt;
        constexpr uint32_t kW4 = 128u;
        constexpr uint32_t kH4 = 128u;
        constexpr uint32_t kW = kW4 / 2u;
        constexpr uint32_t kH = kH4 / 2u;
        constexpr double kUnormToCode10 = 65535.0 / 64.0;
        constexpr int32_t kAnchorIdx = 10;
        constexpr float kMoment = 0.4f;

        // Distinct constant motion vectors in half-px units so every frame slot & thing branch
        // yields an unmistakable, non-integer sub-pixel shift and independently verifies which
        // motion texture/channel (.xy vs .zw, anchor vs next) is read.
        constexpr float kAnchorFwdX = 2.0f;   // anchor.xy -> delta=0 shift (-1.6, -1.6) full-px; delta=+1 (+2.4, +2.4)
        constexpr float kAnchorFwdY = 2.0f;
        constexpr float kAnchorBwdX = -2.5f;  // anchor.zw -> delta=-1 bg shift (-6.6, -4.6) full-px
        constexpr float kAnchorBwdY = -1.5f;
        constexpr float kNextFwdX = 1.5f;     // next.xy   -> delta=+2 bg shift (+5.4, +7.4) full-px
        constexpr float kNextFwdY = 2.5f;
        constexpr float kNextBwdX = -2.5f;    // next.zw   -> delta=+1 thing shift (+3.0, +1.8) full-px
        constexpr float kNextBwdY = -1.5f;

        ComPtr<ID3D11ComputeShader> cs_pre_yh, cs_pre_yv, cs_pre_ch, cs_pre_cv, cs_fetch;
        std::string err;
        const std::string pre_path = cli.shader_dir + "\\Station6_Prefilter.hlsl";
        const std::string test_path = cli.test_shader_dir + "\\test_adversarial_kernels.hlsl";
        if (!CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterLumaH", &cs_pre_yh, &err)
            || !CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterLumaV", &cs_pre_yv, &err)
            || !CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterChromaH", &cs_pre_ch, &err)
            || !CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterChromaV", &cs_pre_cv, &err)
            || !CompileTestCS(gpu.device.Get(), test_path, "CSTestFetchFramePlace", &cs_fetch, &err)) {
            tc->Check(false, "G2 Compile Station6_Prefilter + CSTestFetchFramePlace", err);
            return;
        }

        SimpleTex raw_y, scratch_y, pre_y, raw_uv, scratch_uv, pre_uv;
        SimpleTex anchor_mot, next_mot, mask_tex;
        SimpleTex out_pos_luma_trust, out_chroma_frac, out_meta;
        const bool ok_tex = CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R16_UNORM, false, &raw_y)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R32G32_FLOAT, true, &scratch_y)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R16G16_SNORM, true, &pre_y)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R16G16_UNORM, false, &raw_uv)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &scratch_uv)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R16G16B16A16_SNORM, true, &pre_uv)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &anchor_mot)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &next_mot)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R8_UINT, false, &mask_tex)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &out_pos_luma_trust)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &out_chroma_frac)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R32G32B32A32_UINT, true, &out_meta);
        if (!ok_tex) {
            tc->Check(false, "G2 CreateSimpleTex");
            return;
        }

        // Exact studio-range linear ramps (reproduced analytically by 2-copy cubic B-spline in interior):
        //   Y(x4, y4) = 128 + 4*x4 + 2*y4   in [128..890]
        //   U(xh, yh) = 128 + 8*xh + 4*yh   in [128..884]
        //   V(xh, yh) = 884 - 6*xh - 4*yh   in [254..884] (opposing slope catches U/V swaps & sign flips)
        std::vector<uint16_t> y_ramp(static_cast<size_t>(kW4) * kH4);
        for (uint32_t y4 = 0; y4 < kH4; ++y4) {
            for (uint32_t x4 = 0; x4 < kW4; ++x4) {
                y_ramp[static_cast<size_t>(y4) * kW4 + x4] = Code10ToMsb16(128u + 4u * x4 + 2u * y4);
            }
        }
        std::vector<uint16_t> uv_ramp(static_cast<size_t>(kW) * kH * 2u);
        for (uint32_t yh = 0; yh < kH; ++yh) {
            for (uint32_t xh = 0; xh < kW; ++xh) {
                const size_t idx = (static_cast<size_t>(yh) * kW + xh) * 2u;
                uv_ramp[idx + 0u] = Code10ToMsb16(128u + 8u * xh + 4u * yh);
                uv_ramp[idx + 1u] = Code10ToMsb16(884u - 6u * xh - 4u * yh);
            }
        }
        gpu.ctx->UpdateSubresource(raw_y.tex.Get(), 0, nullptr, y_ramp.data(), kW4 * 2u, 0);
        gpu.ctx->UpdateSubresource(raw_uv.tex.Get(), 0, nullptr, uv_ramp.data(), kW * 4u, 0);

        // Build real production 2-copy B-spline prefilter textures via Station6_Prefilter.hlsl.
        {
            CbPrefilterTest cbp_y{ kW4, kH4, 0u, 0u };
            UploadCb(gpu, cbp_y);
            ID3D11ShaderResourceView* sYH[1] = { raw_y.srv.Get() };
            ID3D11UnorderedAccessView* uYH[1] = { scratch_y.uav.Get() };
            gpu.ctx->CSSetShader(cs_pre_yh.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(0, 1, sYH);
            gpu.ctx->CSSetUnorderedAccessViews(0, 1, uYH, nullptr);
            gpu.ctx->Dispatch((kW4 + 7u) / 8u, (kH4 + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());

            ID3D11ShaderResourceView* sYV[1] = { scratch_y.srv.Get() };
            ID3D11UnorderedAccessView* uYV[1] = { pre_y.uav.Get() };
            gpu.ctx->CSSetShader(cs_pre_yv.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(1, 1, sYV);
            gpu.ctx->CSSetUnorderedAccessViews(0, 1, uYV, nullptr);
            gpu.ctx->Dispatch((kW4 + 7u) / 8u, (kH4 + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());

            CbPrefilterTest cbp_c{ kW, kH, 0u, 0u };
            UploadCb(gpu, cbp_c);
            ID3D11ShaderResourceView* sCH[1] = { raw_uv.srv.Get() };
            ID3D11UnorderedAccessView* uCH[1] = { scratch_uv.uav.Get() };
            gpu.ctx->CSSetShader(cs_pre_ch.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(2, 1, sCH);
            gpu.ctx->CSSetUnorderedAccessViews(0, 1, uCH, nullptr);
            gpu.ctx->Dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());

            ID3D11ShaderResourceView* sCV[1] = { scratch_uv.srv.Get() };
            ID3D11UnorderedAccessView* uCV[1] = { pre_uv.uav.Get() };
            gpu.ctx->CSSetShader(cs_pre_cv.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(3, 1, sCV);
            gpu.ctx->CSSetUnorderedAccessViews(0, 1, uCV, nullptr);
            gpu.ctx->Dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());
        }

        // Upload uniform motion fields and 5-region half-res mask.
        std::vector<float> anchor_mot_data(static_cast<size_t>(kW) * kH * 4u);
        std::vector<float> next_mot_data(static_cast<size_t>(kW) * kH * 4u);
        for (size_t i = 0; i < static_cast<size_t>(kW) * kH; ++i) {
            anchor_mot_data[i * 4u + 0u] = kAnchorFwdX;
            anchor_mot_data[i * 4u + 1u] = kAnchorFwdY;
            anchor_mot_data[i * 4u + 2u] = kAnchorBwdX;
            anchor_mot_data[i * 4u + 3u] = kAnchorBwdY;
            next_mot_data[i * 4u + 0u] = kNextFwdX;
            next_mot_data[i * 4u + 1u] = kNextFwdY;
            next_mot_data[i * 4u + 2u] = kNextBwdX;
            next_mot_data[i * 4u + 3u] = kNextBwdY;
        }
        gpu.ctx->UpdateSubresource(anchor_mot.tex.Get(), 0, nullptr, anchor_mot_data.data(), kW * 16u, 0);
        gpu.ctx->UpdateSubresource(next_mot.tex.Get(), 0, nullptr, next_mot_data.data(), kW * 16u, 0);

        // 5 distinct half-res mask regions (4K spans in comments):
        //   R1 [0..31,  0..31] (4K [0..63,   0..63])  : 0 (clean bg; !fg)
        //   R2 [32..63, 0..31] (4K [64..127, 0..63])  : kUn (uncertain bg; !fg)
        //   R3 [0..21,  32..63](4K [0..43,   64..127]): kFg | kZone (clean fg; occluded bg)
        //   R4 [22..43, 32..63](4K [44..87,  64..127]): kFg | kZone | kUn | kUnk (uncertain fg; Zone>Un for bg)
        //   R5 [44..63, 32..63](4K [88..127, 64..127]): kZone | kUnk (!fg with Unk -> Hidden for both!)
        std::vector<uint8_t> mask_flags(static_cast<size_t>(kW) * kH, 0u);
        for (uint32_t yh = 0; yh < kH; ++yh) {
            for (uint32_t xh = 0; xh < kW; ++xh) {
                uint8_t bits = 0u;
                if (yh < 32u) {
                    bits = (xh < 32u) ? 0u : FgZoneUnBits::kUn;
                } else if (xh < 22u) {
                    bits = static_cast<uint8_t>(FgZoneUnBits::kFg | FgZoneUnBits::kZone);
                } else if (xh < 44u) {
                    bits = static_cast<uint8_t>(
                        FgZoneUnBits::kFg | FgZoneUnBits::kZone | FgZoneUnBits::kUn | FgZoneUnBits::kUnk);
                } else {
                    bits = static_cast<uint8_t>(FgZoneUnBits::kZone | FgZoneUnBits::kUnk);
                }
                mask_flags[static_cast<size_t>(yh) * kW + xh] = bits;
            }
        }
        gpu.ctx->UpdateSubresource(mask_tex.tex.Get(), 0, nullptr, mask_flags.data(), kW, 0);

        struct FetchReadback {
            std::vector<float> pos_luma_trust; // 4 floats/texel: (posX, posY, luma, trust)
            std::vector<float> chroma_frac;    // 4 floats/texel: (u, v, fracX, fracY)
            std::vector<uint32_t> meta;        // 4 uints/texel : (vis, wholeX, wholeY, asuint(winSlot))
        };

        auto dispatchFetch = [&](
            int32_t frame_idx,
            bool frame_avail,
            uint32_t thing_id,
            float moment,
            bool use_part_pixel,
            bool has_prefilter,
            FetchReadback* out_rb) -> bool {
            CbTestFetchFramePlace cb{};
            cb.W4 = kW4;
            cb.H4 = kH4;
            cb.W = kW;
            cb.H = kH;
            cb.FrameIdx = frame_idx;
            cb.AnchorIdx = kAnchorIdx;
            cb.FrameAvail = frame_avail ? 1u : 0u;
            cb.ThingId = thing_id;
            cb.Moment = moment;
            cb.UsePartPixel = use_part_pixel ? 1u : 0u;
            cb.HasPrefilter = has_prefilter ? 1u : 0u;
            UploadCbSlot(gpu, 1u, cb);

            ID3D11ShaderResourceView* srvs[9] = {
                nullptr,
                raw_y.srv.Get(),
                pre_y.srv.Get(),
                raw_uv.srv.Get(),
                pre_uv.srv.Get(),
                nullptr,
                anchor_mot.srv.Get(),
                next_mot.srv.Get(),
                mask_tex.srv.Get()
            };
            ID3D11SamplerState* samps[1] = { gpu.linear_clamp.Get() };
            ID3D11UnorderedAccessView* uavs[3] = {
                out_pos_luma_trust.uav.Get(),
                out_chroma_frac.uav.Get(),
                out_meta.uav.Get()
            };
            gpu.ctx->CSSetShader(cs_fetch.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(0, 9, srvs);
            gpu.ctx->CSSetSamplers(0, 1, samps);
            gpu.ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
            gpu.ctx->Dispatch((kW4 + 7u) / 8u, (kH4 + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());

            const bool ok0 = ReadbackSimpleTex(gpu, out_pos_luma_trust, 4u, &out_rb->pos_luma_trust);
            const bool ok1 = ReadbackSimpleTex(gpu, out_chroma_frac, 4u, &out_rb->chroma_frac);
            const bool ok2 = ReadbackSimpleTex(gpu, out_meta, 4u, &out_rb->meta);
            return ok0 && ok1 && ok2
                && out_rb->pos_luma_trust.size() == static_cast<size_t>(kW4) * kH4 * 4u
                && out_rb->chroma_frac.size() == static_cast<size_t>(kW4) * kH4 * 4u
                && out_rb->meta.size() == static_cast<size_t>(kW4) * kH4 * 4u;
        };

        auto expectedYCode = [](double pos4_x, double pos4_y) -> double {
            return 128.0 + 4.0 * (pos4_x - 0.5) + 2.0 * (pos4_y - 0.5);
        };
        auto expectedUCode = [](double pos4_x, double pos4_y) -> double {
            return 128.0 + 8.0 * ((pos4_x - 0.5) * 0.5) + 4.0 * ((pos4_y - 0.5) * 0.5);
        };
        auto expectedVCode = [](double pos4_x, double pos4_y) -> double {
            return 884.0 - 6.0 * ((pos4_x - 0.5) * 0.5) - 4.0 * ((pos4_y - 0.5) * 0.5);
        };

        // 16-bit SNORM prefilter quantization bound: 10.0 / 32767 * (65535/64) ~= 0.3125 10-bit codes;
        // allow 0.45 10-bit code ceiling (derived from 1 SNORM LSB + FP32 linear filter rounding).
        constexpr double kPartPxRampTolCodes = 0.45;

        auto verifySample = [&](
            const FetchReadback& rb,
            uint32_t x4,
            uint32_t y4,
            double exp_pos_x,
            double exp_pos_y,
            FrameFetchVisibility exp_vis,
            double exp_trust,
            int32_t exp_slot,
            bool check_part_px_ramp,
            const std::string& label) {
            const size_t i4 = (static_cast<size_t>(y4) * kW4 + x4) * 4u;
            const double got_px = rb.pos_luma_trust[i4 + 0u];
            const double got_py = rb.pos_luma_trust[i4 + 1u];
            const double got_y = rb.pos_luma_trust[i4 + 2u] * kUnormToCode10;
            const double got_trust = rb.pos_luma_trust[i4 + 3u];
            const double got_u = rb.chroma_frac[i4 + 0u] * kUnormToCode10;
            const double got_v = rb.chroma_frac[i4 + 1u] * kUnormToCode10;
            const double got_fx = rb.chroma_frac[i4 + 2u];
            const double got_fy = rb.chroma_frac[i4 + 3u];
            const uint32_t got_vis = rb.meta[i4 + 0u];
            const uint32_t got_wx = rb.meta[i4 + 1u];
            const uint32_t got_wy = rb.meta[i4 + 2u];
            const int32_t got_slot = static_cast<int32_t>(rb.meta[i4 + 3u]);

            const bool pos_ok = std::fabs(got_px - exp_pos_x) < 1e-4 && std::fabs(got_py - exp_pos_y) < 1e-4;
            const bool vis_ok = (got_vis == static_cast<uint32_t>(exp_vis));
            const bool trust_ok = std::fabs(got_trust - exp_trust) < 1e-6;
            const bool slot_ok = (got_slot == exp_slot);

            bool wf_ok = true;
            if (exp_vis != FrameFetchVisibility::Outside) {
                const uint32_t exp_wx = static_cast<uint32_t>(std::floor(exp_pos_x));
                const uint32_t exp_wy = static_cast<uint32_t>(std::floor(exp_pos_y));
                const double exp_fx = exp_pos_x - static_cast<double>(exp_wx);
                const double exp_fy = exp_pos_y - static_cast<double>(exp_wy);
                wf_ok = (got_wx == exp_wx && got_wy == exp_wy
                    && std::fabs(got_fx - exp_fx) < 1e-4 && std::fabs(got_fy - exp_fy) < 1e-4);
            }

            bool pix_ok = true;
            std::ostringstream ss;
            ss << std::fixed << std::setprecision(4)
               << "xy=(" << x4 << "," << y4 << ") pos=(" << got_px << "," << got_py
               << ") want=(" << exp_pos_x << "," << exp_pos_y << ") whole=(" << got_wx << "," << got_wy
               << ") frac=(" << got_fx << "," << got_fy << ") vis=" << got_vis
               << " trust=" << got_trust << " slot=" << got_slot;

            if (exp_vis == FrameFetchVisibility::Outside) {
                pix_ok = (rb.pos_luma_trust[i4 + 2u] == 0.0f
                    && rb.chroma_frac[i4 + 0u] == 0.0f
                    && rb.chroma_frac[i4 + 1u] == 0.0f);
                ss << " oob_yuv=(" << got_y << "," << got_u << "," << got_v << ")";
            } else if (check_part_px_ramp) {
                const double wy = expectedYCode(exp_pos_x, exp_pos_y);
                const double wu = expectedUCode(exp_pos_x, exp_pos_y);
                const double wv = expectedVCode(exp_pos_x, exp_pos_y);
                const double ey = std::fabs(got_y - wy);
                const double eu = std::fabs(got_u - wu);
                const double ev = std::fabs(got_v - wv);
                pix_ok = (ey <= kPartPxRampTolCodes && eu <= kPartPxRampTolCodes && ev <= kPartPxRampTolCodes);
                ss << " Y=" << got_y << "(w=" << wy << ",e=" << ey << ")"
                   << " U=" << got_u << "(w=" << wu << ",e=" << eu << ")"
                   << " V=" << got_v << "(w=" << wv << ",e=" << ev << ")";
            }

            tc->Check(pos_ok && wf_ok && vis_ok && trust_ok && slot_ok && pix_ok, label, ss.str());
        };

        // G2a: thingId == 0 (bg) on anchor frame k (delta=0, shift = (-1.6, -1.6) full-px)
        //      covering ALL 4 states (clean, kBitUn, kBitZone / kBitZone|kBitUn, and OOB border)
        //      on BOTH even AND odd 4K pixel coordinates!
        FetchReadback rb_bg_k_part{};
        const bool ok_bg_k_part = dispatchFetch(kAnchorIdx, true, kFrameFetchThingBackground, kMoment, true, true, &rb_bg_k_part);
        tc->Check(ok_bg_k_part, "G2a Dispatch & ReadbackSimpleTex (bg, frame k, part-pixel)");
        if (ok_bg_k_part) {
            const double dx = -2.0 * static_cast<double>(kMoment) * static_cast<double>(kAnchorFwdX); // -1.6
            const double dy = -2.0 * static_cast<double>(kMoment) * static_cast<double>(kAnchorFwdY); // -1.6
            verifySample(rb_bg_k_part, 32u, 32u, 32.5 + dx, 32.5 + dy, FrameFetchVisibility::Visible, 1.0, 0, true,
                "G2a bg k clean visible even (32,32): exact pos4K + part-px Y/UV");
            verifySample(rb_bg_k_part, 33u, 33u, 33.5 + dx, 33.5 + dy, FrameFetchVisibility::Visible, 1.0, 0, true,
                "G2a bg k clean visible odd (33,33): exact pos4K + odd-px part-px Y/UV");
            verifySample(rb_bg_k_part, 96u, 32u, 96.5 + dx, 32.5 + dy, FrameFetchVisibility::Visible, 0.5, 0, true,
                "G2a bg k uncertain (kBitUn) even (96,32): Visible + trust=0.5");
            verifySample(rb_bg_k_part, 97u, 33u, 97.5 + dx, 33.5 + dy, FrameFetchVisibility::Visible, 0.5, 0, true,
                "G2a bg k uncertain (kBitUn) odd (97,33): Visible + trust=0.5");
            verifySample(rb_bg_k_part, 26u, 92u, 26.5 + dx, 92.5 + dy, FrameFetchVisibility::Hidden, 0.0, 0, false,
                "G2a bg k occluded (kBitZone) (26,92): Hidden + trust=0.0");
            verifySample(rb_bg_k_part, 66u, 92u, 66.5 + dx, 92.5 + dy, FrameFetchVisibility::Hidden, 0.0, 0, false,
                "G2a bg k Zone|Un precedence (66,92): Hidden + trust=0.0");
            verifySample(rb_bg_k_part, 0u, 32u, 0.5 + dx, 32.5 + dy, FrameFetchVisibility::Outside, 0.0, 0, false,
                "G2a bg k left-border OOB (0,32): Outside + trust=0.0");
            verifySample(rb_bg_k_part, 32u, 0u, 32.5 + dx, 0.5 + dy, FrameFetchVisibility::Outside, 0.0, 0, false,
                "G2a bg k top-border OOB (32,0): Outside + trust=0.0");
        }

        // G2b: Mandatory In-Test Negative Control — Whole-Pixel Rounding (usePartPixel=false)
        //      on the EXACT SAME inputs + odd-pixel whole-px chroma alignment proof!
        FetchReadback rb_bg_k_whole{};
        const bool ok_bg_k_whole = dispatchFetch(kAnchorIdx, true, kFrameFetchThingBackground, kMoment, false, true, &rb_bg_k_whole);
        tc->Check(ok_bg_k_whole, "G2b Dispatch & ReadbackSimpleTex (bg, frame k, whole-pixel neg control)");
        if (ok_bg_k_whole) {
            const double dx = -1.6;
            const double dy = -1.6;
            for (const std::pair<uint32_t, uint32_t>& pt : std::array<std::pair<uint32_t, uint32_t>, 2>{ { { 32u, 32u }, { 33u, 33u } } }) {
                const uint32_t x4 = pt.first;
                const uint32_t y4 = pt.second;
                const size_t i4 = (static_cast<size_t>(y4) * kW4 + x4) * 4u;
                const double true_px = static_cast<double>(x4) + 0.5 + dx;
                const double true_py = static_cast<double>(y4) + 0.5 + dy;
                const double got_y = rb_bg_k_whole.pos_luma_trust[i4 + 2u] * kUnormToCode10;
                const double got_u = rb_bg_k_whole.chroma_frac[i4 + 0u] * kUnormToCode10;
                const double got_v = rb_bg_k_whole.chroma_frac[i4 + 1u] * kUnormToCode10;

                const double err_y = std::fabs(got_y - expectedYCode(true_px, true_py));
                const double err_u = std::fabs(got_u - expectedUCode(true_px, true_py));
                const double err_v = std::fabs(got_v - expectedVCode(true_px, true_py));

                // Also verify exact whole-pixel integer landing (floor(true_px) = x4-2) on Y and
                // exact odd-pixel half-sample cubic chroma landing (wholeXY4 * 0.5, NOT mis-aligned even!).
                const int32_t wxy_x = static_cast<int32_t>(std::floor(true_px));
                const int32_t wxy_y = static_cast<int32_t>(std::floor(true_py));
                const double exp_whole_u = expectedUCode(static_cast<double>(wxy_x) + 0.5, static_cast<double>(wxy_y) + 0.5);
                const double exp_whole_v = expectedVCode(static_cast<double>(wxy_x) + 0.5, static_cast<double>(wxy_y) + 0.5);
                const double align_err_u = std::fabs(got_u - exp_whole_u);
                const double align_err_v = std::fabs(got_v - exp_whole_v);

                std::ostringstream ss;
                ss << std::fixed << std::setprecision(4)
                   << "xy=(" << x4 << "," << y4 << ") whole_err(Y,U,V)=(" << err_y << "," << err_u << "," << err_v
                   << ") odd_align_err(U,V)=(" << align_err_u << "," << align_err_v << ")";
                tc->Check(
                    err_y >= 2.0 && err_u >= 2.0 && err_v >= 1.8,
                    std::string("G2b NegControl whole-pixel rounding FAILS sub-pixel ramp accuracy at (")
                        + std::to_string(x4) + "," + std::to_string(y4) + ")",
                    ss.str());
                tc->Check(
                    align_err_u < 0.05 && align_err_v < 0.05,
                    std::string("G2b Whole-pixel chroma alignment exact (incl. odd-px half-sample) at (")
                        + std::to_string(x4) + "," + std::to_string(y4) + ")",
                    ss.str());
            }
        }

        // G2c: thingId == 0 (bg) across the remaining 3 active window slots {k+1, k-1, k+2}
        //      verifying exact motion-chain projection, sub-pixel Y/UV, OOB border, and HLSL slot ID.
        struct BgWindowCase {
            const char* name;
            int32_t frame_idx;
            int32_t exp_slot;
            double dx4;
            double dy4;
            uint32_t oob_x;
            uint32_t oob_y;
        };
        const std::array<BgWindowCase, 3> bg_win_cases = {{
            { "k+1", kAnchorIdx + 1, 1,
              2.0 * (1.0 - kMoment) * kAnchorFwdX,
              2.0 * (1.0 - kMoment) * kAnchorFwdY,
              kW4 - 1u, 32u },
            { "k-1", kAnchorIdx - 1, 2,
              -2.0 * kMoment * kAnchorFwdX + 2.0 * kAnchorBwdX,
              -2.0 * kMoment * kAnchorFwdY + 2.0 * kAnchorBwdY,
              0u, 32u },
            { "k+2", kAnchorIdx + 2, 3,
              2.0 * (1.0 - kMoment) * kAnchorFwdX + 2.0 * kNextFwdX,
              2.0 * (1.0 - kMoment) * kAnchorFwdY + 2.0 * kNextFwdY,
              kW4 - 1u, 32u },
        }};
        for (const auto& c : bg_win_cases) {
            FetchReadback rb{};
            const bool ok = dispatchFetch(c.frame_idx, true, kFrameFetchThingBackground, kMoment, true, true, &rb);
            tc->Check(ok, std::string("G2c Dispatch & ReadbackSimpleTex (bg, ") + c.name + ")");
            if (!ok) continue;
            verifySample(rb, 32u, 32u, 32.5 + c.dx4, 32.5 + c.dy4, FrameFetchVisibility::Visible, 1.0, c.exp_slot, true,
                std::string("G2c bg ") + c.name + " clean visible even (32,32): exact pos4K + part-px Y/UV");
            verifySample(rb, 33u, 33u, 33.5 + c.dx4, 33.5 + c.dy4, FrameFetchVisibility::Visible, 1.0, c.exp_slot, true,
                std::string("G2c bg ") + c.name + " clean visible odd (33,33): exact pos4K + part-px Y/UV");
            verifySample(rb, c.oob_x, c.oob_y, static_cast<double>(c.oob_x) + 0.5 + c.dx4,
                static_cast<double>(c.oob_y) + 0.5 + c.dy4, FrameFetchVisibility::Outside, 0.0, c.exp_slot, false,
                std::string("G2c bg ") + c.name + " border OOB: Outside + trust=0.0");
        }

        // G2d: thingId == 1 (foreground/thing) on EXACT SAME mask regions for k (delta=0) & k+1 (delta=+1)
        //      verifying kBitFg clean -> Visible/1.0, kBitFg|kBitUnk -> Visible/0.5, !kBitFg -> Hidden/0.0,
        //      !kBitFg|kBitUnk -> Hidden/0.0, border -> Outside/0.0, and k+1 uses nextMotionTex.zw at (1-moment)!
        {
            FetchReadback rb_fg_k{}, rb_fg_k1{};
            const bool ok_k = dispatchFetch(kAnchorIdx, true, 1u, kMoment, true, true, &rb_fg_k);
            const bool ok_k1 = dispatchFetch(kAnchorIdx + 1, true, 1u, kMoment, true, true, &rb_fg_k1);
            tc->Check(ok_k && ok_k1, "G2d Dispatch & ReadbackSimpleTex (thingId=1, frames k & k+1)");
            if (ok_k) {
                const double dx = -2.0 * static_cast<double>(kMoment) * static_cast<double>(kAnchorFwdX);
                const double dy = -2.0 * static_cast<double>(kMoment) * static_cast<double>(kAnchorFwdY);
                verifySample(rb_fg_k, 26u, 92u, 26.5 + dx, 92.5 + dy, FrameFetchVisibility::Visible, 1.0, 0, true,
                    "G2d thingId=1 frame k clean fg (26,92): Visible + trust=1.0 + part-px Y/UV");
                verifySample(rb_fg_k, 27u, 93u, 27.5 + dx, 93.5 + dy, FrameFetchVisibility::Visible, 1.0, 0, true,
                    "G2d thingId=1 frame k clean fg odd (27,93): Visible + trust=1.0 + part-px Y/UV");
                verifySample(rb_fg_k, 66u, 92u, 66.5 + dx, 92.5 + dy, FrameFetchVisibility::Visible, 0.5, 0, true,
                    "G2d thingId=1 frame k uncertain fg (kBitFg|kBitUnk) (66,92): Visible + trust=0.5");
                verifySample(rb_fg_k, 32u, 32u, 32.5 + dx, 32.5 + dy, FrameFetchVisibility::Hidden, 0.0, 0, false,
                    "G2d thingId=1 frame k clean bg (!kBitFg) (32,32): Hidden + trust=0.0");
                verifySample(rb_fg_k, 96u, 32u, 96.5 + dx, 32.5 + dy, FrameFetchVisibility::Hidden, 0.0, 0, false,
                    "G2d thingId=1 frame k bg kBitUn (!kBitFg) (96,32): Hidden + trust=0.0");
                verifySample(rb_fg_k, 106u, 92u, 106.5 + dx, 92.5 + dy, FrameFetchVisibility::Hidden, 0.0, 0, false,
                    "G2d thingId=1 frame k !kBitFg|kBitUnk (106,92): Hidden + trust=0.0");
                verifySample(rb_fg_k, 0u, 92u, 0.5 + dx, 92.5 + dy, FrameFetchVisibility::Outside, 0.0, 0, false,
                    "G2d thingId=1 frame k left-border OOB (0,92): Outside + trust=0.0");
            }
            if (ok_k1) {
                const double dx1 = -2.0 * (1.0 - static_cast<double>(kMoment)) * static_cast<double>(kNextBwdX); // +3.0
                const double dy1 = -2.0 * (1.0 - static_cast<double>(kMoment)) * static_cast<double>(kNextBwdY); // +1.8
                verifySample(rb_fg_k1, 26u, 92u, 26.5 + dx1, 92.5 + dy1, FrameFetchVisibility::Visible, 1.0, 1, true,
                    "G2d thingId=1 frame k+1 clean fg (26,92): nextMotion.zw at (1-moment) + part-px Y/UV");
                verifySample(rb_fg_k1, 66u, 92u, 66.5 + dx1, 92.5 + dy1, FrameFetchVisibility::Visible, 0.5, 1, true,
                    "G2d thingId=1 frame k+1 uncertain fg (66,92): Visible + trust=0.5");
                verifySample(rb_fg_k1, 32u, 32u, 32.5 + dx1, 32.5 + dy1, FrameFetchVisibility::Hidden, 0.0, 1, false,
                    "G2d thingId=1 frame k+1 !kBitFg (32,32): Hidden + trust=0.0");
                verifySample(rb_fg_k1, kW4 - 1u, 92u, static_cast<double>(kW4 - 1u) + 0.5 + dx1, 92.5 + dy1,
                    FrameFetchVisibility::Outside, 0.0, 1, false,
                    "G2d thingId=1 frame k+1 right-border OOB (127,92): Outside + trust=0.0");
            }
        }

        // G2e: Arbitrary out-of-window frames (anchor+5, anchor-3, anchor-2, anchor+3), thingId=1 on
        //      {k-1, k+2}, AND frameAvailable=false -> ALL pixels cleanly return Outside / trust=0.0 / zero crash!
        struct OutsideCase {
            const char* name;
            int32_t frame_idx;
            bool frame_avail;
            uint32_t thing_id;
            int32_t exp_slot;
        };
        const std::array<OutsideCase, 10> outside_cases = {{
            { "bg frameIdx=anchor+5",       kAnchorIdx + 5, true,  0u, -1 },
            { "bg frameIdx=anchor-3",       kAnchorIdx - 3, true,  0u, -1 },
            { "bg frameIdx=anchor-2",       kAnchorIdx - 2, true,  0u, -1 },
            { "bg frameIdx=anchor+3",       kAnchorIdx + 3, true,  0u, -1 },
            { "bg frameAvailable=false",    kAnchorIdx,     false, 0u,  0 },
            { "thing frameIdx=anchor+5",    kAnchorIdx + 5, true,  1u, -1 },
            { "thing frameIdx=anchor-3",    kAnchorIdx - 3, true,  1u, -1 },
            { "thing frameIdx=anchor-1",    kAnchorIdx - 1, true,  1u,  2 },
            { "thing frameIdx=anchor+2",    kAnchorIdx + 2, true,  1u,  3 },
            { "thing frameAvailable=false", kAnchorIdx,     false, 1u,  0 },
        }};
        for (const auto& oc : outside_cases) {
            FetchReadback rb{};
            const bool ok = dispatchFetch(oc.frame_idx, oc.frame_avail, oc.thing_id, kMoment, true, true, &rb);
            tc->Check(ok, std::string("G2e Dispatch & ReadbackSimpleTex (") + oc.name + ")");
            if (!ok) continue;

            uint32_t bad_count = 0u;
            for (size_t px = 0; px < static_cast<size_t>(kW4) * kH4; ++px) {
                const size_t i4 = px * 4u;
                const bool ok_px = (rb.meta[i4 + 0u] == static_cast<uint32_t>(FrameFetchVisibility::Outside))
                    && (static_cast<int32_t>(rb.meta[i4 + 3u]) == oc.exp_slot)
                    && (rb.pos_luma_trust[i4 + 0u] == 0.0f)
                    && (rb.pos_luma_trust[i4 + 1u] == 0.0f)
                    && (rb.pos_luma_trust[i4 + 2u] == 0.0f)
                    && (rb.pos_luma_trust[i4 + 3u] == 0.0f)
                    && (rb.chroma_frac[i4 + 0u] == 0.0f)
                    && (rb.chroma_frac[i4 + 1u] == 0.0f);
                if (!ok_px) {
                    ++bad_count;
                }
            }
            tc->Check(bad_count == 0u,
                std::string("G2e ") + oc.name + ": all 128x128 pixels return Outside / trust=0.0 / zero payload",
                "bad_count=" + std::to_string(bad_count));
        }

        // G2f: Clean fallback when usePartPixel=true but hasPrefilter=false (matches whole-pixel output).
        {
            FetchReadback rb_nopre{};
            const bool ok = dispatchFetch(kAnchorIdx, true, kFrameFetchThingBackground, kMoment, true, false, &rb_nopre);
            tc->Check(ok, "G2f Dispatch & ReadbackSimpleTex (usePartPixel=true, hasPrefilter=false)");
            if (ok && ok_bg_k_whole) {
                const bool exact_fallback = (rb_nopre.pos_luma_trust == rb_bg_k_whole.pos_luma_trust)
                    && (rb_nopre.chroma_frac == rb_bg_k_whole.chroma_frac)
                    && (rb_nopre.meta == rb_bg_k_whole.meta);
                tc->Check(exact_fallback,
                    "G2f hasPrefilter=false falls back bit-for-bit to whole-pixel + cubic chroma");
            }
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    TestCli cli{};
    if (!ParseArgs(argc, argv, &cli)) {
        return 1;
    }

    std::cout << "=== dejudder_base_gpu Adversarial Test Suite (Red Team) ===\n"
              << "  shader_dir      = " << cli.shader_dir << "\n"
              << "  test_shader_dir = " << cli.test_shader_dir << "\n"
              << "  suite           = " << cli.suite_filter << "\n"
              << "  mode            = " << (cli.cpu_only ? "cpu-only" : (cli.prefer_warp ? "D3D11-WARP" : "D3D11-HW")) << "\n";

    TestCounters tc{};
    TestGpuCtx gpu{};
    bool gpu_ready = false;

    const bool need_gpu = !cli.cpu_only
        && (WantSuite(cli, "B") || WantSuite(cli, "C") || WantSuite(cli, "D")
            || WantSuite(cli, "E") || WantSuite(cli, "F") || WantSuite(cli, "G"));
    if (need_gpu) {
        std::string err;
        gpu_ready = InitTestGpuCtx(cli.prefer_warp, &gpu, &err);
        tc.Check(gpu_ready, "Initialize standalone D3D11 test device", err);
        if (!gpu_ready) {
            std::cerr << "Aborting GPU suites due to D3D11 initialization failure.\n";
            return 2;
        }
    }

    if (WantSuite(cli, "A")) RunSuiteA(&tc);
    if (WantSuite(cli, "B") && gpu_ready) RunSuiteB(cli, gpu, &tc);
    if (WantSuite(cli, "C") && gpu_ready) RunSuiteC(cli, gpu, &tc);
    if (WantSuite(cli, "D")) RunSuiteD(cli, gpu, &tc);
    if (WantSuite(cli, "E")) RunSuiteE(cli, gpu, &tc);
    if (WantSuite(cli, "F")) RunSuiteF(cli, gpu_ready ? &gpu : nullptr, &tc);
    if (WantSuite(cli, "G")) RunSuiteG(cli, gpu_ready ? &gpu : nullptr, &tc);

    std::cout << "\n===========================================================\n"
              << "TOTAL: " << tc.passed << " passed, " << tc.failed << " failed.\n";
    if (tc.failed > 0) {
        std::cerr << "FAILED CHECKS:\n";
        for (const auto& m : tc.failure_notes) {
            std::cerr << "  " << m << "\n";
        }
        return 1;
    }
    return 0;
}
