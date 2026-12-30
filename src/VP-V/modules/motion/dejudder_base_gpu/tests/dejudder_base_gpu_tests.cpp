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
#include <dxgi1_6.h>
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
    std::vector<uint8_t> doubt_flags;  // optional W * H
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
    if (!d.doubt_flags.empty()) {
        tensors.push_back(MakeTensorSpec(
            "doubt_flags",
            DjDxgiFormat::kR8_UINT,
            half_w,
            half_h,
            DjSwitchDepMask::kStation2All | DjSwitchDepMask::kStation3CutAll | DjSwitchDepMask::kStation3WaterAll,
            d.doubt_flags));
    }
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

bool VerifyCrosshairSinglePeakNoGhost(
    const std::vector<uint16_t>& y_msb,
    uint32_t full_w,
    uint32_t full_h,
    double expected_x,
    double expected_y,
    int32_t src_a_x,
    int32_t src_a_y,
    int32_t src_b_x,
    int32_t src_b_y,
    uint32_t bg_code,
    uint32_t fg_code,
    bool part_px,
    double* out_peak_gain,
    double* out_max_ghost_gain) {
    const double contrast = static_cast<double>(fg_code) - static_cast<double>(bg_code);
    if (contrast <= 1.0) {
        return false;
    }
    const int32_t rx = static_cast<int32_t>(std::llround(expected_x));
    const int32_t ry = static_cast<int32_t>(std::llround(expected_y));
    double max_near_exp = -1e9;
    for (int32_t dy = -1; dy <= 1; ++dy) {
        for (int32_t dx = -1; dx <= 1; ++dx) {
            const int32_t px = std::clamp(rx + dx, 0, static_cast<int32_t>(full_w) - 1);
            const int32_t py = std::clamp(ry + dy, 0, static_cast<int32_t>(full_h) - 1);
            const double code = Msb16ToCode10(y_msb[static_cast<size_t>(py) * full_w + static_cast<size_t>(px)]);
            max_near_exp = std::max(max_near_exp, code);
        }
    }
    const double peak_gain = (max_near_exp - static_cast<double>(bg_code)) / contrast;

    // Probe unwarped Frame A & Frame B crosshair centers whenever clear of both '+' arms + 2-px cubic support.
    double max_ghost_gain = 0.0;
    const std::array<std::pair<int32_t, int32_t>, 2> src_sites = { {
        { src_a_x, src_a_y },
        { src_b_x, src_b_y }
    } };
    for (const auto& site : src_sites) {
        if (site.first < 0 || site.first >= static_cast<int32_t>(full_w)
            || site.second < 0 || site.second >= static_cast<int32_t>(full_h)) {
            continue;
        }
        if (std::fabs(static_cast<double>(site.first) - expected_x) >= 3.0
            && std::fabs(static_cast<double>(site.second) - expected_y) >= 3.0) {
            const double s_code = Msb16ToCode10(
                y_msb[static_cast<size_t>(site.second) * full_w + static_cast<size_t>(site.first)]);
            const double g_gain = std::fabs(s_code - static_cast<double>(bg_code)) / contrast;
            max_ghost_gain = std::max(max_ghost_gain, g_gain);
        }
    }

    if (out_peak_gain) *out_peak_gain = peak_gain;
    if (out_max_ghost_gain) *out_max_ghost_gain = max_ghost_gain;

    // Derived from single-frame warp vs 2-frame cross-dissolve physics:
    //   - Whole-px: exact 1.0 peak copy and exact 0.0 ULP background at unwarped source sites.
    //   - Part-px:  2D 2-copy B-spline '+' intersection >= 0.80 (actual >= 0.96 vs <= 0.50 blend),
    //               17-tap prefilter tail at (|dx|>=3, |dy|>=3) <= 0.02 (actual <= 0.003 vs >= 0.40 ghost).
    const double min_peak_gain = part_px ? 0.80 : 0.999;
    const double max_allowed_ghost = part_px ? 0.02 : 0.0;
    return (peak_gain >= min_peak_gain) && (max_ghost_gain <= max_allowed_ghost);
}

// =============================================================================
// Direct D3D11 Helper Utilities for Test Kernels (Suites B & C)
// =============================================================================
struct TestGpuCtx {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11SamplerState> linear_clamp;
    ComPtr<ID3D11Buffer> cb_generic;
    std::string adapter_name = "Unknown";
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
    uint32_t SrcW4, SrcH4, SrcW, SrcH;
    uint32_t PicW4, PicH4, PicW, PicH;
    int32_t FrameIdx, AnchorIdx;
    uint32_t FrameAvail, ThingId;
    float Moment;
    uint32_t UsePartPixel, HasPrefilter, HasThingLabels;
    uint32_t PictureSet;
    float Scale;
    uint32_t Pad0, Pad1;
};
static_assert(sizeof(CbTestFetchFramePlace) == 80, "CbTestFetchFramePlace must match HLSL b1 80-byte layout");

std::string WideDescToUtf8(const WCHAR* ws) {
    if (!ws || ws[0] == L'\0') {
        return "Unknown";
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return "Unknown";
    }
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), needed, nullptr, nullptr);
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
    auto isDisallowedAdapter = [](const DXGI_ADAPTER_DESC1& desc) -> bool {
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) {
            return true;
        }
        if ((desc.Flags & DXGI_ADAPTER_FLAG_REMOTE) != 0u) {
            return true;
        }
        // Microsoft Basic Render Driver (0x1414:0x008c) software fallback.
        if (desc.VendorId == 0x1414u && desc.DeviceId == 0x008cu) {
            return true;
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
            if (FAILED(cand->GetDesc1(&desc)) || isDisallowedAdapter(desc) || hasLuid(desc.AdapterLuid)) {
                continue;
            }
            seenLuids.push_back(desc.AdapterLuid);
            out.push_back(std::move(cand));
        }
    }

    // Fallback: enumerate all non-software hardware adapters sorted descending by DedicatedVideoMemory.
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
            if (FAILED(cand->GetDesc1(&desc)) || isDisallowedAdapter(desc) || hasLuid(desc.AdapterLuid)) {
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

bool InitTestGpuCtx(bool prefer_warp, TestGpuCtx* out, std::string* err) {
    const D3D_FEATURE_LEVEL req[1] = { D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = E_FAIL;
    if (prefer_warp) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, req, 1, D3D11_SDK_VERSION,
            out->device.GetAddressOf(), &got, out->ctx.GetAddressOf());
    } else {
        const auto adapters = EnumerateHighPerfHardwareAdapters();
        bool primary_failed = false;
        std::string adapter_fallback_warnings;
        for (size_t ai = 0u; ai < adapters.size(); ++ai) {
            const auto& cand = adapters[ai];
            out->device.Reset();
            out->ctx.Reset();
            hr = D3D11CreateDevice(
                cand.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, req, 1, D3D11_SDK_VERSION,
                out->device.GetAddressOf(), &got, out->ctx.GetAddressOf());
            if (SUCCEEDED(hr) && out->device && out->ctx) {
                if (ai > 0u) {
                    std::cerr << "[WARN] adapter_fallback_warnings: " << adapter_fallback_warnings
                              << "succeeded on secondary adapter[" << ai << "] '"
                              << QueryDeviceAdapterName(out->device.Get()) << "'\n";
                }
                break;
            }
            primary_failed = true;
            DXGI_ADAPTER_DESC1 desc{};
            const std::string fail_name = SUCCEEDED(cand->GetDesc1(&desc)) ? WideDescToUtf8(desc.Description) : "Unknown";
            std::ostringstream ws;
            ws << "adapter[" << ai << "] '" << fail_name << "' failed (hr=0x" << std::hex << hr << "); ";
            adapter_fallback_warnings += ws.str();
        }
        if (FAILED(hr) || !out->device || !out->ctx) {
            out->device.Reset();
            out->ctx.Reset();
            hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, req, 1, D3D11_SDK_VERSION,
                out->device.GetAddressOf(), &got, out->ctx.GetAddressOf());
            if (SUCCEEDED(hr) && out->device && out->ctx && primary_failed) {
                std::cerr << "[WARN] adapter_fallback_warnings: " << adapter_fallback_warnings
                          << "succeeded on D3D_DRIVER_TYPE_HARDWARE fallback '"
                          << QueryDeviceAdapterName(out->device.Get()) << "'\n";
            }
        }
    }
    if (FAILED(hr)) {
        if (err) {
            std::ostringstream ss;
            ss << "D3D11CreateDevice failed in test harness (hr=0x" << std::hex << hr << ")";
            *err = ss.str();
        }
        return false;
    }
    out->adapter_name = QueryDeviceAdapterName(out->device.Get());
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

class MultiDirD3DInclude final : public ID3DInclude {
public:
    MultiDirD3DInclude(
        const std::filesystem::path& root_shader_dir,
        const std::vector<std::string>& search_dirs)
        : root_shader_dir_(root_shader_dir) {
        for (const auto& dir : search_dirs) {
            if (!dir.empty()) {
                search_dirs_.emplace_back(dir);
            }
        }
    }

    ~MultiDirD3DInclude() {
        for (const auto& kv : parent_dirs_) {
            delete[] static_cast<const char*>(kv.first);
        }
    }

    MultiDirD3DInclude(const MultiDirD3DInclude&) = delete;
    MultiDirD3DInclude& operator=(const MultiDirD3DInclude&) = delete;

    HRESULT STDMETHODCALLTYPE Open(
        D3D_INCLUDE_TYPE /*IncludeType*/,
        LPCSTR pFileName,
        LPCVOID pParentData,
        LPCVOID* ppData,
        UINT* pBytes) override {
        if (!pFileName || !ppData || !pBytes) {
            return E_INVALIDARG;
        }
        *ppData = nullptr;
        *pBytes = 0u;

        std::vector<std::filesystem::path> candidates;
        candidates.reserve(2u + search_dirs_.size());
        if (pParentData != nullptr) {
            const auto it = parent_dirs_.find(pParentData);
            if (it != parent_dirs_.end()) {
                candidates.push_back(it->second);
            }
        }
        if (!root_shader_dir_.empty()) {
            candidates.push_back(root_shader_dir_);
        }
        for (const auto& d : search_dirs_) {
            candidates.push_back(d);
        }

        const std::filesystem::path inc_rel(pFileName);
        for (const auto& base_dir : candidates) {
            std::error_code ec;
            const std::filesystem::path cand = (base_dir / inc_rel).lexically_normal();
            if (!std::filesystem::is_regular_file(cand, ec) || ec) {
                continue;
            }
            std::ifstream fh(cand, std::ios::binary | std::ios::ate);
            if (!fh.is_open()) {
                continue;
            }
            const std::streamoff end_pos = fh.tellg();
            if (end_pos < 0) {
                continue;
            }
            const uint64_t sz64 = static_cast<uint64_t>(end_pos);
            if (sz64 > static_cast<uint64_t>(std::numeric_limits<UINT>::max())) {
                return E_FAIL;
            }
            const size_t sz = static_cast<size_t>(sz64);
            char* buf = new char[sz > 0u ? sz : 1u];
            if (sz > 0u) {
                fh.seekg(0, std::ios::beg);
                if (!fh.read(buf, static_cast<std::streamsize>(sz))) {
                    delete[] buf;
                    continue;
                }
            }
            parent_dirs_[buf] = cand.parent_path();
            *ppData = buf;
            *pBytes = static_cast<UINT>(sz);
            return S_OK;
        }

        return E_FAIL;
    }

    HRESULT STDMETHODCALLTYPE Close(LPCVOID pData) override {
        if (pData != nullptr) {
            parent_dirs_.erase(pData);
            delete[] static_cast<const char*>(pData);
        }
        return S_OK;
    }

private:
    std::filesystem::path root_shader_dir_;
    std::vector<std::filesystem::path> search_dirs_;
    std::unordered_map<const void*, std::filesystem::path> parent_dirs_;
};

bool CompileTestCS(
    ID3D11Device* dev,
    const std::string& path,
    const char* entry,
    ComPtr<ID3D11ComputeShader>* out_cs,
    std::string* err,
    const std::vector<std::string>& include_dirs = {}) {
    std::wstring wpath(path.begin(), path.end());
    MultiDirD3DInclude inc_handler(std::filesystem::path(path).parent_path(), include_dirs);
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> msgs;
    const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
    HRESULT hr = D3DCompileFromFile(
        wpath.c_str(), nullptr, &inc_handler,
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
    static ID3D11ShaderResourceView* const kNullS[32] = {};
    static ID3D11UnorderedAccessView* const kNullU[4] = {};
    ctx->CSSetShaderResources(0, 32, kNullS);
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
        double near_tol = 2.5e-3,
        double tolerance_ms = 4.0)
        : film_hz(f_hz), display_hz(d_hz), quick(quick_in), px(px_in), tol_ms(tolerance_ms) {
        if (film_hz > 0.0 && display_hz > 0.0) {
            ideal = film_hz / display_hz;
            const double r = 1.0 / ideal;
            for (int32_t q = 1; q <= most; ++q) {
                const int32_t num = static_cast<int32_t>(std::llround(r * static_cast<double>(q)));
                if (num > 0 && std::fabs((static_cast<double>(num) / static_cast<double>(q)) / r - 1.0) < near_tol) {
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

    // A9 (Added 11:10): Rates within 0.25% (`near = 2.5e-3`, e.g., 59.94 on 60) abstain 100% cleanly
    // with zero grid locking and zero synthesized frames, while rates outside 0.25% remain active.
    {
        struct AbstainCase {
            const char* name;
            double src_hz;
            double disp_hz;
            bool expect_abstain;
        };
        const std::vector<AbstainCase> abstain_cases = {
            // GENERAL-REF: Added 11:10 same-rate abstention test (59.94 on 60)
            { "59.94->60",      59.94,             60.0,  true  },
            // GENERAL-REF: Added 11:10 same-rate abstention test (60000/1001 on 60)
            { "60000/1001->60", 60000.0 / 1001.0,  60.0,  true  },
            // GENERAL-REF: Added 11:10 same-rate abstention test (23.976 on 24)
            { "23.976->24",     23.976,            24.0,  true  },
            // GENERAL-REF: Added 11:10 same-rate abstention test (50 on 50.05)
            { "50->50.05",      50.0,              50.05, true  },
            // GENERAL-REF: Added 11:10 exact same-rate abstention test (60 on 60)
            { "60->60",         60.0,              60.0,  true  },
            // GENERAL-REF: Added 11:10 boundary just outside 0.25% (59.84 on 60 -> 0.267% diff)
            { "59.84->60",      59.84,             60.0,  false },
            // GENERAL-REF: Added 11:10 boundary outside 0.25% (59.80 on 60 -> 0.333% diff)
            { "59.80->60",      59.80,             60.0,  false },
        };

        for (const auto& ac : abstain_cases) {
            Station1Clock clk(ac.src_hz, ac.disp_hz, 0.01, 0.5, 12, 2.5e-3, 4.0);
            tc->Check(
                clk.IsAbstained() == ac.expect_abstain,
                std::string("A9 IsAbstained ") + ac.name);
            if (!ac.expect_abstain) {
                const auto tk0 = clk.Show(0);
                tc->Check(tk0.state != "abstained", std::string("A9 Active non-abstained state ") + ac.name, tk0.state);
                continue;
            }

            tc->Check(!clk.HasGrid() && clk.GridNum() == 0, std::string("A9 Abstained clock disables grid ") + ac.name);
            const auto tk_pre_reset = clk.Show(0, 0.0013);
            clk.Reset();
            tc->Check(
                tk_pre_reset.state == "abstained" && clk.IsAbstained() && !clk.HasGrid(),
                std::string("A9 Reset preserves abstained state ") + ac.name);

            int32_t bad_ticks = 0;
            for (int64_t n = 0; n < kRefreshes600; ++n) {
                const auto tk = clk.Show(n, 0.0013);
                const auto td = ResolveStation1Time(
                    0, 2000, tk.film_frame_k, tk.shift_s, 4.0, ac.src_hz, 1, tk.state, clk.GridNum(), ac.disp_hz);
                if (tk.state != "abstained"
                    || tk.shift_s != 0.0
                    || !td.abstained
                    || !td.passthrough
                    || td.passthrough_frame_idx != td.base_frame_idx) {
                    ++bad_ticks;
                }
            }
            tc->Check(
                bad_ticks == 0,
                std::string("A9 600 refreshes 100% untouched passthrough ") + ac.name,
                "bad_ticks=" + std::to_string(bad_ticks));
        }

        // Direct ResolveStation1Time abstention check on fractional shifts (<0.5 and >0.5).
        // GENERAL-REF: Added 11:10 direct resolver abstention check at 59.94 Hz
        const auto td_abs_lo = ResolveStation1Time(0, 100, 12, 0.37, 4.0, 59.94, 1, "abstained", 0, 60.0);
        // GENERAL-REF: Added 11:10 direct resolver abstention check mirrored at 59.94 Hz
        const auto td_abs_hi = ResolveStation1Time(0, 100, 12, 0.73, 4.0, 59.94, 1, "abstained", 0, 60.0);
        tc->Check(
            td_abs_lo.abstained && td_abs_lo.passthrough && td_abs_lo.passthrough_frame_idx == 12
            && td_abs_hi.abstained && td_abs_hi.passthrough && td_abs_hi.passthrough_frame_idx == 13,
            "A9 ResolveStation1Time(state='abstained') forces nearest-frame passthrough");

        // Mandatory In-Test Negative Control: on 59.94 -> 60.0 (ideal = 0.999, beat period = 1,000 refreshes),
        // the pre-fix clock without 0.25% abstention locks a 1/1 grid and enters a slew once per beat cycle,
        // fabricating 48 fractional frames per 1,000 refreshes (480 over 10,000 refreshes = 10 full beat cycles),
        // while the production Station1Clock abstains with 0/10,000 fabricated frames on the exact same inputs.
        // GENERAL-REF: 10 full 1,000-refresh beat cycles on 59.94 -> 60.0 (ideal = 0.999)
        constexpr int64_t kRefreshes10k = 10000;
        // GENERAL-REF: Added 11:10 production 59.94 on 60 matched 10,000-refresh baseline
        Station1Clock prod_5994(59.94, 60.0, 0.01, 0.5, 12, 2.5e-3, 4.0);
        // GENERAL-REF: Added 11:10 negative control pre-fix 59.94 on 60
        LegacyAdded1055Clock pre_fix_5994(59.94, 60.0, 0.01, 0.5, 12, 2.5e-3, 4.0);
        int32_t prod_fabricated_5994 = 0;
        int32_t prod_non_abstained_5994 = 0;
        int32_t fabricated_frames = 0;
        for (int64_t n = 0; n < kRefreshes10k; ++n) {
            const auto tk_prod = prod_5994.Show(n);
            if (tk_prod.shift_s > 1e-7) {
                ++prod_fabricated_5994;
            }
            if (tk_prod.state != "abstained" || tk_prod.shift_s != 0.0) {
                ++prod_non_abstained_5994;
            }
            const auto tk = pre_fix_5994.Show(n);
            if (tk.second > 1e-7) {
                ++fabricated_frames;
            }
        }
        tc->Check(
            prod_5994.IsAbstained() && !prod_5994.HasGrid()
            && prod_fabricated_5994 == 0 && prod_non_abstained_5994 == 0,
            "A9 Production clock abstains with 0/10000 fabricated frames on 59.94->60 (10 full beat cycles)",
            "fabricated=" + std::to_string(prod_fabricated_5994)
            + ", non_abstained=" + std::to_string(prod_non_abstained_5994));
        tc->Check(
            pre_fix_5994.has_grid && pre_fix_5994.grid_num == 1 && fabricated_frames > 300,
            "A9 NegControl pre-fix clock without 0.25% abstention locks 1/1 and fabricates >300/10000 frames on 59.94->60 (10 full beat cycles)",
            "fabricated=" + std::to_string(fabricated_frames));
    }

    // A10: Symmetric 1 - 1e-7 boundary parity between Station1Clock::Show and ResolveStation1Time.
    {
        const std::array<double, 11> deltas = {
            -2.0e-7, -1.5e-7, -9.0e-8, -5.0e-8, -5.0e-10, 0.0,
            +5.0e-10, +5.0e-8, +9.0e-8, +1.5e-7, +2.0e-7
        };
        const std::array<int32_t, 3> base_ks = { 1, 10, 100 };
        const std::array<int64_t, 2> refresh_ns = { 0, 25 };
        // GENERAL-REF: A10 symmetric boundary parity rates (24 on 60 and 24000/1001 on 60)
        const std::array<double, 2> src_rates = { 24.0, 24000.0 / 1001.0 };
        // GENERAL-REF: A10 nominal 60 Hz display
        constexpr double kDisp60 = 60.0;

        int32_t parity_mismatches = 0;
        bool exact_upper_snap_ok = false;

        for (double sf : src_rates) {
            Station1Clock clk_unl(sf, kDisp60, 0.01, 0.5, 12, 2.5e-3, 0.0);
            const double ideal = sf / kDisp60;
            for (int64_t n : refresh_ns) {
                for (int32_t kb : base_ks) {
                    for (double d : deltas) {
                        const double target_p = static_cast<double>(kb) + d;
                        const double off_sec = (target_p - static_cast<double>(n) * ideal) / sf;
                        const auto tk = clk_unl.Show(n, off_sec, 0.0);
                        const bool is_zero = (tk.shift_s <= 1e-7);
                        const auto td = ResolveStation1Time(
                            0, 2000, tk.film_frame_k, tk.shift_s, 0.0, sf, 1, tk.state, clk_unl.GridNum(), kDisp60);
                        if (td.passthrough != is_zero) {
                            ++parity_mismatches;
                        }
                        if (sf == 24.0 && n == 0 && kb == 10 && std::fabs(d - (-5.0e-8)) < 1e-15) {
                            exact_upper_snap_ok = (tk.film_frame_k == 10
                                && tk.shift_s == 0.0
                                && td.passthrough
                                && td.passthrough_frame_idx == 10);
                        }
                    }
                }
            }
        }
        tc->Check(
            parity_mismatches == 0 && exact_upper_snap_ok,
            "A10 Symmetric [<=1e-7, >=1-1e-7] boundary: 0 single-decision mismatches across Show() & ResolveStation1Time()",
            "mismatches=" + std::to_string(parity_mismatches));

        // Mandatory In-Test Negative Control: pre-fix asymmetric Show() (s < 1e-7 ? 0 : s, missing s >= 1 - 1e-7)
        // at p = 10.0 - 5e-8 returned {k=9, s=1-5e-8} (is_zero=false) while ResolveStation1Time snapped to passthrough!
        const double p_bug = 10.0 - 5.0e-8;
        const int32_t pre_k = static_cast<int32_t>(std::floor(p_bug + 1e-9));
        const double raw_s = p_bug - static_cast<double>(pre_k);
        const double pre_shift_s = (raw_s < 1e-7) ? 0.0 : raw_s;
        const bool pre_is_zero = (pre_shift_s <= 1e-7);
        // GENERAL-REF: A10 negative control pre-fix asymmetric Show() at 24 on 60
        const auto td_bug = ResolveStation1Time(0, 2000, pre_k, pre_shift_s, 0.0, 24.0, 1, "unlocked", 5, 60.0);
        tc->Check(
            pre_k == 9 && !pre_is_zero && td_bug.passthrough && (td_bug.passthrough != pre_is_zero),
            "A10 NegControl pre-fix asymmetric Show() at p=10-5e-8 violates single-decision passthrough parity");
    }

    // A11 (AUDIT-COMMON-BASE.md:39): 36,000-refresh (10-min @ 60 Hz) fast-pan drifting soak on 23.976 -> 60.0
    // at motion_px = 100.0 and motion_px = 200.0 proving max_step_err_px <= 0.5 px + 1e-6 and single-decision parity,
    // with unvetoed Added 11:10 negative control violating the 0.5 px motion ceiling (> 1.0 px).
    {
        struct UnvetoedAdded1110Clock {
            double film_hz = 0.0;
            double display_hz = 0.0;
            double quick = 0.01;
            double px = 0.5;
            double ideal = 0.0;
            int32_t grid_num = 5;
            double tol_ms = 4.0;
            bool has_pos = false;
            double pos = 0.0;
            int64_t last_n = 0;

            UnvetoedAdded1110Clock(double f_hz, double d_hz)
                : film_hz(f_hz), display_hz(d_hz), ideal(f_hz / d_hz) {}

            std::pair<int32_t, double> Show(int64_t refresh_n, double motion_px) {
                const double true_pos = static_cast<double>(refresh_n) * ideal;
                const double h = 1.0 / static_cast<double>(grid_num);
                double target = std::round(true_pos / h) * h;
                const double raw_tol = (tol_ms / 1000.0) * film_hz;
                if (std::fabs(true_pos - target) > std::max(raw_tol, 0.5 * h + 1e-12)) {
                    target = true_pos;
                }
                std::string st = "locked";
                double p = target;
                if (has_pos && refresh_n > last_n) {
                    const double a = pos + static_cast<double>(refresh_n - last_n) * ideal;
                    const double soft = quick * ideal;
                    const double hard = px / std::max(motion_px, 1e-9);
                    const double lim = std::min(soft, hard);
                    const double d = target - a;
                    if (std::fabs(d) <= lim) {
                        p = target;
                    } else {
                        p = a + std::copysign(lim, d);
                        st = "drifting";
                    }
                }
                has_pos = true;
                pos = p;
                last_n = refresh_n;
                const int32_t k = static_cast<int32_t>(std::floor(p + 1e-9));
                const double s = p - static_cast<double>(k);
                const bool locked_grid = (st == "locked")
                    && (std::fabs(p * static_cast<double>(grid_num) - std::round(p * static_cast<double>(grid_num))) < 1e-6);
                const double tol_fr = EffectiveClockToleranceFrames(
                    tol_ms, film_hz, locked_grid ? grid_num : 0, display_hz, locked_grid);
                // Missing `min(tol_fr, max(0.0, hard - lim))` fast-pan veto cap!
                if (s <= tol_fr || s <= 1e-7) return { k, 0.0 };
                if ((1.0 - s) <= tol_fr || s >= 1.0 - 1e-7) return { k + 1, 0.0 };
                return { k, s };
            }
        };

        constexpr int64_t kSoak36k = 36000;
        // GENERAL-REF: AUDIT-COMMON-BASE.md:39 fast-pan drifting soak (23.976 on 60)
        constexpr double kFilm23976 = 23.976;
        // GENERAL-REF: AUDIT-COMMON-BASE.md:39 fast-pan drifting soak (60 Hz display)
        constexpr double kDisp60 = 60.0;

        for (double motion_px : { 100.0, 200.0 }) {
            Station1Clock clk(kFilm23976, kDisp60, 0.01, 0.5, 12, 2.5e-3, 4.0);
            UnvetoedAdded1110Clock unvetoed(kFilm23976, kDisp60);
            const double ideal = kFilm23976 / kDisp60;
            double prev_pos = 0.0;
            double prev_neg = 0.0;
            double max_err_px = 0.0;
            double neg_max_err_px = 0.0;
            int32_t untouched = 0;
            int32_t drifting_ticks = 0;
            int32_t double_snap_bugs = 0;

            for (int64_t n = 0; n < kSoak36k; ++n) {
                const auto tk = clk.Show(n, 0.0, motion_px);
                const double cur_pos = static_cast<double>(tk.film_frame_k) + tk.shift_s;
                const bool is_zero = (tk.shift_s <= 1e-7);
                if (is_zero) ++untouched;
                if (tk.state == "drifting") ++drifting_ticks;

                const auto td = ResolveStation1Time(
                    0, 100000, tk.film_frame_k, tk.shift_s, 4.0, kFilm23976, 1, tk.state, clk.GridNum(), kDisp60);
                if (td.passthrough != is_zero) {
                    ++double_snap_bugs;
                }

                const auto ntk = unvetoed.Show(n, motion_px);
                const double neg_pos = static_cast<double>(ntk.first) + ntk.second;

                if (n > 0) {
                    max_err_px = std::max(max_err_px, std::fabs((cur_pos - prev_pos) - ideal) * motion_px);
                    neg_max_err_px = std::max(neg_max_err_px, std::fabs((neg_pos - prev_neg) - ideal) * motion_px);
                }
                prev_pos = cur_pos;
                prev_neg = neg_pos;
            }

            const double untouched_pct = 100.0 * static_cast<double>(untouched) / static_cast<double>(kSoak36k);
            const bool expect_veto = (motion_px >= 150.0);
            // Derived from 0.5-px fast-pan ceiling + Station1Clock 1e-7-frame integer singularity snap guard.
            constexpr double kSingularitySnapFrames = 1e-7;
            const double kMaxStepBoundPx = 0.5 + kSingularitySnapFrames * motion_px + 1e-6;
            std::ostringstream a11s;
            a11s << std::fixed << std::setprecision(6)
                 << "motion_px=" << motion_px
                 << " max_err_px=" << max_err_px
                 << " (bound=" << kMaxStepBoundPx << ")"
                 << " untouched=" << std::setprecision(4) << untouched_pct << "%"
                 << " drifting=" << drifting_ticks
                 << " vetoed=" << clk.VetoedCount()
                 << " dsnap=" << double_snap_bugs
                 << " | neg_unvetoed_err_px=" << neg_max_err_px;
            tc->Check(
                drifting_ticks > 1000
                && double_snap_bugs == 0
                && max_err_px <= kMaxStepBoundPx
                && untouched_pct >= 15.0 && untouched_pct <= 21.0
                && (!expect_veto || clk.VetoedCount() > 0),
                // GENERAL-REF: AUDIT-COMMON-BASE.md:39 fast-pan 36k drifting soak label
                "A11 Fast-pan 36k drifting soak 23.976 on 60 m=" + std::to_string(static_cast<int>(motion_px)) + ": <=0.5 px",
                a11s.str());
            tc->Check(
                neg_max_err_px > 1.0,
                // GENERAL-REF: AUDIT-COMMON-BASE.md:39 fast-pan negative control label
                "A11 NegControl unvetoed Added 11:10 snap exceeds >1.0 px (>2x 0.5 px limit) at m="
                    + std::to_string(static_cast<int>(motion_px)),
                a11s.str());
        }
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

            if (s_req > 0.1 && s_req < 0.9) {
                const int32_t bg_cx1 = bg_cx0 + static_cast<int32_t>(std::llround(2.0 * bg_vx_h));
                const int32_t bg_cy1 = bg_cy0 + static_cast<int32_t>(std::llround(2.0 * bg_vy_h));
                const int32_t fg_cx1 = fg_cx0 + static_cast<int32_t>(std::llround(2.0 * fg_vx_h));
                const int32_t fg_cy1 = fg_cy0 + static_cast<int32_t>(std::llround(2.0 * fg_vy_h));

                double bg_pg = 0.0, bg_gg = 0.0, fg_pg = 0.0, fg_gg = 0.0;
                const bool ok_bg_ng = VerifyCrosshairSinglePeakNoGhost(
                    outY, kW4, kH4, exp_bg_x, exp_bg_y, bg_cx0, bg_cy0, bg_cx1, bg_cy1,
                    bg_code, fg_code, part_px, &bg_pg, &bg_gg);
                const bool ok_fg_ng = VerifyCrosshairSinglePeakNoGhost(
                    outY, kW4, kH4, exp_fg_x, exp_fg_y, fg_cx0, fg_cy0, fg_cx1, fg_cy1,
                    bg_code, fg_code, part_px, &fg_pg, &fg_gg);

                std::ostringstream ng_detail;
                ng_detail << std::fixed << std::setprecision(4)
                          << "s=" << s_req
                          << " bg(peak=" << bg_pg << ",ghost=" << bg_gg << ")"
                          << " fg(peak=" << fg_pg << ",ghost=" << fg_gg << ")";
                tc->Check(
                    ok_bg_ng && ok_fg_ng,
                    std::string("B SinglePeakNoGhost ") + tag + " s=" + std::to_string(s_req),
                    ng_detail.str());
            }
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

    // B2c: Mandatory In-Test Negative Control — Zero-Motion Cross-Dissolve `(1 - s) * A + s * B`!
    // Proves that center-of-mass centroid alone IS fooled by a 2-frame blend, whereas
    // VerifyCrosshairSinglePeakNoGhost decisively catches and rejects the ghosted cross-dissolve!
    {
        const int32_t bg_cx0 = 64, bg_cy0 = 64, bg_cx1 = 74, bg_cy1 = 69;
        const int32_t fg_cx0 = 176, fg_cy0 = 152, fg_cx1 = 166, fg_cy1 = 162;
        HostFrameBuf dissA = MakeSolidFrame(kW4, kH4, 64u, 512u, 512u);
        HostFrameBuf dissB = MakeSolidFrame(kW4, kH4, 64u, 512u, 512u);
        DrawCrosshair1Px(&dissA, bg_cx0, bg_cy0, 4, 940u);
        DrawCrosshair1Px(&dissA, fg_cx0, fg_cy0, 4, 940u);
        DrawCrosshair1Px(&dissB, bg_cx1, bg_cy1, 4, 940u);
        DrawCrosshair1Px(&dissB, fg_cx1, fg_cy1, 4, 940u);

        for (double s_diss : { 0.4, 0.6 }) {
            std::vector<uint16_t> dissolve_y(static_cast<size_t>(kW4) * kH4);
            for (size_t i = 0; i < dissolve_y.size(); ++i) {
                const double mix = (1.0 - s_diss) * static_cast<double>(dissA.y_msb[i])
                    + s_diss * static_cast<double>(dissB.y_msb[i]);
                dissolve_y[i] = static_cast<uint16_t>(std::clamp(std::llround(mix), 0LL, 65535LL));
            }
            const double exp_bg_x = static_cast<double>(bg_cx0) + 10.0 * s_diss;
            const double exp_bg_y = static_cast<double>(bg_cy0) + 5.0 * s_diss;
            const double exp_fg_x = static_cast<double>(fg_cx0) - 10.0 * s_diss;
            const double exp_fg_y = static_cast<double>(fg_cy0) + 10.0 * s_diss;

            double c_bg_x = 0.0, c_bg_y = 0.0, c_fg_x = 0.0, c_fg_y = 0.0;
            const bool c_ok_bg = ComputeCrosshairCentroid(dissolve_y, kW4, kH4, exp_bg_x, exp_bg_y, 12, 64.0, &c_bg_x, &c_bg_y);
            const bool c_ok_fg = ComputeCrosshairCentroid(dissolve_y, kW4, kH4, exp_fg_x, exp_fg_y, 12, 64.0, &c_fg_x, &c_fg_y);
            const bool centroid_fooled = c_ok_bg && c_ok_fg
                && std::hypot(c_bg_x - exp_bg_x, c_bg_y - exp_bg_y) < 0.01
                && std::hypot(c_fg_x - exp_fg_x, c_fg_y - exp_fg_y) < 0.01;

            double bg_pg = 0.0, bg_gg = 0.0, fg_pg = 0.0, fg_gg = 0.0;
            const bool pass_bg = VerifyCrosshairSinglePeakNoGhost(
                dissolve_y, kW4, kH4, exp_bg_x, exp_bg_y, bg_cx0, bg_cy0, bg_cx1, bg_cy1,
                64u, 940u, false, &bg_pg, &bg_gg);
            const bool pass_fg = VerifyCrosshairSinglePeakNoGhost(
                dissolve_y, kW4, kH4, exp_fg_x, exp_fg_y, fg_cx0, fg_cy0, fg_cx1, fg_cy1,
                64u, 940u, false, &fg_pg, &fg_gg);
            const bool pass_fg_part = VerifyCrosshairSinglePeakNoGhost(
                dissolve_y, kW4, kH4, exp_fg_x, exp_fg_y, fg_cx0, fg_cy0, fg_cx1, fg_cy1,
                64u, 940u, true, nullptr, nullptr);

            std::ostringstream dss;
            dss << std::fixed << std::setprecision(4)
                << "s=" << s_diss << " centroid_fooled=" << centroid_fooled
                << " bg(peak=" << bg_pg << ",ghost=" << bg_gg << ")"
                << " fg(peak=" << fg_pg << ",ghost=" << fg_gg << ")";
            tc->Check(
                centroid_fooled && !pass_bg && !pass_fg && !pass_fg_part
                && bg_pg < 0.05 && fg_pg < 0.05 && bg_gg > 0.35 && fg_gg > 0.35,
                "B2c NegControl zero-motion cross-dissolve fools centroid (<0.01 px) but is REJECTED by SinglePeakNoGhost s="
                    + std::to_string(s_diss),
                dss.str());
        }
    }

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
        const std::vector<std::string> inc_dirs = { cli.shader_dir, cli.test_shader_dir };
        if (!CompileTestCS(gpu.device.Get(), st2_path, "CSUpsampleCameraHalf", &cs_prod_upsample, &err, inc_dirs)
            || !CompileTestCS(gpu.device.Get(), test_path, "CSNegControlProdCrossGridBias", &cs_neg_crossgrid, &err, inc_dirs)
            || !CompileTestCS(gpu.device.Get(), test_path, "CSTestCoordTruncationNegControl", &cs_trunc, &err, inc_dirs)) {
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

    // -------------------------------------------------------------------------
    // B5: Direct One-Source-Frame-Per-Patch Exclusivity Proof (Zero Frame Blending)
    //     Feeds 4 uniform-luma source frames {200, 400, 600, 800} across all 4 stencil slots
    //     {A=0, B=1, K=2, N=3} partitioned into 4 quadrants + an interior Station 6 foreground
    //     paste (A over K), proving 100.0000% of pixels match their single chosen fr_idx source
    //     frame at exact 0 ULP with zero intermediate blended codes anywhere.
    // -------------------------------------------------------------------------
    {
        constexpr uint32_t kBW4 = 256u;
        constexpr uint32_t kBH4 = 128u;
        constexpr uint32_t kBW = kBW4 / 2u;
        constexpr uint32_t kBH = kBH4 / 2u;
        const std::array<uint32_t, 4> kSlotY = { 200u, 400u, 600u, 800u };
        const std::array<uint32_t, 4> kSlotU = { 220u, 420u, 620u, 820u };
        const std::array<uint32_t, 4> kSlotV = { 240u, 440u, 640u, 840u };

        DjBaseSwitches sw = MakeAllOffSwitches(false);
        const uint64_t sw_hash = ComputeSwitchHashS1ToS4(sw);

        DjBaseGpuPipeline pipe;
        std::string err;
        if (!pipe.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err)
            || !pipe.Configure(kBW4, kBH4, sw, &err)) {
            tc->Check(false, "B5 OneSourceFramePerPatch pipeline init/configure", err);
            return;
        }

        std::array<HostFrameBuf, 4> src_frames;
        for (int slot = 0; slot < 4; ++slot) {
            src_frames[slot] = MakeSolidFrame(kBW4, kBH4, kSlotY[slot], kSlotU[slot], kSlotV[slot]);
            if (!pipe.UploadSourceFrame(slot, src_frames[slot].View(), &err)) {
                tc->Check(false, "B5 UploadSourceFrame", err);
                return;
            }
        }

        // Partition canvas into 4 quadrants:
        //   Q0 [x4 < 128,  y4 < 64 ] : A clean                -> picks slot 0 (Y=200)
        //   Q1 [x4 >= 128, y4 < 64 ] : A occluded, B clean    -> picks slot 1 (Y=400)
        //   Q2 [x4 < 128,  y4 >= 64] : A & B occluded, K clean-> picks slot 2 (Y=600)
        //   Q3 [x4 >= 128, y4 >= 64] : A, B, K occluded, N clean -> picks slot 3 (Y=800)
        // Plus a 32x32 foreground box [32..63, 80..111] deep inside Q2 on Frame A -> Station 6 pastes slot 0 (Y=200) over slot 2!
        auto makeQuadPack = [&](int slot) -> SyntheticFramePackData {
            SyntheticFramePackData d = MakeUniformPackData(kBW4, kBH4, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            for (uint32_t yh = 0; yh < kBH; ++yh) {
                for (uint32_t xh = 0; xh < kBW; ++xh) {
                    const int quad = ((yh >= kBH / 2u) ? 2 : 0) + ((xh >= kBW / 2u) ? 1 : 0);
                    if (slot < quad) {
                        d.fg_zone_un[static_cast<size_t>(yh) * kBW + xh] |= FgZoneUnBits::kZone;
                    }
                }
            }
            if (slot == 0) {
                for (uint32_t y4 = 80u; y4 < 112u; ++y4) {
                    for (uint32_t x4 = 32u; x4 < 64u; ++x4) {
                        d.fg4_pre_pull[static_cast<size_t>(y4) * kBW4 + x4] = Fg4PrePullBits::kFg4PrePull;
                        d.fg_zone_un[static_cast<size_t>(y4 / 2u) * kBW + (x4 / 2u)] |= FgZoneUnBits::kFg;
                    }
                }
            }
            return d;
        };

        const bool ok_load = LoadSyntheticPackIntoPipeline(&pipe, 0, 0, kBW4, kBH4, sw_hash, DjPackStage::Final, makeQuadPack(0), &err)
            && LoadSyntheticPackIntoPipeline(&pipe, 1, 1, kBW4, kBH4, sw_hash, DjPackStage::Final, makeQuadPack(1), &err)
            && LoadSyntheticPackIntoPipeline(&pipe, 2, -1, kBW4, kBH4, sw_hash, DjPackStage::Round0, makeQuadPack(2), &err)
            && LoadSyntheticPackIntoPipeline(&pipe, 3, -1, kBW4, kBH4, sw_hash, DjPackStage::Round0, makeQuadPack(3), &err);
        if (!ok_load) {
            tc->Check(false, "B5 LoadSyntheticPackIntoPipeline", err);
            return;
        }

        StageAInputs sA{};
        sA.slot_A = 0; sA.slot_B = 1; sA.slot_K = 2; sA.slot_N = 3;
        StageBInputs sB{};
        sB.moment.s_eff = 0.4;
        sB.moment.mirrored = false;
        sB.moment.passthrough = false;
        sB.moment.avail_mask = 0xFu;
        sB.moment.active_frame_count = 4;
        sB.slot_A = 0; sB.slot_B = 1; sB.slot_K = 2; sB.slot_N = 3;

        std::vector<uint16_t> outY, outUV;
        std::vector<uint32_t> outFrIdx;
        if (!pipe.RunStageA(sA, &err)
            || !pipe.RunStageB(sB, &err)
            || !pipe.ReadbackFrame(&outY, &outUV, &err)
            || !pipe.ReadbackFrIdx(&outFrIdx, &err)) {
            tc->Check(false, "B5 RunStageA/RunStageB/Readback", err);
            return;
        }

        auto checkExclusivityY = [&](const std::vector<uint16_t>& y_buf, std::array<uint32_t, 4>* slot_counts) -> uint32_t {
            if (slot_counts) slot_counts->fill(0u);
            uint32_t bad_px = 0u;
            for (size_t i = 0; i < y_buf.size(); ++i) {
                const uint32_t slot = (outFrIdx[i] >> 23u) & 0x7u;
                if (slot >= 4u) {
                    ++bad_px;
                    continue;
                }
                if (slot_counts) ++(*slot_counts)[slot];
                if (y_buf[i] != Code10ToMsb16(kSlotY[slot])) {
                    ++bad_px;
                }
            }
            return bad_px;
        };

        std::array<uint32_t, 4> counts{};
        const uint32_t bad_y_px = checkExclusivityY(outY, &counts);
        uint32_t bad_uv_px = 0u;
        for (uint32_t yh = 0; yh < kBH; ++yh) {
            for (uint32_t xh = 0; xh < kBW; ++xh) {
                const uint32_t slot = (outFrIdx[static_cast<size_t>(yh * 2u) * kBW4 + (xh * 2u)] >> 23u) & 0x7u;
                const size_t ci = (static_cast<size_t>(yh) * kBW + xh) * 2u;
                if (slot >= 4u
                    || outUV[ci + 0u] != Code10ToMsb16(kSlotU[slot])
                    || outUV[ci + 1u] != Code10ToMsb16(kSlotV[slot])) {
                    ++bad_uv_px;
                }
            }
        }

        std::ostringstream b5s;
        b5s << "counts=[" << counts[0] << "," << counts[1] << "," << counts[2] << "," << counts[3]
            << "] bad_y=" << bad_y_px << " bad_uv=" << bad_uv_px;
        tc->Check(
            bad_y_px == 0u && bad_uv_px == 0u
            && counts[0] > 4000u && counts[1] > 4000u && counts[2] > 4000u && counts[3] > 4000u,
            "B5_OneSourceFramePerPatchExclusivity: 100% of pixels across all 4 slots + fg paste match 1 source frame at 0 ULP",
            b5s.str());

        // Mandatory In-Test Negative Control: 2-frame blend (1 - 0.4)*src0 + 0.4*src1 (Y=280) MUST be 100% rejected!
        std::vector<uint16_t> blendedY(outY.size());
        for (size_t i = 0; i < blendedY.size(); ++i) {
            const double mix = 0.6 * static_cast<double>(src_frames[0].y_msb[i])
                + 0.4 * static_cast<double>(src_frames[1].y_msb[i]);
            blendedY[i] = static_cast<uint16_t>(std::llround(mix));
        }
        const uint32_t neg_bad_px = checkExclusivityY(blendedY, nullptr);
        tc->Check(
            neg_bad_px == static_cast<uint32_t>(blendedY.size()),
            "B5 NegControl 2-frame linear blend (0.6*A + 0.4*B) rejected on 100% of pixels",
            "rejected_px=" + std::to_string(neg_bad_px));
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
    const std::vector<std::string> inc_dirs = { cli.shader_dir, cli.test_shader_dir };

    if (!CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterLumaH", &cs_pre_yh, &err, inc_dirs)
        || !CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterLumaV", &cs_pre_yv, &err, inc_dirs)
        || !CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterChromaH", &cs_pre_ch, &err, inc_dirs)
        || !CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterChromaV", &cs_pre_cv, &err, inc_dirs)
        || !CompileTestCS(gpu.device.Get(), test_path, "CSTestBSplineSampleY", &cs_samp_y, &err, inc_dirs)
        || !CompileTestCS(gpu.device.Get(), test_path, "CSTestBSplineSampleUV", &cs_samp_uv, &err, inc_dirs)
        || !CompileTestCS(gpu.device.Get(), test_path, "CSTestBSplineLatticeDirect", &cs_lattice, &err, inc_dirs)
        || !CompileTestCS(gpu.device.Get(), test_path, "CSTestBSplineLatticeDirectUV", &cs_lattice_uv, &err, inc_dirs)
        || !CompileTestCS(gpu.device.Get(), test_path, "CSNegControlPrefilterHalfScaleV", &cs_neg_half_v, &err, inc_dirs)) {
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

        DjBaseSwitches s3_opt6b_sc = l12;
        s3_opt6b_sc.opt6b_scale = 1.3f;
        tc->Check(ComputeSwitchHashS1ToS4(s3_opt6b_sc) != h_l12, "D4 switch_hash_s1_s4 changes on opt6b_scale");

        DjBaseSwitches s3_opt6f_sc = l12;
        s3_opt6f_sc.opt6f_scale = 0.7f;
        tc->Check(ComputeSwitchHashS1ToS4(s3_opt6f_sc) != h_l12, "D4 switch_hash_s1_s4 changes on opt6f_scale");

        DjBaseSwitches s3_opt6n_thr = l12;
        s3_opt6n_thr.opt6n_thr = 0.65f;
        tc->Check(ComputeSwitchHashS1ToS4(s3_opt6n_thr) != h_l12, "D4 switch_hash_s1_s4 changes on opt6n_thr");

        DjBaseSwitches s4_bend = l12;
        s4_bend.bend_smooth = true;
        tc->Check(ComputeSwitchHashS1ToS4(s4_bend) != h_l12, "D4 switch_hash_s1_s4 changes on bend_smooth");

        DjBaseSwitches s4_bend_sc = l12;
        s4_bend_sc.bend_smooth_scale = 1.3f;
        tc->Check(ComputeSwitchHashS1ToS4(s4_bend_sc) != h_l12, "D4 switch_hash_s1_s4 changes on bend_smooth_scale");

        auto check_bad_s34 = [&](const char* label, auto mutate) {
            DjBaseSwitches b = MakeL12Switches(false);
            mutate(&b);
            err.clear();
            tc->Check(!ValidateSwitches(b, false, "L12", &err) && !err.empty(), label);
        };
        check_bad_s34("D4 Rejects opt6b_scale=0",       [](DjBaseSwitches* b) { b->opt6b_scale = 0.0f; });
        check_bad_s34("D4 Rejects opt6f_scale=-1",      [](DjBaseSwitches* b) { b->opt6f_scale = -1.0f; });
        check_bad_s34("D4 Rejects opt6n_thr=0",         [](DjBaseSwitches* b) { b->opt6n_thr = 0.0f; });
        check_bad_s34("D4 Rejects opt6n_thr=1.5",       [](DjBaseSwitches* b) { b->opt6n_thr = 1.5f; });
        check_bad_s34("D4 Rejects bend_smooth_scale=0", [](DjBaseSwitches* b) { b->bend_smooth_scale = 0.0f; });

        DjBaseSwitches fut_changed = l12;
        fut_changed.future_s1_s4_switches["see_through"] = "on";
        tc->Check(ComputeSwitchHashS1ToS4(fut_changed) != h_l12, "D4 switch_hash_s1_s4 hashes future see_through switch");
    }

    // 4 (Advisory): Direct LoadPresetFromSettingsJson() tests (inheritance, overrides, governance, fail-closed)!
    {
        const std::string valid_json = R"JSON({
            "rules": [
                { "name": "time_tolerance_ms", "default": 4.0 },
                { "name": "opt6b_scale", "default": 1.0 },
                { "name": "opt6f_scale", "default": 1.0 },
                { "name": "opt6n_thr", "default": 0.5 },
                { "name": "bend_smooth", "default": false },
                { "name": "bend_smooth_scale", "default": 1.0 },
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
        tc->Check(
            res_l12.ok
            && std::fabs(res_l12.switches.opt6b_scale - 1.0f) < 1e-6f
            && std::fabs(res_l12.switches.opt6f_scale - 1.0f) < 1e-6f
            && std::fabs(res_l12.switches.opt6n_thr - 0.5f) < 1e-6f
            && !res_l12.switches.bend_smooth
            && std::fabs(res_l12.switches.bend_smooth_scale - 1.0f) < 1e-6f,
            "D4 LoadPresetFromSettingsJson loads default S3/S4 opt6/bend switches cleanly", res_l12.error);

        const auto res_s34_ovr = LoadPresetFromSettingsJson(
            tf_ok.Path(),
            "L12",
            {
                { "opt6b_scale", "1.3" },
                { "opt6f_scale", "0.7" },
                { "opt6n_thr", "0.65" },
                { "bend_smooth", "true" },
                { "bend_smooth_scale", "1.3" },
            },
            false,
            false);
        tc->Check(
            res_s34_ovr.ok
            && std::fabs(res_s34_ovr.switches.opt6b_scale - 1.3f) < 1e-6f
            && std::fabs(res_s34_ovr.switches.opt6f_scale - 0.7f) < 1e-6f
            && std::fabs(res_s34_ovr.switches.opt6n_thr - 0.65f) < 1e-6f
            && res_s34_ovr.switches.bend_smooth
            && std::fabs(res_s34_ovr.switches.bend_smooth_scale - 1.3f) < 1e-6f
            && ComputeSwitchHashS1ToS4(res_s34_ovr.switches) != ComputeSwitchHashS1ToS4(res_l12.switches),
            "D4 LoadPresetFromSettingsJson parses non-default S3/S4 opt6/bend overrides", res_s34_ovr.error);

        const std::array<std::pair<const char*, const char*>, 5> bad_s34_overrides = {{
            { "opt6b_scale", "0" },
            { "opt6f_scale", "-1" },
            { "opt6n_thr", "0" },
            { "opt6n_thr", "1.5" },
            { "bend_smooth_scale", "0" },
        }};
        for (const auto& kv : bad_s34_overrides) {
            const auto bad_r = LoadPresetFromSettingsJson(tf_ok.Path(), "L12", { { kv.first, kv.second } }, false, false);
            tc->Check(
                !bad_r.ok && !bad_r.error.empty(),
                std::string("D4 LoadPresetFromSettingsJson rejects invalid ") + kv.first + "=" + kv.second);
        }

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

    // D2c (AUDIT-COMMON-BASE.md Must-Fix #3): Unified 10-Source Doubt Engine Parity
    // Exercises ALL 4 newly unified doubt sources simultaneously on 4 disjoint 16x16 (= 256 active 4K px)
    // patches + 4 matching 16x16 bar-strip patches (with zero old 6-bit triggers):
    //   1. matcher_trust_low_px  == 256 (1.2500%) via live Station 2 UploadStation2Cells (cellF.w < 0.5)
    //   2. odd_frame_disagree_px == 256 (1.2500%) via real 3-frame Station 5 agreement voting (0-px halo)
    //   3. undecided_order_px    == 256 (1.2500%) via 128 px half-res doubt_flags + 128 px 4K fg4_pre_pull
    //   4. repaired_unknown_px   == 256 (1.2500%) obeying exact `rep.un_mark ?? rep.un_scene` precedence:
    //      - Primary run (`kHasRepUnMark` set): 256 px `kUnMark` counted while a disjoint 256 px `kUnScene`-only
    //        decoy patch is suppressed (proving `un_mark` precedence over `un_scene`, NEVER bitwise OR!).
    //      - Legacy v1 fallback run (`kHasRepUnMark` unset): `kUnScene` fallback counted at exact 256 px!
    {
        constexpr uint32_t kWC = kW / 4u;
        constexpr uint32_t kHC = kH / 4u;

        // Uniform bright srcA (Y=900) vs agreeing srcB & srcK (Y=500): wherever slot K (tMask2) is unoccluded,
        // Station 5 CSBgAgreeVote flags slot A as odd-frame outvoted (badBits=1 -> picks slot B, tAgreeBad!=0)
        // with exact 0-pixel halo outside the unmasked slot-K patch!
        HostFrameBuf d2cA = MakeSolidFrame(kW4, kH4, 900u, 512u, 512u);
        HostFrameBuf d2cB = MakeSolidFrame(kW4, kH4, 500u, 512u, 512u);
        HostFrameBuf d2cK = MakeSolidFrame(kW4, kH4, 500u, 512u, 512u);

        auto runUnifiedDoubtCase = [&](
            MotionSourceKind mot_src,
            bool opt2_on,
            bool pack_has_un_mark,
            FallbackTelemetry* out_tel,
            uint32_t* out_naive_or_active_px = nullptr) -> bool {
            DjBaseSwitches sw = MakeL12Switches(false);
            sw.motion_source = mot_src;
            sw.opt2_black_bar = opt2_on;
            sw.bg_frame_agreement = true;
            sw.outline_pull = false;
            sw.soft_share = false;
            const uint64_t sw_hash = ComputeSwitchHashS1ToS4(sw);

            DjBaseGpuPipeline pipe;
            std::string err;
            if (!pipe.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err)
                || !pipe.Configure(kW4, kH4, sw, &err)) {
                tc->Check(false, "D2c Pipeline init/configure", err);
                return false;
            }
            if (!pipe.UploadSourceFrame(0, d2cA.View(), &err)
                || !pipe.UploadSourceFrame(1, d2cB.View(), &err)
                || !pipe.UploadSourceFrame(2, d2cK.View(), &err)
                || !pipe.UploadCanonicalBarRef(bar_ref.View(), &err)) {
                tc->Check(false, "D2c UploadSourceFrame", err);
                return false;
            }

            // Slot A pack (zero motion -> exact identity dst == src).
            const size_t n_half = static_cast<size_t>(kW) * kH;
            SyntheticFramePackData pkA = MakeUniformPackData(kW4, kH4, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            pkA.doubt_flags.assign(n_half, 0u);
            pkA.has_repaired = true;
            pkA.flags_ext = DjPackFlagsExt::kHasRepairedA | DjPackFlagsExt::kHasRepairedB
                | (pack_has_un_mark ? DjPackFlagsExt::kHasRepUnMark : 0u);
            pkA.rep_a_v.assign(n_half * 2u, 0.0f);
            pkA.rep_b_v.assign(n_half * 2u, 0.0f);
            pkA.rep_flags.assign(n_half, static_cast<uint8_t>(RepFlagsBits::kOnA | RepFlagsBits::kOnB | RepFlagsBits::kThingIs0));

            // Patch 3 (undecided_order): x4 in [144..159], y4 in [48..63] (active) + y4 in [0..15] (top bar).
            // Left 8x16 (128 px) via half-res doubt_flags kUndecidedOrder; right 8x16 (128 px) via 4K kUndecidedOrder4.
            for (uint32_t yh : { 24u, 25u, 26u, 27u, 28u, 29u, 30u, 31u, 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u }) {
                for (uint32_t xh = 72u; xh < 76u; ++xh) {
                    pkA.doubt_flags[static_cast<size_t>(yh) * kW + xh] |= DoubtFlagsBits::kUndecidedOrder;
                }
            }
            for (uint32_t y4 = 48u; y4 < 64u; ++y4) {
                for (uint32_t x4 = 152u; x4 < 160u; ++x4) {
                    pkA.fg4_pre_pull[static_cast<size_t>(y4) * kW4 + x4] |= Fg4PrePullBits::kUndecidedOrder4;
                }
            }
            for (uint32_t y4 = 0u; y4 < 16u; ++y4) {
                for (uint32_t x4 = 152u; x4 < 160u; ++x4) {
                    pkA.fg4_pre_pull[static_cast<size_t>(y4) * kW4 + x4] |= Fg4PrePullBits::kUndecidedOrder4;
                }
            }

            // Patch 4 (repaired_unknown): x4 in [208..223], y4 in [48..63] (active) + y4 in [0..15] (top bar).
            if (pack_has_un_mark) {
                // Full 16x16 active + 16x16 bar carry kUnMark.
                for (uint32_t yh : { 24u, 25u, 26u, 27u, 28u, 29u, 30u, 31u, 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u }) {
                    for (uint32_t xh = 104u; xh < 112u; ++xh) {
                        pkA.rep_flags[static_cast<size_t>(yh) * kW + xh] |= RepFlagsBits::kUnMark;
                    }
                }
                // Disjoint 16x16 active precedence decoy patch at xh in [104..111], yh in [36..43]
                // (x4 in [208..223], y4 in [72..87]): kUnScene = 1, kUnMark = 0, doubt_flags = 0!
                // Under `rep.un_mark ?? rep.un_scene`, kHasRepUnMark MUST suppress this decoy (0 extra px).
                for (uint32_t yh = 36u; yh < 44u; ++yh) {
                    for (uint32_t xh = 104u; xh < 112u; ++xh) {
                        pkA.rep_flags[static_cast<size_t>(yh) * kW + xh] |= RepFlagsBits::kUnScene;
                    }
                }
            } else {
                // Legacy v1 pack without kHasRepUnMark: kUnMark = 0 everywhere, kUnScene = 1 on Patch 4 active + bar.
                for (uint32_t yh : { 24u, 25u, 26u, 27u, 28u, 29u, 30u, 31u, 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u }) {
                    for (uint32_t xh = 104u; xh < 112u; ++xh) {
                        pkA.rep_flags[static_cast<size_t>(yh) * kW + xh] |= RepFlagsBits::kUnScene;
                    }
                }
            }

            if (out_naive_or_active_px) {
                uint32_t or_cnt_4k = 0u;
                const uint32_t yh_lo = static_cast<uint32_t>(kBarH4) / 2u;
                const uint32_t yh_hi = (kH4 - static_cast<uint32_t>(kBarH4)) / 2u;
                for (uint32_t yh = yh_lo; yh < yh_hi; ++yh) {
                    for (uint32_t xh = 0u; xh < kW; ++xh) {
                        if ((pkA.rep_flags[static_cast<size_t>(yh) * kW + xh]
                                & (RepFlagsBits::kUnMark | RepFlagsBits::kUnScene)) != 0u) {
                            or_cnt_4k += 4u;
                        }
                    }
                }
                *out_naive_or_active_px = or_cnt_4k;
            }

            SyntheticFramePackData pkB = MakeUniformPackData(kW4, kH4, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            SyntheticFramePackData pkK = MakeUniformPackData(kW4, kH4, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            // Patch 2 (odd_frame_disagree): enable 3rd candidate K ONLY inside xh in [40..47], yh in [24..31] (active)
            // and xh in [40..47], yh in [2..9] (top bar) -> exact 256 active px & 256 bar px, 0-px halo!
            std::fill(pkK.fg_zone_un.begin(), pkK.fg_zone_un.end(), FgZoneUnBits::kZone);
            for (uint32_t yh = 24u; yh < 32u; ++yh) {
                for (uint32_t xh = 40u; xh < 48u; ++xh) {
                    pkK.fg_zone_un[static_cast<size_t>(yh) * kW + xh] = 0u;
                }
            }
            for (uint32_t yh = 2u; yh < 10u; ++yh) {
                for (uint32_t xh = 40u; xh < 48u; ++xh) {
                    pkK.fg_zone_un[static_cast<size_t>(yh) * kW + xh] = 0u;
                }
            }

            if (!LoadSyntheticPackIntoPipeline(&pipe, 0, 0, kW4, kH4, sw_hash, DjPackStage::Final, pkA, &err)
                || !LoadSyntheticPackIntoPipeline(&pipe, 1, 1, kW4, kH4, sw_hash, DjPackStage::Final, pkB, &err)
                || !LoadSyntheticPackIntoPipeline(&pipe, 2, -1, kW4, kH4, sw_hash, DjPackStage::Round0, pkK, &err)) {
                tc->Check(false, "D2c LoadSyntheticPackIntoPipeline", err);
                return false;
            }

            // Patch 1 (matcher_trust_low): upload live Station 2 cellF on slot 0 (AFTER UploadSourceFrame!)
            // with trust .w = 0.25f (< 0.5f) ONLY on 2x2 cells xc in [2..3], yc in [6..7] (x4 in [16..31], y4 in [48..63])
            // and 2x2 top-bar cells xc in [2..3], yc in [0..1] (x4 in [16..31], y4 in [0..15]).
            std::vector<float> cell_f0(static_cast<size_t>(kWC) * kHC * 4u, 0.0f);
            std::vector<float> cell_g1(static_cast<size_t>(kWC) * kHC * 4u, 0.0f);
            for (size_t ci = 0; ci < static_cast<size_t>(kWC) * kHC; ++ci) {
                cell_f0[ci * 4u + 3u] = 1.0f;
                cell_g1[ci * 4u + 3u] = 1.0f;
            }
            for (uint32_t yc : { 6u, 7u, 0u, 1u }) {
                for (uint32_t xc : { 2u, 3u }) {
                    cell_f0[(static_cast<size_t>(yc) * kWC + xc) * 4u + 3u] = 0.25f;
                }
            }
            HostMotionCellInput cells0{ cell_f0.data(), nullptr, nullptr };
            HostMotionCellInput cells1{ nullptr, cell_g1.data(), nullptr };
            if (!pipe.UploadStation2Cells(0, cells0, &err)
                || !pipe.UploadStation2Cells(1, cells1, &err)) {
                tc->Check(false, "D2c UploadStation2Cells", err);
                return false;
            }

            StageAInputs sA{};
            sA.slot_A = 0; sA.slot_B = 1; sA.slot_K = 2; sA.slot_N = -1;
            sA.has_repaired_A = (mot_src == MotionSourceKind::Repaired);
            sA.has_bar_box = opt2_on;
            sA.bar_box4 = kActiveBox;

            StageBInputs sB{};
            sB.moment.s_eff = 0.5;
            sB.moment.mirrored = false;
            sB.moment.passthrough = false;
            sB.moment.avail_mask = 0x7u;
            sB.moment.active_frame_count = 3;
            sB.slot_A = 0; sB.slot_B = 1; sB.slot_K = 2; sB.slot_N = -1;
            sB.has_bar_box = opt2_on;
            sB.bar_box4 = kActiveBox;

            std::vector<uint16_t> outY, outUV;
            if (!pipe.RunStageA(sA, &err) || !pipe.RunStageB(sB, &err) || !pipe.ReadbackFrame(&outY, &outUV, &err)) {
                tc->Check(false, "D2c RunStageA/RunStageB/Readback", err);
                return false;
            }
            *out_tel = pipe.GetFallbackTelemetry();
            return true;
        };

        FallbackTelemetry tel_rep_bar{}, tel_unscene_fallback{}, tel_raw_bar{}, tel_rep_unbar{};
        uint32_t naive_or_active_px = 0u;
        if (runUnifiedDoubtCase(MotionSourceKind::Repaired, true, true, &tel_rep_bar, &naive_or_active_px)
            && runUnifiedDoubtCase(MotionSourceKind::Repaired, true, false, &tel_unscene_fallback)
            && runUnifiedDoubtCase(MotionSourceKind::Raw, true, true, &tel_raw_bar)
            && runUnifiedDoubtCase(MotionSourceKind::Repaired, false, true, &tel_rep_unbar)) {
            const uint32_t legacy_6bit_px = tel_rep_bar.bg_unseen_px + tel_rep_bar.bg_un_used_px
                + tel_rep_bar.fg_unk_used_px + tel_rep_bar.opt4_unconf_px
                + tel_rep_bar.hook_unsure_px + tel_rep_bar.opt3_water_unsure_px;
            const double legacy_6bit_pct = 100.0 * static_cast<double>(legacy_6bit_px)
                / std::max(1.0, static_cast<double>(tel_rep_bar.active_px));

            std::ostringstream d2cs;
            d2cs << std::fixed << std::setprecision(4)
                 << "active=" << tel_rep_bar.active_px
                 << " trust_low=" << tel_rep_bar.matcher_trust_low_px
                 << " disagree=" << tel_rep_bar.odd_frame_disagree_px
                 << " undec_ord=" << tel_rep_bar.undecided_order_px
                 << " rep_unk=" << tel_rep_bar.repaired_unknown_px
                 << " (naive_or=" << naive_or_active_px
                 << ", v1_unscene_fb=" << tel_unscene_fallback.repaired_unknown_px << ")"
                 << " legacy6=" << legacy_6bit_px
                 << " union=" << tel_rep_bar.unsure_union_px
                 << " pct=" << tel_rep_bar.would_need_fallback_pct << "%";

            tc->Check(
                tel_rep_bar.active_px == 20480u
                && tel_rep_bar.matcher_trust_low_px == 256u
                && tel_rep_bar.odd_frame_disagree_px == 256u
                && tel_rep_bar.undecided_order_px == 256u
                && tel_rep_bar.repaired_unknown_px == 256u
                && naive_or_active_px == 512u
                && legacy_6bit_px == 0u
                && tel_rep_bar.unsure_union_px == 1024u
                && std::fabs(tel_rep_bar.matcher_trust_low_pct - 1.25) < 1e-4
                && std::fabs(tel_rep_bar.odd_frame_disagree_pct - 1.25) < 1e-4
                && std::fabs(tel_rep_bar.undecided_order_pct - 1.25) < 1e-4
                && std::fabs(tel_rep_bar.repaired_unknown_pct - 1.25) < 1e-4
                && std::fabs(tel_rep_bar.would_need_fallback_pct - 5.0) < 1e-4,
                "D2c Unified 10-source doubt telemetry: exact 256 px (1.2500%) on each of 4 new sources (kHasRepUnMark suppresses 256-px kUnScene decoy -> 5.0000% union)",
                d2cs.str());

            // Legacy v1 fallback proof (`kHasRepUnMark` absent -> `?? rep.un_scene` fallback counts exact 256 px):
            tc->Check(
                tel_unscene_fallback.active_px == 20480u
                && tel_unscene_fallback.repaired_unknown_px == 256u
                && tel_unscene_fallback.unsure_union_px == 1024u
                && std::fabs(tel_unscene_fallback.would_need_fallback_pct - 5.0) < 1e-4,
                "D2c Legacy v1 fallback (kHasRepUnMark unset): `?? rep.un_scene` fallback counts exact 256 px -> 5.0000% union",
                d2cs.str());

            // Mandatory In-Test Negative Control 1: Legacy 6-bit telemetry on exact same GPU readback misses all 5.0000%!
            tc->Check(
                legacy_6bit_px == 0u && legacy_6bit_pct == 0.0
                && (tel_rep_bar.would_need_fallback_pct - legacy_6bit_pct) >= 4.9999,
                "D2c NegControl legacy 6-bit telemetry reports 0.0000% and misses all 1024 px (5.0000%) of unified doubt",
                d2cs.str());

            // Mandatory In-Test Negative Control 2: motion_source == Raw gates off repaired_unknown_px (0 vs 256)!
            tc->Check(
                tel_raw_bar.active_px == 20480u
                && tel_raw_bar.repaired_unknown_px == 0u
                && tel_raw_bar.matcher_trust_low_px == 256u
                && tel_raw_bar.odd_frame_disagree_px == 256u
                && tel_raw_bar.undecided_order_px == 256u
                && tel_raw_bar.unsure_union_px == 768u
                && std::fabs(tel_raw_bar.would_need_fallback_pct - 3.75) < 1e-4,
                "D2c NegControl motion_source=Raw gates repaired_unknown_px to 0 while preserving 3.7500% on other 3 sources");

            // Mandatory In-Test Negative Control 3: opt2_black_bar=false counts all 4 bar-strip patches (512 each = 2048 px)!
            tc->Check(
                tel_rep_unbar.active_px == kW4 * kH4
                && tel_rep_unbar.matcher_trust_low_px == 512u
                && tel_rep_unbar.odd_frame_disagree_px == 512u
                && tel_rep_unbar.undecided_order_px == 512u
                && tel_rep_unbar.repaired_unknown_px == 512u
                && tel_rep_unbar.unsure_union_px == 2048u,
                "D2c NegControl unbarred run doubles all 4 new doubt counters to 512 px each (proving bar exclusion & kHasRepUnMark decoy suppression)");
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

    // D5 (Red-Team Stale doubtFlags Isolation):
    //   1. Positive control: pack WITH doubt_flags (kMatcherTrustLow | kHookUnsure) -> telemetry > 0.
    //   2. Slot reuse: UploadSourceFrame + pack WITHOUT doubt_flags -> telemetry == 0.
    //   3. Failed UploadDjPackFrame (missing fg_zone_un) after a doubt_flags pack -> clears UAV & valid mask -> 0.
    //   4. Failed UploadDjPackFrame (bad doubt_flags format) after a doubt_flags pack -> clears UAV & valid mask -> 0.
    {
        DjBaseSwitches sw = MakeL12Switches(false);
        sw.opt2_black_bar = false;
        sw.outline_pull = false;
        sw.bg_frame_agreement = false;
        sw.soft_share = false;
        const uint64_t sw_hash = ComputeSwitchHashS1ToS4(sw);
        const size_t n_half = static_cast<size_t>(kW) * static_cast<size_t>(kH);

        DjBaseGpuPipeline pipe;
        std::string err;
        if (!pipe.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err)
            || !pipe.Configure(kW4, kH4, sw, &err)) {
            tc->Check(false, "D5 Pipeline init/configure", err);
        } else {
            HostFrameBuf fA = MakeSolidFrame(kW4, kH4, 500u, 512u, 512u);
            HostFrameBuf fB = MakeSolidFrame(kW4, kH4, 500u, 512u, 512u);
            SyntheticFramePackData pk_doubt = MakeUniformPackData(kW4, kH4, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            pk_doubt.doubt_flags.assign(n_half, static_cast<uint8_t>(DoubtFlagsBits::kMatcherTrustLow | DoubtFlagsBits::kHookUnsure));
            SyntheticFramePackData pk_clean = MakeUniformPackData(kW4, kH4, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);

            auto buildLoaded = [&](const SyntheticFramePackData& d, LoadedDjPack* out_loaded) -> bool {
                DjPackHeader hdr = MakeBasePackHeader(kW4, kH4, sw_hash, DjPackStage::Final, 0u, 0u);
                std::vector<SyntheticTensorSpec> tensors;
                tensors.push_back(MakeTensorSpec("fg_zone_un", DjDxgiFormat::kR8_UINT, kW, kH, DjSwitchDepMask::kStation3CutAll, d.fg_zone_un));
                if (!d.doubt_flags.empty()) {
                    tensors.push_back(MakeTensorSpec(
                        "doubt_flags", DjDxgiFormat::kR8_UINT, kW, kH,
                        DjSwitchDepMask::kStation2All | DjSwitchDepMask::kStation3CutAll | DjSwitchDepMask::kStation3WaterAll,
                        d.doubt_flags));
                }
                tensors.push_back(MakeTensorSpec("wa_wb", DjDxgiFormat::kR32G32B32A32_FLOAT, kW, kH, DjSwitchDepMask::kStation2All, d.wa_wb));
                tensors.push_back(MakeTensorSpec("va_vb", DjDxgiFormat::kR32G32B32A32_FLOAT, kW, kH, DjSwitchDepMask::kStation2All, d.va_vb));
                tensors.push_back(MakeTensorSpec("T_mat", DjDxgiFormat::kR32_FLOAT, kW, kH, DjSwitchDepMask::kStation2All, d.t_mat));
                tensors.push_back(MakeTensorSpec("fg4_pre_pull", DjDxgiFormat::kR8_UINT, kW4, kH4, DjSwitchDepMask::kStation3CutAll, d.fg4_pre_pull));
                tensors.push_back(MakeTensorSpec("ma_mb", DjDxgiFormat::kR32G32B32A32_FLOAT, kW, kH, DjSwitchDepMask::kStation4All, d.ma_mb));
                TempFileGuard tmp("d5.djpack");
                if (!WriteBytesFile(tmp.Path(), SerializeDjPack(hdr, tensors, true))) return false;
                return LoadDjPackFile(tmp.Path(), sw_hash, true, out_loaded, &err);
            };

            StageAInputs sA{};
            sA.slot_A = 0; sA.slot_B = 1;
            StageBInputs sB{};
            sB.moment.s_eff = 0.5;
            sB.moment.avail_mask = 0x3u;
            sB.moment.active_frame_count = 2;
            sB.slot_A = 0; sB.slot_B = 1;

            LoadedDjPack loaded_doubt{}, loaded_clean{};
            const bool setup_ok = pipe.UploadSourceFrame(0, fA.View(), &err)
                && pipe.UploadSourceFrame(1, fB.View(), &err)
                && buildLoaded(pk_doubt, &loaded_doubt)
                && buildLoaded(pk_clean, &loaded_clean);
            tc->Check(setup_ok, "D5 Setup sources and LoadedDjPack buffers", err);

            if (setup_ok) {
                // Step 1: Positive control with doubt_flags uploaded to slot 0 (check live mask pre- AND post-RunStageB).
                const bool ok1_up = pipe.UploadDjPackFrame(0, 0, loaded_doubt, &err)
                    && pipe.UploadDjPackFrame(1, 1, loaded_clean, &err);
                const uint32_t doubt_mask1_pre = pipe.GetDoubtFlagsValidMask();
                const bool ok1 = ok1_up
                    && pipe.RunStageA(sA, &err)
                    && pipe.RunStageB(sB, &err);
                const uint32_t doubt_mask1 = pipe.GetDoubtFlagsValidMask();
                const FallbackTelemetry tel1 = pipe.GetFallbackTelemetry();
                tc->Check(
                    ok1 && ((doubt_mask1_pre & 1u) != 0u) && ((doubt_mask1_pre & 2u) == 0u)
                        && ((doubt_mask1 & 1u) != 0u) && ((doubt_mask1 & 2u) == 0u)
                        && tel1.matcher_trust_low_px > 0u && tel1.hook_unsure_px > 0u,
                    "D5 PosControl doubt_flags populated in ring_slot=0 reports matcher_trust_low_px > 0, hook_unsure_px > 0 & live valid bit 0 pre/post RunStageB",
                    "mask_pre=" + std::to_string(doubt_mask1_pre) + " mask_post=" + std::to_string(doubt_mask1)
                    + " trust_low=" + std::to_string(tel1.matcher_trust_low_px)
                    + " hook=" + std::to_string(tel1.hook_unsure_px));

                // Step 2: Reuse ring_slot=0 via UploadSourceFrame + pack WITHOUT doubt_flags (pre- AND post-RunStageB).
                const bool ok2_src = pipe.UploadSourceFrame(0, fA.View(), &err);
                const uint32_t doubt_mask2_after_src = pipe.GetDoubtFlagsValidMask();
                const bool ok2_clean = ok2_src && pipe.UploadDjPackFrame(0, 0, loaded_clean, &err);
                const uint32_t doubt_mask2_pre = pipe.GetDoubtFlagsValidMask();
                const bool ok2 = ok2_clean
                    && pipe.RunStageA(sA, &err)
                    && pipe.RunStageB(sB, &err);
                const uint32_t doubt_mask2_after_clean = pipe.GetDoubtFlagsValidMask();
                const FallbackTelemetry tel2 = pipe.GetFallbackTelemetry();
                tc->Check(
                    ok2 && ((doubt_mask2_after_src & 1u) == 0u) && ((doubt_mask2_pre & 1u) == 0u)
                        && ((doubt_mask2_after_clean & 1u) == 0u)
                        && tel2.matcher_trust_low_px == 0u && tel2.hook_unsure_px == 0u
                        && tel2.undecided_order_px == 0u && tel2.repaired_unknown_px == 0u,
                    "D5 Reuse ring_slot=0 via UploadSourceFrame + pack without doubt_flags clears stale doubt flags & live valid bit 0 pre/post RunStageB",
                    "mask_src=" + std::to_string(doubt_mask2_after_src) + " mask_pre=" + std::to_string(doubt_mask2_pre)
                    + " mask_clean=" + std::to_string(doubt_mask2_after_clean)
                    + " trust_low=" + std::to_string(tel2.matcher_trust_low_px) + " hook=" + std::to_string(tel2.hook_unsure_px));

                // Step 3: Upload doubt_flags again (re-arm), then fail UploadDjPackFrame (missing fg_zone_un).
                const bool ok3_up = pipe.UploadDjPackFrame(0, 0, loaded_doubt, &err);
                const uint32_t doubt_mask3_arm_pre = pipe.GetDoubtFlagsValidMask();
                const bool ok3_arm = ok3_up
                    && pipe.RunStageA(sA, &err)
                    && pipe.RunStageB(sB, &err);
                const uint32_t doubt_mask3_arm = pipe.GetDoubtFlagsValidMask();
                const FallbackTelemetry tel3_arm = pipe.GetFallbackTelemetry();
                LoadedDjPack bad_missing_fg = loaded_clean;
                auto it_fg = bad_missing_fg.index_by_name.find("fg_zone_un");
                if (it_fg != bad_missing_fg.index_by_name.end()) {
                    const size_t rm_idx = it_fg->second;
                    bad_missing_fg.tensors.erase(bad_missing_fg.tensors.begin() + static_cast<std::ptrdiff_t>(rm_idx));
                    bad_missing_fg.index_by_name.clear();
                    for (size_t i = 0; i < bad_missing_fg.tensors.size(); ++i) {
                        bad_missing_fg.index_by_name[bad_missing_fg.tensors[i].name] = i;
                    }
                }
                std::string fail_err;
                const bool fail_ret = pipe.UploadDjPackFrame(0, 0, bad_missing_fg, &fail_err);
                const uint32_t doubt_mask3_post_up = pipe.GetDoubtFlagsValidMask();
                const bool ok3_post = pipe.RunStageB(sB, &err);
                const uint32_t doubt_mask3_post_run = pipe.GetDoubtFlagsValidMask();
                const FallbackTelemetry tel3_post = pipe.GetFallbackTelemetry();
                tc->Check(
                    ok3_arm && ((doubt_mask3_arm_pre & 1u) != 0u) && ((doubt_mask3_arm & 1u) != 0u)
                        && tel3_arm.matcher_trust_low_px > 0u
                        && !fail_ret && !fail_err.empty()
                        && ((doubt_mask3_post_up & 1u) == 0u)
                        && ok3_post && ((doubt_mask3_post_run & 1u) == 0u)
                        && tel3_post.matcher_trust_low_px == 0u && tel3_post.hook_unsure_px == 0u,
                    "D5 Failed UploadDjPackFrame (missing fg_zone_un) returns false and clears stale doubtFlags & live valid bit 0 pre/post RunStageB",
                    "arm_pre=" + std::to_string(doubt_mask3_arm_pre) + " arm_post=" + std::to_string(doubt_mask3_arm)
                    + " post_up=" + std::to_string(doubt_mask3_post_up) + " post_run=" + std::to_string(doubt_mask3_post_run)
                    + " arm=" + std::to_string(tel3_arm.matcher_trust_low_px)
                    + " post=" + std::to_string(tel3_post.matcher_trust_low_px)
                    + " err=" + fail_err);

                // Step 4: Re-arm doubt_flags, then fail UploadDjPackFrame on bad doubt_flags format.
                const bool ok4_up = pipe.UploadDjPackFrame(0, 0, loaded_doubt, &err);
                const uint32_t doubt_mask4_arm_pre = pipe.GetDoubtFlagsValidMask();
                const bool ok4_arm = ok4_up && pipe.RunStageB(sB, &err);
                const uint32_t doubt_mask4_arm_post = pipe.GetDoubtFlagsValidMask();
                LoadedDjPack bad_doubt_fmt = loaded_doubt;
                auto it_df = bad_doubt_fmt.index_by_name.find("doubt_flags");
                if (it_df != bad_doubt_fmt.index_by_name.end()) {
                    bad_doubt_fmt.tensors[it_df->second].dxgi_format = DjDxgiFormat::kR16_UNORM;
                }
                std::string fail_df_err;
                const bool fail_df_ret = pipe.UploadDjPackFrame(0, 0, bad_doubt_fmt, &fail_df_err);
                const uint32_t doubt_mask4_post_up = pipe.GetDoubtFlagsValidMask();
                const bool ok4_post = pipe.RunStageB(sB, &err);
                const uint32_t doubt_mask4_post_run = pipe.GetDoubtFlagsValidMask();
                const FallbackTelemetry tel4_post = pipe.GetFallbackTelemetry();
                tc->Check(
                    ok4_arm && ((doubt_mask4_arm_pre & 1u) != 0u) && ((doubt_mask4_arm_post & 1u) != 0u)
                        && !fail_df_ret && !fail_df_err.empty()
                        && ((doubt_mask4_post_up & 1u) == 0u)
                        && ok4_post && ((doubt_mask4_post_run & 1u) == 0u)
                        && tel4_post.matcher_trust_low_px == 0u && tel4_post.hook_unsure_px == 0u,
                    "D5 Failed UploadDjPackFrame (bad doubt_flags format) returns false and clears stale doubtFlags & live valid bit 0 pre/post RunStageB",
                    "arm_pre=" + std::to_string(doubt_mask4_arm_pre) + " arm_post=" + std::to_string(doubt_mask4_arm_post)
                    + " post_up=" + std::to_string(doubt_mask4_post_up) + " post_run=" + std::to_string(doubt_mask4_post_run)
                    + " post=" + std::to_string(tel4_post.matcher_trust_low_px) + " err=" + fail_df_err);
            }
        }
    }

    // D6 (Red-Team UploadDjPackFrame uploadOpt format / dimension / row_pitch / buffer validation):
    {
        constexpr uint32_t kDW4 = 64u;
        constexpr uint32_t kDH4 = 64u;
        constexpr uint32_t kDW = kDW4 / 2u;
        constexpr uint32_t kDH = kDH4 / 2u;
        DjBaseSwitches sw = MakeL12Switches(false);
        const uint64_t sw_hash = ComputeSwitchHashS1ToS4(sw);

        DjBaseGpuPipeline pipe;
        std::string err;
        if (!pipe.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err)
            || !pipe.Configure(kDW4, kDH4, sw, &err)) {
            tc->Check(false, "D6 Pipeline init/configure", err);
        } else {
            SyntheticFramePackData d = MakeUniformPackData(kDW4, kDH4, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            DjPackHeader hdr = MakeBasePackHeader(kDW4, kDH4, sw_hash, DjPackStage::Final, 0u, 0u);
            std::vector<SyntheticTensorSpec> tensors;
            tensors.push_back(MakeTensorSpec("fg_zone_un", DjDxgiFormat::kR8_UINT, kDW, kDH, DjSwitchDepMask::kStation3CutAll, d.fg_zone_un));
            tensors.push_back(MakeTensorSpec("wa_wb", DjDxgiFormat::kR32G32B32A32_FLOAT, kDW, kDH, DjSwitchDepMask::kStation2All, d.wa_wb));
            tensors.push_back(MakeTensorSpec("va_vb", DjDxgiFormat::kR32G32B32A32_FLOAT, kDW, kDH, DjSwitchDepMask::kStation2All, d.va_vb));
            tensors.push_back(MakeTensorSpec("T_mat", DjDxgiFormat::kR32_FLOAT, kDW, kDH, DjSwitchDepMask::kStation2All, d.t_mat));
            tensors.push_back(MakeTensorSpec("fg4_pre_pull", DjDxgiFormat::kR8_UINT, kDW4, kDH4, DjSwitchDepMask::kStation3CutAll, d.fg4_pre_pull));
            tensors.push_back(MakeTensorSpec("ma_mb", DjDxgiFormat::kR32G32B32A32_FLOAT, kDW, kDH, DjSwitchDepMask::kStation4All, d.ma_mb));
            TempFileGuard tmp("d6.djpack");
            LoadedDjPack valid_pack{};
            const bool loaded_ok = WriteBytesFile(tmp.Path(), SerializeDjPack(hdr, tensors, true))
                && LoadDjPackFile(tmp.Path(), sw_hash, true, &valid_pack, &err)
                && pipe.UploadDjPackFrame(0, 0, valid_pack, &err);
            tc->Check(loaded_ok, "D6 PosControl valid LoadedDjPack uploads cleanly", err);

            auto checkBadMutation = [&](const char* label, const char* tensor_name, auto mutateFn) {
                LoadedDjPack bad = valid_pack;
                auto it = bad.index_by_name.find(tensor_name);
                if (it == bad.index_by_name.end()) {
                    tc->Check(false, std::string("D6 Mutation missing tensor ") + tensor_name);
                    return;
                }
                mutateFn(&bad.tensors[it->second]);
                std::string m_err;
                const bool ok = pipe.UploadDjPackFrame(0, 0, bad, &m_err);
                tc->Check(!ok && !m_err.empty(), std::string("D6 Reject ") + label, m_err);
            };

            checkBadMutation("wa_wb bad format kR16_UNORM", "wa_wb", [](DjPackTensorView* tv) {
                tv->dxgi_format = DjDxgiFormat::kR16_UNORM;
            });
            checkBadMutation("fg4_pre_pull wrong width", "fg4_pre_pull", [](DjPackTensorView* tv) {
                tv->width -= 1u;
            });
            checkBadMutation("fg4_pre_pull wrong height", "fg4_pre_pull", [](DjPackTensorView* tv) {
                tv->height /= 2u;
            });
            checkBadMutation("fg_zone_un row_pitch too small", "fg_zone_un", [](DjPackTensorView* tv) {
                tv->row_pitch -= 1u;
            });
            checkBadMutation("fg_zone_un truncated byte_size", "fg_zone_un", [](DjPackTensorView* tv) {
                const uint64_t bpp = BytesPerTexelForDjFormat(tv->dxgi_format);
                const uint64_t min_pitch = static_cast<uint64_t>(tv->width) * bpp;
                tv->byte_size = static_cast<size_t>(
                    static_cast<uint64_t>(tv->row_pitch) * static_cast<uint64_t>(tv->height - 1u) + min_pitch - 1u);
            });
            checkBadMutation("ma_mb null raw_bytes with nonzero byte_size", "ma_mb", [](DjPackTensorView* tv) {
                tv->raw_bytes = nullptr;
            });
            checkBadMutation("ma_mb valid raw_bytes with zero byte_size", "ma_mb", [](DjPackTensorView* tv) {
                tv->byte_size = 0u;
            });
            checkBadMutation("ma_mb truncated byte_size (1 byte short)", "ma_mb", [](DjPackTensorView* tv) {
                const uint64_t bpp = BytesPerTexelForDjFormat(tv->dxgi_format);
                const uint64_t min_pitch = static_cast<uint64_t>(tv->width) * bpp;
                tv->byte_size = static_cast<size_t>(
                    static_cast<uint64_t>(tv->row_pitch) * static_cast<uint64_t>(tv->height - 1u) + min_pitch - 1u);
            });

            // D6b (M4: UploadDjPairSidecar validation & atomic rejection preserving prior valid sidecar):
            DjBaseSwitches sw_w = MakeL12Switches(false);
            sw_w.opt2_black_bar = false;
            sw_w.outline_pull = false;
            sw_w.bg_frame_agreement = false;
            sw_w.soft_share = false;
            sw_w.opt3_water_alone = true;
            const uint64_t sw_w_hash = ComputeSwitchHashS1ToS4(sw_w);
            DjBaseGpuPipeline pipe_w;
            std::string w_err;
            const bool pw_ok = pipe_w.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &w_err)
                && pipe_w.Configure(kDW4, kDH4, sw_w, &w_err);
            tc->Check(pw_ok, "D6b Water pipeline init/configure", w_err);
            if (pw_ok) {
                const size_t n_full = static_cast<size_t>(kDW4) * kDH4;
                const size_t n_half = static_cast<size_t>(kDW) * kDH;
                auto buildPair = [&](uint16_t of_code, uint32_t idx_val, LoadedDjPair* out_pair) -> bool {
                    DjPairHeader ph{};
                    std::memcpy(ph.magic, kDjPairMagic, sizeof(kDjPairMagic));
                    ph.version = kDjPairVersion;
                    ph.pair_k = 0;
                    ph.water_mode = static_cast<uint32_t>(DjPairWaterMode::BaseF);
                    ph.W4 = kDW4; ph.H4 = kDH4; ph.W = kDW; ph.H = kDH;
                    ph.flags = DjPairFlags::kHasIdxF;
                    ph.switch_hash_s1_s4 = sw_w_hash;
                    std::vector<uint16_t> o_f(n_full, Code10ToMsb16(of_code));
                    std::vector<uint16_t> c_f(n_half * 2u, Code10ToMsb16(512u));
                    std::vector<uint8_t> fr_f(n_full, 0u);
                    std::vector<uint32_t> idx_f(n_full, idx_val);
                    std::vector<SyntheticTensorSpec> pt;
                    pt.push_back(MakeTensorSpec("O_F", DjDxgiFormat::kR16_UNORM, kDW4, kDH4, 0u, o_f));
                    pt.push_back(MakeTensorSpec("C_F", DjDxgiFormat::kR16G16_UNORM, kDW, kDH, 0u, c_f));
                    pt.push_back(MakeTensorSpec("fr_F", DjDxgiFormat::kR8_UINT, kDW4, kDH4, 0u, fr_f));
                    pt.push_back(MakeTensorSpec("idx_F", DjDxgiFormat::kR32_UINT, kDW4, kDH4, 0u, idx_f));
                    TempFileGuard fp("d6b.djpair");
                    if (!WriteBytesFile(fp.Path(), SerializeDjPair(ph, pt, true))) return false;
                    return LoadDjPairFile(fp.Path(), sw_w_hash, true, out_pair, &w_err);
                };

                LoadedDjPair valid_pair{}, overwrite_pair{};
                const bool pairs_ok = buildPair(700u, 42u, &valid_pair)
                    && buildPair(111u, 99u, &overwrite_pair)
                    && pipe_w.UploadDjPairSidecar(valid_pair, &w_err);
                tc->Check(pairs_ok, "D6b PosControl valid .djpair uploads cleanly", w_err);

                if (pairs_ok) {
                    auto checkBadPairMutation = [&](const char* label, const char* tensor_name, auto mutateFn) {
                        LoadedDjPair bad = overwrite_pair;
                        auto it = bad.index_by_name.find(tensor_name);
                        if (it == bad.index_by_name.end()) {
                            tc->Check(false, std::string("D6b Mutation missing tensor ") + tensor_name);
                            return;
                        }
                        mutateFn(&bad.tensors[it->second]);
                        std::string m_err;
                        const bool ok = pipe_w.UploadDjPairSidecar(bad, &m_err);
                        tc->Check(!ok && !m_err.empty(), std::string("D6b Reject sidecar ") + label, m_err);
                    };
                    auto truncate1 = [](DjPackTensorView* tv) {
                        const uint64_t bpp = BytesPerTexelForDjFormat(tv->dxgi_format);
                        const uint64_t min_pitch = static_cast<uint64_t>(tv->width) * bpp;
                        tv->byte_size = static_cast<size_t>(
                            static_cast<uint64_t>(tv->row_pitch) * static_cast<uint64_t>(tv->height - 1u) + min_pitch - 1u);
                    };

                    checkBadPairMutation("O_F bad format", "O_F", [](DjPackTensorView* tv) { tv->dxgi_format = DjDxgiFormat::kR8_UINT; });
                    checkBadPairMutation("O_F wrong width", "O_F", [](DjPackTensorView* tv) { tv->width -= 1u; });
                    checkBadPairMutation("O_F truncated byte_size", "O_F", truncate1);
                    checkBadPairMutation("C_F bad format", "C_F", [](DjPackTensorView* tv) { tv->dxgi_format = DjDxgiFormat::kR16_UNORM; });
                    checkBadPairMutation("C_F wrong height", "C_F", [](DjPackTensorView* tv) { tv->height /= 2u; });
                    checkBadPairMutation("C_F truncated byte_size", "C_F", truncate1);
                    checkBadPairMutation("fr_F bad format", "fr_F", [](DjPackTensorView* tv) { tv->dxgi_format = DjDxgiFormat::kR16_UNORM; });
                    checkBadPairMutation("fr_F truncated byte_size", "fr_F", truncate1);
                    checkBadPairMutation("idx_F bad format", "idx_F", [](DjPackTensorView* tv) { tv->dxgi_format = DjDxgiFormat::kR8_UINT; });
                    checkBadPairMutation("idx_F wrong width", "idx_F", [](DjPackTensorView* tv) { tv->width -= 1u; });
                    // Keep this last so it immediately precedes the atomic non-clobber readback proof!
                    checkBadPairMutation("idx_F truncated byte_size", "idx_F", truncate1);

                    // Atomic non-clobber proof (M4): after failed UploadDjPairSidecar(overwrite_pair with bad idx_F),
                    // running Stage B on water pixels MUST still read O_F=700 & idx_F=42 (NOT overwritten 111!).
                    HostFrameBuf wfA = MakeSolidFrame(kDW4, kDH4, 400u, 512u, 512u);
                    HostFrameBuf wfB = MakeSolidFrame(kDW4, kDH4, 400u, 512u, 512u);
                    SyntheticFramePackData wpk = MakeUniformPackData(kDW4, kDH4, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
                    wpk.fg_zone_un.assign(n_half, FgZoneUnBits::kWaterMask);
                    StageAInputs wsA{};
                    wsA.slot_A = 0; wsA.slot_B = 1; wsA.has_water = true; wsA.water_hold_film = false;
                    StageBInputs wsB{};
                    wsB.moment.s_eff = 0.5; wsB.moment.avail_mask = 0x3u; wsB.moment.active_frame_count = 2;
                    wsB.slot_A = 0; wsB.slot_B = 1; wsB.has_water = true; wsB.water_hold_film = false;
                    std::vector<uint16_t> out_y, out_uv;
                    std::vector<uint32_t> out_fr;
                    const bool run_w_ok = pipe_w.UploadSourceFrame(0, wfA.View(), &w_err)
                        && pipe_w.UploadSourceFrame(1, wfB.View(), &w_err)
                        && LoadSyntheticPackIntoPipeline(&pipe_w, 0, 0, kDW4, kDH4, sw_w_hash, DjPackStage::Final, wpk, &w_err)
                        && LoadSyntheticPackIntoPipeline(&pipe_w, 1, 1, kDW4, kDH4, sw_w_hash, DjPackStage::Final, wpk, &w_err)
                        && pipe_w.RunStageA(wsA, &w_err)
                        && pipe_w.RunStageB(wsB, &w_err)
                        && pipe_w.ReadbackFrame(&out_y, &out_uv, &w_err)
                        && pipe_w.ReadbackFrIdx(&out_fr, &w_err);
                    const uint16_t exp_y = Code10ToMsb16(700u);
                    const uint32_t mid_idx = (kDH4 / 2u) * kDW4 + (kDW4 / 2u);
                    const bool preserved = run_w_ok && out_y.size() == n_full && out_fr.size() == n_full
                        && out_y[mid_idx] == exp_y && (out_fr[mid_idx] & 0x007FFFFFu) == 42u;
                    tc->Check(
                        preserved,
                        "D6b M4 Atomic UploadDjPairSidecar failure on idx_F does NOT clobber prior valid O_F=700 / idx_F=42",
                        "run_ok=" + std::to_string(run_w_ok ? 1 : 0)
                        + " got_y=" + std::to_string(run_w_ok && !out_y.empty() ? out_y[mid_idx] : 0u)
                        + " got_idx=" + std::to_string(run_w_ok && !out_fr.empty() ? (out_fr[mid_idx] & 0x007FFFFFu) : 0u));
                }
            }
        }
    }

    // D7a (Red-Team EncodeSnorm16Exact Boundary, Half-LSB Tie & Clamp Proof against real Coord.hlsli):
    {
        static const char* kEncodeSnormTestHlsl = R"HLSL(
#include "Coord.hlsli"
StructuredBuffer<float4> tIn : register(t0);
RWTexture2D<float4> uOutF4 : register(u0);
RWTexture2D<snorm float4> uOutSnorm : register(u1);
RWTexture2D<float2> uOutF2 : register(u2);
[numthreads(8, 1, 1)]
void CSTestEncodeSnorm16Exact(uint3 id : SV_DispatchThreadID) {
    uint count = 0u, stride = 0u;
    tIn.GetDimensions(count, stride);
    if (id.x >= count || id.y >= 1u) return;
    float4 v = tIn[id.x];
    uOutF4[int2(id.x, 0)] = EncodeSnorm16Exact(v);
    uOutSnorm[int2(id.x, 0)] = EncodeSnorm16Exact(v);
    uOutF2[int2(id.x, 0)] = EncodeSnorm16Exact(v.xy);
}
)HLSL";
        MultiDirD3DInclude inc_handler(std::filesystem::path(cli.shader_dir), { cli.shader_dir });
        ComPtr<ID3DBlob> code, msgs;
        const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
        const HRESULT hr_c = D3DCompile(
            kEncodeSnormTestHlsl, std::strlen(kEncodeSnormTestHlsl),
            "CSTestEncodeSnorm16Exact.hlsl", nullptr, &inc_handler,
            "CSTestEncodeSnorm16Exact", "cs_5_0", flags, 0, &code, &msgs);
        std::string c_err = (msgs && msgs->GetBufferPointer()) ? static_cast<const char*>(msgs->GetBufferPointer()) : "";
        ComPtr<ID3D11ComputeShader> cs_enc;
        const bool compiled = SUCCEEDED(hr_c)
            && SUCCEEDED(gpu.device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, cs_enc.GetAddressOf()));
        tc->Check(compiled, "D7a Compile CSTestEncodeSnorm16Exact with Coord.hlsli (/WX)", c_err);

        if (compiled) {
            constexpr float kInvS = 1.0f / 32767.0f;
            const float qnan = std::numeric_limits<float>::quiet_NaN();
            const float pinf = std::numeric_limits<float>::infinity();
            const std::vector<std::array<float, 4>> inputs = {
                { 0.0f, 1.0f, -1.0f, 12345.0f * kInvS },
                { 1.5f, -2.5f, 100.0f, -100.0f },
                { 0.5f * kInvS, 1.5f * kInvS, 2.5f * kInvS, 3.5f * kInvS },
                { -0.5f * kInvS, -1.5f * kInvS, -2.5f * kInvS, -32767.0f * kInvS },
                { qnan, pinf, -pinf, -qnan },
            };
            const std::vector<std::array<int16_t, 4>> expected_i16 = {
                { 0, 32767, -32767, 12345 },
                { 32767, -32767, 32767, -32767 },
                { 0, 2, 2, 4 },
                { 0, -2, -2, -32767 },
                { 0, 0, 0, 0 },
            };
            const uint32_t n_vec = static_cast<uint32_t>(inputs.size());
            D3D11_BUFFER_DESC sbd{};
            sbd.ByteWidth = static_cast<UINT>(n_vec * sizeof(float) * 4u);
            sbd.Usage = D3D11_USAGE_IMMUTABLE;
            sbd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            sbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            sbd.StructureByteStride = static_cast<UINT>(sizeof(float) * 4u);
            D3D11_SUBRESOURCE_DATA init_d{};
            init_d.pSysMem = inputs.data();
            ComPtr<ID3D11Buffer> in_buf;
            ComPtr<ID3D11ShaderResourceView> in_srv;
            SimpleTex out_f4{}, out_snorm{}, out_f2{};
            const bool res_ok = SUCCEEDED(gpu.device->CreateBuffer(&sbd, &init_d, in_buf.GetAddressOf()))
                && SUCCEEDED(gpu.device->CreateShaderResourceView(in_buf.Get(), nullptr, in_srv.GetAddressOf()))
                && CreateSimpleTex(gpu.device.Get(), n_vec, 1u, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &out_f4)
                && CreateSimpleTex(gpu.device.Get(), n_vec, 1u, DXGI_FORMAT_R16G16B16A16_SNORM, true, &out_snorm)
                && CreateSimpleTex(gpu.device.Get(), n_vec, 1u, DXGI_FORMAT_R32G32_FLOAT, true, &out_f2);
            tc->Check(res_ok, "D7a Allocate EncodeSnorm16Exact test resources");

            if (res_ok) {
                ID3D11ShaderResourceView* srvs[1] = { in_srv.Get() };
                ID3D11UnorderedAccessView* uavs[3] = { out_f4.uav.Get(), out_snorm.uav.Get(), out_f2.uav.Get() };
                gpu.ctx->CSSetShader(cs_enc.Get(), nullptr, 0);
                gpu.ctx->CSSetShaderResources(0, 1, srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
                gpu.ctx->Dispatch(1u, 1u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<float> got_f4, got_f2;
                std::vector<int16_t> got_i16;
                if (ReadbackSimpleTex(gpu, out_f4, 4u, &got_f4)
                    && ReadbackSimpleTex(gpu, out_snorm, 4u, &got_i16)
                    && ReadbackSimpleTex(gpu, out_f2, 2u, &got_f2)) {
                    uint32_t bad_f4 = 0u, bad_i16 = 0u, bad_f2 = 0u;
                    for (uint32_t i = 0u; i < n_vec; ++i) {
                        for (uint32_t c = 0u; c < 4u; ++c) {
                            const int16_t exp_q = expected_i16[i][c];
                            const float exp_f = static_cast<float>(exp_q) * kInvS;
                            if (got_i16[i * 4u + c] != exp_q) ++bad_i16;
                            if (!(std::isfinite(got_f4[i * 4u + c]) && std::fabs(got_f4[i * 4u + c] - exp_f) <= 1e-7f)) ++bad_f4;
                            if (c < 2u && !(std::isfinite(got_f2[i * 2u + c]) && std::fabs(got_f2[i * 2u + c] - exp_f) <= 1e-7f)) ++bad_f2;
                        }
                    }
                    tc->Check(
                        bad_f4 == 0u && bad_i16 == 0u && bad_f2 == 0u,
                        "D7a EncodeSnorm16Exact(float2|float4) exact round-trip, clamp [-1,1], NaN/Inf->0 & even-tie rounding",
                        "bad_f4=" + std::to_string(bad_f4) + " bad_i16=" + std::to_string(bad_i16)
                        + " bad_f2=" + std::to_string(bad_f2));
                } else {
                    tc->Check(false, "D7a ReadbackSimpleTex failed");
                }
            }
        }
    }

    // D7b (Red-Team CSPasteBLuma & CSPasteBChroma NaN/Inf pq/pa Safety against real Station6_Draw.hlsl):
    {
        struct alignas(16) CbDrawParamsTest {
            uint32_t gW4, gH4, gW, gH;
            float gSEff;
            uint32_t gUseSoftShare, gUseOpt5, gUseKeep;
            uint32_t gPartPixelLuma, gHasPrefilterA, gHasPrefilterB, gHasWo;
            uint32_t gOpt4Hold, gWaterMode, gWriteP4, gPad1;
        };
        static_assert(sizeof(CbDrawParamsTest) == 64, "CbDrawParamsTest must match Station6_Draw.hlsl DrawParams");

        const std::string draw_path = cli.shader_dir + "\\Station6_Draw.hlsl";
        ComPtr<ID3D11ComputeShader> cs_pb_luma, cs_pb_chroma;
        std::string sh_err;
        const bool compiled = CompileTestCS(gpu.device.Get(), draw_path, "CSPasteBLuma", &cs_pb_luma, &sh_err, { cli.shader_dir })
            && CompileTestCS(gpu.device.Get(), draw_path, "CSPasteBChroma", &cs_pb_chroma, &sh_err, { cli.shader_dir });
        tc->Check(compiled, "D7b Compile real Station6_Draw.hlsl CSPasteBLuma/CSPasteBChroma (/WX)", sh_err);

        if (compiled) {
            constexpr uint32_t kNW4 = 16u;
            constexpr uint32_t kNH4 = 16u;
            constexpr uint32_t kNW = kNW4 / 2u;
            constexpr uint32_t kNH = kNH4 / 2u;
            constexpr uint32_t kSentinelY = 333u;
            constexpr uint32_t kSentinelU = 444u;
            constexpr uint32_t kSentinelV = 555u;
            constexpr uint32_t kSentinelFrIdx = 0x05A5A5A5u;
            constexpr uint32_t kSrcValY = 900u;
            constexpr uint32_t kSrcValU = 800u;
            constexpr uint32_t kSrcValV = 200u;

            SimpleTex t_src_yb{}, t_src_uvb{}, t_fg4p{}, t_fg4q{}, t_mambq{};
            SimpleTex u_out_y{}, u_out_uv{}, u_fr_idx{};
            const bool tex_ok = CreateSimpleTex(gpu.device.Get(), kNW4, kNH4, DXGI_FORMAT_R16_UNORM, false, &t_src_yb)
                && CreateSimpleTex(gpu.device.Get(), kNW, kNH, DXGI_FORMAT_R16G16_UNORM, false, &t_src_uvb)
                && CreateSimpleTex(gpu.device.Get(), kNW4, kNH4, DXGI_FORMAT_R8_UINT, false, &t_fg4p)
                && CreateSimpleTex(gpu.device.Get(), kNW4, kNH4, DXGI_FORMAT_R8_UINT, false, &t_fg4q)
                && CreateSimpleTex(gpu.device.Get(), kNW, kNH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_mambq)
                && CreateSimpleTex(gpu.device.Get(), kNW4, kNH4, DXGI_FORMAT_R16_UNORM, true, &u_out_y)
                && CreateSimpleTex(gpu.device.Get(), kNW, kNH, DXGI_FORMAT_R16G16_UNORM, true, &u_out_uv)
                && CreateSimpleTex(gpu.device.Get(), kNW4, kNH4, DXGI_FORMAT_R32_UINT, true, &u_fr_idx);
            tc->Check(tex_ok, "D7b Create CSPasteB NaN-safety test textures");

            if (tex_ok) {
                std::vector<uint16_t> src_y(kNW4 * kNH4, Code10ToMsb16(kSrcValY));
                std::vector<uint16_t> src_uv(kNW * kNH * 2u, 0u);
                std::vector<uint16_t> init_y(kNW4 * kNH4, Code10ToMsb16(kSentinelY));
                std::vector<uint16_t> init_uv(kNW * kNH * 2u, 0u);
                for (size_t i = 0u; i < kNW * kNH; ++i) {
                    src_uv[i * 2u + 0u] = Code10ToMsb16(kSrcValU);
                    src_uv[i * 2u + 1u] = Code10ToMsb16(kSrcValV);
                    init_uv[i * 2u + 0u] = Code10ToMsb16(kSentinelU);
                    init_uv[i * 2u + 1u] = Code10ToMsb16(kSentinelV);
                }
                std::vector<uint8_t> fg_all(kNW4 * kNH4, Fg4PrePullBits::kFg4PrePull);
                std::vector<uint32_t> init_fr(kNW4 * kNH4, kSentinelFrIdx);
                std::vector<float> mamb_q(kNW * kNH * 4u, 0.0f);
                const float qnan = std::numeric_limits<float>::quiet_NaN();
                const float pinf = std::numeric_limits<float>::infinity();
                for (uint32_t yh = 0u; yh < kNH; ++yh) {
                    for (uint32_t xh = 0u; xh < kNW; ++xh) {
                        const size_t base = (static_cast<size_t>(yh) * kNW + xh) * 4u;
                        if (yh < 2u) {
                            mamb_q[base + 2u] = qnan;
                            mamb_q[base + 3u] = qnan;
                        } else if (yh < 4u) {
                            mamb_q[base + 2u] = pinf;
                            mamb_q[base + 3u] = -pinf;
                        } else {
                            // Valid (0, 0) rows serve as positive control proving Paste B truly executes.
                            mamb_q[base + 2u] = 0.0f;
                            mamb_q[base + 3u] = 0.0f;
                        }
                    }
                }
                gpu.ctx->UpdateSubresource(t_src_yb.tex.Get(), 0, nullptr, src_y.data(), kNW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_src_uvb.tex.Get(), 0, nullptr, src_uv.data(), kNW * 2u * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_fg4p.tex.Get(), 0, nullptr, fg_all.data(), kNW4 * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_fg4q.tex.Get(), 0, nullptr, fg_all.data(), kNW4 * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_mambq.tex.Get(), 0, nullptr, mamb_q.data(), kNW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(u_out_y.tex.Get(), 0, nullptr, init_y.data(), kNW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(u_out_uv.tex.Get(), 0, nullptr, init_uv.data(), kNW * 2u * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(u_fr_idx.tex.Get(), 0, nullptr, init_fr.data(), kNW4 * sizeof(uint32_t), 0);

                CbDrawParamsTest cbd{};
                cbd.gW4 = kNW4;
                cbd.gH4 = kNH4;
                cbd.gW = kNW;
                cbd.gH = kNH;
                cbd.gSEff = 0.5f;
                cbd.gPartPixelLuma = 0u;
                cbd.gWriteP4 = 0u;
                UploadCb(gpu, cbd);
                ID3D11SamplerState* smps[1] = { gpu.linear_clamp.Get() };
                gpu.ctx->CSSetSamplers(0, 1, smps);
                ID3D11ShaderResourceView* srvs[12] = {};
                srvs[4] = t_src_yb.srv.Get();
                srvs[5] = t_src_uvb.srv.Get();
                srvs[8] = t_fg4p.srv.Get();
                srvs[9] = t_fg4q.srv.Get();
                srvs[11] = t_mambq.srv.Get();
                ID3D11UnorderedAccessView* uavs[3] = { u_out_y.uav.Get(), u_out_uv.uav.Get(), u_fr_idx.uav.Get() };
                gpu.ctx->CSSetShaderResources(0, 12, srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
                gpu.ctx->CSSetShader(cs_pb_luma.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kNW4 + 7u) / 8u, (kNH4 + 7u) / 8u, 1u);
                gpu.ctx->CSSetShader(cs_pb_chroma.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kNW + 7u) / 8u, (kNH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<uint16_t> got_y, got_uv;
                std::vector<uint32_t> got_fr;
                if (ReadbackSimpleTex(gpu, u_out_y, 1u, &got_y)
                    && ReadbackSimpleTex(gpu, u_out_uv, 2u, &got_uv)
                    && ReadbackSimpleTex(gpu, u_fr_idx, 1u, &got_fr)) {
                    uint32_t nan_corrupt_y = 0u, nan_corrupt_fr = 0u, nan_corrupt_uv = 0u;
                    uint32_t pos_ok_y = 0u, pos_ok_uv = 0u;
                    for (uint32_t y4 = 0u; y4 < kNH4; ++y4) {
                        for (uint32_t x4 = 0u; x4 < kNW4; ++x4) {
                            const size_t i = static_cast<size_t>(y4) * kNW4 + x4;
                            if (y4 < 8u) {
                                if (got_y[i] != Code10ToMsb16(kSentinelY)) ++nan_corrupt_y;
                                if (got_fr[i] != kSentinelFrIdx) ++nan_corrupt_fr;
                            } else if (y4 >= 10u) {
                                if (got_y[i] == Code10ToMsb16(kSrcValY) && got_fr[i] != kSentinelFrIdx) ++pos_ok_y;
                            }
                        }
                    }
                    for (uint32_t yh = 0u; yh < kNH; ++yh) {
                        for (uint32_t xh = 0u; xh < kNW; ++xh) {
                            const size_t i = (static_cast<size_t>(yh) * kNW + xh) * 2u;
                            if (yh < 4u) {
                                if (got_uv[i + 0u] != Code10ToMsb16(kSentinelU)
                                    || got_uv[i + 1u] != Code10ToMsb16(kSentinelV)) {
                                    ++nan_corrupt_uv;
                                }
                            } else if (yh >= 5u) {
                                if (got_uv[i + 0u] == Code10ToMsb16(kSrcValU)
                                    && got_uv[i + 1u] == Code10ToMsb16(kSrcValV)) {
                                    ++pos_ok_uv;
                                }
                            }
                        }
                    }
                    tc->Check(
                        nan_corrupt_y == 0u && nan_corrupt_fr == 0u && nan_corrupt_uv == 0u
                            && pos_ok_y > 0u && pos_ok_uv > 0u,
                        "D7b CSPasteBLuma/CSPasteBChroma preserve sentinels on NaN/Inf tMaMbQ while pasting valid rows",
                        "corrupt_y=" + std::to_string(nan_corrupt_y)
                        + " corrupt_fr=" + std::to_string(nan_corrupt_fr)
                        + " corrupt_uv=" + std::to_string(nan_corrupt_uv)
                        + " pos_y=" + std::to_string(pos_ok_y)
                        + " pos_uv=" + std::to_string(pos_ok_uv));
                } else {
                    tc->Check(false, "D7b ReadbackSimpleTex failed");
                }
            }
        }
    }

    // D7c (Red-Team CSPasteALuma, CSPasteAChroma & CSApplyOpt4MaskAndHold NaN/Inf Safety — Station6_Draw.hlsl):
    {
        struct alignas(16) CbDrawTest {
            uint32_t gW4, gH4, gW, gH;
            float gSEff;
            uint32_t gUseSoftShare, gUseOpt5, gUseKeep;
            uint32_t gPartPixelLuma, gHasPrefilterA, gHasPrefilterB, gHasWo;
            uint32_t gOpt4Hold, gWaterMode, gWriteP4, gPad1;
        };
        static_assert(sizeof(CbDrawTest) == 64, "CbDrawTest must match Station6_Draw.hlsl DrawParams");

        const std::string draw_path = cli.shader_dir + "\\Station6_Draw.hlsl";
        ComPtr<ID3D11ComputeShader> cs_pa_luma, cs_pa_chroma, cs_opt4;
        std::string sh_err;
        const bool compiled = CompileTestCS(gpu.device.Get(), draw_path, "CSPasteALuma", &cs_pa_luma, &sh_err, { cli.shader_dir })
            && CompileTestCS(gpu.device.Get(), draw_path, "CSPasteAChroma", &cs_pa_chroma, &sh_err, { cli.shader_dir })
            && CompileTestCS(gpu.device.Get(), draw_path, "CSApplyOpt4MaskAndHold", &cs_opt4, &sh_err, { cli.shader_dir });
        tc->Check(compiled, "D7c Compile Station6_Draw.hlsl CSPasteA/CSApplyOpt4MaskAndHold (/WX)", sh_err);

        if (compiled) {
            constexpr uint32_t kNW4 = 16u, kNH4 = 16u, kNW = 8u, kNH = 8u;
            constexpr uint32_t kSentinelY = 333u, kSentinelU = 444u, kSentinelV = 555u;
            constexpr uint32_t kSentinelFrIdx = 0x05A5A5A5u;
            constexpr uint32_t kSrcValY = 850u, kSrcValU = 750u, kSrcValV = 250u;
            constexpr uint32_t kFrFlagOpt4UnconfC = 1u << 30;
            constexpr uint32_t kFrSlotShiftC = 23u;

            SimpleTex t_src_ya{}, t_src_uva{}, t_fg4p{}, t_fg4q{}, t_mambp{}, t_mambq{}, t_alpha{}, t_bgy{}, t_bguv{};
            SimpleTex u_out_y{}, u_out_uv{}, u_fr_idx{}, u_shown_a{};
            const bool tex_ok = CreateSimpleTex(gpu.device.Get(), kNW4, kNH4, DXGI_FORMAT_R16_UNORM, false, &t_src_ya)
                && CreateSimpleTex(gpu.device.Get(), kNW, kNH, DXGI_FORMAT_R16G16_UNORM, false, &t_src_uva)
                && CreateSimpleTex(gpu.device.Get(), kNW4, kNH4, DXGI_FORMAT_R8_UINT, false, &t_fg4p)
                && CreateSimpleTex(gpu.device.Get(), kNW4, kNH4, DXGI_FORMAT_R8_UINT, false, &t_fg4q)
                && CreateSimpleTex(gpu.device.Get(), kNW, kNH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_mambp)
                && CreateSimpleTex(gpu.device.Get(), kNW, kNH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_mambq)
                && CreateSimpleTex(gpu.device.Get(), kNW4, kNH4, DXGI_FORMAT_R32_FLOAT, false, &t_alpha)
                && CreateSimpleTex(gpu.device.Get(), kNW4, kNH4, DXGI_FORMAT_R16_UNORM, false, &t_bgy)
                && CreateSimpleTex(gpu.device.Get(), kNW, kNH, DXGI_FORMAT_R16G16_UNORM, false, &t_bguv)
                && CreateSimpleTex(gpu.device.Get(), kNW4, kNH4, DXGI_FORMAT_R16_UNORM, true, &u_out_y)
                && CreateSimpleTex(gpu.device.Get(), kNW, kNH, DXGI_FORMAT_R16G16_UNORM, true, &u_out_uv)
                && CreateSimpleTex(gpu.device.Get(), kNW4, kNH4, DXGI_FORMAT_R32_UINT, true, &u_fr_idx)
                && CreateSimpleTex(gpu.device.Get(), kNW4, kNH4, DXGI_FORMAT_R32_FLOAT, true, &u_shown_a);
            tc->Check(tex_ok, "D7c Allocate CSPasteA/Opt4 NaN-safety textures");

            if (tex_ok) {
                std::vector<uint16_t> src_y(kNW4 * kNH4, Code10ToMsb16(kSrcValY));
                std::vector<uint16_t> src_uv(kNW * kNH * 2u, 0u);
                std::vector<uint16_t> init_y(kNW4 * kNH4, Code10ToMsb16(kSentinelY));
                std::vector<uint16_t> init_uv(kNW * kNH * 2u, 0u);
                for (size_t i = 0u; i < kNW * kNH; ++i) {
                    src_uv[i * 2u + 0u] = Code10ToMsb16(kSrcValU);
                    src_uv[i * 2u + 1u] = Code10ToMsb16(kSrcValV);
                    init_uv[i * 2u + 0u] = Code10ToMsb16(kSentinelU);
                    init_uv[i * 2u + 1u] = Code10ToMsb16(kSentinelV);
                }
                std::vector<uint8_t> fg_opt4(kNW4 * kNH4, Fg4PrePullBits::kFg4PrePull | Fg4PrePullBits::kOpt4UnconfFg4);
                std::vector<float> alpha_one(kNW4 * kNH4, 1.0f);
                std::vector<float> init_shown(kNW4 * kNH4, 0.77f);
                std::vector<uint32_t> init_fr(kNW4 * kNH4, kSentinelFrIdx);
                std::vector<float> mamb_bad(kNW * kNH * 4u, 0.0f);
                const float qnan = std::numeric_limits<float>::quiet_NaN();
                const float pinf = std::numeric_limits<float>::infinity();
                for (uint32_t yh = 0u; yh < kNH; ++yh) {
                    for (uint32_t xh = 0u; xh < kNW; ++xh) {
                        const size_t base = (static_cast<size_t>(yh) * kNW + xh) * 4u;
                        if (yh < 2u) {
                            mamb_bad[base + 0u] = qnan; mamb_bad[base + 1u] = qnan;
                            mamb_bad[base + 2u] = qnan; mamb_bad[base + 3u] = qnan;
                        } else if (yh < 4u) {
                            mamb_bad[base + 0u] = pinf; mamb_bad[base + 1u] = -pinf;
                            mamb_bad[base + 2u] = pinf; mamb_bad[base + 3u] = -pinf;
                        }
                    }
                }
                gpu.ctx->UpdateSubresource(t_src_ya.tex.Get(), 0, nullptr, src_y.data(), kNW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_src_uva.tex.Get(), 0, nullptr, src_uv.data(), kNW * 2u * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_fg4p.tex.Get(), 0, nullptr, fg_opt4.data(), kNW4 * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_fg4q.tex.Get(), 0, nullptr, fg_opt4.data(), kNW4 * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_mambp.tex.Get(), 0, nullptr, mamb_bad.data(), kNW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_mambq.tex.Get(), 0, nullptr, mamb_bad.data(), kNW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_alpha.tex.Get(), 0, nullptr, alpha_one.data(), kNW4 * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_bgy.tex.Get(), 0, nullptr, init_y.data(), kNW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_bguv.tex.Get(), 0, nullptr, init_uv.data(), kNW * 2u * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(u_out_y.tex.Get(), 0, nullptr, init_y.data(), kNW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(u_out_uv.tex.Get(), 0, nullptr, init_uv.data(), kNW * 2u * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(u_fr_idx.tex.Get(), 0, nullptr, init_fr.data(), kNW4 * sizeof(uint32_t), 0);
                gpu.ctx->UpdateSubresource(u_shown_a.tex.Get(), 0, nullptr, init_shown.data(), kNW4 * sizeof(float), 0);

                CbDrawTest cbd{};
                cbd.gW4 = kNW4; cbd.gH4 = kNH4; cbd.gW = kNW; cbd.gH = kNH;
                cbd.gSEff = 0.5f;
                UploadCb(gpu, cbd);
                ID3D11SamplerState* smps[1] = { gpu.linear_clamp.Get() };
                gpu.ctx->CSSetSamplers(0, 1, smps);
                ID3D11ShaderResourceView* srvs[21] = {};
                srvs[0] = t_src_ya.srv.Get();
                srvs[1] = t_src_uva.srv.Get();
                srvs[8] = t_fg4p.srv.Get();
                srvs[9] = t_fg4q.srv.Get();
                srvs[10] = t_mambp.srv.Get();
                srvs[11] = t_mambq.srv.Get();
                srvs[15] = t_alpha.srv.Get();
                srvs[19] = t_bgy.srv.Get();
                srvs[20] = t_bguv.srv.Get();
                ID3D11UnorderedAccessView* uavs[4] = { u_out_y.uav.Get(), u_out_uv.uav.Get(), u_fr_idx.uav.Get(), u_shown_a.uav.Get() };
                gpu.ctx->CSSetShaderResources(0, 21, srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
                gpu.ctx->CSSetShader(cs_pa_luma.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kNW4 + 7u) / 8u, (kNH4 + 7u) / 8u, 1u);
                gpu.ctx->CSSetShader(cs_pa_chroma.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kNW + 7u) / 8u, (kNH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<uint16_t> got_y, got_uv;
                std::vector<uint32_t> got_fr;
                std::vector<float> got_shown;
                const bool rb_pa = ReadbackSimpleTex(gpu, u_out_y, 1u, &got_y)
                    && ReadbackSimpleTex(gpu, u_out_uv, 2u, &got_uv)
                    && ReadbackSimpleTex(gpu, u_fr_idx, 1u, &got_fr)
                    && ReadbackSimpleTex(gpu, u_shown_a, 1u, &got_shown);
                if (rb_pa) {
                    uint32_t corrupt_y = 0u, corrupt_fr = 0u, corrupt_shown = 0u, corrupt_uv = 0u;
                    uint32_t pos_y = 0u, pos_uv = 0u;
                    for (uint32_t y4 = 0u; y4 < kNH4; ++y4) {
                        for (uint32_t x4 = 0u; x4 < kNW4; ++x4) {
                            const size_t i = static_cast<size_t>(y4) * kNW4 + x4;
                            if (y4 < 8u) {
                                if (got_y[i] != Code10ToMsb16(kSentinelY)) ++corrupt_y;
                                if (got_fr[i] != kSentinelFrIdx) ++corrupt_fr;
                                if (!(std::isfinite(got_shown[i]) && got_shown[i] == 0.0f)) ++corrupt_shown;
                            } else if (y4 >= 10u) {
                                if (got_y[i] == Code10ToMsb16(kSrcValY) && got_shown[i] == 1.0f) ++pos_y;
                            }
                        }
                    }
                    for (uint32_t yh = 0u; yh < kNH; ++yh) {
                        for (uint32_t xh = 0u; xh < kNW; ++xh) {
                            const size_t i = (static_cast<size_t>(yh) * kNW + xh) * 2u;
                            if (yh < 4u) {
                                if (got_uv[i + 0u] != Code10ToMsb16(kSentinelU)
                                    || got_uv[i + 1u] != Code10ToMsb16(kSentinelV)) {
                                    ++corrupt_uv;
                                }
                            } else if (yh >= 5u) {
                                if (got_uv[i + 0u] == Code10ToMsb16(kSrcValU)
                                    && got_uv[i + 1u] == Code10ToMsb16(kSrcValV)) {
                                    ++pos_uv;
                                }
                            }
                        }
                    }
                    tc->Check(
                        corrupt_y == 0u && corrupt_fr == 0u && corrupt_shown == 0u && corrupt_uv == 0u
                            && pos_y > 0u && pos_uv > 0u,
                        "D7c CSPasteALuma/CSPasteAChroma preserve sentinels & write shownAlphaA=0 on NaN/Inf tMaMbP",
                        "cy=" + std::to_string(corrupt_y) + " cfr=" + std::to_string(corrupt_fr)
                        + " cs=" + std::to_string(corrupt_shown) + " cuv=" + std::to_string(corrupt_uv)
                        + " py=" + std::to_string(pos_y) + " puv=" + std::to_string(pos_uv));
                } else {
                    tc->Check(false, "D7c CSPasteA ReadbackSimpleTex failed");
                }

                // Now test CSApplyOpt4MaskAndHold with slot==1 initial fr_idx (no opt4 flag).
                const uint32_t init_slot1 = (1u << kFrSlotShiftC);
                std::vector<uint32_t> opt4_init(kNW4 * kNH4, init_slot1);
                gpu.ctx->UpdateSubresource(u_fr_idx.tex.Get(), 0, nullptr, opt4_init.data(), kNW4 * sizeof(uint32_t), 0);
                ID3D11ShaderResourceView* opt4_srvs[12] = {};
                opt4_srvs[8] = t_fg4p.srv.Get();
                opt4_srvs[9] = t_fg4q.srv.Get();
                opt4_srvs[10] = t_mambp.srv.Get();
                opt4_srvs[11] = t_mambq.srv.Get();
                ID3D11UnorderedAccessView* opt4_uavs[3] = { nullptr, nullptr, u_fr_idx.uav.Get() };
                gpu.ctx->CSSetShaderResources(0, 12, opt4_srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 3, opt4_uavs, nullptr);
                gpu.ctx->CSSetShader(cs_opt4.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kNW4 + 7u) / 8u, (kNH4 + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<uint32_t> got_opt4;
                if (ReadbackSimpleTex(gpu, u_fr_idx, 1u, &got_opt4)) {
                    uint32_t false_set = 0u, pos_set = 0u;
                    for (uint32_t y4 = 0u; y4 < kNH4; ++y4) {
                        for (uint32_t x4 = 0u; x4 < kNW4; ++x4) {
                            const uint32_t v = got_opt4[static_cast<size_t>(y4) * kNW4 + x4];
                            if (y4 < 8u) {
                                if (v != init_slot1) ++false_set;
                            } else if (y4 >= 10u) {
                                if ((v & kFrFlagOpt4UnconfC) != 0u) ++pos_set;
                            }
                        }
                    }
                    tc->Check(
                        false_set == 0u && pos_set > 0u,
                        "D7c CSApplyOpt4MaskAndHold does NOT set kFrFlagOpt4Unconf on NaN/Inf tMaMbP/Q",
                        "false_set=" + std::to_string(false_set) + " pos_set=" + std::to_string(pos_set));
                } else {
                    tc->Check(false, "D7c CSApplyOpt4MaskAndHold ReadbackSimpleTex failed");
                }
            }
        }
    }

    // D7d (Red-Team H3: Station5_BgFetch.hlsl CSBgAgreeSamples & CSBgAgreeVote NaN/Invalid Guard):
    {
        struct alignas(16) CbBgFetchTest {
            uint32_t gW4, gH4, gW, gH;
            float gSEff, gScMax;
            uint32_t gAvailMask, gSkipA;
            uint32_t gUseAgree, gUseCoveredBg, gPartPixelLuma, gPrefilterMask;
            uint32_t gTilesX, gTilesY, gWriteP4, gPad1;
        };
        static_assert(sizeof(CbBgFetchTest) == 64, "CbBgFetchTest must match Station5_BgFetch.hlsl BgFetchParams");

        const std::string bgf_path = cli.shader_dir + "\\Station5_BgFetch.hlsl";
        ComPtr<ID3D11ComputeShader> cs_samples, cs_vote;
        std::string sh_err;
        const bool compiled = CompileTestCS(gpu.device.Get(), bgf_path, "CSBgAgreeSamples", &cs_samples, &sh_err, { cli.shader_dir })
            && CompileTestCS(gpu.device.Get(), bgf_path, "CSBgAgreeVote", &cs_vote, &sh_err, { cli.shader_dir });
        tc->Check(compiled, "D7d Compile Station5_BgFetch.hlsl CSBgAgreeSamples/CSBgAgreeVote (/WX)", sh_err);

        if (compiled) {
            constexpr uint32_t kSW = 16u, kSH = 16u;
            const float qnan = std::numeric_limits<float>::quiet_NaN();
            SimpleTex t_babb{}, t_m0{}, t_m1{}, t_s0{}, t_s1{}, t_s2{}, t_s3{};
            SimpleTex u_c0{}, u_c1{}, u_c2{}, u_c3{}, u_bad{};
            const bool tex_ok = CreateSimpleTex(gpu.device.Get(), kSW, kSH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_babb)
                && CreateSimpleTex(gpu.device.Get(), kSW, kSH, DXGI_FORMAT_R8_UINT, false, &t_m0)
                && CreateSimpleTex(gpu.device.Get(), kSW, kSH, DXGI_FORMAT_R8_UINT, false, &t_m1)
                && CreateSimpleTex(gpu.device.Get(), kSW, kSH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_s0)
                && CreateSimpleTex(gpu.device.Get(), kSW, kSH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_s1)
                && CreateSimpleTex(gpu.device.Get(), kSW, kSH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_s2)
                && CreateSimpleTex(gpu.device.Get(), kSW, kSH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_s3)
                && CreateSimpleTex(gpu.device.Get(), kSW, kSH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &u_c0)
                && CreateSimpleTex(gpu.device.Get(), kSW, kSH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &u_c1)
                && CreateSimpleTex(gpu.device.Get(), kSW, kSH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &u_c2)
                && CreateSimpleTex(gpu.device.Get(), kSW, kSH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &u_c3)
                && CreateSimpleTex(gpu.device.Get(), kSW, kSH, DXGI_FORMAT_R8_UINT, true, &u_bad);
            tc->Check(tex_ok, "D7d Allocate CSBgAgreeSamples/Vote test textures");

            if (tex_ok) {
                // Part 1: CSBgAgreeSamples skips sampling when !ok (outside frame) even if border texels hold NaN.
                // Tests both finite out-of-bounds shifts (+100 -> p0<0/p1>=dim, -100 -> p0>=dim/p1<0) AND NaN motion.
                std::vector<float> babb(kSW * kSH * 4u, 0.0f);
                std::vector<uint8_t> m_bg(kSW * kSH, 0u);
                std::vector<float> soft_clean(kSW * kSH * 4u, 0.5f);
                for (uint32_t y = 0u; y < kSH; ++y) {
                    for (uint32_t x = 0u; x < kSW; ++x) {
                        const size_t base = (static_cast<size_t>(y) * kSW + x) * 4u;
                        if (y < 2u) {
                            // Finite large positive shift forces p0 < 0 and p1 >= dim (outside -> !ok).
                            babb[base + 0u] = 100.0f; babb[base + 1u] = 100.0f;
                        } else if (y < 4u) {
                            // Finite large negative shift forces p0 >= dim and p1 >= dim (outside -> !ok).
                            babb[base + 0u] = -100.0f; babb[base + 1u] = -100.0f;
                        } else if (y == 4u) {
                            // Non-finite motion forces BackLookbackBg5 quiet-NaN return -> !ok.
                            babb[base + 0u] = qnan; babb[base + 1u] = qnan;
                        }
                        if (x == 0u || y == 0u || x == kSW - 1u || y == kSH - 1u) {
                            soft_clean[base + 0u] = qnan;
                            soft_clean[base + 1u] = qnan;
                            soft_clean[base + 2u] = qnan;
                        }
                    }
                }
                gpu.ctx->UpdateSubresource(t_babb.tex.Get(), 0, nullptr, babb.data(), kSW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_m0.tex.Get(), 0, nullptr, m_bg.data(), kSW * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_m1.tex.Get(), 0, nullptr, m_bg.data(), kSW * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_s0.tex.Get(), 0, nullptr, soft_clean.data(), kSW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_s1.tex.Get(), 0, nullptr, soft_clean.data(), kSW * 4u * sizeof(float), 0);

                CbBgFetchTest cbf{};
                cbf.gW4 = kSW * 2u; cbf.gH4 = kSH * 2u; cbf.gW = kSW; cbf.gH = kSH;
                cbf.gSEff = 0.5f; cbf.gScMax = 4.0f; cbf.gAvailMask = 0x3u; cbf.gUseAgree = 1u;
                UploadCb(gpu, cbf);

                ID3D11ShaderResourceView* s_srvs[8] = {};
                s_srvs[0] = t_babb.srv.Get();
                s_srvs[2] = t_m0.srv.Get();
                s_srvs[3] = t_m1.srv.Get();
                s_srvs[6] = t_s0.srv.Get();
                s_srvs[7] = t_s1.srv.Get();
                ID3D11UnorderedAccessView* s_uavs[4] = { u_c0.uav.Get(), u_c1.uav.Get(), u_c2.uav.Get(), u_c3.uav.Get() };
                gpu.ctx->CSSetShaderResources(0, 8, s_srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 4, s_uavs, nullptr);
                gpu.ctx->CSSetShader(cs_samples.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kSW + 7u) / 8u, (kSH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<float> got_c0, got_c1;
                if (ReadbackSimpleTex(gpu, u_c0, 4u, &got_c0) && ReadbackSimpleTex(gpu, u_c1, 4u, &got_c1)) {
                    uint32_t bad_outside = 0u, pos_ok = 0u;
                    for (uint32_t y = 0u; y < 5u; ++y) {
                        for (uint32_t x = 0u; x < kSW; ++x) {
                            const size_t b = (static_cast<size_t>(y) * kSW + x) * 4u;
                            for (uint32_t ch = 0u; ch < 4u; ++ch) {
                                if (!(std::isfinite(got_c0[b + ch]) && got_c0[b + ch] == 0.0f)) ++bad_outside;
                                if (!(std::isfinite(got_c1[b + ch]) && got_c1[b + ch] == 0.0f)) ++bad_outside;
                            }
                        }
                    }
                    for (uint32_t y = 8u; y < 12u; ++y) {
                        for (uint32_t x = 4u; x < 12u; ++x) {
                            const size_t b = (static_cast<size_t>(y) * kSW + x) * 4u;
                            if (got_c0[b + 3u] == 1.0f && got_c1[b + 3u] == 1.0f
                                && std::isfinite(got_c0[b + 0u]) && std::isfinite(got_c1[b + 0u])) {
                                ++pos_ok;
                            }
                        }
                    }
                    tc->Check(
                        bad_outside == 0u && pos_ok > 0u,
                        "D7d H3 CSBgAgreeSamples skips sampling & writes 0.0 on !ok outside pixels (no NaN leak)",
                        "bad_outside=" + std::to_string(bad_outside) + " pos_ok=" + std::to_string(pos_ok));
                } else {
                    tc->Check(false, "D7d CSBgAgreeSamples ReadbackSimpleTex failed");
                }

                // Part 2: CSBgAgreeVote PairNear5x5 skips neighbor with .w == 0 and poisoned NaN .xyz.
                std::vector<float> v0(kSW * kSH * 4u), v1(kSW * kSH * 4u), v2(kSW * kSH * 4u), v3(kSW * kSH * 4u, 0.0f);
                for (uint32_t y = 0u; y < kSH; ++y) {
                    for (uint32_t x = 0u; x < kSW; ++x) {
                        const size_t b = (static_cast<size_t>(y) * kSW + x) * 4u;
                        const bool agree_region = (x >= 10u);
                        const float c0_val = agree_region ? 500.0f : 900.0f;
                        v0[b + 0u] = c0_val; v0[b + 1u] = c0_val; v0[b + 2u] = c0_val; v0[b + 3u] = 1.0f;
                        v1[b + 0u] = 500.0f; v1[b + 1u] = 500.0f; v1[b + 2u] = 500.0f; v1[b + 3u] = 1.0f;
                        v2[b + 0u] = 500.0f; v2[b + 1u] = 500.0f; v2[b + 2u] = 500.0f; v2[b + 3u] = 1.0f;
                    }
                }
                // Poison neighbor (3, 4) of center (4, 4) in cand 1 with NaN .xyz and .w == 0.0f!
                const size_t poison_b = (static_cast<size_t>(4u) * kSW + 3u) * 4u;
                v1[poison_b + 0u] = qnan; v1[poison_b + 1u] = qnan; v1[poison_b + 2u] = qnan; v1[poison_b + 3u] = 0.0f;

                gpu.ctx->UpdateSubresource(t_s0.tex.Get(), 0, nullptr, v0.data(), kSW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_s1.tex.Get(), 0, nullptr, v1.data(), kSW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_s2.tex.Get(), 0, nullptr, v2.data(), kSW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_s3.tex.Get(), 0, nullptr, v3.data(), kSW * 4u * sizeof(float), 0);
                ID3D11ShaderResourceView* v_srvs[10] = {};
                v_srvs[6] = t_s0.srv.Get(); v_srvs[7] = t_s1.srv.Get(); v_srvs[8] = t_s2.srv.Get(); v_srvs[9] = t_s3.srv.Get();
                ID3D11UnorderedAccessView* v_uavs[1] = { u_bad.uav.Get() };
                gpu.ctx->CSSetShaderResources(0, 10, v_srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, v_uavs, nullptr);
                gpu.ctx->CSSetShader(cs_vote.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kSW + 7u) / 8u, (kSH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<uint8_t> got_bad;
                if (ReadbackSimpleTex(gpu, u_bad, 1u, &got_bad)) {
                    const uint8_t b_poisoned_nb = got_bad[4u * kSW + 4u];
                    const uint8_t b_clean_outvote = got_bad[11u * kSW + 4u];
                    const uint8_t b_all_agree = got_bad[11u * kSW + 13u];
                    tc->Check(
                        b_poisoned_nb == 1u && b_clean_outvote == 1u && b_all_agree == 0u,
                        "D7d H3 CSBgAgreeVote PairNear5x5 ignores .w==0 NaN-poisoned neighbor & still outvotes cand 0",
                        "poisoned_nb=" + std::to_string(b_poisoned_nb)
                        + " clean_outvote=" + std::to_string(b_clean_outvote)
                        + " all_agree=" + std::to_string(b_all_agree));
                } else {
                    tc->Check(false, "D7d CSBgAgreeVote ReadbackSimpleTex failed");
                }
            }
        }
    }

    // D7e (Red-Team H4: Station5_BgMotion.hlsl CSBgInitResidual & CSWeightedBlurH NaN/Inf Guard):
    {
        struct alignas(16) CbBgMotionTest {
            uint32_t gW, gH, gDstW, gDstH;
            uint32_t gSide, gBlurRadius;
            float gSigma, gApart, gLeast, gWeightEps;
            uint32_t gBlurWeightOnly, gHasRepaired;
        };
        static_assert(sizeof(CbBgMotionTest) == 48, "CbBgMotionTest must match Station5_BgMotion.hlsl BgMotionParams");

        const std::string bgm_path = cli.shader_dir + "\\Station5_BgMotion.hlsl";
        ComPtr<ID3D11ComputeShader> cs_init, cs_blurh;
        std::string sh_err;
        const bool compiled = CompileTestCS(gpu.device.Get(), bgm_path, "CSBgInitResidual", &cs_init, &sh_err, { cli.shader_dir })
            && CompileTestCS(gpu.device.Get(), bgm_path, "CSWeightedBlurH", &cs_blurh, &sh_err, { cli.shader_dir });
        tc->Check(compiled, "D7e Compile Station5_BgMotion.hlsl CSBgInitResidual/CSWeightedBlurH (/WX)", sh_err);

        if (compiled) {
            constexpr uint32_t kMW = 16u, kMH = 8u;
            const float qnan = std::numeric_limits<float>::quiet_NaN();
            const float pinf = std::numeric_limits<float>::infinity();
            SimpleTex t_wawb{}, t_vavb{}, t_mask{}, t_tmat{}, t_worka{}, u_out{};
            const bool tex_ok = CreateSimpleTex(gpu.device.Get(), kMW, kMH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_wawb)
                && CreateSimpleTex(gpu.device.Get(), kMW, kMH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_vavb)
                && CreateSimpleTex(gpu.device.Get(), kMW, kMH, DXGI_FORMAT_R8_UINT, false, &t_mask)
                && CreateSimpleTex(gpu.device.Get(), kMW, kMH, DXGI_FORMAT_R32_FLOAT, false, &t_tmat)
                && CreateSimpleTex(gpu.device.Get(), kMW, kMH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_worka)
                && CreateSimpleTex(gpu.device.Get(), kMW, kMH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &u_out);
            tc->Check(tex_ok, "D7e Allocate BgMotion NaN-safety test textures");

            if (tex_ok) {
                std::vector<float> wawb(kMW * kMH * 4u, 0.0f);
                std::vector<float> vavb(kMW * kMH * 4u, 0.0f);
                std::vector<uint8_t> m_bg(kMW * kMH, 0u);
                std::vector<float> tmat(kMW * kMH, 10.0f);
                for (uint32_t y = 0u; y < kMH; ++y) {
                    for (uint32_t x = 0u; x < kMW; ++x) {
                        const size_t b = (static_cast<size_t>(y) * kMW + x) * 4u;
                        if (y == 0u) {
                            wawb[b + 0u] = qnan; vavb[b + 0u] = 1.0f;
                        } else if (y == 1u) {
                            wawb[b + 0u] = 1.0f; vavb[b + 1u] = pinf;
                        } else if (y == 2u) {
                            wawb[b + 0u] = -pinf; vavb[b + 0u] = 1.0f;
                        } else {
                            wawb[b + 0u] = 2.0f; wawb[b + 1u] = 1.0f;
                            vavb[b + 0u] = 5.0f; vavb[b + 1u] = 1.0f;
                        }
                    }
                }
                gpu.ctx->UpdateSubresource(t_wawb.tex.Get(), 0, nullptr, wawb.data(), kMW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_vavb.tex.Get(), 0, nullptr, vavb.data(), kMW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_mask.tex.Get(), 0, nullptr, m_bg.data(), kMW * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_tmat.tex.Get(), 0, nullptr, tmat.data(), kMW * sizeof(float), 0);

                CbBgMotionTest cbm{};
                cbm.gW = kMW; cbm.gH = kMH; cbm.gDstW = kMW; cbm.gDstH = kMH;
                cbm.gBlurRadius = 2u; cbm.gSigma = 2.0f; cbm.gApart = 2.0f; cbm.gLeast = 0.02f; cbm.gWeightEps = 1e-6f;
                UploadCb(gpu, cbm);
                ID3D11ShaderResourceView* i_srvs[4] = { t_wawb.srv.Get(), t_vavb.srv.Get(), t_mask.srv.Get(), t_tmat.srv.Get() };
                ID3D11UnorderedAccessView* o_uavs[1] = { u_out.uav.Get() };
                gpu.ctx->CSSetShaderResources(0, 4, i_srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, o_uavs, nullptr);
                gpu.ctx->CSSetShader(cs_init.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kMW + 7u) / 8u, (kMH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<float> got_init;
                if (ReadbackSimpleTex(gpu, u_out, 4u, &got_init)) {
                    uint32_t bad_nan = 0u, pos_ok = 0u;
                    for (uint32_t y = 0u; y < kMH; ++y) {
                        for (uint32_t x = 0u; x < kMW; ++x) {
                            const size_t b = (static_cast<size_t>(y) * kMW + x) * 4u;
                            if (y < 3u) {
                                if (!(std::isfinite(got_init[b + 0u]) && std::isfinite(got_init[b + 1u])
                                    && std::isfinite(got_init[b + 2u]) && got_init[b + 2u] == 0.0f)) {
                                    ++bad_nan;
                                }
                            } else if (y >= 4u) {
                                if (std::fabs(got_init[b + 0u] - 3.0f) < 1e-5f
                                    && std::fabs(got_init[b + 1u]) < 1e-5f
                                    && got_init[b + 2u] == 1.0f) {
                                    ++pos_ok;
                                }
                            }
                        }
                    }
                    tc->Check(
                        bad_nan == 0u && pos_ok > 0u,
                        "D7e H4 CSBgInitResidual outputs finite w=0 on NaN/Inf tWaWb/tVaVb",
                        "bad_nan=" + std::to_string(bad_nan) + " pos_ok=" + std::to_string(pos_ok));
                } else {
                    tc->Check(false, "D7e CSBgInitResidual ReadbackSimpleTex failed");
                }

                // Part 2: CSWeightedBlurH must not let a poisoned NaN/Inf texel poison neighboring blur outputs.
                std::vector<float> worka(kMW * kMH * 4u, 0.0f);
                for (uint32_t y = 0u; y < kMH; ++y) {
                    for (uint32_t x = 0u; x < kMW; ++x) {
                        const size_t b = (static_cast<size_t>(y) * kMW + x) * 4u;
                        worka[b + 0u] = 4.0f; worka[b + 1u] = 2.0f; worka[b + 2u] = 1.0f; worka[b + 3u] = 0.0f;
                    }
                }
                worka[(0u * kMW + 8u) * 4u + 0u] = qnan;
                worka[(0u * kMW + 8u) * 4u + 1u] = qnan;
                worka[(1u * kMW + 8u) * 4u + 2u] = qnan;
                worka[(2u * kMW + 8u) * 4u + 0u] = pinf;
                worka[(2u * kMW + 8u) * 4u + 1u] = -pinf;
                worka[(3u * kMW + 8u) * 4u + 2u] = pinf;
                worka[(4u * kMW + 8u) * 4u + 2u] = -pinf;
                gpu.ctx->UpdateSubresource(t_worka.tex.Get(), 0, nullptr, worka.data(), kMW * 4u * sizeof(float), 0);

                ID3D11ShaderResourceView* b_srvs[5] = {};
                b_srvs[4] = t_worka.srv.Get();
                gpu.ctx->CSSetShaderResources(0, 5, b_srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, o_uavs, nullptr);
                gpu.ctx->CSSetShader(cs_blurh.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kMW + 7u) / 8u, (kMH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<float> got_blur;
                if (ReadbackSimpleTex(gpu, u_out, 4u, &got_blur)) {
                    uint32_t nonfinite = 0u, bad_nb = 0u;
                    for (uint32_t y = 0u; y < kMH; ++y) {
                        for (uint32_t x = 0u; x < kMW; ++x) {
                            const size_t b = (static_cast<size_t>(y) * kMW + x) * 4u;
                            for (uint32_t ch = 0u; ch < 4u; ++ch) {
                                if (!std::isfinite(got_blur[b + ch])) ++nonfinite;
                            }
                            if (x >= 6u && x <= 10u && got_blur[b + 2u] > 1e-4f) {
                                const float vx = got_blur[b + 0u] / got_blur[b + 2u];
                                const float vy = got_blur[b + 1u] / got_blur[b + 2u];
                                if (std::fabs(vx - 4.0f) > 1e-3f || std::fabs(vy - 2.0f) > 1e-3f) ++bad_nb;
                            }
                        }
                    }
                    const float poisoned_orig_w = got_blur[(1u * kMW + 8u) * 4u + 3u];
                    tc->Check(
                        nonfinite == 0u && bad_nb == 0u && poisoned_orig_w == 0.0f,
                        "D7e H4 CSWeightedBlurH isolates NaN/Inf texels across all 4 channels incl. origW (.w == 0 on NaN)",
                        "nonfinite=" + std::to_string(nonfinite) + " bad_nb=" + std::to_string(bad_nb)
                        + " poisoned_orig_w=" + std::to_string(poisoned_orig_w));
                } else {
                    tc->Check(false, "D7e CSWeightedBlurH ReadbackSimpleTex failed");
                }
            }
        }
    }

    // D7f (Red-Team M8: Station6_CutPrep.hlsl CSRimInitFgAndSpeed NaN/Inf -> h == 1.5f, NOT 16.0f):
    {
        struct alignas(16) CbCutPrepTest {
            uint32_t gW4, gH4, gW, gH;
            int32_t gRadius;
            float gSc, gOpt5Scale, gAlongWd;
            uint32_t gUseOpt5, gUseSoftShare, gReplicatePad, gSelectStage;
            float gRangeLo, gRangeHi, gPad0, gPad1;
        };
        static_assert(sizeof(CbCutPrepTest) == 64, "CbCutPrepTest must match Station6_CutPrep.hlsl CutPrepParams");

        const std::string cp_path = cli.shader_dir + "\\Station6_CutPrep.hlsl";
        ComPtr<ID3D11ComputeShader> cs_init_fg_h;
        std::string sh_err;
        const bool compiled = CompileTestCS(gpu.device.Get(), cp_path, "CSRimInitFgAndSpeed", &cs_init_fg_h, &sh_err, { cli.shader_dir });
        tc->Check(compiled, "D7f Compile Station6_CutPrep.hlsl CSRimInitFgAndSpeed (/WX)", sh_err);

        if (compiled) {
            constexpr uint32_t kCW4 = 16u, kCH4 = 16u, kCW = 8u, kCH = 8u;
            const float qnan = std::numeric_limits<float>::quiet_NaN();
            const float pinf = std::numeric_limits<float>::infinity();
            SimpleTex t_fg4{}, t_mamb{}, u_h{};
            const bool tex_ok = CreateSimpleTex(gpu.device.Get(), kCW4, kCH4, DXGI_FORMAT_R8_UINT, false, &t_fg4)
                && CreateSimpleTex(gpu.device.Get(), kCW, kCH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_mamb)
                && CreateSimpleTex(gpu.device.Get(), kCW4, kCH4, DXGI_FORMAT_R32_FLOAT, true, &u_h);
            tc->Check(tex_ok, "D7f Allocate CSRimInitFgAndSpeed NaN-safety textures");

            if (tex_ok) {
                std::vector<uint8_t> fg4(kCW4 * kCH4, 0u);
                std::vector<float> mamb(kCW * kCH * 4u, 0.0f);
                for (uint32_t yh = 0u; yh < kCH; ++yh) {
                    for (uint32_t xh = 0u; xh < kCW; ++xh) {
                        const size_t b = (static_cast<size_t>(yh) * kCW + xh) * 4u;
                        if (yh == 0u) { mamb[b + 0u] = qnan; mamb[b + 1u] = qnan; }
                        else if (yh == 1u) { mamb[b + 0u] = pinf; mamb[b + 1u] = 0.0f; }
                        else if (yh == 2u) { mamb[b + 0u] = -pinf; mamb[b + 1u] = 1.0f; }
                        else { mamb[b + 0u] = 6.0f; mamb[b + 1u] = 8.0f; } // length = 10 -> h = 6.5
                    }
                }
                gpu.ctx->UpdateSubresource(t_fg4.tex.Get(), 0, nullptr, fg4.data(), kCW4 * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_mamb.tex.Get(), 0, nullptr, mamb.data(), kCW * 4u * sizeof(float), 0);

                CbCutPrepTest cbc{};
                cbc.gW4 = kCW4; cbc.gH4 = kCH4; cbc.gW = kCW; cbc.gH = kCH;
                cbc.gSelectStage = 1u; // write h
                UploadCb(gpu, cbc);
                ID3D11ShaderResourceView* srvs[7] = {};
                srvs[0] = t_fg4.srv.Get();
                srvs[6] = t_mamb.srv.Get();
                ID3D11UnorderedAccessView* uavs[1] = { u_h.uav.Get() };
                gpu.ctx->CSSetShaderResources(0, 7, srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                gpu.ctx->CSSetShader(cs_init_fg_h.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kCW4 + 7u) / 8u, (kCH4 + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<float> got_h;
                if (ReadbackSimpleTex(gpu, u_h, 1u, &got_h)) {
                    uint32_t bad_nan = 0u, pos_ok = 0u;
                    for (uint32_t y4 = 0u; y4 < kCH4; ++y4) {
                        for (uint32_t x4 = 0u; x4 < kCW4; ++x4) {
                            const float hv = got_h[static_cast<size_t>(y4) * kCW4 + x4];
                            if (y4 < 6u) {
                                if (!(std::isfinite(hv) && std::fabs(hv - 1.5f) < 1e-5f)) ++bad_nan;
                            } else {
                                if (std::isfinite(hv) && std::fabs(hv - 6.5f) < 1e-5f) ++pos_ok;
                            }
                        }
                    }
                    tc->Check(
                        bad_nan == 0u && pos_ok > 0u,
                        "D7f M8 CSRimInitFgAndSpeed yields finite h=1.5 (NOT 16.0/NaN) on non-finite tMaMb",
                        "bad_nan=" + std::to_string(bad_nan) + " pos_ok=" + std::to_string(pos_ok));
                } else {
                    tc->Check(false, "D7f CSRimInitFgAndSpeed ReadbackSimpleTex failed");
                }
            }
        }
    }

    // D7g (Red-Team H1: opt5 FG-only [fLo, fHi] clamp in CSPasteALuma & CSPasteAChroma):
    //   FG envelope [200, 220], new bg = 900, old Wo = 100, src = 500, aa = 0.5.
    //   fDec = (500 - 0.5 * 100) / 0.5 = 900.
    //   H1 FG-only clamp -> fDec = 220 -> yMix = 0.5 * 220 + 0.5 * 900 = 560.
    //   Naive combined [200, 900] negative control -> fDec = 900 -> yMix = 900 (340-code leak!).
    {
        struct alignas(16) CbDrawTest {
            uint32_t gW4, gH4, gW, gH;
            float gSEff;
            uint32_t gUseSoftShare, gUseOpt5, gUseKeep;
            uint32_t gPartPixelLuma, gHasPrefilterA, gHasPrefilterB, gHasWo;
            uint32_t gOpt4Hold, gWaterMode, gWriteP4, gPad1;
        };
        static_assert(sizeof(CbDrawTest) == 64, "CbDrawTest must match Station6_Draw.hlsl DrawParams");
        const std::string draw_path = cli.shader_dir + "\\Station6_Draw.hlsl";
        ComPtr<ID3D11ComputeShader> cs_pa_luma, cs_pa_chroma;
        std::string sh_err;
        const bool compiled = CompileTestCS(gpu.device.Get(), draw_path, "CSPasteALuma", &cs_pa_luma, &sh_err, { cli.shader_dir })
            && CompileTestCS(gpu.device.Get(), draw_path, "CSPasteAChroma", &cs_pa_chroma, &sh_err, { cli.shader_dir });
        tc->Check(compiled, "D7g H1 Compile Station6_Draw.hlsl CSPasteALuma/CSPasteAChroma (/WX)", sh_err);

        if (compiled) {
            constexpr uint32_t kOW4 = 16u, kOH4 = 16u, kOW = 8u, kOH = 8u;
            constexpr uint32_t kFrFlagSeenC = 1u << 26;
            const float f_lo = 200.0f, f_hi = 220.0f, bg_val = 900.0f, wo_val = 100.0f, src_val = 500.0f, aa = 0.5f;
            const float fdec_raw = (src_val - (1.0f - aa) * wo_val) / aa;
            const float naive_combined = aa * std::clamp(fdec_raw, std::min(f_lo, bg_val), std::max(f_hi, bg_val)) + (1.0f - aa) * bg_val;
            const float want_fg_only = aa * std::clamp(fdec_raw, f_lo, f_hi) + (1.0f - aa) * bg_val;

            SimpleTex t_src_y{}, t_src_uv{}, t_fg4{}, t_mamb{}, t_wo_y{}, t_wo_c{}, t_wo_fr{}, t_alpha{};
            SimpleTex t_fgb_y{}, t_fgb_c{}, t_gmap{}, t_hmasks{}, t_bgy{}, t_bguv{};
            SimpleTex u_out_y{}, u_out_uv{}, u_fr{}, u_shown{};
            const bool tex_ok = CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R16_UNORM, false, &t_src_y)
                && CreateSimpleTex(gpu.device.Get(), kOW, kOH, DXGI_FORMAT_R16G16_UNORM, false, &t_src_uv)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R8_UINT, false, &t_fg4)
                && CreateSimpleTex(gpu.device.Get(), kOW, kOH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_mamb)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R16_UNORM, false, &t_wo_y)
                && CreateSimpleTex(gpu.device.Get(), kOW, kOH, DXGI_FORMAT_R16G16_UNORM, false, &t_wo_c)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R32_UINT, false, &t_wo_fr)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R32_FLOAT, false, &t_alpha)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_fgb_y)
                && CreateSimpleTex(gpu.device.Get(), kOW, kOH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_fgb_c)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R32_FLOAT, false, &t_gmap)
                && CreateSimpleTex(gpu.device.Get(), kOW, kOH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_hmasks)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R16_UNORM, false, &t_bgy)
                && CreateSimpleTex(gpu.device.Get(), kOW, kOH, DXGI_FORMAT_R16G16_UNORM, false, &t_bguv)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R16_UNORM, true, &u_out_y)
                && CreateSimpleTex(gpu.device.Get(), kOW, kOH, DXGI_FORMAT_R16G16_UNORM, true, &u_out_uv)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R32_UINT, true, &u_fr)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R32_FLOAT, true, &u_shown);
            tc->Check(tex_ok, "D7g H1 Allocate opt5 FG-clamp test textures");

            if (tex_ok) {
                std::vector<uint16_t> src_y(kOW4 * kOH4, Code10ToMsb16(500u));
                std::vector<uint16_t> src_uv(kOW * kOH * 2u, Code10ToMsb16(500u));
                std::vector<uint16_t> wo_y(kOW4 * kOH4, Code10ToMsb16(100u));
                std::vector<uint16_t> wo_uv(kOW * kOH * 2u, Code10ToMsb16(100u));
                std::vector<uint16_t> bg_y(kOW4 * kOH4, Code10ToMsb16(900u));
                std::vector<uint16_t> bg_uv(kOW * kOH * 2u, Code10ToMsb16(900u));
                std::vector<uint8_t> fg_all(kOW4 * kOH4, Fg4PrePullBits::kFg4PrePull);
                std::vector<float> mamb_zero(kOW * kOH * 4u, 0.0f);
                std::vector<uint32_t> wo_seen(kOW4 * kOH4, kFrFlagSeenC);
                std::vector<float> alpha_half(kOW4 * kOH4, aa);
                std::vector<float> gmap_half(kOW4 * kOH4, 0.5f);
                std::vector<float> fgb_y(kOW4 * kOH4 * 4u, 0.0f);
                std::vector<float> fgb_c(kOW * kOH * 4u, 0.0f);
                std::vector<float> hmasks(kOW * kOH * 4u, 0.0f);
                for (size_t i = 0u; i < kOW4 * kOH4; ++i) {
                    fgb_y[i * 4u + 0u] = -f_lo; fgb_y[i * 4u + 1u] = f_hi;
                }
                for (size_t i = 0u; i < kOW * kOH; ++i) {
                    fgb_c[i * 4u + 0u] = -f_lo; fgb_c[i * 4u + 1u] = f_hi;
                    fgb_c[i * 4u + 2u] = -f_lo; fgb_c[i * 4u + 3u] = f_hi;
                    hmasks[i * 4u + 0u] = 1.0f; hmasks[i * 4u + 1u] = 1.0f; hmasks[i * 4u + 3u] = 1.0f;
                }
                gpu.ctx->UpdateSubresource(t_src_y.tex.Get(), 0, nullptr, src_y.data(), kOW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_src_uv.tex.Get(), 0, nullptr, src_uv.data(), kOW * 2u * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_fg4.tex.Get(), 0, nullptr, fg_all.data(), kOW4 * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_mamb.tex.Get(), 0, nullptr, mamb_zero.data(), kOW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_wo_y.tex.Get(), 0, nullptr, wo_y.data(), kOW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_wo_c.tex.Get(), 0, nullptr, wo_uv.data(), kOW * 2u * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_wo_fr.tex.Get(), 0, nullptr, wo_seen.data(), kOW4 * sizeof(uint32_t), 0);
                gpu.ctx->UpdateSubresource(t_alpha.tex.Get(), 0, nullptr, alpha_half.data(), kOW4 * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_fgb_y.tex.Get(), 0, nullptr, fgb_y.data(), kOW4 * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_fgb_c.tex.Get(), 0, nullptr, fgb_c.data(), kOW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_gmap.tex.Get(), 0, nullptr, gmap_half.data(), kOW4 * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_hmasks.tex.Get(), 0, nullptr, hmasks.data(), kOW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_bgy.tex.Get(), 0, nullptr, bg_y.data(), kOW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_bguv.tex.Get(), 0, nullptr, bg_uv.data(), kOW * 2u * sizeof(uint16_t), 0);

                CbDrawTest cbd{};
                cbd.gW4 = kOW4; cbd.gH4 = kOH4; cbd.gW = kOW; cbd.gH = kOH;
                cbd.gSEff = 0.0f; cbd.gUseOpt5 = 1u; cbd.gHasWo = 1u;
                UploadCb(gpu, cbd);
                ID3D11SamplerState* smps[1] = { gpu.linear_clamp.Get() };
                gpu.ctx->CSSetSamplers(0, 1, smps);

                // Pass 1: CSPasteALuma (writes uOutY, uFrIdx, uShownAlphaA).
                ID3D11ShaderResourceView* srvs_y[20] = {};
                srvs_y[0] = t_src_y.srv.Get(); srvs_y[8] = t_fg4.srv.Get(); srvs_y[10] = t_mamb.srv.Get();
                srvs_y[12] = t_wo_y.srv.Get(); srvs_y[14] = t_wo_fr.srv.Get(); srvs_y[15] = t_alpha.srv.Get();
                srvs_y[16] = t_fgb_y.srv.Get(); srvs_y[17] = t_gmap.srv.Get(); srvs_y[19] = t_bgy.srv.Get();
                ID3D11UnorderedAccessView* uavs_y[4] = { u_out_y.uav.Get(), nullptr, u_fr.uav.Get(), u_shown.uav.Get() };
                gpu.ctx->CSSetShaderResources(0, 20, srvs_y);
                gpu.ctx->CSSetUnorderedAccessViews(0, 4, uavs_y, nullptr);
                gpu.ctx->CSSetShader(cs_pa_luma.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kOW4 + 7u) / 8u, (kOH4 + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                // Pass 2: CSPasteAChroma (reads tShownAlphaA SRV at t27, writes uOutUV at u1).
                ID3D11ShaderResourceView* srvs_c[28] = {};
                srvs_c[1] = t_src_uv.srv.Get(); srvs_c[8] = t_fg4.srv.Get(); srvs_c[10] = t_mamb.srv.Get();
                srvs_c[13] = t_wo_c.srv.Get(); srvs_c[14] = t_wo_fr.srv.Get(); srvs_c[15] = t_alpha.srv.Get();
                srvs_c[16] = t_fgb_c.srv.Get(); srvs_c[18] = t_hmasks.srv.Get(); srvs_c[20] = t_bguv.srv.Get();
                srvs_c[27] = u_shown.srv.Get();
                ID3D11UnorderedAccessView* uavs_c[2] = { nullptr, u_out_uv.uav.Get() };
                gpu.ctx->CSSetShaderResources(0, 28, srvs_c);
                gpu.ctx->CSSetUnorderedAccessViews(0, 2, uavs_c, nullptr);
                gpu.ctx->CSSetShader(cs_pa_chroma.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kOW + 7u) / 8u, (kOH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<uint16_t> got_y, got_uv;
                if (ReadbackSimpleTex(gpu, u_out_y, 1u, &got_y) && ReadbackSimpleTex(gpu, u_out_uv, 2u, &got_uv)) {
                    const size_t mid4 = 8u * kOW4 + 8u;
                    const size_t midh = (4u * kOW + 4u) * 2u;
                    const double y_code = Msb16ToCode10(got_y[mid4]);
                    const double u_code = Msb16ToCode10(got_uv[midh + 0u]);
                    const double v_code = Msb16ToCode10(got_uv[midh + 1u]);
                    const bool neg_ctrl_leaks = (naive_combined - want_fg_only) > 300.0;
                    tc->Check(
                        neg_ctrl_leaks
                            && std::fabs(y_code - want_fg_only) <= 1.0
                            && std::fabs(u_code - want_fg_only) <= 1.0
                            && std::fabs(v_code - want_fg_only) <= 1.0,
                        "D7g H1 CSPasteALuma/CSPasteAChroma clamp fDec strictly to FG-only [200,220] -> 560 (not naive 900)",
                        "y=" + std::to_string(y_code) + " u=" + std::to_string(u_code) + " v=" + std::to_string(v_code)
                        + " want=" + std::to_string(want_fg_only) + " naive=" + std::to_string(naive_combined));
                } else {
                    tc->Check(false, "D7g H1 ReadbackSimpleTex failed");
                }

                // Part 2: Lower-bound fLo leak regression (fg=[700,720], oBg=100, wo=900, src=500, aa=0.5).
                //   fDec = (500 - 0.5*900)/0.5 = 100.
                //   FG-only clamp -> fDec = 700 -> yMix = 0.5*700 + 0.5*100 = 400.
                //   Naive combined [100,720] -> fDec = 100 -> yMix = 100 (300-code downward leak!).
                {
                    const float lo_fg = 700.0f, hi_fg = 720.0f, lo_bg = 100.0f, hi_wo = 900.0f;
                    const float fdec_lo_raw = (src_val - (1.0f - aa) * hi_wo) / aa;
                    const float naive_lo = aa * std::clamp(fdec_lo_raw, std::min(lo_fg, lo_bg), std::max(hi_fg, lo_bg)) + (1.0f - aa) * lo_bg;
                    const float want_lo = aa * std::clamp(fdec_lo_raw, lo_fg, hi_fg) + (1.0f - aa) * lo_bg;
                    std::vector<uint16_t> wo_hi_y(kOW4 * kOH4, Code10ToMsb16(900u));
                    std::vector<uint16_t> wo_hi_uv(kOW * kOH * 2u, Code10ToMsb16(900u));
                    std::vector<uint16_t> bg_lo_y(kOW4 * kOH4, Code10ToMsb16(100u));
                    std::vector<uint16_t> bg_lo_uv(kOW * kOH * 2u, Code10ToMsb16(100u));
                    std::vector<float> fgb_hi_y(kOW4 * kOH4 * 4u, 0.0f);
                    std::vector<float> fgb_hi_c(kOW * kOH * 4u, 0.0f);
                    for (size_t i = 0u; i < kOW4 * kOH4; ++i) {
                        fgb_hi_y[i * 4u + 0u] = -lo_fg; fgb_hi_y[i * 4u + 1u] = hi_fg;
                    }
                    for (size_t i = 0u; i < kOW * kOH; ++i) {
                        fgb_hi_c[i * 4u + 0u] = -lo_fg; fgb_hi_c[i * 4u + 1u] = hi_fg;
                        fgb_hi_c[i * 4u + 2u] = -lo_fg; fgb_hi_c[i * 4u + 3u] = hi_fg;
                    }
                    gpu.ctx->UpdateSubresource(t_wo_y.tex.Get(), 0, nullptr, wo_hi_y.data(), kOW4 * sizeof(uint16_t), 0);
                    gpu.ctx->UpdateSubresource(t_wo_c.tex.Get(), 0, nullptr, wo_hi_uv.data(), kOW * 2u * sizeof(uint16_t), 0);
                    gpu.ctx->UpdateSubresource(t_bgy.tex.Get(), 0, nullptr, bg_lo_y.data(), kOW4 * sizeof(uint16_t), 0);
                    gpu.ctx->UpdateSubresource(t_bguv.tex.Get(), 0, nullptr, bg_lo_uv.data(), kOW * 2u * sizeof(uint16_t), 0);
                    gpu.ctx->UpdateSubresource(t_fgb_y.tex.Get(), 0, nullptr, fgb_hi_y.data(), kOW4 * 4u * sizeof(float), 0);
                    gpu.ctx->UpdateSubresource(t_fgb_c.tex.Get(), 0, nullptr, fgb_hi_c.data(), kOW * 4u * sizeof(float), 0);

                    UploadCb(gpu, cbd);
                    gpu.ctx->CSSetSamplers(0, 1, smps);
                    gpu.ctx->CSSetShaderResources(0, 20, srvs_y);
                    gpu.ctx->CSSetUnorderedAccessViews(0, 4, uavs_y, nullptr);
                    gpu.ctx->CSSetShader(cs_pa_luma.Get(), nullptr, 0);
                    gpu.ctx->Dispatch((kOW4 + 7u) / 8u, (kOH4 + 7u) / 8u, 1u);
                    ClearCs(gpu.ctx.Get());

                    gpu.ctx->CSSetShaderResources(0, 28, srvs_c);
                    gpu.ctx->CSSetUnorderedAccessViews(0, 2, uavs_c, nullptr);
                    gpu.ctx->CSSetShader(cs_pa_chroma.Get(), nullptr, 0);
                    gpu.ctx->Dispatch((kOW + 7u) / 8u, (kOH + 7u) / 8u, 1u);
                    ClearCs(gpu.ctx.Get());

                    std::vector<uint16_t> got_lo_y, got_lo_uv;
                    if (ReadbackSimpleTex(gpu, u_out_y, 1u, &got_lo_y) && ReadbackSimpleTex(gpu, u_out_uv, 2u, &got_lo_uv)) {
                        const size_t mid4 = 8u * kOW4 + 8u;
                        const size_t midh = (4u * kOW + 4u) * 2u;
                        const double y_lo = Msb16ToCode10(got_lo_y[mid4]);
                        const double u_lo = Msb16ToCode10(got_lo_uv[midh + 0u]);
                        const double v_lo = Msb16ToCode10(got_lo_uv[midh + 1u]);
                        const bool neg_ctrl_lo_leaks = (want_lo - naive_lo) > 250.0;
                        tc->Check(
                            neg_ctrl_lo_leaks
                                && std::fabs(y_lo - want_lo) <= 1.0
                                && std::fabs(u_lo - want_lo) <= 1.0
                                && std::fabs(v_lo - want_lo) <= 1.0,
                            "D7g H1 lower-bound fLo leak regression clamps fDec to [700,720] -> 400 (not naive 100)",
                            "y=" + std::to_string(y_lo) + " u=" + std::to_string(u_lo) + " v=" + std::to_string(v_lo)
                            + " want=" + std::to_string(want_lo) + " naive=" + std::to_string(naive_lo));
                    } else {
                        tc->Check(false, "D7g H1 Part 2 ReadbackSimpleTex failed");
                    }
                }

                // Part 3: Odd chroma subpixel (fxC=1, fyC=1 via non-zero mamb=(-1,-1) at gSEff=0.5) on CSPasteAChroma.
                //   For id=(4,4): xy4=(8,8), xyh=(4.25,4.25), pp=(4.75,4.75), p4=(9.5,9.5), ixy=(9,9) -> fxC=1, fyC=1.
                //   fg_c=(200,220) everywhere except diagonal neighbor (5,5) which is (200,600).
                //   With fxC=1 && fyC=1: b11=(5,5) merges -> fHiC=600 -> cOut = 0.5*600 + 0.5*900 = 750.
                //   Negative control with mamb=(0,0) (fxC=0, fyC=0): b11 excluded -> fHiC=220 -> cOut = 560.
                {
                    std::vector<float> fgb_diag(kOW * kOH * 4u, 0.0f);
                    for (size_t i = 0u; i < kOW * kOH; ++i) {
                        fgb_diag[i * 4u + 0u] = -200.0f; fgb_diag[i * 4u + 1u] = 220.0f;
                        fgb_diag[i * 4u + 2u] = -200.0f; fgb_diag[i * 4u + 3u] = 220.0f;
                    }
                    const size_t d11 = (5u * kOW + 5u) * 4u;
                    fgb_diag[d11 + 1u] = 600.0f; fgb_diag[d11 + 3u] = 600.0f;
                    std::vector<float> mamb_odd(kOW * kOH * 4u, -1.0f);
                    gpu.ctx->UpdateSubresource(t_wo_y.tex.Get(), 0, nullptr, wo_y.data(), kOW4 * sizeof(uint16_t), 0);
                    gpu.ctx->UpdateSubresource(t_wo_c.tex.Get(), 0, nullptr, wo_uv.data(), kOW * 2u * sizeof(uint16_t), 0);
                    gpu.ctx->UpdateSubresource(t_bgy.tex.Get(), 0, nullptr, bg_y.data(), kOW4 * sizeof(uint16_t), 0);
                    gpu.ctx->UpdateSubresource(t_bguv.tex.Get(), 0, nullptr, bg_uv.data(), kOW * 2u * sizeof(uint16_t), 0);
                    gpu.ctx->UpdateSubresource(t_fgb_c.tex.Get(), 0, nullptr, fgb_diag.data(), kOW * 4u * sizeof(float), 0);
                    gpu.ctx->UpdateSubresource(t_mamb.tex.Get(), 0, nullptr, mamb_odd.data(), kOW * 4u * sizeof(float), 0);

                    CbDrawTest cbd_odd = cbd;
                    cbd_odd.gSEff = 0.5f;
                    UploadCb(gpu, cbd_odd);
                    gpu.ctx->CSSetSamplers(0, 1, smps);
                    gpu.ctx->CSSetShaderResources(0, 20, srvs_y);
                    gpu.ctx->CSSetUnorderedAccessViews(0, 4, uavs_y, nullptr);
                    gpu.ctx->CSSetShader(cs_pa_luma.Get(), nullptr, 0);
                    gpu.ctx->Dispatch((kOW4 + 7u) / 8u, (kOH4 + 7u) / 8u, 1u);
                    ClearCs(gpu.ctx.Get());

                    gpu.ctx->CSSetShaderResources(0, 28, srvs_c);
                    gpu.ctx->CSSetUnorderedAccessViews(0, 2, uavs_c, nullptr);
                    gpu.ctx->CSSetShader(cs_pa_chroma.Get(), nullptr, 0);
                    gpu.ctx->Dispatch((kOW + 7u) / 8u, (kOH + 7u) / 8u, 1u);
                    ClearCs(gpu.ctx.Get());

                    std::vector<uint16_t> got_odd_uv, got_even_uv;
                    const bool rb_odd = ReadbackSimpleTex(gpu, u_out_uv, 2u, &got_odd_uv);

                    // Negative control: mamb=(0,0) -> fxC=0, fyC=0 -> b11=(5,5) must NOT merge!
                    gpu.ctx->UpdateSubresource(t_mamb.tex.Get(), 0, nullptr, mamb_zero.data(), kOW * 4u * sizeof(float), 0);
                    UploadCb(gpu, cbd);
                    gpu.ctx->CSSetSamplers(0, 1, smps);
                    gpu.ctx->CSSetShaderResources(0, 20, srvs_y);
                    gpu.ctx->CSSetUnorderedAccessViews(0, 4, uavs_y, nullptr);
                    gpu.ctx->CSSetShader(cs_pa_luma.Get(), nullptr, 0);
                    gpu.ctx->Dispatch((kOW4 + 7u) / 8u, (kOH4 + 7u) / 8u, 1u);
                    ClearCs(gpu.ctx.Get());

                    gpu.ctx->CSSetShaderResources(0, 28, srvs_c);
                    gpu.ctx->CSSetUnorderedAccessViews(0, 2, uavs_c, nullptr);
                    gpu.ctx->CSSetShader(cs_pa_chroma.Get(), nullptr, 0);
                    gpu.ctx->Dispatch((kOW + 7u) / 8u, (kOH + 7u) / 8u, 1u);
                    ClearCs(gpu.ctx.Get());

                    const bool rb_even = ReadbackSimpleTex(gpu, u_out_uv, 2u, &got_even_uv);
                    if (rb_odd && rb_even) {
                        const size_t px = (4u * kOW + 4u) * 2u;
                        const double u_odd = Msb16ToCode10(got_odd_uv[px + 0u]);
                        const double v_odd = Msb16ToCode10(got_odd_uv[px + 1u]);
                        const double u_even = Msb16ToCode10(got_even_uv[px + 0u]);
                        const double v_even = Msb16ToCode10(got_even_uv[px + 1u]);
                        tc->Check(
                            std::fabs(u_odd - 750.0) <= 1.0 && std::fabs(v_odd - 750.0) <= 1.0
                                && std::fabs(u_even - 560.0) <= 1.0 && std::fabs(v_even - 560.0) <= 1.0,
                            "D7g H1 CSPasteAChroma odd subpixel (fxC=1,fyC=1) merges diagonal FG bound (5,5) -> 750 vs even-only 560",
                            "odd=(" + std::to_string(u_odd) + "," + std::to_string(v_odd)
                            + ") even=(" + std::to_string(u_even) + "," + std::to_string(v_even) + ")");
                    } else {
                        tc->Check(false, "D7g H1 Part 3 ReadbackSimpleTex failed");
                    }
                }
            }
        }
    }

    // D7h (Red-Team H2: Station6_CutPrep.hlsl opt5 not_old_bg_h / not_old_bg_4 rejection):
    //   gSc = 4.0, gOpt5Scale = 1.0 -> thrLo = 12.0 codes. Old bg W = (300, 512, 512).
    //   Sliver A half (1,1) / full (2..3,2..3): P=(305,512,512), kn=true  -> |P-W|=5 <= 12 -> REJECTED.
    //   Sliver B half (5,1) / full (10..11,2..3): P=(600,512,512), kn=true -> |P-W|=300 > 12 -> KEPT.
    //   Sliver C half (3,5) / full (6..7,10..11): P=(305,512,512), kn=false -> unknown old bg -> KEPT.
    {
        struct alignas(16) CbCutPrepTest {
            uint32_t gW4, gH4, gW, gH;
            int32_t gRadius;
            float gSc, gOpt5Scale, gAlongWd;
            uint32_t gUseOpt5, gUseSoftShare, gReplicatePad, gSelectStage;
            float gRangeLo, gRangeHi, gPad0, gPad1;
        };
        static_assert(sizeof(CbCutPrepTest) == 64, "CbCutPrepTest must match Station6_CutPrep.hlsl CutPrepParams");
        const std::string cp_path = cli.shader_dir + "\\Station6_CutPrep.hlsl";
        ComPtr<ID3D11ComputeShader> cs_half_tc, cs_bounds_4k, cs_tc_fallback, cs_select_g;
        std::string sh_err;
        const bool compiled = CompileTestCS(gpu.device.Get(), cp_path, "CSRimHalfMasksAndTcInit", &cs_half_tc, &sh_err, { cli.shader_dir })
            && CompileTestCS(gpu.device.Get(), cp_path, "CSInitFgBounds4K", &cs_bounds_4k, &sh_err, { cli.shader_dir })
            && CompileTestCS(gpu.device.Get(), cp_path, "CSRimTcFallback", &cs_tc_fallback, &sh_err, { cli.shader_dir })
            && CompileTestCS(gpu.device.Get(), cp_path, "CSRimSelectG", &cs_select_g, &sh_err, { cli.shader_dir });
        tc->Check(compiled, "D7h H2 Compile Station6_CutPrep.hlsl CSRimHalfMasksAndTcInit/CSInitFgBounds4K/CSRimTcFallback/CSRimSelectG (/WX)", sh_err);

        if (compiled) {
            constexpr uint32_t kCW4 = 16u, kCH4 = 16u, kCW = 8u, kCH = 8u;
            constexpr uint32_t kFrFlagSeenC = 1u << 26;
            SimpleTex t_fg4{}, t_src_y{}, t_src_uv{}, t_wo_y{}, t_wo_c{}, t_fzu{}, t_wo_fr{};
            SimpleTex t_thin_forced{}, t_box_r{}, t_h_dummy{};
            SimpleTex u_f4a{}, u_f4b{}, u_bounds{}, u_g_out{};
            D3D11_BUFFER_DESC any_bd{};
            any_bd.ByteWidth = sizeof(uint32_t);
            any_bd.Usage = D3D11_USAGE_DEFAULT;
            any_bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
            any_bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            any_bd.StructureByteStride = sizeof(uint32_t);
            D3D11_BUFFER_DESC any_stage_bd{};
            any_stage_bd.ByteWidth = sizeof(uint32_t);
            any_stage_bd.Usage = D3D11_USAGE_STAGING;
            any_stage_bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Buffer> b_wtc_any, b_wtc_any_stage;
            ComPtr<ID3D11UnorderedAccessView> u_wtc_any;
            ComPtr<ID3D11ShaderResourceView> s_wtc_any;
            bool any_ok = SUCCEEDED(gpu.device->CreateBuffer(&any_bd, nullptr, b_wtc_any.GetAddressOf()))
                && SUCCEEDED(gpu.device->CreateBuffer(&any_stage_bd, nullptr, b_wtc_any_stage.GetAddressOf()));
            if (any_ok) {
                D3D11_UNORDERED_ACCESS_VIEW_DESC udesc{};
                udesc.Format = DXGI_FORMAT_UNKNOWN;
                udesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
                udesc.Buffer.NumElements = 1u;
                D3D11_SHADER_RESOURCE_VIEW_DESC sdesc{};
                sdesc.Format = DXGI_FORMAT_UNKNOWN;
                sdesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
                sdesc.Buffer.NumElements = 1u;
                any_ok = SUCCEEDED(gpu.device->CreateUnorderedAccessView(b_wtc_any.Get(), &udesc, u_wtc_any.GetAddressOf()))
                    && SUCCEEDED(gpu.device->CreateShaderResourceView(b_wtc_any.Get(), &sdesc, s_wtc_any.GetAddressOf()));
            }
            auto readWtcAny = [&](uint32_t* out_val) -> bool {
                gpu.ctx->CopyResource(b_wtc_any_stage.Get(), b_wtc_any.Get());
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (FAILED(gpu.ctx->Map(b_wtc_any_stage.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
                    return false;
                }
                std::memcpy(out_val, mapped.pData, sizeof(uint32_t));
                gpu.ctx->Unmap(b_wtc_any_stage.Get(), 0);
                return true;
            };
            const bool tex_ok = any_ok
                && CreateSimpleTex(gpu.device.Get(), kCW4, kCH4, DXGI_FORMAT_R8_UINT, false, &t_fg4)
                && CreateSimpleTex(gpu.device.Get(), kCW4, kCH4, DXGI_FORMAT_R16_UNORM, false, &t_src_y)
                && CreateSimpleTex(gpu.device.Get(), kCW, kCH, DXGI_FORMAT_R16G16_UNORM, false, &t_src_uv)
                && CreateSimpleTex(gpu.device.Get(), kCW4, kCH4, DXGI_FORMAT_R16_UNORM, false, &t_wo_y)
                && CreateSimpleTex(gpu.device.Get(), kCW, kCH, DXGI_FORMAT_R16G16_UNORM, false, &t_wo_c)
                && CreateSimpleTex(gpu.device.Get(), kCW, kCH, DXGI_FORMAT_R8_UINT, false, &t_fzu)
                && CreateSimpleTex(gpu.device.Get(), kCW4, kCH4, DXGI_FORMAT_R32_UINT, false, &t_wo_fr)
                && CreateSimpleTex(gpu.device.Get(), kCW, kCH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_thin_forced)
                && CreateSimpleTex(gpu.device.Get(), kCW4, kCH4, DXGI_FORMAT_R32_FLOAT, false, &t_box_r)
                && CreateSimpleTex(gpu.device.Get(), kCW4, kCH4, DXGI_FORMAT_R32_FLOAT, false, &t_h_dummy)
                && CreateSimpleTex(gpu.device.Get(), kCW, kCH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &u_f4a)
                && CreateSimpleTex(gpu.device.Get(), kCW, kCH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &u_f4b)
                && CreateSimpleTex(gpu.device.Get(), kCW4, kCH4, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &u_bounds)
                && CreateSimpleTex(gpu.device.Get(), kCW4, kCH4, DXGI_FORMAT_R32_FLOAT, true, &u_g_out);
            tc->Check(tex_ok, "D7h H2 Allocate not_old_bg test textures");

            if (tex_ok) {
                std::vector<uint8_t> fg4(kCW4 * kCH4, 0u);
                std::vector<uint8_t> fzu(kCW * kCH, 0u);
                std::vector<uint16_t> src_y(kCW4 * kCH4, Code10ToMsb16(300u));
                std::vector<uint16_t> src_uv(kCW * kCH * 2u, Code10ToMsb16(512u));
                std::vector<uint16_t> wo_y(kCW4 * kCH4, Code10ToMsb16(300u));
                std::vector<uint16_t> wo_uv(kCW * kCH * 2u, Code10ToMsb16(512u));
                std::vector<uint32_t> wo_fr(kCW4 * kCH4, kFrFlagSeenC);

                auto markSliver = [&](uint32_t hx, uint32_t hy, uint32_t y_code, bool kn) {
                    fzu[hy * kCW + hx] = FgZoneUnBits::kFg;
                    for (uint32_t dy = 0u; dy < 2u; ++dy) {
                        for (uint32_t dx = 0u; dx < 2u; ++dx) {
                            const size_t i4 = static_cast<size_t>(hy * 2u + dy) * kCW4 + (hx * 2u + dx);
                            fg4[i4] = Fg4PrePullBits::kFg4PrePull;
                            src_y[i4] = Code10ToMsb16(y_code);
                            wo_fr[i4] = kn ? kFrFlagSeenC : 0u;
                        }
                    }
                };
                markSliver(1u, 1u, 305u, true);  // Sliver A: mis-cut old bg (reject)
                markSliver(5u, 1u, 600u, true);  // Sliver B: bright thin strand (keep)
                markSliver(3u, 5u, 305u, false); // Sliver C: unknown old bg (keep)

                gpu.ctx->UpdateSubresource(t_fg4.tex.Get(), 0, nullptr, fg4.data(), kCW4 * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_fzu.tex.Get(), 0, nullptr, fzu.data(), kCW * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_src_y.tex.Get(), 0, nullptr, src_y.data(), kCW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_src_uv.tex.Get(), 0, nullptr, src_uv.data(), kCW * 2u * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_wo_y.tex.Get(), 0, nullptr, wo_y.data(), kCW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_wo_c.tex.Get(), 0, nullptr, wo_uv.data(), kCW * 2u * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_wo_fr.tex.Get(), 0, nullptr, wo_fr.data(), kCW4 * sizeof(uint32_t), 0);

                CbCutPrepTest cbc{};
                cbc.gW4 = kCW4; cbc.gH4 = kCH4; cbc.gW = kCW; cbc.gH = kCH;
                cbc.gSc = 4.0f; cbc.gOpt5Scale = 1.0f; cbc.gUseOpt5 = 1u; cbc.gUseSoftShare = 1u;
                UploadCb(gpu, cbc);

                ID3D11ShaderResourceView* srvs[12] = {};
                srvs[0] = t_fg4.srv.Get();
                srvs[1] = t_src_y.srv.Get();
                srvs[2] = t_src_uv.srv.Get();
                srvs[3] = t_wo_y.srv.Get();
                srvs[4] = t_wo_c.srv.Get();
                srvs[5] = t_fzu.srv.Get();
                srvs[11] = t_wo_fr.srv.Get();
                const UINT zero4[4] = { 0u, 0u, 0u, 0u };
                gpu.ctx->ClearUnorderedAccessViewUint(u_wtc_any.Get(), zero4);
                ID3D11UnorderedAccessView* uavs_h[3] = { u_f4a.uav.Get(), u_f4b.uav.Get(), u_wtc_any.Get() };
                gpu.ctx->CSSetShaderResources(0, 12, srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 3, uavs_h, nullptr);
                gpu.ctx->CSSetShader(cs_half_tc.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kCW + 7u) / 8u, (kCH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                ID3D11UnorderedAccessView* uavs_b[1] = { u_bounds.uav.Get() };
                gpu.ctx->CSSetShaderResources(0, 12, srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, uavs_b, nullptr);
                gpu.ctx->CSSetShader(cs_bounds_4k.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kCW4 + 7u) / 8u, (kCH4 + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                uint32_t wtc_any_abc = 0u;
                const bool rb_any_abc = readWtcAny(&wtc_any_abc);
                std::vector<float> got_wtc, got_maskb, got_bounds;
                if (rb_any_abc
                    && ReadbackSimpleTex(gpu, u_f4a, 4u, &got_wtc)
                    && ReadbackSimpleTex(gpu, u_f4b, 4u, &got_maskb)
                    && ReadbackSimpleTex(gpu, u_bounds, 4u, &got_bounds)) {
                    const size_t ha = (1u * kCW + 1u) * 4u;
                    const size_t hb = (1u * kCW + 5u) * 4u;
                    const size_t hc = (5u * kCW + 3u) * 4u;
                    const size_t fa = (2u * kCW4 + 2u) * 4u;
                    const size_t fb = (2u * kCW4 + 10u) * 4u;
                    const size_t fc = (10u * kCW4 + 6u) * 4u;
                    const bool half_ok = (wtc_any_abc == 1u)
                        && (got_wtc[ha + 3u] == 0.0f && got_maskb[ha + 1u] == 0.0f && got_maskb[ha + 2u] == 0.0f)
                        && (got_wtc[hb + 3u] > 0.5f && got_maskb[hb + 1u] > 0.5f && got_maskb[hb + 2u] == 1.0f)
                        && (got_wtc[hc + 3u] > 0.5f && got_maskb[hc + 1u] > 0.5f && got_maskb[hc + 2u] == 1.0f);
                    const bool bounds_ok = (got_bounds[fa + 1u] < -5e4f)
                        && (std::fabs(got_bounds[fb + 0u] + 600.0f) < 0.5f && std::fabs(got_bounds[fb + 1u] - 600.0f) < 0.5f)
                        && (std::fabs(got_bounds[fc + 0u] + 305.0f) < 0.5f && std::fabs(got_bounds[fc + 1u] - 305.0f) < 0.5f);
                    tc->Check(
                        half_ok && bounds_ok,
                        "D7h H2 opt5 not_old_bg_h/4 rejects old-bg sliver A (thinZone=0), keeps B/C (thinZone=1) & sets wtc_any=1",
                        "wtc_any=" + std::to_string(wtc_any_abc)
                        + " wtcA=" + std::to_string(got_wtc[ha + 3u]) + " thinA=" + std::to_string(got_maskb[ha + 2u])
                        + " wtcB=" + std::to_string(got_wtc[hb + 3u]) + " thinB=" + std::to_string(got_maskb[hb + 2u])
                        + " wtcC=" + std::to_string(got_wtc[hc + 3u]) + " thinC=" + std::to_string(got_maskb[hc + 2u])
                        + " bndA_hi=" + std::to_string(got_bounds[fa + 1u])
                        + " bndB_hi=" + std::to_string(got_bounds[fb + 1u])
                        + " bndC_hi=" + std::to_string(got_bounds[fc + 1u]));
                } else {
                    tc->Check(false, "D7h H2 ReadbackSimpleTex / b_wtc_any failed");
                }

                // Negative control for CSRimTcFallback when tWTcAny[0] == 1u: must leave u_f4a sentinel untouched.
                std::vector<float> f4a_sent(kCW * kCH * 4u, -99.0f);
                gpu.ctx->UpdateSubresource(u_f4a.tex.Get(), 0, nullptr, f4a_sent.data(), kCW * 4u * sizeof(float), 0);
                ID3D11ShaderResourceView* fb_srvs[13] = {};
                fb_srvs[1] = t_src_y.srv.Get();
                fb_srvs[2] = t_src_uv.srv.Get();
                fb_srvs[7] = u_f4b.srv.Get();
                fb_srvs[12] = s_wtc_any.Get();
                ID3D11UnorderedAccessView* fb_uavs[1] = { u_f4a.uav.Get() };
                UploadCb(gpu, cbc);
                gpu.ctx->CSSetShaderResources(0, 13, fb_srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, fb_uavs, nullptr);
                gpu.ctx->CSSetShader(cs_tc_fallback.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kCW + 7u) / 8u, (kCH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());
                std::vector<float> got_fb_skip;
                if (ReadbackSimpleTex(gpu, u_f4a, 4u, &got_fb_skip)) {
                    const size_t ha = (1u * kCW + 1u) * 4u;
                    tc->Check(
                        got_fb_skip[ha + 3u] == -99.0f,
                        "D7h H2 NegControl CSRimTcFallback skips write when tWTcAny[0]==1",
                        "w_after_skip=" + std::to_string(got_fb_skip[ha + 3u]));
                } else {
                    tc->Check(false, "D7h H2 CSRimTcFallback skip ReadbackSimpleTex failed");
                }

                // Part 2: CSRimSelectG (selectStage==2, gUseOpt5=1) with thinZone forced to 1.0 on ALL slivers
                //   proves notOldBg4 blocks thin-zone boost on mis-cut old-bg sliver A while allowing B & C.
                std::vector<float> thin_forced(kCW * kCH * 4u, 0.0f);
                thin_forced[(1u * kCW + 1u) * 4u + 2u] = 1.0f; // Sliver A
                thin_forced[(1u * kCW + 5u) * 4u + 2u] = 1.0f; // Sliver B
                thin_forced[(5u * kCW + 3u) * 4u + 2u] = 1.0f; // Sliver C
                std::vector<float> box_r_val(kCW4 * kCH4, 0.9f);
                std::vector<float> h_dummy_val(kCW4 * kCH4, 2.0f);
                std::vector<float> g_init(kCW4 * kCH4, 0.1f);
                gpu.ctx->UpdateSubresource(t_thin_forced.tex.Get(), 0, nullptr, thin_forced.data(), kCW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_box_r.tex.Get(), 0, nullptr, box_r_val.data(), kCW4 * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_h_dummy.tex.Get(), 0, nullptr, h_dummy_val.data(), kCW4 * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(u_g_out.tex.Get(), 0, nullptr, g_init.data(), kCW4 * sizeof(float), 0);
                CbCutPrepTest cbc_sel = cbc;
                cbc_sel.gSelectStage = 2u;
                UploadCb(gpu, cbc_sel);
                ID3D11ShaderResourceView* sel_srvs[12] = {};
                sel_srvs[1] = t_src_y.srv.Get();
                sel_srvs[2] = t_src_uv.srv.Get();
                sel_srvs[3] = t_wo_y.srv.Get();
                sel_srvs[4] = t_wo_c.srv.Get();
                sel_srvs[7] = t_thin_forced.srv.Get();
                sel_srvs[9] = t_box_r.srv.Get();
                sel_srvs[10] = t_h_dummy.srv.Get();
                sel_srvs[11] = t_wo_fr.srv.Get();
                ID3D11UnorderedAccessView* sel_uavs[1] = { u_g_out.uav.Get() };
                gpu.ctx->CSSetShaderResources(0, 12, sel_srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, sel_uavs, nullptr);
                gpu.ctx->CSSetShader(cs_select_g.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kCW4 + 7u) / 8u, (kCH4 + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());
                std::vector<float> got_g;
                if (ReadbackSimpleTex(gpu, u_g_out, 1u, &got_g)) {
                    const float g_a = got_g[2u * kCW4 + 2u];
                    const float g_b = got_g[2u * kCW4 + 10u];
                    const float g_c = got_g[10u * kCW4 + 6u];
                    tc->Check(
                        std::fabs(g_a - 0.1f) < 1e-5f && std::fabs(g_b - 0.9f) < 1e-5f && std::fabs(g_c - 0.9f) < 1e-5f,
                        "D7h H2 CSRimSelectG (stage=2, gUseOpt5=1) notOldBg4 blocks thin boost on sliver A while allowing B & C",
                        "gA=" + std::to_string(g_a) + " gB=" + std::to_string(g_b) + " gC=" + std::to_string(g_c));
                } else {
                    tc->Check(false, "D7h H2 CSRimSelectG ReadbackSimpleTex failed");
                }

                // Part 3: Sliver-A-only dispatch asserts wtc_any==0u and CSRimTcFallback populates pyrAn[0] from fg_hf.
                std::vector<uint8_t> fg4_a(kCW4 * kCH4, 0u);
                std::vector<uint8_t> fzu_a(kCW * kCH, 0u);
                std::vector<uint16_t> src_y_a(kCW4 * kCH4, Code10ToMsb16(300u));
                std::vector<uint32_t> wo_fr_a(kCW4 * kCH4, kFrFlagSeenC);
                fzu_a[1u * kCW + 1u] = FgZoneUnBits::kFg;
                for (uint32_t dy = 0u; dy < 2u; ++dy) {
                    for (uint32_t dx = 0u; dx < 2u; ++dx) {
                        const size_t i4 = static_cast<size_t>(2u + dy) * kCW4 + (2u + dx);
                        fg4_a[i4] = Fg4PrePullBits::kFg4PrePull;
                        src_y_a[i4] = Code10ToMsb16(305u);
                    }
                }
                gpu.ctx->UpdateSubresource(t_fg4.tex.Get(), 0, nullptr, fg4_a.data(), kCW4 * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_fzu.tex.Get(), 0, nullptr, fzu_a.data(), kCW * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_src_y.tex.Get(), 0, nullptr, src_y_a.data(), kCW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_wo_fr.tex.Get(), 0, nullptr, wo_fr_a.data(), kCW4 * sizeof(uint32_t), 0);

                UploadCb(gpu, cbc);
                gpu.ctx->ClearUnorderedAccessViewUint(u_wtc_any.Get(), zero4);
                gpu.ctx->CSSetShaderResources(0, 12, srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 3, uavs_h, nullptr);
                gpu.ctx->CSSetShader(cs_half_tc.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kCW + 7u) / 8u, (kCH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                uint32_t wtc_any_a_only = 99u;
                const bool rb_any_a = readWtcAny(&wtc_any_a_only);

                gpu.ctx->UpdateSubresource(u_f4a.tex.Get(), 0, nullptr, f4a_sent.data(), kCW * 4u * sizeof(float), 0);
                gpu.ctx->CSSetShaderResources(0, 13, fb_srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 1, fb_uavs, nullptr);
                gpu.ctx->CSSetShader(cs_tc_fallback.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kCW + 7u) / 8u, (kCH + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<float> got_fb, got_maskb_a;
                if (rb_any_a && ReadbackSimpleTex(gpu, u_f4a, 4u, &got_fb) && ReadbackSimpleTex(gpu, u_f4b, 4u, &got_maskb_a)) {
                    const size_t ha = (1u * kCW + 1u) * 4u;
                    const size_t h0 = 0u;
                    const bool any0_ok = (wtc_any_a_only == 0u) && (got_maskb_a[ha + 2u] == 0.0f) && (got_maskb_a[ha + 3u] == 1.0f);
                    const bool fb_ok = (std::fabs(got_fb[ha + 0u] - 305.0f) < 0.5f)
                        && (std::fabs(got_fb[ha + 1u] - 512.0f) < 0.5f)
                        && (std::fabs(got_fb[ha + 2u] - 512.0f) < 0.5f)
                        && (std::fabs(got_fb[ha + 3u] - 1.0f) < 1e-5f)
                        && (got_fb[h0 + 3u] == 0.0f);
                    tc->Check(
                        any0_ok && fb_ok,
                        "D7h H2 Sliver-A-only yields wtc_any=0 & CSRimTcFallback populates pyrAn[0] from fg_hf",
                        "wtc_any=" + std::to_string(wtc_any_a_only)
                        + " fbA=(" + std::to_string(got_fb[ha + 0u]) + "," + std::to_string(got_fb[ha + 1u])
                        + "," + std::to_string(got_fb[ha + 2u]) + "," + std::to_string(got_fb[ha + 3u])
                        + ") fb0_w=" + std::to_string(got_fb[h0 + 3u]));
                } else {
                    tc->Check(false, "D7h H2 Sliver-A-only / CSRimTcFallback readback failed");
                }
            }
        }
    }

    // D8 (Red-Team SetEnableParityP4Dump / ReadbackP4Out Contract & Zero Default Overhead):
    {
        constexpr uint32_t kPW4 = 64u;
        constexpr uint32_t kPH4 = 64u;
        DjBaseSwitches sw = MakeL12Switches(true);
        sw.outline_pull = false;
        sw.bg_frame_agreement = false;
        const uint64_t sw_hash = ComputeSwitchHashS1ToS4(sw);
        HostFrameBuf pA = MakeSolidFrame(kPW4, kPH4, 400u, 512u, 512u);
        HostFrameBuf pB = MakeSolidFrame(kPW4, kPH4, 400u, 512u, 512u);
        SyntheticFramePackData pk = MakeUniformPackData(kPW4, kPH4, 1.5f, -2.0f, -1.5f, 2.0f, 1.5f, -2.0f, -1.5f, 2.0f);
        StageAInputs sA{};
        sA.slot_A = 0; sA.slot_B = 1;
        StageBInputs sB{};
        sB.moment.s_eff = 0.5;
        sB.moment.avail_mask = 0x3u;
        sB.moment.active_frame_count = 2;
        sB.slot_A = 0; sB.slot_B = 1;

        DjBaseGpuPipeline pipe_off, pipe_on;
        std::string err_off, err_on;
        // Verify default disabled behavior on a FRESH pipeline WITHOUT calling SetEnableParityP4Dump(false).
        // SetEnableParityP4Dump(true) must be called after Initialize() (since Initialize calls Reset()) and before Configure().
        const bool cfg_ok = pipe_off.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err_off)
            && pipe_off.Configure(kPW4, kPH4, sw, &err_off)
            && pipe_on.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err_on)
            && ([&]() { pipe_on.SetEnableParityP4Dump(true); return true; }())
            && pipe_on.Configure(kPW4, kPH4, sw, &err_on);
        tc->Check(cfg_ok, "D8 Configure fresh default pipeline vs p4 dump enabled", err_off + " " + err_on);

        if (cfg_ok) {
            const VramBudgetBreakdown v_off = pipe_off.GetVramBudgetBreakdown();
            const VramBudgetBreakdown v_on = pipe_on.GetVramBudgetBreakdown();
            const uint64_t expected_p4_bytes = static_cast<uint64_t>(kPW4) * kPH4 * 8ULL;
            tc->Check(
                v_on.total_standalone_bytes >= v_off.total_standalone_bytes + expected_p4_bytes,
                "D8 Fresh default pipeline (p4 dump never toggled) has zero p4Out VRAM overhead vs enabled",
                "v_off=" + std::to_string(v_off.total_standalone_bytes)
                + " v_on=" + std::to_string(v_on.total_standalone_bytes));

            std::vector<float> p4_off, p4_on;
            std::string rb_off_err, rb_on_err;
            const bool run_off = pipe_off.UploadSourceFrame(0, pA.View(), &err_off)
                && pipe_off.UploadSourceFrame(1, pB.View(), &err_off)
                && LoadSyntheticPackIntoPipeline(&pipe_off, 0, 0, kPW4, kPH4, sw_hash, DjPackStage::Final, pk, &err_off)
                && LoadSyntheticPackIntoPipeline(&pipe_off, 1, 1, kPW4, kPH4, sw_hash, DjPackStage::Final, pk, &err_off)
                && pipe_off.RunStageA(sA, &err_off)
                && pipe_off.RunStageB(sB, &err_off);
            const bool rb_off_ok = pipe_off.ReadbackP4Out(&p4_off, &rb_off_err);
            tc->Check(
                run_off && !rb_off_ok && !rb_off_err.empty(),
                "D8 ReadbackP4Out fails closed on fresh default pipeline (no explicit SetEnableParityP4Dump(false))",
                rb_off_err);

            const bool run_on = pipe_on.UploadSourceFrame(0, pA.View(), &err_on)
                && pipe_on.UploadSourceFrame(1, pB.View(), &err_on)
                && LoadSyntheticPackIntoPipeline(&pipe_on, 0, 0, kPW4, kPH4, sw_hash, DjPackStage::Final, pk, &err_on)
                && LoadSyntheticPackIntoPipeline(&pipe_on, 1, 1, kPW4, kPH4, sw_hash, DjPackStage::Final, pk, &err_on)
                && pipe_on.RunStageA(sA, &err_on)
                && pipe_on.RunStageB(sB, &err_on);
            const bool rb_on_ok = pipe_on.ReadbackP4Out(&p4_on, &rb_on_err);
            uint32_t bad_coords = 0u;
            float max_coord_err = 0.0f;
            if (rb_on_ok && p4_on.size() == static_cast<size_t>(kPW4) * kPH4 * 2u) {
                // Uniform half-res bg shift (1.5, -2.0) at s_eff=0.5 -> full-res p4 = (x4 + 0.5 - 1.5, y4 + 0.5 + 2.0).
                for (uint32_t y4 = 8u; y4 < kPH4 - 8u; ++y4) {
                    for (uint32_t x4 = 8u; x4 < kPW4 - 8u; ++x4) {
                        const size_t idx = (static_cast<size_t>(y4) * kPW4 + x4) * 2u;
                        const float exp_x = static_cast<float>(x4) - 1.0f;
                        const float exp_y = static_cast<float>(y4) + 2.5f;
                        const float gx = p4_on[idx + 0u];
                        const float gy = p4_on[idx + 1u];
                        if (!std::isfinite(gx) || !std::isfinite(gy)) {
                            ++bad_coords;
                        } else {
                            const float ex = std::fabs(gx - exp_x);
                            const float ey = std::fabs(gy - exp_y);
                            max_coord_err = std::max(max_coord_err, std::max(ex, ey));
                            if (ex > 1e-3f || ey > 1e-3f) ++bad_coords;
                        }
                    }
                }
            } else {
                bad_coords = 1u;
            }
            tc->Check(
                run_on && rb_on_ok && p4_on.size() == static_cast<size_t>(kPW4) * kPH4 * 2u && bad_coords == 0u,
                "D8 ReadbackP4Out matches exact (x4-1.0, y4+2.5) p4 coordinates for uniform (1.5,-2.0) shift at s_eff=0.5",
                "bad=" + std::to_string(bad_coords) + " max_err=" + std::to_string(max_coord_err) + " " + rb_on_err);
        }
    }

    // D7i (BH4 #1: CSApplyOpt4MaskAndHold 2x2 quad OR + holdC priority over restoreC):
    {
        struct alignas(16) CbDrawBh4 {
            uint32_t gW4, gH4, gW, gH;
            float gSEff;
            uint32_t gUseSoftShare, gUseOpt5, gUseKeep;
            uint32_t gPartPixelLuma, gHasPrefilterA, gHasPrefilterB, gHasWo;
            uint32_t gOpt4Hold, gWaterMode, gWriteP4, gPad1;
        };
        static_assert(sizeof(CbDrawBh4) == 64, "CbDrawBh4 must match Station6_Draw.hlsl DrawParams");

        const std::string draw_path = cli.shader_dir + "\\Station6_Draw.hlsl";
        ComPtr<ID3D11ComputeShader> cs_opt4;
        std::string sh_err;
        if (!CompileTestCS(gpu.device.Get(), draw_path, "CSApplyOpt4MaskAndHold", &cs_opt4, &sh_err, { cli.shader_dir })) {
            tc->Check(false, "D7i Compile CSApplyOpt4MaskAndHold (/WX)", sh_err);
        } else {
            constexpr uint32_t kOW4 = 32u, kOH4 = 16u, kOW = 16u, kOH = 8u;
            SimpleTex t_src_ya{}, t_src_uva{}, t_fg4p{}, t_fg4q{}, t_mambp{}, t_mambq{};
            SimpleTex t_bgy{}, t_bguv{}, t_bgfr{}, u_out_y{}, u_out_uv{}, u_fr_idx{};
            const bool ok = CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R16_UNORM, false, &t_src_ya)
                && CreateSimpleTex(gpu.device.Get(), kOW, kOH, DXGI_FORMAT_R16G16_UNORM, false, &t_src_uva)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R8_UINT, false, &t_fg4p)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R8_UINT, false, &t_fg4q)
                && CreateSimpleTex(gpu.device.Get(), kOW, kOH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_mambp)
                && CreateSimpleTex(gpu.device.Get(), kOW, kOH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &t_mambq)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R16_UNORM, false, &t_bgy)
                && CreateSimpleTex(gpu.device.Get(), kOW, kOH, DXGI_FORMAT_R16G16_UNORM, false, &t_bguv)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R32_UINT, false, &t_bgfr)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R16_UNORM, true, &u_out_y)
                && CreateSimpleTex(gpu.device.Get(), kOW, kOH, DXGI_FORMAT_R16G16_UNORM, true, &u_out_uv)
                && CreateSimpleTex(gpu.device.Get(), kOW4, kOH4, DXGI_FORMAT_R32_UINT, true, &u_fr_idx);
            tc->Check(ok, "D7i Allocate CSApplyOpt4MaskAndHold 2x2 chroma quad test textures");
            if (ok) {
                std::vector<uint16_t> src_y(kOW4 * kOH4, Code10ToMsb16(700u));
                std::vector<uint16_t> bg_y(kOW4 * kOH4, Code10ToMsb16(200u));
                std::vector<uint16_t> init_y(kOW4 * kOH4, Code10ToMsb16(512u));
                std::vector<uint16_t> src_uv(kOW * kOH * 2u), bg_uv(kOW * kOH * 2u), init_uv(kOW * kOH * 2u);
                for (size_t i = 0; i < kOW * kOH; ++i) {
                    src_uv[i * 2u + 0u] = Code10ToMsb16(800u); src_uv[i * 2u + 1u] = Code10ToMsb16(200u);
                    bg_uv[i * 2u + 0u] = Code10ToMsb16(200u);  bg_uv[i * 2u + 1u] = Code10ToMsb16(800u);
                    init_uv[i * 2u + 0u] = Code10ToMsb16(512u); init_uv[i * 2u + 1u] = Code10ToMsb16(512u);
                }
                std::vector<uint8_t> fg4p(kOW4 * kOH4, 0u), fg4q(kOW4 * kOH4, 0u);
                // Shift ma = (-8, 0) half-px at s=0.5 -> back() projects xy4 to (x4 + 8, y4).
                // Quad (10,4) [h=(5,2)]: top-left (10,4) clean, top-right (11,4) restore4 (markP via (19,4), dx=8 > 4).
                fg4p[4u * kOW4 + 19u] = Fg4PrePullBits::kOpt4UnconfFg4;
                // Quad (16,10) [h=(8,5)]: top-left (16,10) restore4 (markP via (24,10), dx=8 > 4),
                // top-right (17,10) hold4 (footA via (21,10), dx=4 <= 4; (16,10) has dx=5 > 4).
                fg4p[10u * kOW4 + 24u] = Fg4PrePullBits::kOpt4UnconfFg4;
                fg4p[10u * kOW4 + 21u] = Fg4PrePullBits::kOpt4UnconfFg4;

                std::vector<float> mambp(kOW * kOH * 4u, 0.0f), mambq(kOW * kOH * 4u, 0.0f);
                for (size_t i = 0; i < kOW * kOH; ++i) {
                    mambp[i * 4u + 0u] = -8.0f;
                }
                std::vector<uint32_t> fr_zero(kOW4 * kOH4, 0u);
                gpu.ctx->UpdateSubresource(t_src_ya.tex.Get(), 0, nullptr, src_y.data(), kOW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_src_uva.tex.Get(), 0, nullptr, src_uv.data(), kOW * 2u * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_fg4p.tex.Get(), 0, nullptr, fg4p.data(), kOW4 * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_fg4q.tex.Get(), 0, nullptr, fg4q.data(), kOW4 * sizeof(uint8_t), 0);
                gpu.ctx->UpdateSubresource(t_mambp.tex.Get(), 0, nullptr, mambp.data(), kOW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_mambq.tex.Get(), 0, nullptr, mambq.data(), kOW * 4u * sizeof(float), 0);
                gpu.ctx->UpdateSubresource(t_bgy.tex.Get(), 0, nullptr, bg_y.data(), kOW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_bguv.tex.Get(), 0, nullptr, bg_uv.data(), kOW * 2u * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(t_bgfr.tex.Get(), 0, nullptr, fr_zero.data(), kOW4 * sizeof(uint32_t), 0);
                gpu.ctx->UpdateSubresource(u_out_y.tex.Get(), 0, nullptr, init_y.data(), kOW4 * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(u_out_uv.tex.Get(), 0, nullptr, init_uv.data(), kOW * 2u * sizeof(uint16_t), 0);
                gpu.ctx->UpdateSubresource(u_fr_idx.tex.Get(), 0, nullptr, fr_zero.data(), kOW4 * sizeof(uint32_t), 0);

                CbDrawBh4 cbd{};
                cbd.gW4 = kOW4; cbd.gH4 = kOH4; cbd.gW = kOW; cbd.gH = kOH;
                cbd.gSEff = 0.5f; cbd.gOpt4Hold = 1u;
                UploadCb(gpu, cbd);
                ID3D11ShaderResourceView* srvs[22] = {};
                srvs[0] = t_src_ya.srv.Get();
                srvs[1] = t_src_uva.srv.Get();
                srvs[8] = t_fg4p.srv.Get();
                srvs[9] = t_fg4q.srv.Get();
                srvs[10] = t_mambp.srv.Get();
                srvs[11] = t_mambq.srv.Get();
                srvs[19] = t_bgy.srv.Get();
                srvs[20] = t_bguv.srv.Get();
                srvs[21] = t_bgfr.srv.Get();
                ID3D11UnorderedAccessView* uavs[3] = { u_out_y.uav.Get(), u_out_uv.uav.Get(), u_fr_idx.uav.Get() };
                gpu.ctx->CSSetShaderResources(0, 22, srvs);
                gpu.ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
                gpu.ctx->CSSetShader(cs_opt4.Get(), nullptr, 0);
                gpu.ctx->Dispatch((kOW4 + 7u) / 8u, (kOH4 + 7u) / 8u, 1u);
                ClearCs(gpu.ctx.Get());

                std::vector<uint16_t> got_uv, got_y;
                std::vector<uint32_t> got_fr;
                const bool rb_ok = ReadbackSimpleTex(gpu, u_out_uv, 2u, &got_uv)
                    && ReadbackSimpleTex(gpu, u_out_y, 1u, &got_y)
                    && ReadbackSimpleTex(gpu, u_fr_idx, 1u, &got_fr);
                if (rb_ok) {
                    const size_t i_odd = (2u * kOW + 5u) * 2u;   // quad (10,4): odd-only restore4 -> bg (200,800)
                    const size_t i_pri = (5u * kOW + 8u) * 2u;   // quad (16,10): restore4 + hold4 -> srcA (800,200)
                    const bool odd_ok = (got_uv[i_odd + 0u] == Code10ToMsb16(200u)
                        && got_uv[i_odd + 1u] == Code10ToMsb16(800u));
                    const bool pri_ok = (got_uv[i_pri + 0u] == Code10ToMsb16(800u)
                        && got_uv[i_pri + 1u] == Code10ToMsb16(200u));
                    constexpr uint32_t kFrFlagOpt4UnconfD7i = 1u << 30;
                    constexpr uint32_t kFrIdxMaskD7i = 0x007FFFFFu;
                    const size_t y_restore = 4u * kOW4 + 11u;    // restore4 pixel (11,4) -> bgY (200), bgFr (0) + unconf
                    const size_t y_pri_restore = 10u * kOW4 + 16u; // quad (16,10) TL restore4 -> bgY (200), bgFr (0) + unconf
                    const size_t y_hold = 10u * kOW4 + 17u;      // quad (16,10) TR hold4 (footA via (21,10), markP=0) -> srcY (700), flatSelf
                    const bool y_ok = (got_y[y_restore] == Code10ToMsb16(200u)
                        && got_y[y_pri_restore] == Code10ToMsb16(200u)
                        && got_y[y_hold] == Code10ToMsb16(700u));
                    const bool fr_ok = ((got_fr[y_restore] & kFrFlagOpt4UnconfD7i) != 0u
                        && (got_fr[y_restore] & kFrIdxMaskD7i) == 0u
                        && (got_fr[y_pri_restore] & kFrFlagOpt4UnconfD7i) != 0u
                        && (got_fr[y_pri_restore] & kFrIdxMaskD7i) == 0u
                        && (got_fr[y_hold] & kFrFlagOpt4UnconfD7i) == 0u
                        && (got_fr[y_hold] & kFrIdxMaskD7i) == static_cast<uint32_t>(y_hold));
                    tc->Check(odd_ok && pri_ok && y_ok && fr_ok,
                        "D7i CSApplyOpt4MaskAndHold 2x2 quad OR updates odd-only restore4, enforces holdC > restoreC, and matches u_out_y/u_fr_idx",
                        "odd=(" + std::to_string(got_uv[i_odd] / 64u) + "," + std::to_string(got_uv[i_odd + 1u] / 64u)
                        + ") pri=(" + std::to_string(got_uv[i_pri] / 64u) + "," + std::to_string(got_uv[i_pri + 1u] / 64u)
                        + ") y=(" + std::to_string(got_y[y_restore] / 64u) + "," + std::to_string(got_y[y_hold] / 64u)
                        + ") fr=(" + std::to_string(got_fr[y_restore]) + "," + std::to_string(got_fr[y_hold]) + ")");
                } else {
                    tc->Check(false, "D7i ReadbackSimpleTex failed");
                }
            }
        }
    }

    // D1c & D1d (BH4 #2 fail-closed missing canonical bar ref & BH4 #4 locked bar clears kFrFlagOpt4Unconf):
    {
        DjBaseSwitches sw = MakeL12Switches(false);
        sw.opt2_black_bar = true;
        sw.opt4_unsure_no_vote = true;
        sw.outline_pull = false;
        sw.soft_share = false;
        sw.bg_frame_agreement = false;
        const uint64_t sw_hash = ComputeSwitchHashS1ToS4(sw);

        DjBaseGpuPipeline pipe_nobar, pipe_bar;
        std::string err;
        HostFrameBuf src_f = MakeSolidFrame(kW4, kH4, 400u, 512u, 512u);
        SyntheticFramePackData pk = MakeUniformPackData(kW4, kH4, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        // Poison kOpt4UnconfFg4 inside the top bar (y4 < kBarH4) so D1d proves locked bar clears bit30.
        for (uint32_t y4 = 0u; y4 < static_cast<uint32_t>(kBarH4); ++y4) {
            for (uint32_t x4 = 0u; x4 < kW4; ++x4) {
                pk.fg4_pre_pull[static_cast<size_t>(y4) * kW4 + x4] |= Fg4PrePullBits::kOpt4UnconfFg4;
            }
        }
        StageAInputs sA{};
        sA.slot_A = 0; sA.slot_B = 1; sA.has_opt4_A = true; sA.has_bar_box = true; sA.bar_box4 = kActiveBox;
        StageBInputs sB{};
        sB.moment.s_eff = 0.5; sB.moment.avail_mask = 0x3u; sB.moment.active_frame_count = 2;
        sB.slot_A = 0; sB.slot_B = 1; sB.has_opt4 = true; sB.has_bar_box = true; sB.bar_box4 = kActiveBox;

        // D1c: without UploadCanonicalBarRef, RunStageB MUST fail closed visibly!
        if (pipe_nobar.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err)
            && pipe_nobar.Configure(kW4, kH4, sw, &err)
            && pipe_nobar.UploadSourceFrame(0, src_f.View(), &err)
            && pipe_nobar.UploadSourceFrame(1, src_f.View(), &err)
            && LoadSyntheticPackIntoPipeline(&pipe_nobar, 0, 0, kW4, kH4, sw_hash, DjPackStage::Final, pk, &err)
            && LoadSyntheticPackIntoPipeline(&pipe_nobar, 1, 1, kW4, kH4, sw_hash, DjPackStage::Final, pk, &err)
            && pipe_nobar.RunStageA(sA, &err)) {
            std::string b_err;
            const bool b_ok = pipe_nobar.RunStageB(sB, &b_err);
            tc->Check(!b_ok && b_err.find("UploadCanonicalBarRef") != std::string::npos,
                "D1c RunStageB fails closed when opt2_black_bar has bar_box4 without UploadCanonicalBarRef", b_err);
        } else {
            tc->Check(false, "D1c setup failed", err);
        }

        // D1d: with UploadCanonicalBarRef, locked bar pixels MUST have kFrFlagOpt4Unconf (bit30) == 0!
        err.clear();
        std::vector<uint32_t> fr_idx_out;
        if (pipe_bar.Initialize(gpu.device.Get(), gpu.ctx.Get(), cli.shader_dir, cli.prefer_warp, &err)
            && pipe_bar.Configure(kW4, kH4, sw, &err)
            && pipe_bar.UploadSourceFrame(0, src_f.View(), &err)
            && pipe_bar.UploadSourceFrame(1, src_f.View(), &err)
            && pipe_bar.UploadCanonicalBarRef(bar_ref.View(), &err)
            && LoadSyntheticPackIntoPipeline(&pipe_bar, 0, 0, kW4, kH4, sw_hash, DjPackStage::Final, pk, &err)
            && LoadSyntheticPackIntoPipeline(&pipe_bar, 1, 1, kW4, kH4, sw_hash, DjPackStage::Final, pk, &err)
            && pipe_bar.RunStageA(sA, &err)
            && pipe_bar.RunStageB(sB, &err)
            && pipe_bar.ReadbackFrIdx(&fr_idx_out, &err)) {
            constexpr uint32_t kOpt4Bit = 1u << 30;
            uint32_t leaked = 0u;
            for (uint32_t y4 = 0u; y4 < static_cast<uint32_t>(kBarH4); ++y4) {
                for (uint32_t x4 = 0u; x4 < kW4; ++x4) {
                    if ((fr_idx_out[static_cast<size_t>(y4) * kW4 + x4] & kOpt4Bit) != 0u) ++leaked;
                }
            }
            tc->Check(leaked == 0u,
                "D1d CSBarClampLockLuma clears kFrFlagOpt4Unconf on locked black-bar pixels",
                "leaked_bar_opt4_px=" + std::to_string(leaked));
        } else {
            tc->Check(false, "D1d setup/run failed", err);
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
    const std::unordered_set<std::string> base_guarded_srvs = {
        "tBaBbA", "tBaBbB", "tMaMb", "tMaMbP", "tMaMbQ", "tWaWb", "tVaVb",
        "tRepV", "tRepVB",
        "tCellTrust0", "tCellTrust1", "tCellTrust2", "tCellTrust3",
        "tPreY0", "tPreY1", "tPreY2", "tPreY3", "tPreYA", "tPreYB",
        "tPreUV0", "tPreUV1", "tPreUV2", "tPreUV3", "tPreUVA", "tPreUVB",
        "tWoY0", "tWoC0", "tWoFrIdx", "tFixY0", "tFixC0",
        "tAlphaA", "tShownAlphaA", "tFgBounds", "tGMap", "tHalfMasks",
        "anchorMotionTex", "nextMotionTex", "preY", "preUV", "targetPreY", "targetPreUV"
    };
    // Tiny explicit allowlist of non-storage Texture2D<uint> mask/label helper parameters.
    const std::unordered_set<std::string> allowed_uint_mask_params = {
        "fgTex", "targetMaskTex", "targetThingLabelTex"
    };
    // Sanctioned Access.hlsli & FrameFetchContract.hlsli functions allowed to receive a guarded SRV argument.
    const std::unordered_set<std::string> sanctioned_guarded_callees = {
        "SampleBgMotion", "LoadBgMotionHalf", "SampleThingMotion", "LoadThingMotionHalf",
        "SampleCameraMotion", "LoadCameraMotionHalf", "LoadOwnerMotionHalf",
        "LoadRepairedMotionHalf", "LoadMatcherCellTrust",
        "BackLookbackBg5", "BackLookbackThing5",
        "SamplePrefilterY", "SamplePrefilterUV",
        "LoadRimWoYCode10", "LoadRimWoYHalfMeanCode10", "LoadRimWoCHalfCode10", "SampleRimWoCCode10",
        "LoadRimAlpha", "LoadRimAlpha2x2Mean", "LoadRimShownAlpha2x2Mean",
        "LoadRimDeepInteriorHalf", "LoadRimSeen", "LoadRimSeen2x2All",
        "LoadRimG", "LoadRimFgBounds4K", "LoadRimFgBoundsHalf",
        "ProjectPlaceToFrameHalf", "SampleFramePlaceLuma", "SampleFramePlaceChroma", "FetchFramePlace"
    };
    const std::unordered_set<std::string> direct_methods = {
        "Load", "Sample", "SampleLevel", "SampleGrad", "SampleBias",
        "SampleCmp", "SampleCmpLevelZero",
        "Gather", "GatherRed", "GatherGreen", "GatherBlue", "GatherAlpha"
    };
    const std::unordered_set<std::string> control_flow_keywords = {
        "return", "else", "do", "case", "break", "continue", "discard"
    };

    auto isIdentStart = [](unsigned char c) { return std::isalpha(c) != 0 || c == '_'; };
    auto isIdentChar = [](unsigned char c) { return std::isalnum(c) != 0 || c == '_'; };
    auto trimWs = [](const std::string& s) -> std::string {
        size_t a = 0;
        while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
        size_t b = s.size();
        while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
        return s.substr(a, b - a);
    };

    const size_t n = code.size();
    std::unordered_set<std::string> guarded_idents = base_guarded_srvs;

    // Pass 1: Discover all Texture2D<ElemType> helper parameter declarations so aliased
    // Texture2D<...> parameters cannot bypass Access.hlsli via a renamed formal parameter.
    for (size_t pos = 0; pos < n;) {
        const unsigned char c = static_cast<unsigned char>(code[pos]);
        if (!isIdentStart(c)) {
            ++pos;
            continue;
        }
        const size_t id_start = pos;
        while (pos < n && isIdentChar(static_cast<unsigned char>(code[pos]))) {
            ++pos;
        }
        const std::string tok = code.substr(id_start, pos - id_start);
        if (tok == "Texture2D") {
            size_t k = pos;
            while (k < n && std::isspace(static_cast<unsigned char>(code[k]))) ++k;
            if (k < n && code[k] == '<') {
                ++k;
                const size_t ty_start = k;
                int angle_depth = 1;
                while (k < n && angle_depth > 0) {
                    if (code[k] == '<') ++angle_depth;
                    else if (code[k] == '>') --angle_depth;
                    ++k;
                }
                if (angle_depth == 0) {
                    const std::string elem_ty = trimWs(code.substr(ty_start, (k - 1) - ty_start));
                    while (k < n && std::isspace(static_cast<unsigned char>(code[k]))) ++k;
                    if (k < n && isIdentStart(static_cast<unsigned char>(code[k]))) {
                        const size_t nm_start = k;
                        while (k < n && isIdentChar(static_cast<unsigned char>(code[k]))) ++k;
                        const std::string param_name = code.substr(nm_start, k - nm_start);
                        while (k < n && std::isspace(static_cast<unsigned char>(code[k]))) ++k;
                        // Parameter declarations end with ',' or ')' (global SRVs end with ':' or ';').
                        if (k < n && (code[k] == ',' || code[k] == ')')) {
                            const bool is_allowed_mask = (elem_ty == "uint")
                                && (allowed_uint_mask_params.find(param_name) != allowed_uint_mask_params.end());
                            if (!is_allowed_mask) {
                                guarded_idents.insert(param_name);
                            }
                        }
                    }
                }
            }
        }
    }

    // Pass 2: Scan for direct `.Load/.Sample*/.Gather*` or `[` on any guarded SRV or aliased Texture2D<...>
    // parameter, AND flag any call site that passes a guarded SRV into an unsanctioned helper or mask parameter!
    std::vector<std::string> hits;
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

            if (guarded_idents.find(ident) != guarded_idents.end()) {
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
                continue;
            }

            // Function call-site check: `ident ( arg0, arg1, ... )` (skip declarations preceded by a type token).
            size_t j = i;
            while (j < n && std::isspace(static_cast<unsigned char>(code[j]))) {
                ++j;
            }
            if (j < n && code[j] == '(') {
                // Check if preceded by '.' (method call, already handled above) or a type identifier (function decl).
                // Control-flow keywords (`return`, `else`, `do`, etc.) precede call expressions, NOT declarations!
                size_t p = start;
                while (p > 0 && std::isspace(static_cast<unsigned char>(code[p - 1]))) {
                    --p;
                }
                bool is_method_or_decl = false;
                if (p > 0) {
                    const unsigned char prev_ch = static_cast<unsigned char>(code[p - 1]);
                    if (prev_ch == '.' || prev_ch == '>') {
                        is_method_or_decl = true;
                    } else if (isIdentChar(prev_ch)) {
                        size_t kw_start = p;
                        while (kw_start > 0 && isIdentChar(static_cast<unsigned char>(code[kw_start - 1]))) {
                            --kw_start;
                        }
                        const std::string prev_tok = code.substr(kw_start, p - kw_start);
                        is_method_or_decl = (control_flow_keywords.find(prev_tok) == control_flow_keywords.end());
                    }
                }
                if (!is_method_or_decl) {
                    // Extract top-level comma-separated arguments of `ident(...)`.
                    size_t k = j + 1;
                    int paren_depth = 1;
                    size_t arg_start = k;
                    std::vector<std::string> args;
                    while (k < n && paren_depth > 0) {
                        if (code[k] == '(') {
                            ++paren_depth;
                        } else if (code[k] == ')') {
                            --paren_depth;
                            if (paren_depth == 0) {
                                args.push_back(code.substr(arg_start, k - arg_start));
                            }
                        } else if (code[k] == ',' && paren_depth == 1) {
                            args.push_back(code.substr(arg_start, k - arg_start));
                            arg_start = k + 1;
                        }
                        ++k;
                    }

                    for (size_t ai = 0; ai < args.size(); ++ai) {
                        const std::string& arg_str = args[ai];
                        int inner_paren_depth = 0;
                        for (size_t q = 0; q < arg_str.size();) {
                            if (arg_str[q] == '(') {
                                ++inner_paren_depth;
                                ++q;
                                continue;
                            }
                            if (arg_str[q] == ')') {
                                if (inner_paren_depth > 0) --inner_paren_depth;
                                ++q;
                                continue;
                            }
                            if (!isIdentStart(static_cast<unsigned char>(arg_str[q]))) {
                                ++q;
                                continue;
                            }
                            const size_t qs = q;
                            while (q < arg_str.size() && isIdentChar(static_cast<unsigned char>(arg_str[q]))) {
                                ++q;
                            }
                            if (inner_paren_depth != 0) {
                                // Nested function call arguments are checked when the scanner visits the inner call.
                                continue;
                            }
                            const std::string arg_tok = arg_str.substr(qs, q - qs);
                            if (base_guarded_srvs.find(arg_tok) != base_guarded_srvs.end()) {
                                const bool callee_ok = (sanctioned_guarded_callees.find(ident) != sanctioned_guarded_callees.end());
                                const bool mask_slot_abuse =
                                    (ident == "FetchFramePlace" && args.size() == 24u && (ai == 10u || ai == 11u))
                                    || (ident == "FetchFramePlace" && args.size() == 18u && ai == 8u);
                                if (!callee_ok || mask_slot_abuse) {
                                    hits.push_back(filename + ":" + std::to_string(ident_line)
                                        + " passes guarded SRV " + arg_tok + " into unsanctioned parameter of " + ident + "(");
                                }
                            }
                        }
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

    // F1: Auto-discovered static source audit across ALL *.hlsl/*.hlsli in cli.shader_dir,
    //     REFERENCE=0 compile-gate, and Mandatory Negative Controls!
    {
        const std::unordered_set<std::string> access_layer_exempt = {
            "Access.hlsli",
            "Coord.hlsli"
        };
        const std::unordered_set<std::string> must_include_access = {
            "FrameFetchContract.hlsli",
            "Station5_BgMotion.hlsl",
            "Station5_BgFetch.hlsl",
            "Station6_CutPrep.hlsl",
            "Station6_Draw.hlsl",
            "Station7_LimitsTelemetry.hlsl"
        };

        std::vector<std::string> discovered_shaders;
        std::error_code dir_ec;
        for (const auto& entry : std::filesystem::directory_iterator(cli.shader_dir, dir_ec)) {
            if (!entry.is_regular_file(dir_ec)) {
                continue;
            }
            std::string ext = entry.path().extension().string();
            for (char& ch : ext) {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            if (ext == ".hlsl" || ext == ".hlsli") {
                discovered_shaders.push_back(entry.path().filename().string());
            }
        }
        std::sort(discovered_shaders.begin(), discovered_shaders.end());
        tc->Check(
            !dir_ec && discovered_shaders.size() >= 10u,
            "F1 Auto-discovers >= 10 *.hlsl/*.hlsli shaders in cli.shader_dir",
            "count=" + std::to_string(discovered_shaders.size()));

        std::unordered_set<std::string> discovered_set(discovered_shaders.begin(), discovered_shaders.end());
        for (const auto& req_sh : must_include_access) {
            tc->Check(
                discovered_set.find(req_sh) != discovered_set.end(),
                "F1 Required shader present in cli.shader_dir: " + req_sh);
        }

        for (const auto& sh : discovered_shaders) {
            std::ifstream fh(cli.shader_dir + "\\" + sh);
            if (!fh) {
                tc->Check(false, "F1 Read shader " + sh, "file not found in " + cli.shader_dir);
                continue;
            }
            std::ostringstream ss;
            ss << fh.rdbuf();
            const std::string text = ss.str();
            const std::string stripped = StripHlslComments(text);

            if (must_include_access.find(sh) != must_include_access.end()) {
                tc->Check(stripped.find("#include \"Access.hlsli\"") != std::string::npos,
                    "F1 " + sh + " includes Access.hlsli");
            }
            if (access_layer_exempt.find(sh) != access_layer_exempt.end()) {
                continue;
            }
            const auto bypasses = ScanForDirectAccessBypasses(sh, text);
            tc->Check(bypasses.empty(),
                "F1 " + sh + " has ZERO direct or aliased motion/prefilter/rim backing SRV bypasses",
                bypasses.empty() ? "" : bypasses.front());
        }

        // Verify Station 5, 6, 7 & FrameFetchContract shaders genuinely route through Access.hlsli functions.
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
            && fileContains("Station6_Draw.hlsl", "LoadRimWoYCode10(")
            && fileContains("Station7_LimitsTelemetry.hlsl", "LoadMatcherCellTrust("),
            "F1 Station 5/6/7 & FrameFetchContract shaders actively invoke Access.hlsli exchange accessors");

        // Mandatory In-Test Negative Controls: prove scanner catches single-line, multiline/whitespace,
        // .Gather*/.SampleGrad/.SampleBias/.SampleCmp*, guarded tFixY0/tFixC0/tRepV/tRepVB/tCellTrust0..3,
        // aliased Texture2D<...> helper parameters, AND passing guarded SRVs into mask helpers (DilateFg4Grow1(tWoFrIdx))!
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
        const std::string bad_cell_trust = "float t0 = tCellTrust0.Load(p).w; float t3 = tCellTrust3[xy].w;\n";
        const std::string bad_fetch_contract = "float4 am = anchorMotionTex.Load(int3(0,0,0)); float4 nm = nextMotionTex[xy]; float2 py = targetPreY.SampleLevel(s, uv, 0.0f); float4 puv = targetPreUV.Gather(s, uv);\n";
        const std::string bad_alias_load = "float2 BadHelper(Texture2D<float2> aliasTex) { return aliasTex.Load(int3(0, 0, 0)); }\n";
        const std::string bad_alias_sample = "float4 BadHelper2(Texture2D<float4> m) { return m.SampleLevel(sLinearClamp, float2(0, 0), 0.0f); }\n";
        const std::string bad_alias_index = "float BadHelper3(Texture2D<float> r) { return r[int2(0, 0)]; }\n";
        const std::string bad_fake_mask_type = "float4 BadHelper4(Texture2D<float4> fgTex) { return fgTex.Load(int3(0, 0, 0)); }\n";
        const std::string bad_call_alias = "bool x = DilateFg4Grow1(tWoFrIdx, int2(0, 0), int2(16, 16));\n";
        const std::string bad_return_call_alias = "bool f() { return DilateFg4Grow1(tWoFrIdx, int2(0, 0), int2(16, 16)); }\n";
        const std::string bad_else_call_alias = "void f(bool c) { if (c) {} else DilateFg4Grow1(tWoFrIdx, int2(0, 0), int2(16, 16)); }\n";
        const std::string clean_comment_and_accessor =
            "// tPreY0.Load(0)\n/* tRepV.Load(p) anchorMotionTex.Load(0) */\n"
            "bool DilateFg4Grow1(Texture2D<uint> fgTex, int2 p, int2 d) { return (fgTex.Load(int3(p, 0)) & 1u) != 0u; }\n"
            "float WrapSanctioned(int2 xy, float2 p4, int2 dim) { return SamplePrefilterY(tSrcY0, tPreY0, sLinearClamp, xy, p4, dim, true, true); }\n"
            "float y = SamplePrefilterY(tSrcY0, tPreY0, sLinearClamp, xy, p4, dim, true, true);\n"
            "float tr = LoadMatcherCellTrust(tCellTrust0, cellXY);\n";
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
            && ScanForDirectAccessBypasses("neg_cell_trust.hlsl", bad_cell_trust).size() == 2u
            && ScanForDirectAccessBypasses("neg_fetch_contract.hlsli", bad_fetch_contract).size() == 4u
            && !ScanForDirectAccessBypasses("neg_alias_load.hlsl", bad_alias_load).empty()
            && !ScanForDirectAccessBypasses("neg_alias_sample.hlsl", bad_alias_sample).empty()
            && !ScanForDirectAccessBypasses("neg_alias_index.hlsl", bad_alias_index).empty()
            && !ScanForDirectAccessBypasses("neg_fake_mask_type.hlsl", bad_fake_mask_type).empty()
            && !ScanForDirectAccessBypasses("neg_call_alias.hlsl", bad_call_alias).empty()
            && !ScanForDirectAccessBypasses("neg_return_call_alias.hlsl", bad_return_call_alias).empty()
            && !ScanForDirectAccessBypasses("neg_else_call_alias.hlsl", bad_else_call_alias).empty()
            && ScanForDirectAccessBypasses("pos_clean.hlsl", clean_comment_and_accessor).empty(),
            "F1 NegControl bypass scanner catches direct/aliased/tCellTrust/return+else DilateFg4Grow1(tWoFrIdx) bypasses with zero false positives");

        // F1b: CPU-only REFERENCE=0 Exchangeable Backend Compile-Gate (runs even under --cpu-only!).
        const D3D_SHADER_MACRO ref0_macros[] = {
            { "DJ_MOTION_STORAGE_REFERENCE", "0" },
            { "DJ_PREFILTER_STORAGE_REFERENCE", "0" },
            { "DJ_RIM_STORAGE_REFERENCE", "0" },
            { nullptr, nullptr }
        };
        const std::array<std::pair<const char*, const char*>, 13> ref0_entries = {{
            { "Station5_BgFetch.hlsl", "CSSoft3Half" },
            { "Station5_BgFetch.hlsl", "CSBgAgreeSamples" },
            { "Station5_BgFetch.hlsl", "CSBgAgreeVote" },
            { "Station5_BgFetch.hlsl", "CSBgAssemble" },
            { "Station5_BgFetch.hlsl", "CSBgHoleFill" },
            { "Station5_BgFetch.hlsl", "CSBgFetchLuma" },
            { "Station5_BgFetch.hlsl", "CSBgFetchChroma" },
            { "Station6_Draw.hlsl",    "CSPasteBLuma" },
            { "Station6_Draw.hlsl",    "CSPasteBChroma" },
            { "Station6_Draw.hlsl",    "CSPasteALuma" },
            { "Station6_Draw.hlsl",    "CSPasteAChroma" },
            { "Station6_Draw.hlsl",    "CSApplyOpt4MaskAndHold" },
            { "Station6_Draw.hlsl",    "CSApplyOpt3Water" },
        }};
        const UINT compile_flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
        MultiDirD3DInclude inc_handler(std::filesystem::path(cli.shader_dir), { cli.shader_dir });
        for (const auto& item : ref0_entries) {
            const std::string full_path = cli.shader_dir + "\\" + item.first;
            const std::wstring wpath(full_path.begin(), full_path.end());
            ComPtr<ID3DBlob> code_blob;
            ComPtr<ID3DBlob> msg_blob;
            const HRESULT hr = D3DCompileFromFile(
                wpath.c_str(), ref0_macros, &inc_handler,
                item.second, "cs_5_0", compile_flags, 0, &code_blob, &msg_blob);
            std::string comp_err;
            if (FAILED(hr) && msg_blob && msg_blob->GetBufferPointer()) {
                comp_err = static_cast<const char*>(msg_blob->GetBufferPointer());
            }
            tc->Check(
                SUCCEEDED(hr) && code_blob != nullptr,
                std::string("F1b REFERENCE=0 compile-gate (WX) ") + item.first + "::" + item.second,
                comp_err);
        }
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
// SUITE G — Added 11:40 + Entry #26 Shared FrameFetchContract (C++ & GPU Proof)
// =============================================================================
static_assert(static_cast<uint32_t>(FrameFetchVisibility::Visible) == 0u, "FrameFetchVisibility::Visible must be 0");
static_assert(static_cast<uint32_t>(FrameFetchVisibility::Hidden) == 1u, "FrameFetchVisibility::Hidden must be 1");
static_assert(static_cast<uint32_t>(FrameFetchVisibility::Outside) == 2u, "FrameFetchVisibility::Outside must be 2");
static_assert(static_cast<uint32_t>(FrameFetchVisibility::Unknown) == 3u, "FrameFetchVisibility::Unknown must be 3");
static_assert(static_cast<uint32_t>(FrameFetchPictureSet::Source) == 0u, "FrameFetchPictureSet::Source must be 0");
static_assert(static_cast<uint32_t>(FrameFetchPictureSet::Finished) == 1u, "FrameFetchPictureSet::Finished must be 1");
static_assert(kFrameFetchThingBackground == 0u, "kFrameFetchThingBackground must be 0");
static_assert(FrameFetchActiveWindowSlot(10, 10) == 0, "k -> slot 0");
static_assert(FrameFetchActiveWindowSlot(11, 10) == 1, "k+1 -> slot 1");
static_assert(FrameFetchActiveWindowSlot(9, 10) == 2, "k-1 -> slot 2");
static_assert(FrameFetchActiveWindowSlot(12, 10) == 3, "k+2 -> slot 3");
static_assert(FrameFetchActiveWindowSlot(5, 10) == -1, "k-5 -> -1");
static_assert(FrameFetchActiveWindowSlot(110, 10) == -1, "k+100 -> -1");

void RunSuiteG(const TestCli& cli, const TestGpuCtx* gpu_opt, TestCounters* tc) {
    std::cout << "\n=== Suite G: Added 11:40 + Entry #26 Shared FrameFetchContract ===\n";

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
            && def_req.part_pixel
            && def_req.picture_set == FrameFetchPictureSet::Source
            && def_req.scale == 1.0f,
            "G1 FrameFetchRequest defaults match Added 11:40 + Entry #26 contract (bg, part_pixel=true, Source, scale=1.0)");

        tc->Check(
            def_res.visibility == FrameFetchVisibility::Outside
            && def_res.trust == 0.0f
            && def_res.pos_x4 == 0.0f
            && def_res.pos_y4 == 0.0f
            && def_res.luma_unorm == 0.0f
            && def_res.chroma_u_unorm == 0.0f
            && def_res.chroma_v_unorm == 0.0f
            && def_res.picture_set == FrameFetchPictureSet::Source,
            "G1 FrameFetchResult defaults fail closed to Outside / trust=0.0 / Source");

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
        const std::vector<std::string> inc_dirs = { cli.shader_dir, cli.test_shader_dir };
        if (!CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterLumaH", &cs_pre_yh, &err, inc_dirs)
            || !CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterLumaV", &cs_pre_yv, &err, inc_dirs)
            || !CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterChromaH", &cs_pre_ch, &err, inc_dirs)
            || !CompileTestCS(gpu.device.Get(), pre_path, "CSPrefilterChromaV", &cs_pre_cv, &err, inc_dirs)
            || !CompileTestCS(gpu.device.Get(), test_path, "CSTestFetchFramePlace", &cs_fetch, &err, inc_dirs)) {
            tc->Check(false, "G2 Compile Station6_Prefilter + CSTestFetchFramePlace", err);
            return;
        }

        SimpleTex raw_y, scratch_y, pre_y, raw_uv, scratch_uv, pre_uv;
        SimpleTex anchor_mot, next_mot, mask_tex, thing_label_tex;
        SimpleTex out_pos_luma_trust, out_chroma_frac, out_meta, out_pic_set;
        const bool ok_tex = CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R16_UNORM, false, &raw_y)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R32G32_FLOAT, true, &scratch_y)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R16G16_SNORM, true, &pre_y)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R16G16_UNORM, false, &raw_uv)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &scratch_uv)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R16G16B16A16_SNORM, true, &pre_uv)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &anchor_mot)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT, false, &next_mot)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R8_UINT, false, &mask_tex)
            && CreateSimpleTex(gpu.device.Get(), kW, kH, DXGI_FORMAT_R8_UINT, false, &thing_label_tex)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &out_pos_luma_trust)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &out_chroma_frac)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R32G32B32A32_UINT, true, &out_meta)
            && CreateSimpleTex(gpu.device.Get(), kW4, kH4, DXGI_FORMAT_R32_UINT, true, &out_pic_set);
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

        // 7 distinct half-res mask + per-thing label regions (4K spans in comments):
        //   Top half yh in [0..31]:
        //     B1 [0..31,  0..31] (4K [0..63,   0..63])  : mask=0,   label=0 (clean bg; !fg)
        //     B2 [32..63, 0..31] (4K [64..127, 0..63])  : mask=kUn, label=0 (uncertain bg; !fg)
        //   Bottom half yh in [32..63]:
        //     F1 [0..15,  32..63](4K [0..31,   64..127]): mask=kFg|kZone,               label=1 (clean fg thing 1)
        //     F2 [16..27, 32..63](4K [32..55,  64..127]): mask=kFg|kZone,               label=2 (clean fg thing 2!)
        //     F3 [28..39, 32..63](4K [56..79,  64..127]): mask=kFg|kZone|kUn|kUnk,      label=1 (unk fg thing 1 -> Unknown!)
        //     F4 [40..51, 32..63](4K [80..103, 64..127]): mask=kFg|kZone|kUnconfFg,     label=1 (unconf fg thing 1 -> Visible/0.5!)
        //     F5 [52..63, 32..63](4K [104..127,64..127]): mask=kZone|kUnk,              label=1 (!fg with label=1 -> Hidden!)
        std::vector<uint8_t> mask_flags(static_cast<size_t>(kW) * kH, 0u);
        std::vector<uint8_t> thing_labels(static_cast<size_t>(kW) * kH, 0u);
        for (uint32_t yh = 0; yh < kH; ++yh) {
            for (uint32_t xh = 0; xh < kW; ++xh) {
                uint8_t bits = 0u;
                uint8_t lbl = 0u;
                if (yh < 32u) {
                    bits = (xh < 32u) ? 0u : FgZoneUnBits::kUn;
                    lbl = 0u;
                } else if (xh < 16u) {
                    bits = static_cast<uint8_t>(FgZoneUnBits::kFg | FgZoneUnBits::kZone);
                    lbl = 1u;
                } else if (xh < 28u) {
                    bits = static_cast<uint8_t>(FgZoneUnBits::kFg | FgZoneUnBits::kZone);
                    lbl = 2u;
                } else if (xh < 40u) {
                    bits = static_cast<uint8_t>(
                        FgZoneUnBits::kFg | FgZoneUnBits::kZone | FgZoneUnBits::kUn | FgZoneUnBits::kUnk);
                    lbl = 1u;
                } else if (xh < 52u) {
                    bits = static_cast<uint8_t>(FgZoneUnBits::kFg | FgZoneUnBits::kZone | FgZoneUnBits::kUnconfFg);
                    lbl = 1u;
                } else {
                    bits = static_cast<uint8_t>(FgZoneUnBits::kZone | FgZoneUnBits::kUnk);
                    lbl = 1u;
                }
                mask_flags[static_cast<size_t>(yh) * kW + xh] = bits;
                thing_labels[static_cast<size_t>(yh) * kW + xh] = lbl;
            }
        }
        gpu.ctx->UpdateSubresource(mask_tex.tex.Get(), 0, nullptr, mask_flags.data(), kW, 0);
        gpu.ctx->UpdateSubresource(thing_label_tex.tex.Get(), 0, nullptr, thing_labels.data(), kW, 0);

        struct FetchReadback {
            std::vector<float> pos_luma_trust; // 4 floats/texel: (posX, posY, luma, trust)
            std::vector<float> chroma_frac;    // 4 floats/texel: (u, v, fracX, fracY)
            std::vector<uint32_t> meta;        // 4 uints/texel : (vis, wholeX, wholeY, asuint(winSlot))
            std::vector<uint32_t> pic_set;     // 1 uint/texel  : echoed s.pictureSet
        };

        auto dispatchFetchEx = [&](
            int32_t frame_idx,
            bool frame_avail,
            uint32_t thing_id,
            float moment,
            bool use_part_pixel,
            bool has_prefilter,
            bool has_thing_labels,
            uint32_t picture_set,
            float scale,
            uint32_t pic_w4,
            uint32_t pic_h4,
            ID3D11ShaderResourceView* pic_raw_y_srv,
            ID3D11ShaderResourceView* pic_pre_y_srv,
            ID3D11ShaderResourceView* pic_raw_uv_srv,
            ID3D11ShaderResourceView* pic_pre_uv_srv,
            FetchReadback* out_rb) -> bool {
            const FLOAT zero_f[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            const UINT zero_u[4] = { 0u, 0u, 0u, 0u };
            gpu.ctx->ClearUnorderedAccessViewFloat(out_pos_luma_trust.uav.Get(), zero_f);
            gpu.ctx->ClearUnorderedAccessViewFloat(out_chroma_frac.uav.Get(), zero_f);
            gpu.ctx->ClearUnorderedAccessViewUint(out_meta.uav.Get(), zero_u);
            gpu.ctx->ClearUnorderedAccessViewUint(out_pic_set.uav.Get(), zero_u);

            CbTestFetchFramePlace cb{};
            cb.SrcW4 = kW4;
            cb.SrcH4 = kH4;
            cb.SrcW = kW;
            cb.SrcH = kH;
            cb.PicW4 = pic_w4;
            cb.PicH4 = pic_h4;
            cb.PicW = pic_w4 / 2u;
            cb.PicH = pic_h4 / 2u;
            cb.FrameIdx = frame_idx;
            cb.AnchorIdx = kAnchorIdx;
            cb.FrameAvail = frame_avail ? 1u : 0u;
            cb.ThingId = thing_id;
            cb.Moment = moment;
            cb.UsePartPixel = use_part_pixel ? 1u : 0u;
            cb.HasPrefilter = has_prefilter ? 1u : 0u;
            cb.HasThingLabels = has_thing_labels ? 1u : 0u;
            cb.PictureSet = picture_set;
            cb.Scale = scale;
            UploadCbSlot(gpu, 1u, cb);

            ID3D11ShaderResourceView* srvs[10] = {
                nullptr,
                pic_raw_y_srv,
                pic_pre_y_srv,
                pic_raw_uv_srv,
                pic_pre_uv_srv,
                nullptr,
                anchor_mot.srv.Get(),
                next_mot.srv.Get(),
                mask_tex.srv.Get(),
                thing_label_tex.srv.Get()
            };
            ID3D11SamplerState* samps[1] = { gpu.linear_clamp.Get() };
            ID3D11UnorderedAccessView* uavs[4] = {
                out_pos_luma_trust.uav.Get(),
                out_chroma_frac.uav.Get(),
                out_meta.uav.Get(),
                out_pic_set.uav.Get()
            };
            gpu.ctx->CSSetShader(cs_fetch.Get(), nullptr, 0);
            gpu.ctx->CSSetShaderResources(0, 10, srvs);
            gpu.ctx->CSSetSamplers(0, 1, samps);
            gpu.ctx->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
            gpu.ctx->Dispatch((pic_w4 + 7u) / 8u, (pic_h4 + 7u) / 8u, 1u);
            ClearCs(gpu.ctx.Get());

            const bool ok0 = ReadbackSimpleTex(gpu, out_pos_luma_trust, 4u, &out_rb->pos_luma_trust);
            const bool ok1 = ReadbackSimpleTex(gpu, out_chroma_frac, 4u, &out_rb->chroma_frac);
            const bool ok2 = ReadbackSimpleTex(gpu, out_meta, 4u, &out_rb->meta);
            const bool ok3 = ReadbackSimpleTex(gpu, out_pic_set, 1u, &out_rb->pic_set);
            return ok0 && ok1 && ok2 && ok3
                && out_rb->pos_luma_trust.size() == static_cast<size_t>(kW4) * kH4 * 4u
                && out_rb->chroma_frac.size() == static_cast<size_t>(kW4) * kH4 * 4u
                && out_rb->meta.size() == static_cast<size_t>(kW4) * kH4 * 4u
                && out_rb->pic_set.size() == static_cast<size_t>(kW4) * kH4;
        };

        auto dispatchFetch = [&](
            int32_t frame_idx,
            bool frame_avail,
            uint32_t thing_id,
            float moment,
            bool use_part_pixel,
            bool has_prefilter,
            FetchReadback* out_rb,
            bool has_thing_labels = false,
            uint32_t picture_set = static_cast<uint32_t>(FrameFetchPictureSet::Source),
            float scale = 1.0f) -> bool {
            return dispatchFetchEx(
                frame_idx, frame_avail, thing_id, moment, use_part_pixel, has_prefilter,
                has_thing_labels, picture_set, scale, kW4, kH4,
                raw_y.srv.Get(), pre_y.srv.Get(), raw_uv.srv.Get(), pre_uv.srv.Get(), out_rb);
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

        // G2d (AUDIT-COMMON-BASE.md:31): 4-State `FrameFetchVisibility::Unknown = 3` Proof!
        //   1. hasThingLabels == false: foreground pixels (kBitFg, clean OR kBitUnk OR kBitUnconfFg) MUST
        //      fail closed to FrameFetchVisibility::Unknown (= 3, trust = 0.0), NEVER claiming Visible!
        //   2. hasThingLabels == true: per-thing targetThingLabelTex distinguishes:
        //      - label == thingId clean fg      -> Visible (0), trust = 1.0 + exact part-px Y/UV
        //      - label != thingId (other thing) -> Hidden  (1), trust = 0.0
        //      - label == thingId + kBitUnk     -> Unknown (3), trust = 0.0
        //      - label == thingId + kBitUnconfFg-> Visible (0), trust = 0.5 + exact part-px Y/UV
        //      - !kBitFg (even w/ label == 1)   -> Hidden  (1), trust = 0.0
        //      - Border OOB                     -> Outside (2), trust = 0.0
        {
            const double dx = -2.0 * static_cast<double>(kMoment) * static_cast<double>(kAnchorFwdX);
            const double dy = -2.0 * static_cast<double>(kMoment) * static_cast<double>(kAnchorFwdY);
            const double dx1 = -2.0 * (1.0 - static_cast<double>(kMoment)) * static_cast<double>(kNextBwdX);
            const double dy1 = -2.0 * (1.0 - static_cast<double>(kMoment)) * static_cast<double>(kNextBwdY);

            // 1. Without per-thing labels (hasThingLabels = false): ALL kBitFg queries MUST return Unknown (3)!
            FetchReadback rb_nolbl_k{}, rb_nolbl_k1{};
            const bool ok_nl_k = dispatchFetch(kAnchorIdx, true, 1u, kMoment, true, true, &rb_nolbl_k, false);
            const bool ok_nl_k1 = dispatchFetch(kAnchorIdx + 1, true, 1u, kMoment, true, true, &rb_nolbl_k1, false);
            tc->Check(ok_nl_k && ok_nl_k1, "G2d Dispatch & ReadbackSimpleTex (thingId=1, hasThingLabels=false, k & k+1)");
            if (ok_nl_k) {
                verifySample(rb_nolbl_k, 26u, 92u, 26.5 + dx, 92.5 + dy, FrameFetchVisibility::Unknown, 0.0, 0, false,
                    "G2d hasThingLabels=false frame k clean kFg (26,92): Unknown(3) + trust=0.0 (NEVER Visible)");
                verifySample(rb_nolbl_k, 42u, 92u, 42.5 + dx, 92.5 + dy, FrameFetchVisibility::Unknown, 0.0, 0, false,
                    "G2d hasThingLabels=false frame k other-thing kFg (42,92): Unknown(3) + trust=0.0");
                verifySample(rb_nolbl_k, 66u, 92u, 66.5 + dx, 92.5 + dy, FrameFetchVisibility::Unknown, 0.0, 0, false,
                    "G2d hasThingLabels=false frame k kFg|kUnk (66,92): Unknown(3) + trust=0.0");
                verifySample(rb_nolbl_k, 90u, 92u, 90.5 + dx, 92.5 + dy, FrameFetchVisibility::Unknown, 0.0, 0, false,
                    "G2d hasThingLabels=false frame k kFg|kUnconfFg (90,92): Unknown(3) + trust=0.0");
                verifySample(rb_nolbl_k, 32u, 32u, 32.5 + dx, 32.5 + dy, FrameFetchVisibility::Hidden, 0.0, 0, false,
                    "G2d hasThingLabels=false frame k !kBitFg bg (32,32): Hidden + trust=0.0");
                verifySample(rb_nolbl_k, 114u, 92u, 114.5 + dx, 92.5 + dy, FrameFetchVisibility::Hidden, 0.0, 0, false,
                    "G2d hasThingLabels=false frame k !kBitFg|kBitUnk (114,92): Hidden + trust=0.0");
                verifySample(rb_nolbl_k, 0u, 92u, 0.5 + dx, 92.5 + dy, FrameFetchVisibility::Outside, 0.0, 0, false,
                    "G2d hasThingLabels=false frame k left-border OOB (0,92): Outside + trust=0.0");
            }
            if (ok_nl_k1) {
                verifySample(rb_nolbl_k1, 26u, 92u, 26.5 + dx1, 92.5 + dy1, FrameFetchVisibility::Unknown, 0.0, 1, false,
                    "G2d hasThingLabels=false frame k+1 clean kFg (26,92): Unknown(3) + trust=0.0");
                verifySample(rb_nolbl_k1, 32u, 32u, 32.5 + dx1, 32.5 + dy1, FrameFetchVisibility::Hidden, 0.0, 1, false,
                    "G2d hasThingLabels=false frame k+1 !kBitFg (32,32): Hidden + trust=0.0");
                verifySample(rb_nolbl_k1, kW4 - 1u, 92u, static_cast<double>(kW4 - 1u) + 0.5 + dx1, 92.5 + dy1,
                    FrameFetchVisibility::Outside, 0.0, 1, false,
                    "G2d hasThingLabels=false frame k+1 right-border OOB (127,92): Outside + trust=0.0");
            }

            // 2. With per-thing labels (hasThingLabels = true) on frames k & k+1 (and thingId=2 cross-check!):
            FetchReadback rb_lbl_k{}, rb_lbl_k1{}, rb_lbl_t2{};
            const bool ok_lb_k = dispatchFetch(kAnchorIdx, true, 1u, kMoment, true, true, &rb_lbl_k, true);
            const bool ok_lb_k1 = dispatchFetch(kAnchorIdx + 1, true, 1u, kMoment, true, true, &rb_lbl_k1, true);
            const bool ok_lb_t2 = dispatchFetch(kAnchorIdx, true, 2u, kMoment, true, true, &rb_lbl_t2, true);
            tc->Check(ok_lb_k && ok_lb_k1 && ok_lb_t2, "G2d Dispatch & ReadbackSimpleTex (hasThingLabels=true, thingId=1 & 2)");
            if (ok_lb_k && ok_lb_t2) {
                verifySample(rb_lbl_k, 26u, 92u, 26.5 + dx, 92.5 + dy, FrameFetchVisibility::Visible, 1.0, 0, true,
                    "G2d hasThingLabels=true thingId=1 frame k label==1 clean (26,92): Visible + trust=1.0 + part-px Y/UV");
                verifySample(rb_lbl_k, 27u, 93u, 27.5 + dx, 93.5 + dy, FrameFetchVisibility::Visible, 1.0, 0, true,
                    "G2d hasThingLabels=true thingId=1 frame k label==1 clean odd (27,93): Visible + trust=1.0 + part-px Y/UV");
                verifySample(rb_lbl_k, 42u, 92u, 42.5 + dx, 92.5 + dy, FrameFetchVisibility::Hidden, 0.0, 0, false,
                    "G2d hasThingLabels=true thingId=1 frame k label==2 different thing (42,92): Hidden + trust=0.0");
                verifySample(rb_lbl_t2, 42u, 92u, 42.5 + dx, 92.5 + dy, FrameFetchVisibility::Visible, 1.0, 0, true,
                    "G2d hasThingLabels=true thingId=2 frame k label==2 match (42,92): Visible + trust=1.0 + part-px Y/UV");
                verifySample(rb_lbl_t2, 26u, 92u, 26.5 + dx, 92.5 + dy, FrameFetchVisibility::Hidden, 0.0, 0, false,
                    "G2d hasThingLabels=true thingId=2 frame k label==1 other thing (26,92): Hidden + trust=0.0");
                verifySample(rb_lbl_k, 66u, 92u, 66.5 + dx, 92.5 + dy, FrameFetchVisibility::Unknown, 0.0, 0, false,
                    "G2d hasThingLabels=true thingId=1 frame k label==1 kBitUnk (66,92): Unknown(3) + trust=0.0");
                verifySample(rb_lbl_k, 90u, 92u, 90.5 + dx, 92.5 + dy, FrameFetchVisibility::Visible, 0.5, 0, true,
                    "G2d hasThingLabels=true thingId=1 frame k label==1 kBitUnconfFg (90,92): Visible + trust=0.5 + part-px Y/UV");
                verifySample(rb_lbl_k, 32u, 32u, 32.5 + dx, 32.5 + dy, FrameFetchVisibility::Hidden, 0.0, 0, false,
                    "G2d hasThingLabels=true thingId=1 frame k !kBitFg bg (32,32): Hidden + trust=0.0");
                verifySample(rb_lbl_k, 114u, 92u, 114.5 + dx, 92.5 + dy, FrameFetchVisibility::Hidden, 0.0, 0, false,
                    "G2d hasThingLabels=true thingId=1 frame k !kBitFg w/ label==1 (114,92): Hidden + trust=0.0");
                verifySample(rb_lbl_k, 0u, 92u, 0.5 + dx, 92.5 + dy, FrameFetchVisibility::Outside, 0.0, 0, false,
                    "G2d hasThingLabels=true thingId=1 frame k left-border OOB (0,92): Outside + trust=0.0");
            }
            if (ok_lb_k1) {
                verifySample(rb_lbl_k1, 26u, 92u, 26.5 + dx1, 92.5 + dy1, FrameFetchVisibility::Visible, 1.0, 1, true,
                    "G2d hasThingLabels=true thingId=1 frame k+1 label==1 clean (26,92): nextMotion.zw + part-px Y/UV");
                verifySample(rb_lbl_k1, 42u, 92u, 42.5 + dx1, 92.5 + dy1, FrameFetchVisibility::Hidden, 0.0, 1, false,
                    "G2d hasThingLabels=true thingId=1 frame k+1 label==2 (42,92): Hidden + trust=0.0");
                verifySample(rb_lbl_k1, 66u, 92u, 66.5 + dx1, 92.5 + dy1, FrameFetchVisibility::Unknown, 0.0, 1, false,
                    "G2d hasThingLabels=true thingId=1 frame k+1 label==1 kBitUnk (66,92): Unknown(3) + trust=0.0");
                verifySample(rb_lbl_k1, 90u, 92u, 90.5 + dx1, 92.5 + dy1, FrameFetchVisibility::Visible, 0.5, 1, true,
                    "G2d hasThingLabels=true thingId=1 frame k+1 label==1 kBitUnconfFg (90,92): Visible + trust=0.5 + part-px Y/UV");
            }

            // 3. Mandatory In-Test Negative Control: pre-fix 3-state classifier (which ignored hasThingLabels &
            //    per-thing IDs and treated kBitFg as Visible) falsely claims Visible on the exact same pixels!
            if (ok_nl_k && ok_lb_k) {
                auto naivePreFix3State = [](uint8_t m) -> FrameFetchVisibility {
                    return ((m & FgZoneUnBits::kFg) == 0u)
                        ? FrameFetchVisibility::Hidden
                        : FrameFetchVisibility::Visible;
                };
                const size_t h_f1 = static_cast<size_t>(45u) * kW + 12u; // projected (26, 92)
                const size_t h_f2 = static_cast<size_t>(45u) * kW + 20u; // projected (42, 92)
                const size_t h_f3 = static_cast<size_t>(45u) * kW + 32u; // projected (66, 92)
                const uint32_t gpu_nl_f1 = rb_nolbl_k.meta[(92u * kW4 + 26u) * 4u + 0u];
                const uint32_t gpu_lb_f2 = rb_lbl_k.meta[(92u * kW4 + 42u) * 4u + 0u];
                const uint32_t gpu_lb_f3 = rb_lbl_k.meta[(92u * kW4 + 66u) * 4u + 0u];
                tc->Check(
                    naivePreFix3State(mask_flags[h_f1]) == FrameFetchVisibility::Visible
                    && gpu_nl_f1 == static_cast<uint32_t>(FrameFetchVisibility::Unknown)
                    && naivePreFix3State(mask_flags[h_f2]) == FrameFetchVisibility::Visible
                    && gpu_lb_f2 == static_cast<uint32_t>(FrameFetchVisibility::Hidden)
                    && naivePreFix3State(mask_flags[h_f3]) == FrameFetchVisibility::Visible
                    && gpu_lb_f3 == static_cast<uint32_t>(FrameFetchVisibility::Unknown),
                    "G2d NegControl pre-fix 3-state classifier falsely claims Visible where production returns Unknown(3)/Hidden(1)");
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

        // G2g (Entry #26): `picture_set` (Source vs Finished + invalid fail-closed) and non-unit `scale`
        // (0.5f scaled 64x64 picture grid on 128x128 source motion/mask grid + invalid scale fail-closed).
        {
            // 1. Source (0) vs Finished (1) picture_set echo, plus invalid picture_set = 2 fail-closed.
            FetchReadback rb_ps_src{}, rb_ps_fin{}, rb_ps_bad{};
            const bool ok_ps = dispatchFetch(
                    kAnchorIdx, true, kFrameFetchThingBackground, kMoment, true, true, &rb_ps_src, false,
                    static_cast<uint32_t>(FrameFetchPictureSet::Source), 1.0f)
                && dispatchFetch(
                    kAnchorIdx, true, kFrameFetchThingBackground, kMoment, true, true, &rb_ps_fin, false,
                    static_cast<uint32_t>(FrameFetchPictureSet::Finished), 1.0f)
                && dispatchFetch(
                    kAnchorIdx, true, kFrameFetchThingBackground, kMoment, true, true, &rb_ps_bad, false,
                    2u, 1.0f);
            tc->Check(ok_ps, "G2g Dispatch & ReadbackSimpleTex (pictureSet Source/Finished/Invalid=2)");
            if (ok_ps) {
                const bool all_echo_src = std::all_of(rb_ps_src.pic_set.begin(), rb_ps_src.pic_set.end(),
                    [](uint32_t v) { return v == static_cast<uint32_t>(FrameFetchPictureSet::Source); });
                const bool all_echo_fin = std::all_of(rb_ps_fin.pic_set.begin(), rb_ps_fin.pic_set.end(),
                    [](uint32_t v) { return v == static_cast<uint32_t>(FrameFetchPictureSet::Finished); });
                const bool same_payload = (rb_ps_src.pos_luma_trust == rb_ps_fin.pos_luma_trust)
                    && (rb_ps_src.chroma_frac == rb_ps_fin.chroma_frac)
                    && (rb_ps_src.meta == rb_ps_fin.meta);
                tc->Check(all_echo_src && all_echo_fin && same_payload,
                    "G2g pictureSet Source(0) and Finished(1) echoed cleanly across all 128x128 pixels");

                uint32_t bad_ps_cnt = 0u;
                for (size_t px = 0; px < static_cast<size_t>(kW4) * kH4; ++px) {
                    const size_t i4 = px * 4u;
                    if (rb_ps_bad.meta[i4 + 0u] != static_cast<uint32_t>(FrameFetchVisibility::Outside)
                        || rb_ps_bad.pos_luma_trust[i4 + 0u] != 0.0f
                        || rb_ps_bad.pos_luma_trust[i4 + 1u] != 0.0f
                        || rb_ps_bad.pos_luma_trust[i4 + 2u] != 0.0f
                        || rb_ps_bad.pos_luma_trust[i4 + 3u] != 0.0f
                        || rb_ps_bad.chroma_frac[i4 + 0u] != 0.0f
                        || rb_ps_bad.chroma_frac[i4 + 1u] != 0.0f
                        || rb_ps_bad.pic_set[px] != 2u) {
                        ++bad_ps_cnt;
                    }
                }
                tc->Check(bad_ps_cnt == 0u,
                    "G2g Invalid pictureSet=2 fails closed to Outside / trust=0.0 / zero payload across all pixels",
                    "bad_cnt=" + std::to_string(bad_ps_cnt));
            }

            // 2. Non-unit scale = 0.5f: 64x64 picture (32x32 chroma) with real Station6_Prefilter 2-copy B-spline
            //    on the 128x128 source motion/mask grid (Finished picture set).
            constexpr uint32_t kPicW4 = 64u;
            constexpr uint32_t kPicH4 = 64u;
            constexpr uint32_t kPicW = kPicW4 / 2u;
            constexpr uint32_t kPicH = kPicH4 / 2u;
            SimpleTex pic64_raw_y, pic64_scr_y, pic64_pre_y, pic32_raw_uv, pic32_scr_uv, pic32_pre_uv;
            const bool ok_pic64 = CreateSimpleTex(gpu.device.Get(), kPicW4, kPicH4, DXGI_FORMAT_R16_UNORM, false, &pic64_raw_y)
                && CreateSimpleTex(gpu.device.Get(), kPicW4, kPicH4, DXGI_FORMAT_R32G32_FLOAT, true, &pic64_scr_y)
                && CreateSimpleTex(gpu.device.Get(), kPicW4, kPicH4, DXGI_FORMAT_R16G16_SNORM, true, &pic64_pre_y)
                && CreateSimpleTex(gpu.device.Get(), kPicW, kPicH, DXGI_FORMAT_R16G16_UNORM, false, &pic32_raw_uv)
                && CreateSimpleTex(gpu.device.Get(), kPicW, kPicH, DXGI_FORMAT_R32G32B32A32_FLOAT, true, &pic32_scr_uv)
                && CreateSimpleTex(gpu.device.Get(), kPicW, kPicH, DXGI_FORMAT_R16G16B16A16_SNORM, true, &pic32_pre_uv);
            tc->Check(ok_pic64, "G2g CreateSimpleTex 64x64 scaled picture + prefilter");
            if (ok_pic64) {
                std::vector<uint16_t> y64_ramp(static_cast<size_t>(kPicW4) * kPicH4);
                for (uint32_t y4 = 0; y4 < kPicH4; ++y4) {
                    for (uint32_t x4 = 0; x4 < kPicW4; ++x4) {
                        y64_ramp[static_cast<size_t>(y4) * kPicW4 + x4] = Code10ToMsb16(160u + 6u * x4 + 4u * y4);
                    }
                }
                std::vector<uint16_t> uv32_ramp(static_cast<size_t>(kPicW) * kPicH * 2u);
                for (uint32_t yh = 0; yh < kPicH; ++yh) {
                    for (uint32_t xh = 0; xh < kPicW; ++xh) {
                        const size_t idx = (static_cast<size_t>(yh) * kPicW + xh) * 2u;
                        uv32_ramp[idx + 0u] = Code10ToMsb16(160u + 12u * xh + 8u * yh);
                        uv32_ramp[idx + 1u] = Code10ToMsb16(860u - 10u * xh - 8u * yh);
                    }
                }
                gpu.ctx->UpdateSubresource(pic64_raw_y.tex.Get(), 0, nullptr, y64_ramp.data(), kPicW4 * 2u, 0);
                gpu.ctx->UpdateSubresource(pic32_raw_uv.tex.Get(), 0, nullptr, uv32_ramp.data(), kPicW * 4u, 0);

                // Run production Station6_Prefilter on 64x64 Y and 32x32 UV.
                {
                    CbPrefilterTest cbp_y{ kPicW4, kPicH4, 0u, 0u };
                    UploadCb(gpu, cbp_y);
                    ID3D11ShaderResourceView* sYH[1] = { pic64_raw_y.srv.Get() };
                    ID3D11UnorderedAccessView* uYH[1] = { pic64_scr_y.uav.Get() };
                    gpu.ctx->CSSetShader(cs_pre_yh.Get(), nullptr, 0);
                    gpu.ctx->CSSetShaderResources(0, 1, sYH);
                    gpu.ctx->CSSetUnorderedAccessViews(0, 1, uYH, nullptr);
                    gpu.ctx->Dispatch((kPicW4 + 7u) / 8u, (kPicH4 + 7u) / 8u, 1u);
                    ClearCs(gpu.ctx.Get());

                    ID3D11ShaderResourceView* sYV[1] = { pic64_scr_y.srv.Get() };
                    ID3D11UnorderedAccessView* uYV[1] = { pic64_pre_y.uav.Get() };
                    gpu.ctx->CSSetShader(cs_pre_yv.Get(), nullptr, 0);
                    gpu.ctx->CSSetShaderResources(1, 1, sYV);
                    gpu.ctx->CSSetUnorderedAccessViews(0, 1, uYV, nullptr);
                    gpu.ctx->Dispatch((kPicW4 + 7u) / 8u, (kPicH4 + 7u) / 8u, 1u);
                    ClearCs(gpu.ctx.Get());

                    CbPrefilterTest cbp_c{ kPicW, kPicH, 0u, 0u };
                    UploadCb(gpu, cbp_c);
                    ID3D11ShaderResourceView* sCH[1] = { pic32_raw_uv.srv.Get() };
                    ID3D11UnorderedAccessView* uCH[1] = { pic32_scr_uv.uav.Get() };
                    gpu.ctx->CSSetShader(cs_pre_ch.Get(), nullptr, 0);
                    gpu.ctx->CSSetShaderResources(2, 1, sCH);
                    gpu.ctx->CSSetUnorderedAccessViews(0, 1, uCH, nullptr);
                    gpu.ctx->Dispatch((kPicW + 7u) / 8u, (kPicH + 7u) / 8u, 1u);
                    ClearCs(gpu.ctx.Get());

                    ID3D11ShaderResourceView* sCV[1] = { pic32_scr_uv.srv.Get() };
                    ID3D11UnorderedAccessView* uCV[1] = { pic32_pre_uv.uav.Get() };
                    gpu.ctx->CSSetShader(cs_pre_cv.Get(), nullptr, 0);
                    gpu.ctx->CSSetShaderResources(3, 1, sCV);
                    gpu.ctx->CSSetUnorderedAccessViews(0, 1, uCV, nullptr);
                    gpu.ctx->Dispatch((kPicW + 7u) / 8u, (kPicH + 7u) / 8u, 1u);
                    ClearCs(gpu.ctx.Get());
                }

                FetchReadback rb_sc05{}, rb_sc10_neg{};
                const bool ok_sc = dispatchFetchEx(
                        kAnchorIdx, true, kFrameFetchThingBackground, kMoment, true, true, false,
                        static_cast<uint32_t>(FrameFetchPictureSet::Finished), 0.5f, kPicW4, kPicH4,
                        pic64_raw_y.srv.Get(), pic64_pre_y.srv.Get(), pic32_raw_uv.srv.Get(), pic32_pre_uv.srv.Get(),
                        &rb_sc05)
                    && dispatchFetchEx(
                        kAnchorIdx, true, kFrameFetchThingBackground, kMoment, true, true, false,
                        static_cast<uint32_t>(FrameFetchPictureSet::Finished), 1.0f, kPicW4, kPicH4,
                        pic64_raw_y.srv.Get(), pic64_pre_y.srv.Get(), pic32_raw_uv.srv.Get(), pic32_pre_uv.srv.Get(),
                        &rb_sc10_neg);
                tc->Check(ok_sc, "G2g Dispatch & ReadbackSimpleTex (scale=0.5f 64x64 picture on 128x128 source grid)");
                if (ok_sc) {
                    auto expY64 = [](double px, double py) { return 160.0 + 6.0 * (px - 0.5) + 4.0 * (py - 0.5); };
                    auto expU32 = [](double px, double py) { return 160.0 + 12.0 * ((px - 0.5) * 0.5) + 8.0 * ((py - 0.5) * 0.5); };
                    auto expV32 = [](double px, double py) { return 860.0 - 10.0 * ((px - 0.5) * 0.5) - 8.0 * ((py - 0.5) * 0.5); };

                    // At scale=0.5f, source shift (-1.6, -1.6) maps to (-0.8, -0.8) picture-grid pixels!
                    for (uint32_t xy : { 16u, 17u }) {
                        const size_t i4 = (static_cast<size_t>(xy) * kW4 + xy) * 4u;
                        const double want_p = static_cast<double>(xy) + 0.5 - 0.8; // srcP4 * 0.5f
                        const double got_px = rb_sc05.pos_luma_trust[i4 + 0u];
                        const double got_py = rb_sc05.pos_luma_trust[i4 + 1u];
                        const double got_y = rb_sc05.pos_luma_trust[i4 + 2u] * kUnormToCode10;
                        const double got_tr = rb_sc05.pos_luma_trust[i4 + 3u];
                        const double got_u = rb_sc05.chroma_frac[i4 + 0u] * kUnormToCode10;
                        const double got_v = rb_sc05.chroma_frac[i4 + 1u] * kUnormToCode10;
                        const uint32_t got_vis = rb_sc05.meta[i4 + 0u];
                        const uint32_t got_ps = rb_sc05.pic_set[static_cast<size_t>(xy) * kW4 + xy];

                        const double ey = std::fabs(got_y - expY64(want_p, want_p));
                        const double eu = std::fabs(got_u - expU32(want_p, want_p));
                        const double ev = std::fabs(got_v - expV32(want_p, want_p));
                        std::ostringstream scs;
                        scs << std::fixed << std::setprecision(4)
                            << "xy=" << xy << " pos=(" << got_px << "," << got_py << ") want=" << want_p
                            << " err(Y,U,V)=(" << ey << "," << eu << "," << ev << ") vis=" << got_vis << " ps=" << got_ps;
                        tc->Check(
                            std::fabs(got_px - want_p) < 1e-4 && std::fabs(got_py - want_p) < 1e-4
                            && got_vis == static_cast<uint32_t>(FrameFetchVisibility::Visible)
                            && std::fabs(got_tr - 1.0) < 1e-6
                            && got_ps == static_cast<uint32_t>(FrameFetchPictureSet::Finished)
                            && ey <= kPartPxRampTolCodes && eu <= kPartPxRampTolCodes && ev <= kPartPxRampTolCodes,
                            "G2g scale=0.5f exact sub-pixel pos4K=srcP4*0.5 & part-px Y/UV ramp at ("
                                + std::to_string(xy) + "," + std::to_string(xy) + ")",
                            scs.str());
                    }

                    // Verify mask lookup scales back onto 128x128 source grid: place=(48,16) -> srcP4=(95.4,31.4) in B2 (kBitUn -> trust=0.5)!
                    const size_t i_un = (16u * kW4 + 48u) * 4u;
                    tc->Check(
                        rb_sc05.meta[i_un + 0u] == static_cast<uint32_t>(FrameFetchVisibility::Visible)
                        && std::fabs(rb_sc05.pos_luma_trust[i_un + 3u] - 0.5f) < 1e-6,
                        "G2g scale=0.5f maps place=(48,16) back to source kBitUn region (Visible + trust=0.5)");

                    // Verify border OOB at place=(0,16) -> picP4=(-0.3, 15.7) -> Outside!
                    const size_t i_oob = (16u * kW4 + 0u) * 4u;
                    tc->Check(
                        rb_sc05.meta[i_oob + 0u] == static_cast<uint32_t>(FrameFetchVisibility::Outside)
                        && rb_sc05.pos_luma_trust[i_oob + 2u] == 0.0f
                        && rb_sc05.pos_luma_trust[i_oob + 3u] == 0.0f,
                        "G2g scale=0.5f left-border OOB (0,16): Outside + trust=0.0");

                    // Negative control: unscaled scale=1.0f on the same 64x64 picture lands at 14.9 instead of 15.7 (>7 codes error)!
                    const size_t i16 = (16u * kW4 + 16u) * 4u;
                    const double neg_y = rb_sc10_neg.pos_luma_trust[i16 + 2u] * kUnormToCode10;
                    const double neg_err_y = std::fabs(neg_y - expY64(15.7, 15.7));
                    tc->Check(
                        std::fabs(rb_sc10_neg.pos_luma_trust[i16 + 0u] - 15.7) > 0.75 && neg_err_y > 6.0,
                        "G2g NegControl unscaled scale=1.0f on 64x64 picture misses scaled position by 0.8 px (>6 codes error)");
                }
            }

            // 3. Invalid scales (0.0f, -1.0f, NaN, +Inf) fail closed to Outside / trust=0.0 / zero payload!
            const std::array<std::pair<const char*, float>, 4> bad_scales = {{
                { "scale=0.0",  0.0f },
                { "scale=-1.0", -1.0f },
                { "scale=NaN",  std::numeric_limits<float>::quiet_NaN() },
                { "scale=+Inf", std::numeric_limits<float>::infinity() },
            }};
            for (const auto& bs : bad_scales) {
                FetchReadback rb_bs{};
                const bool ok_bs = dispatchFetch(
                    kAnchorIdx, true, kFrameFetchThingBackground, kMoment, true, true, &rb_bs, false,
                    static_cast<uint32_t>(FrameFetchPictureSet::Finished), bs.second);
                tc->Check(ok_bs, std::string("G2g Dispatch & ReadbackSimpleTex (") + bs.first + ")");
                if (!ok_bs) continue;
                uint32_t bad_cnt = 0u;
                for (size_t px = 0; px < static_cast<size_t>(kW4) * kH4; ++px) {
                    const size_t i4 = px * 4u;
                    if (rb_bs.meta[i4 + 0u] != static_cast<uint32_t>(FrameFetchVisibility::Outside)
                        || rb_bs.pos_luma_trust[i4 + 0u] != 0.0f
                        || rb_bs.pos_luma_trust[i4 + 1u] != 0.0f
                        || rb_bs.pos_luma_trust[i4 + 2u] != 0.0f
                        || rb_bs.pos_luma_trust[i4 + 3u] != 0.0f
                        || rb_bs.chroma_frac[i4 + 0u] != 0.0f
                        || rb_bs.chroma_frac[i4 + 1u] != 0.0f) {
                        ++bad_cnt;
                    }
                }
                tc->Check(bad_cnt == 0u,
                    std::string("G2g Invalid ") + bs.first + " fails closed to Outside / trust=0.0 / zero payload",
                    "bad_cnt=" + std::to_string(bad_cnt));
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
        std::cout << "  adapter         = " << gpu.adapter_name << "\n";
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
