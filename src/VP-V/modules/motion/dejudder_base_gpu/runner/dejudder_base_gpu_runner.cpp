// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// dejudder_base_gpu_runner.cpp — Standalone Win32/D3D11 CLI runner for Step 2 Common-Base De-Judder.
// Zero coupling to the player; zero linkage into VideoProcessor-Lib.
//
// Modes:
//   --mode parity : loads .djpack (+ optional .djpair), runs Stage A + Stage B, writes per-station
//                   readbacks (out_Y.u16, out_UV.u16, bg_Y.u16, bg_UV.u16, fr_idx.u32), reports
//                   median/p95/p99 GPU timings, top-3 slowest passes, VRAM breakdown & fallback %.
//   --mode clip   : renders >= 48 consecutive shown pictures in shown order (including untouched film
//                   frames via Station 1 clock/passthrough), pipes 10-bit yuv420p10le to --ffmpeg
//                   into local output file(s), optional --repeat-each 4 for quarter-speed, crisp
//                   corner-only --label (<= 160x32 px), reports per-station ms + top-3 slowest passes.

#include "../include/DjBaseConfig.h"
#include "../include/DjBaseGpuPipeline.h"
#include "../include/DjPackLoader.h"
#include "../include/Station1Clock.h"
#include "core/RobustStats.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace VpV::DejudderBaseGpu;

namespace {

struct CliOptions {
    std::string mode = "parity"; // "parity" | "clip"
    std::string preset = "BEST";
    std::string settings_json;
    std::string shader_dir = "shaders";
    std::string pack_dir;
    std::string clip_tag;
    std::string input_yuv;
    std::string bar_ref_yuv;
    std::string out_dir;
    std::string out_mp4;
    std::string ffmpeg_exe;
    std::string corner_label;

    uint32_t dim_x = 0u;
    uint32_t dim_y = 0u;
    int32_t start_source_idx = 0;
    int32_t source_step = 1;
    int32_t pair_k = 0;
    int32_t source_lo = 0;
    int32_t source_hi = 0;
    int32_t queue_step = 1; // 1=4-fr, 2=3-fr, 3=2-fr
    int32_t num_shown = 50;
    int32_t repeat_each = 1; // 4 for quarter-speed clip
    int32_t repeats_timing = 1;
    double shift_s = 0.4;
    double film_rate = 0.0;
    double display_rate = 0.0;
    bool part_pixel_set = false;
    bool part_pixel_luma = true;
    bool prefer_warp = false;
    bool verify_switch_hash = true;
    bool input_is_8bit = false;
    bool input_is_msb16 = false;
    std::vector<double> explicit_shifts;
    std::unordered_map<std::string, std::string> overrides;
};

void PrintUsage() {
    std::cout
        << "Usage: dejudder_base_gpu_runner.exe --mode <parity|clip> [options]\n"
        << "  --width <W4> --height <H4>         Full-resolution frame dimensions (required)\n"
        << "  --shader-dir <dir>                 Directory containing *.hlsl (default: shaders)\n"
        << "  --settings <settings.json>         Optional dj-base/settings.json path\n"
        << "  --preset <L12|BEST|ALL_OFF>        Switch preset (default: BEST)\n"
        << "  --set <key=val>                    Override switch (repeatable)\n"
        << "  --part-pixel-luma <0|1>            0=whole-px L12 parity, 1=2-copy B-spline part-px\n"
        << "  --pack-dir <dir> --clip-tag <tag>  Directory and prefix for .djpack / .djpair files\n"
        << "  --input-yuv <file.yuv>             Raw 10-bit yuv420p10le source clip (or 8-bit/--msb16)\n"
        << "  --bar-ref-yuv <file.yuv>           Optional MSB-16 canonical bar reference frame (opt2_black_bar)\n"
        << "  --8bit                             Read 8-bit yuv420p source and promote to 10-bit MSB on upload\n"
        << "  --msb16                            Read planar 4:2:0 MSB-16 uint16 (code10 * 64) source directly\n"
        << "  --start-idx <n> --source-step <s>  First source picture index and step between film frames\n"
        << "  --source-lo <lo> --source-hi <hi>  Film index range [lo..hi]\n"
        << "  --pair-k <k> --s <shift>           Single pair index & shift (parity mode)\n"
        << "  --source-hz <r> --display-hz <d>   Measured source & display rates (alias: --film-hz)\n"
        << "  --shifts <csv>                     Optional explicit shift pattern per film pair (e.g. 0,0.4,0.8,0.2,0.6)\n"
        << "  --num-shown <N>                    Number of consecutive shown pictures (clip mode)\n"
        << "  --repeat-each <R>                  Repeat each shown picture R times (e.g. 4 for 0.25x)\n"
        << "  --queue-step <1|2|3>               4/3/2 frame lookahead ladder (1=4fr, 2=3fr, 3=2fr)\n"
        << "  --label <text>                     Clip-only top-left corner label (<=16 chars; ignored in parity)\n"
        << "  --ffmpeg <path> --out-mp4 <path>   FFmpeg binary and local output clip path\n"
        << "  --out-dir <dir>                    Directory for parity binary readbacks\n"
        << "  --repeats <N>                      Timing repeat iterations in parity mode\n"
        << "  --warp                             Use D3D11 WARP adapter instead of hardware GPU\n"
        << "  --no-hash-check                    Skip switch_hash_s1_s4 verification (diagnostic only)\n";
}

bool ParseCli(int argc, char** argv, CliOptions* o) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto needVal = [&](std::string* dst) -> bool {
            if (i + 1 >= argc) {
                std::cerr << "Missing argument value after " << a << "\n";
                return false;
            }
            *dst = argv[++i];
            return true;
        };
        std::string v;
        if (a == "--help" || a == "-h") { PrintUsage(); return false; }
        else if (a == "--mode") { if (!needVal(&o->mode)) return false; }
        else if (a == "--preset") { if (!needVal(&o->preset)) return false; }
        else if (a == "--settings") { if (!needVal(&o->settings_json)) return false; }
        else if (a == "--shader-dir") { if (!needVal(&o->shader_dir)) return false; }
        else if (a == "--pack-dir") { if (!needVal(&o->pack_dir)) return false; }
        else if (a == "--clip-tag") { if (!needVal(&o->clip_tag)) return false; }
        else if (a == "--input-yuv") { if (!needVal(&o->input_yuv)) return false; }
        else if (a == "--bar-ref-yuv") { if (!needVal(&o->bar_ref_yuv)) return false; }
        else if (a == "--out-dir") { if (!needVal(&o->out_dir)) return false; }
        else if (a == "--out-mp4") { if (!needVal(&o->out_mp4)) return false; }
        else if (a == "--ffmpeg") { if (!needVal(&o->ffmpeg_exe)) return false; }
        else if (a == "--label") { if (!needVal(&o->corner_label)) return false; }
        else if (a == "--width") { if (!needVal(&v)) return false; o->dim_x = static_cast<uint32_t>(std::stoul(v)); }
        else if (a == "--height") { if (!needVal(&v)) return false; o->dim_y = static_cast<uint32_t>(std::stoul(v)); }
        else if (a == "--start-idx") { if (!needVal(&v)) return false; o->start_source_idx = std::stoi(v); }
        else if (a == "--source-step") { if (!needVal(&v)) return false; o->source_step = std::stoi(v); }
        else if (a == "--source-lo") { if (!needVal(&v)) return false; o->source_lo = std::stoi(v); }
        else if (a == "--source-hi") { if (!needVal(&v)) return false; o->source_hi = std::stoi(v); }
        else if (a == "--pair-k") { if (!needVal(&v)) return false; o->pair_k = std::stoi(v); }
        else if (a == "--queue-step") { if (!needVal(&v)) return false; o->queue_step = std::stoi(v); }
        else if (a == "--num-shown") { if (!needVal(&v)) return false; o->num_shown = std::stoi(v); }
        else if (a == "--repeat-each") { if (!needVal(&v)) return false; o->repeat_each = std::max(1, std::stoi(v)); }
        else if (a == "--repeats") { if (!needVal(&v)) return false; o->repeats_timing = std::max(1, std::stoi(v)); }
        else if (a == "--s") { if (!needVal(&v)) return false; o->shift_s = std::stod(v); }
        else if (a == "--source-hz" || a == "--film-hz") { if (!needVal(&v)) return false; o->film_rate = std::stod(v); }
        else if (a == "--display-hz") { if (!needVal(&v)) return false; o->display_rate = std::stod(v); }
        else if (a == "--part-pixel-luma") {
            if (!needVal(&v)) return false;
            o->part_pixel_set = true;
            o->part_pixel_luma = (v != "0" && v != "false" && v != "off");
        }
        else if (a == "--shifts") {
            if (!needVal(&v)) return false;
            std::stringstream ss(v);
            std::string tok;
            while (std::getline(ss, tok, ',')) {
                if (!tok.empty()) o->explicit_shifts.push_back(std::stod(tok));
            }
        }
        else if (a == "--set") {
            if (!needVal(&v)) return false;
            const size_t eq = v.find('=');
            if (eq == std::string::npos) {
                std::cerr << "Invalid --set token (expected key=value): " << v << "\n";
                return false;
            }
            o->overrides[v.substr(0, eq)] = v.substr(eq + 1);
        }
        else if (a == "--warp") { o->prefer_warp = true; }
        else if (a == "--no-hash-check") { o->verify_switch_hash = false; }
        else if (a == "--8bit") { o->input_is_8bit = true; }
        else if (a == "--msb16") { o->input_is_msb16 = true; }
        else {
            std::cerr << "Unknown option: " << a << "\n";
            return false;
        }
    }
    return true;
}

// Read one planar 4:2:0 10-bit (yuv420p10le) source frame and pack MSB-aligned (code10 * 64)
// into host uint16 buffers matching R16_UNORM (Y) and R16G16_UNORM (interleaved UV).
bool ReadYuv420p10Frame(
    const std::string& path,
    int64_t raw_index,
    uint32_t dim_x,
    uint32_t dim_y,
    std::vector<uint16_t>* out_y_msb,
    std::vector<uint16_t>* out_uv_msb,
    std::string* err) {
    if (raw_index < 0) {
        if (err) *err = "Negative frame index (" + std::to_string(raw_index) + ") reading " + path;
        return false;
    }
    if (dim_x == 0u || dim_y == 0u || (dim_x & 1u) != 0u || (dim_y & 1u) != 0u) {
        if (err) *err = "Invalid zero or odd dimensions reading " + path;
        return false;
    }
    const uint64_t nY = static_cast<uint64_t>(dim_x) * static_cast<uint64_t>(dim_y);
    const uint64_t nC = (static_cast<uint64_t>(dim_x) / 2u) * (static_cast<uint64_t>(dim_y) / 2u);
    const uint64_t maxU64 = std::numeric_limits<uint64_t>::max();
    if (nC > (maxU64 - nY) / 2u) {
        if (err) *err = "Frame size overflow reading " + path;
        return false;
    }
    const uint64_t frameWords = nY + 2u * nC;
    const uint64_t maxStream = static_cast<uint64_t>(std::numeric_limits<std::streamsize>::max());
    const uint64_t maxSizeT = static_cast<uint64_t>(std::numeric_limits<size_t>::max());
    if (frameWords == 0u || frameWords > maxSizeT / sizeof(uint16_t) || frameWords > maxStream / sizeof(uint16_t)) {
        if (err) *err = "Frame byte count overflow reading " + path;
        return false;
    }
    const uint64_t frameBytes = frameWords * sizeof(uint16_t);
    const uint64_t uIdx = static_cast<uint64_t>(raw_index);
    const uint64_t maxOff = static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max());
    if (frameBytes == 0u || uIdx > maxOff / frameBytes) {
        if (err) *err = "Stream offset overflow reading " + path + " at index " + std::to_string(raw_index);
        return false;
    }
    const uint64_t byteOffset = uIdx * frameBytes;

    std::ifstream fh(path, std::ios::binary);
    if (!fh) {
        if (err) *err = "Unable to open raw YUV file: " + path;
        return false;
    }
    if (!fh.seekg(static_cast<std::streamoff>(byteOffset), std::ios::beg)) {
        if (err) *err = "Seek failed on raw YUV file at index " + std::to_string(raw_index);
        return false;
    }
    std::vector<uint16_t> rawBuf(static_cast<size_t>(frameWords));
    if (!fh.read(reinterpret_cast<char*>(rawBuf.data()), static_cast<std::streamsize>(frameBytes))) {
        if (err) *err = "Short read on raw YUV file at index " + std::to_string(raw_index);
        return false;
    }

    out_y_msb->resize(static_cast<size_t>(nY));
    for (size_t i = 0; i < static_cast<size_t>(nY); ++i) {
        const uint32_t c10 = std::min<uint32_t>(1023u, rawBuf[i]);
        (*out_y_msb)[i] = static_cast<uint16_t>(c10 * 64u);
    }

    out_uv_msb->resize(static_cast<size_t>(2u * nC));
    const uint16_t* uSrc = rawBuf.data() + static_cast<size_t>(nY);
    const uint16_t* vSrc = uSrc + static_cast<size_t>(nC);
    for (size_t i = 0; i < static_cast<size_t>(nC); ++i) {
        const uint32_t u10 = std::min<uint32_t>(1023u, uSrc[i]);
        const uint32_t v10 = std::min<uint32_t>(1023u, vSrc[i]);
        (*out_uv_msb)[2u * i + 0u] = static_cast<uint16_t>(u10 * 64u);
        (*out_uv_msb)[2u * i + 1u] = static_cast<uint16_t>(v10 * 64u);
    }
    return true;
}

// Read one planar 4:2:0 MSB-16 little-endian uint16 (code10 * 64) source frame directly
// into host uint16 buffers matching R16_UNORM (Y) and R16G16_UNORM (interleaved UV)
// without truncating fractional 10-bit precision.
bool ReadYuv420p16MsbFrame(
    const std::string& path,
    int64_t raw_index,
    uint32_t dim_x,
    uint32_t dim_y,
    std::vector<uint16_t>* out_y_msb,
    std::vector<uint16_t>* out_uv_msb,
    std::string* err) {
    if (raw_index < 0) {
        if (err) *err = "Negative frame index (" + std::to_string(raw_index) + ") reading " + path;
        return false;
    }
    if (dim_x == 0u || dim_y == 0u || (dim_x & 1u) != 0u || (dim_y & 1u) != 0u) {
        if (err) *err = "Invalid zero or odd dimensions reading " + path;
        return false;
    }
    const uint64_t nY = static_cast<uint64_t>(dim_x) * static_cast<uint64_t>(dim_y);
    const uint64_t nC = (static_cast<uint64_t>(dim_x) / 2u) * (static_cast<uint64_t>(dim_y) / 2u);
    const uint64_t maxU64 = std::numeric_limits<uint64_t>::max();
    if (nC > (maxU64 - nY) / 2u) {
        if (err) *err = "Frame size overflow reading " + path;
        return false;
    }
    const uint64_t frameWords = nY + 2u * nC;
    const uint64_t maxStream = static_cast<uint64_t>(std::numeric_limits<std::streamsize>::max());
    const uint64_t maxSizeT = static_cast<uint64_t>(std::numeric_limits<size_t>::max());
    if (frameWords == 0u || frameWords > maxSizeT / sizeof(uint16_t) || frameWords > maxStream / sizeof(uint16_t)) {
        if (err) *err = "Frame byte count overflow reading " + path;
        return false;
    }
    const uint64_t frameBytes = frameWords * sizeof(uint16_t);
    const uint64_t uIdx = static_cast<uint64_t>(raw_index);
    const uint64_t maxOff = static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max());
    if (frameBytes == 0u || uIdx > maxOff / frameBytes) {
        if (err) *err = "Stream offset overflow reading " + path + " at index " + std::to_string(raw_index);
        return false;
    }
    const uint64_t byteOffset = uIdx * frameBytes;

    std::ifstream fh(path, std::ios::binary);
    if (!fh) {
        if (err) *err = "Unable to open raw MSB-16 YUV file: " + path;
        return false;
    }
    if (!fh.seekg(static_cast<std::streamoff>(byteOffset), std::ios::beg)) {
        if (err) *err = "Seek failed on raw MSB-16 YUV file at index " + std::to_string(raw_index);
        return false;
    }
    std::vector<uint16_t> rawBuf(static_cast<size_t>(frameWords));
    if (!fh.read(reinterpret_cast<char*>(rawBuf.data()), static_cast<std::streamsize>(frameBytes))) {
        if (err) *err = "Short read on raw MSB-16 YUV file at index " + std::to_string(raw_index);
        return false;
    }

    out_y_msb->resize(static_cast<size_t>(nY));
    std::memcpy(out_y_msb->data(), rawBuf.data(), static_cast<size_t>(nY) * sizeof(uint16_t));

    out_uv_msb->resize(static_cast<size_t>(2u * nC));
    const uint16_t* uSrc = rawBuf.data() + static_cast<size_t>(nY);
    const uint16_t* vSrc = uSrc + static_cast<size_t>(nC);
    for (size_t i = 0; i < static_cast<size_t>(nC); ++i) {
        (*out_uv_msb)[2u * i + 0u] = uSrc[i];
        (*out_uv_msb)[2u * i + 1u] = vSrc[i];
    }
    return true;
}

// Read one planar 4:2:0 8-bit (yuv420p) source file frame and promote immediately to
// 10-bit MSB-aligned uint16 (val8 * 4 * 64 = val8 * 256) for 16-bit GPU R16_UNORM / R16G16_UNORM.
bool ReadYuv420p8Frame(
    const std::string& path,
    int64_t raw_index,
    uint32_t dim_x,
    uint32_t dim_y,
    std::vector<uint16_t>* out_y_msb,
    std::vector<uint16_t>* out_uv_msb,
    std::string* err) {
    if (raw_index < 0) {
        if (err) *err = "Negative frame index (" + std::to_string(raw_index) + ") reading " + path;
        return false;
    }
    if (dim_x == 0u || dim_y == 0u || (dim_x & 1u) != 0u || (dim_y & 1u) != 0u) {
        if (err) *err = "Invalid zero or odd dimensions reading " + path;
        return false;
    }
    const uint64_t nY = static_cast<uint64_t>(dim_x) * static_cast<uint64_t>(dim_y);
    const uint64_t nC = (static_cast<uint64_t>(dim_x) / 2u) * (static_cast<uint64_t>(dim_y) / 2u);
    const uint64_t maxU64 = std::numeric_limits<uint64_t>::max();
    if (nC > (maxU64 - nY) / 2u) {
        if (err) *err = "Frame size overflow reading " + path;
        return false;
    }
    const uint64_t frameBytes = nY + 2u * nC;
    const uint64_t maxStream = static_cast<uint64_t>(std::numeric_limits<std::streamsize>::max());
    const uint64_t maxSizeT = static_cast<uint64_t>(std::numeric_limits<size_t>::max());
    if (frameBytes == 0u || frameBytes > maxSizeT || frameBytes > maxStream) {
        if (err) *err = "Frame byte count overflow reading " + path;
        return false;
    }
    const uint64_t uIdx = static_cast<uint64_t>(raw_index);
    const uint64_t maxOff = static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max());
    if (uIdx > maxOff / frameBytes) {
        if (err) *err = "Stream offset overflow reading " + path + " at index " + std::to_string(raw_index);
        return false;
    }
    const uint64_t byteOffset = uIdx * frameBytes;

    std::ifstream fh(path, std::ios::binary);
    if (!fh) {
        if (err) *err = "Unable to open raw 8-bit YUV file: " + path;
        return false;
    }
    if (!fh.seekg(static_cast<std::streamoff>(byteOffset), std::ios::beg)) {
        if (err) *err = "Seek failed on raw 8-bit YUV file at index " + std::to_string(raw_index);
        return false;
    }
    std::vector<uint8_t> raw_bytes(static_cast<size_t>(frameBytes));
    if (!fh.read(reinterpret_cast<char*>(raw_bytes.data()), static_cast<std::streamsize>(frameBytes))) {
        if (err) *err = "Short read on raw 8-bit YUV file at index " + std::to_string(raw_index);
        return false;
    }

    out_y_msb->resize(static_cast<size_t>(nY));
    for (size_t i = 0; i < static_cast<size_t>(nY); ++i) {
        (*out_y_msb)[i] = static_cast<uint16_t>(static_cast<uint32_t>(raw_bytes[i]) * 256u);
    }

    out_uv_msb->resize(static_cast<size_t>(2u * nC));
    const size_t uOff = static_cast<size_t>(nY);
    const size_t vOff = uOff + static_cast<size_t>(nC);
    for (size_t i = 0; i < static_cast<size_t>(nC); ++i) {
        (*out_uv_msb)[2u * i + 0u] = static_cast<uint16_t>(static_cast<uint32_t>(raw_bytes[uOff + i]) * 256u);
        (*out_uv_msb)[2u * i + 1u] = static_cast<uint16_t>(static_cast<uint32_t>(raw_bytes[vOff + i]) * 256u);
    }
    return true;
}

// Convert MSB-aligned uint16 (code10 * 64) back to planar yuv420p10le (0..1023) without bit-shifts.
void PackYuv420p10Planar(
    const std::vector<uint16_t>& y_msb,
    const std::vector<uint16_t>& uv_msb,
    std::vector<uint16_t>* out_planar) {
    const size_t nY = y_msb.size();
    const size_t nC = uv_msb.size() / 2u;
    out_planar->resize(nY + 2u * nC);
    for (size_t i = 0; i < nY; ++i) {
        (*out_planar)[i] = static_cast<uint16_t>(std::min<uint32_t>(1023u, (static_cast<uint32_t>(y_msb[i]) + 32u) / 64u));
    }
    uint16_t* uDst = out_planar->data() + nY;
    uint16_t* vDst = uDst + nC;
    for (size_t i = 0; i < nC; ++i) {
        uDst[i] = static_cast<uint16_t>(std::min<uint32_t>(1023u, (static_cast<uint32_t>(uv_msb[2u * i + 0u]) + 32u) / 64u));
        vDst[i] = static_cast<uint16_t>(std::min<uint32_t>(1023u, (static_cast<uint32_t>(uv_msb[2u * i + 1u]) + 32u) / 64u));
    }
}

std::string MakeDjPackPath(const std::string& dir, const std::string& tag, int32_t fIdx, const char* stage, const char* dirTag) {
    std::ostringstream ss;
    ss << dir;
    if (!dir.empty() && dir.back() != '\\' && dir.back() != '/') ss << '\\';
    ss << tag << "_f" << fIdx << "_" << stage << "_" << dirTag << ".djpack";
    return ss.str();
}

std::string MakeDjPairPath(const std::string& dir, const std::string& tag, int32_t pairK, double sReq) {
    const int32_t sMilli = static_cast<int32_t>(std::llround(sReq * 1000.0));
    std::ostringstream ss;
    ss << dir;
    if (!dir.empty() && dir.back() != '\\' && dir.back() != '/') ss << '\\';
    ss << tag << "_p" << pairK << "_s" << sMilli << ".djpair";
    return ss.str();
}

bool WriteBinaryFile(const std::string& path, const void* data, size_t bytes) {
    if (bytes > 0u && !data) return false;
    std::ofstream fh(path, std::ios::binary);
    if (!fh) return false;
    if (bytes > 0u) {
        fh.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(bytes));
    }
    fh.flush();
    fh.close();
    return !fh.fail() && !fh.bad();
}

void PrintVramSummary(const VramBudgetBreakdown& v) {
    auto mib = [](uint64_t b) { return static_cast<double>(b) / 1048576.0; };
    std::cout << std::fixed << std::setprecision(2)
              << "[VRAM] standalone=" << mib(v.total_standalone_bytes) << " MiB"
              << " | player_added_est=" << mib(v.player_added_estimate_bytes) << " MiB"
              << " (src=" << mib(v.source_ring_bytes)
              << ", half=" << mib(v.half_yuv_bytes)
              << ", prefilter=" << mib(v.prefilter_bytes)
              << ", cells=" << mib(v.motion_cells_bytes)
              << ", masks=" << mib(v.masks_bytes)
              << ", motion=" << mib(v.motion_fields_bytes)
              << ", rim=" << mib(v.rim_data_bytes)
              << ", fr_idx=" << mib(v.fr_idx_bytes)
              << ", out=" << mib(v.output_ring_bytes)
              << ", scratch=" << mib(v.transient_scratch_bytes) << ")\n";
}

void PrintTimingSummaryAndTop3(
    const std::vector<StationTimingsMs>& samples,
    double measured_source_hz = 0.0,
    double measured_display_hz = 0.0) {
    if (samples.empty()) return;
    std::cout << std::fixed << std::setprecision(3);
    std::cout << "[Timing] Per-station median / p95 / p99 ms (n=" << samples.size() << "):\n";
    for (int st = 1; st <= 7; ++st) {
        std::vector<double> vals;
        vals.reserve(samples.size());
        for (const auto& s : samples) vals.push_back(s.station_ms[static_cast<size_t>(st)]);
        const double med = RobustStats::Median(vals);
        const double p95 = RobustStats::Quantile(vals, 0.95, RobustStats::RankRule::NearestRank);
        const double p99 = RobustStats::Quantile(vals, 0.99, RobustStats::RankRule::NearestRank);
        if (p99 > 0.0) {
            std::cout << "  Station " << st << ": median=" << med << " ms, p95=" << p95 << " ms, p99=" << p99 << " ms\n";
        }
    }

    // Separate Stage A (once per source picture: A1..A5) and Stage B (per synthesized shown picture: B1..B4),
    // excluding passthrough frames (where A1..A5 / B1..B4 did not run) so medians reflect true GPU cost.
    std::vector<double> stageA_vals, stageB_vals;
    stageA_vals.reserve(samples.size());
    stageB_vals.reserve(samples.size());
    size_t passthroughCount = 0u;
    size_t disjointCount = 0u;
    for (const auto& s : samples) {
        if (s.disjoint_or_error) ++disjointCount;
        double aSum = 0.0;
        double bSum = 0.0;
        for (size_t i = static_cast<size_t>(GpuPassId::A1_MotionIn);
             i <= static_cast<size_t>(GpuPassId::A5_BlackBarUpdate); ++i) {
            aSum += s.pass_ms[i];
        }
        for (size_t i = static_cast<size_t>(GpuPassId::B1_BgAgree);
             i <= static_cast<size_t>(GpuPassId::B4_TelemetryReduce); ++i) {
            bSum += s.pass_ms[i];
        }
        if (bSum > 0.0) {
            if (aSum > 0.0) stageA_vals.push_back(aSum);
            stageB_vals.push_back(bSum);
        } else {
            ++passthroughCount;
        }
    }
    const double medA = stageA_vals.empty() ? 0.0 : RobustStats::Median(stageA_vals);
    const double medB = stageB_vals.empty() ? 0.0 : RobustStats::Median(stageB_vals);
    const double amort_2_5_synth = medA * (2.0 / 5.0) + medB;
    const double amort_2_5_all = medA * (2.0 / 5.0) + medB * (4.0 / 5.0);
    const double amort_5_6_synth = medA * (5.0 / 6.0) + medB;
    std::cout << "[Timing] Synthesized=" << stageB_vals.size() << " Passthrough=" << passthroughCount
              << " | Stage A (once/source) median=" << medA
              << " ms | Stage B (per-synth-shown) median=" << medB << " ms\n";
    std::cout << "[Timing] Amortized total (2:5, A/2.5 + B): synth=" << amort_2_5_synth
              << " ms (mean incl. untouched passthrough: " << amort_2_5_all << " ms)\n";
    std::cout << "[Timing] Amortized total (5:6, A*5/6 + B): synth=" << amort_5_6_synth
              << " ms (once-per-source work falls on 5/6 of shown pictures)\n";
    if (measured_source_hz > 0.0 && measured_display_hz > 0.0) {
        const double ratio = measured_source_hz / measured_display_hz;
        std::cout << "[Timing] Amortized total (active " << measured_source_hz << "->"
                  << measured_display_hz << ", A*" << ratio << " + B): synth="
                  << (medA * ratio + medB) << " ms\n";
    }

    if (disjointCount > 0u) {
        std::cout << "[Timing] WARNING: " << disjointCount
                  << " sample(s) reported GPU timestamp disjoint or query error (timings zeroed for affected passes).\n";
    }

    // Rank all passes by median ms and print top-3 most expensive passes (Claude 10:05 #4).
    std::vector<std::pair<double, GpuPassId>> ranked;
    for (size_t i = 0; i < static_cast<size_t>(GpuPassId::Count); ++i) {
        std::vector<double> vals;
        vals.reserve(samples.size());
        for (const auto& s : samples) vals.push_back(s.pass_ms[i]);
        const double med = RobustStats::Median(vals);
        if (med > 0.0) {
            ranked.emplace_back(med, static_cast<GpuPassId>(i));
        }
    }
    std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::cout << "[Timing] Top-3 most expensive GPU passes:\n";
    const size_t topN = std::min<size_t>(3u, ranked.size());
    for (size_t k = 0; k < topN; ++k) {
        const GpuPassId pid = ranked[k].second;
        std::vector<double> vals;
        for (const auto& s : samples) vals.push_back(s.pass_ms[static_cast<size_t>(pid)]);
        const double p95 = RobustStats::Quantile(vals, 0.95, RobustStats::RankRule::NearestRank);
        const double p99 = RobustStats::Quantile(vals, 0.99, RobustStats::RankRule::NearestRank);
        std::cout << "  #" << (k + 1) << " " << GpuPassName(pid) << " (St." << GpuPassStation(pid)
                  << "): median=" << ranked[k].first << " ms, p95=" << p95 << " ms, p99=" << p99 << " ms\n";
    }
}

void PrintTelemetry(const FallbackTelemetry& t) {
    std::cout << std::fixed << std::setprecision(4)
              << "[Telemetry] would_need_fallback_pct=" << t.would_need_fallback_pct << "%"
              << " (bg_unseen=" << t.bg_unseen_pct << "%"
              << ", bg_un=" << t.bg_un_pct << "%"
              << ", fg_unk=" << t.fg_unk_pct << "%"
              << ", matcher_trust_low=" << t.matcher_trust_low_pct << "%"
              << ", odd_frame_disagree=" << t.odd_frame_disagree_pct << "%"
              << ", undecided_order=" << t.undecided_order_pct << "%"
              << ", repaired_unknown=" << t.repaired_unknown_pct << "%"
              << ", opt4_unconf=" << t.opt4_unconf_pct << "%"
              << ", hook_unsure=" << t.hook_unsure_pct << "%"
              << ", opt3_water_unsure=" << t.opt3_water_unsure_pct << "%)\n";
}

} // namespace

int main(int argc, char** argv) {
    CliOptions opt{};
    if (!ParseCli(argc, argv, &opt)) {
        return 1;
    }
    if (opt.dim_x == 0u || opt.dim_y == 0u) {
        std::cerr << "Error: --width and --height must be specified.\n";
        return 2;
    }
    if (opt.input_is_8bit && opt.input_is_msb16) {
        std::cerr << "Error: --8bit and --msb16 are mutually exclusive.\n";
        return 2;
    }

    // Resolve switches from settings.json or built-in preset.
    const bool defaultPartPx = (opt.mode == "clip");
    const bool usePartPx = opt.part_pixel_set ? opt.part_pixel_luma : defaultPartPx;
    DjBaseSwitches sw{};
    std::string err;

    if (!opt.settings_json.empty()) {
        DjBaseConfigResult cfgRes = LoadPresetFromSettingsJson(
            opt.settings_json, opt.preset, opt.overrides, false, usePartPx);
        if (!cfgRes.ok) {
            std::cerr << "Config error: " << cfgRes.error << "\n";
            return 2;
        }
        sw = cfgRes.switches;
    } else {
        if (opt.preset == "ALL_OFF") {
            sw = MakeAllOffSwitches(usePartPx);
        } else if (opt.preset == "L12") {
            sw = MakeL12Switches(usePartPx);
        } else {
            sw = MakeBestSwitches(usePartPx);
        }
        if (!ApplySwitchOverrides(&sw, opt.overrides, false, opt.preset, &err)) {
            std::cerr << "Switch override error: " << err << "\n";
            return 2;
        }
    }

    const uint64_t expectedHash = ComputeSwitchHashS1ToS4(sw);

    DjBaseGpuPipeline pipe;
    if (!pipe.Initialize(nullptr, nullptr, opt.shader_dir, opt.prefer_warp, &err)) {
        std::cerr << "Pipeline Initialize failed: " << err << "\n";
        return 3;
    }
    const std::string adapterWarn = pipe.GetAdapterFallbackWarnings();
    if (!adapterWarn.empty()) {
        std::cerr << "[Adapter Warning] " << adapterWarn << "\n";
    }
    std::cout << "[Config] mode=" << opt.mode << " preset=" << opt.preset
              << " part_pixel_luma=" << (sw.part_pixel_luma ? "true" : "false")
              << " switch_hash_s1_s4=0x" << std::hex << expectedHash << std::dec
              << " adapter=" << pipe.GetAdapterName() << "\n";
    if (opt.mode == "parity" && !opt.out_dir.empty()) {
        pipe.SetEnableParityP4Dump(true);
    }
    if (!pipe.Configure(opt.dim_x, opt.dim_y, sw, &err)) {
        std::cerr << "Pipeline Configure failed: " << err << "\n";
        return 3;
    }
    if (sw.opt2_black_bar) {
        std::string barRefPath = opt.bar_ref_yuv;
        if (barRefPath.empty() && !opt.pack_dir.empty() && !opt.clip_tag.empty()) {
            std::string cand = opt.pack_dir;
            if (cand.back() != '\\' && cand.back() != '/') cand += '\\';
            cand += opt.clip_tag + "_bar_ref.yuv";
            std::ifstream probe(cand, std::ios::binary);
            if (probe.good()) {
                barRefPath = std::move(cand);
            }
        }
        if (!barRefPath.empty()) {
            std::vector<uint16_t> brY, brUV;
            if (!ReadYuv420p16MsbFrame(barRefPath, 0, opt.dim_x, opt.dim_y, &brY, &brUV, &err)) {
                std::cerr << "Failed to read canonical bar ref (" << barRefPath << "): " << err << "\n";
                return 3;
            }
            HostSourceFrame16 brFrame{ brY.data(), opt.dim_x, brUV.data(), opt.dim_x };
            if (!pipe.UploadCanonicalBarRef(brFrame, &err)) {
                std::cerr << "UploadCanonicalBarRef failed: " << err << "\n";
                return 3;
            }
            std::cout << "[Config] Loaded canonical bar ref: " << barRefPath << "\n";
        }
    }
    PrintVramSummary(pipe.GetVramBudgetBreakdown());

    // Persistent 4-slot physical frame cache keyed by modulo-4 slot ((phys % 4 + 4) % 4) so
    // consecutive 4-frame stencils {k-1, k, k+1, k+2} never alias, never re-upload unchanged
    // source frames, and keep preValid[slot] intact so A3 prefilter runs strictly once/film-frame!
    std::array<int64_t, 4> cachedSlotRawIdx = { -1, -1, -1, -1 };
    int32_t cachedStageAPairK = -1;
    int32_t cachedStageADir = -1;
    StageBInputs cachedStageBMeta{};

    auto resetSlotCaches = [&]() {
        cachedSlotRawIdx = { -1, -1, -1, -1 };
        cachedStageAPairK = -1;
        cachedStageADir = -1;
    };

    auto loadAndExecuteOnePicture = [&](
        int32_t pairK,
        double sReq,
        const std::string& clockState,
        int32_t gridNum,
        const std::string& labelForClip,
        bool allowReuseCache,
        std::vector<uint16_t>* outY,
        std::vector<uint16_t>* outUV,
        std::vector<uint16_t>* outBgY,
        std::vector<uint16_t>* outBgUV,
        std::vector<uint32_t>* outFrIdx,
        std::vector<float>* outP4,
        StationTimingsMs* outTimings,
        FallbackTelemetry* outTel,
        std::vector<uint32_t>* outWoFrIdx = nullptr,
        std::vector<uint32_t>* outPostBFrIdx = nullptr) -> bool {
        const Station1TimeDecision td = ResolveStation1Time(
            opt.source_lo, opt.source_hi, pairK, sReq, sw.time_tolerance_ms, opt.film_rate, opt.queue_step, clockState, gridNum, opt.display_rate);

        const int32_t dirInt = td.mirrored ? 1 : 0;
        const char* dirTag = td.mirrored ? "mir" : "fwd";
        std::vector<uint16_t> hostY, hostUV;

        // Upload only source frames not already resident in their deterministic modulo-4 ring slot.
        int32_t ringSlots[4] = { -1, -1, -1, -1 };
        for (int c = 0; c < 4; ++c) {
            if ((td.avail_mask & (1u << static_cast<uint32_t>(c))) == 0u) {
                continue;
            }
            const int32_t physIdx = td.phys_frame_indices[c];
            const int32_t slot = ((physIdx % 4) + 4) % 4;
            const int64_t rawIdx = static_cast<int64_t>(opt.start_source_idx)
                + static_cast<int64_t>(physIdx) * static_cast<int64_t>(opt.source_step);
            if (!allowReuseCache || cachedSlotRawIdx[static_cast<size_t>(slot)] != rawIdx) {
                bool readOk = false;
                if (opt.input_is_8bit) {
                    readOk = ReadYuv420p8Frame(opt.input_yuv, rawIdx, opt.dim_x, opt.dim_y, &hostY, &hostUV, &err);
                } else if (opt.input_is_msb16) {
                    readOk = ReadYuv420p16MsbFrame(opt.input_yuv, rawIdx, opt.dim_x, opt.dim_y, &hostY, &hostUV, &err);
                } else {
                    readOk = ReadYuv420p10Frame(opt.input_yuv, rawIdx, opt.dim_x, opt.dim_y, &hostY, &hostUV, &err);
                }
                if (!readOk) {
                    return false;
                }
                HostSourceFrame16 hf{ hostY.data(), opt.dim_x, hostUV.data(), opt.dim_x };
                if (!pipe.UploadSourceFrame(slot, hf, &err)) {
                    return false;
                }
                cachedSlotRawIdx[static_cast<size_t>(slot)] = rawIdx;
            }
            ringSlots[c] = slot;
        }

        StageAInputs sA{};
        StageBInputs sB{};
        sA.slot_A = ringSlots[0];
        sA.slot_B = ringSlots[1];
        sA.slot_K = ringSlots[2];
        sA.slot_N = ringSlots[3];

        sB.moment = td.ToStationMoment();
        sB.slot_A = ringSlots[0];
        sB.slot_B = ringSlots[1];
        sB.slot_K = ringSlots[2];
        sB.slot_N = ringSlots[3];
        sB.corner_label = labelForClip;

        if (!td.passthrough) {
            const bool needStageA = !allowReuseCache
                || (cachedStageAPairK != pairK)
                || (cachedStageADir != dirInt);
            if (needStageA) {
                const int32_t effIdx[4] = { pairK, pairK + 1, pairK - 1, pairK + 2 };
                const char* stageTags[4] = { "final", "final", "round0", "round0" };
                for (int c = 0; c < 4; ++c) {
                    if (ringSlots[c] < 0) continue;
                    const std::string pPath = MakeDjPackPath(opt.pack_dir, opt.clip_tag, effIdx[c], stageTags[c], dirTag);
                    LoadedDjPack pack{};
                    if (!LoadDjPackFile(pPath, expectedHash, opt.verify_switch_hash, &pack, &err)) {
                        return false;
                    }
                    const int32_t pairSlot = (c < 2) ? c : -1;
                    if (!pipe.UploadDjPackFrame(ringSlots[c], pairSlot, pack, &err)) {
                        return false;
                    }
                    const bool extRepA = (pack.header.flags_ext & DjPackFlagsExt::kHasRepairedA) != 0u;
                    const bool extRepB = (pack.header.flags_ext & DjPackFlagsExt::kHasRepairedB) != 0u;
                    const bool hasAnyExt = extRepA || extRepB;
                    if (c == 0) {
                        sA.sc_A = sB.sc_A = pack.header.sc;
                        sA.barp_A = sB.barp_A = pack.header.barp;
                        sA.has_fix_bg_A = (pack.header.flags & DjPackFlags::kHasFixBg) != 0u;
                        sA.has_repaired_A = (pack.header.flags & DjPackFlags::kHasRepaired) != 0u;
                        sA.has_repaired_A_a = hasAnyExt ? extRepA : true;
                        sA.has_repaired_A_b = hasAnyExt ? extRepB : true;
                        sA.low_other_motion_A = (pack.header.flags & DjPackFlags::kLowOtherMotion) != 0u;
                        sA.has_opt4_A = (pack.header.flags & DjPackFlags::kHasOpt4) != 0u;
                        sA.has_water = sB.has_water = (pack.header.flags & DjPackFlags::kHasWater) != 0u;
                        sA.water_hold_film = sB.water_hold_film =
                            (pack.header.flags_ext & DjPackFlagsExt::kWaterModeHoldFilm) != 0u;
                        sA.bar_box4 = sB.bar_box4 = {
                            pack.header.bar_box4[0], pack.header.bar_box4[1],
                            pack.header.bar_box4[2], pack.header.bar_box4[3]
                        };
                        sA.has_bar_box = sB.has_bar_box = (sA.bar_box4.x1 > sA.bar_box4.x0 && sA.bar_box4.y1 > sA.bar_box4.y0);
                        sB.has_opt4 = sA.has_opt4_A;
                    } else if (c == 1) {
                        sA.sc_B = sB.sc_B = pack.header.sc;
                        sA.has_fix_bg_B = (pack.header.flags & DjPackFlags::kHasFixBg) != 0u;
                        sA.has_repaired_B = (pack.header.flags & DjPackFlags::kHasRepaired) != 0u;
                        sA.has_repaired_B_a = hasAnyExt ? extRepA : true;
                        sA.has_repaired_B_b = hasAnyExt ? extRepB : true;
                        sA.low_other_motion_B = (pack.header.flags & DjPackFlags::kLowOtherMotion) != 0u;
                        sA.has_opt4_B = (pack.header.flags & DjPackFlags::kHasOpt4) != 0u;
                        sB.has_opt4 = sB.has_opt4 || sA.has_opt4_B;
                    }
                }

                if (!pipe.RunStageA(sA, &err)) {
                    return false;
                }
                cachedStageAPairK = pairK;
                cachedStageADir = dirInt;
                cachedStageBMeta = sB;
            } else {
                sB.sc_A = cachedStageBMeta.sc_A;
                sB.sc_B = cachedStageBMeta.sc_B;
                sB.barp_A = cachedStageBMeta.barp_A;
                sB.has_opt4 = cachedStageBMeta.has_opt4;
                sB.has_water = cachedStageBMeta.has_water;
                sB.water_hold_film = cachedStageBMeta.water_hold_film;
                sB.has_bar_box = cachedStageBMeta.has_bar_box;
                sB.bar_box4 = cachedStageBMeta.bar_box4;
            }

            if (sw.opt3_water_alone && sB.has_water && !sB.water_hold_film) {
                const std::string pairPath = MakeDjPairPath(opt.pack_dir, opt.clip_tag, pairK, sReq);
                LoadedDjPair sidecar{};
                if (!LoadDjPairFile(pairPath, expectedHash, opt.verify_switch_hash, &sidecar, &err)) {
                    return false;
                }
                if (!pipe.UploadDjPairSidecar(sidecar, &err)) {
                    return false;
                }
            }
        }

        if (!pipe.RunStageB(sB, &err)) {
            return false;
        }
        if (outTimings) *outTimings = pipe.GetStationTimingsMs();
        if (outTel) *outTel = pipe.GetFallbackTelemetry();
        if (!pipe.ReadbackFrame(outY, outUV, &err)) {
            return false;
        }
        if (outBgY && outBgUV && !td.passthrough) {
            if (!pipe.ReadbackBackgroundPlate(outBgY, outBgUV, &err)) {
                return false;
            }
        }
        if (outFrIdx && !td.passthrough) {
            if (!pipe.ReadbackFrIdx(outFrIdx, &err)) {
                return false;
            }
        }
        if (outP4 && !td.passthrough) {
            if (!pipe.ReadbackP4Out(outP4, &err)) {
                return false;
            }
        }
        if (outWoFrIdx && !td.passthrough) {
            if (!pipe.ReadbackParityWoFrIdx(outWoFrIdx, &err)) {
                return false;
            }
        }
        if (outPostBFrIdx && !td.passthrough) {
            if (!pipe.ReadbackParityPostBFrIdx(outPostBFrIdx, &err)) {
                return false;
            }
        }
        return true;
    };

    if (opt.mode == "parity") {
        if (opt.film_rate <= 0.0 || opt.display_rate <= 0.0) {
            std::cerr << "Parity mode requires positive --source-hz (or --film-hz) and --display-hz.\n";
            return 2;
        }
        if (opt.input_is_msb16) {
            std::cout << "[Parity] Note: Step 1 and GPU evaluated on identical MSB-16 inputs (--msb16).\n";
        }
        // Parity mode: corner label is strictly disabled (empty string)!
        Station1Clock parityClock(opt.film_rate, opt.display_rate, 0.01, 0.5, 12, 2.5e-3, sw.time_tolerance_ms);
        const int32_t parityGridNum = parityClock.HasGrid() ? parityClock.GridNum() : 0;
        std::vector<uint16_t> outY, outUV, bgY, bgUV;
        std::vector<uint32_t> frIdx, woFrIdx, postBFrIdx;
        std::vector<float> p4Out;
        std::vector<StationTimingsMs> samples;
        FallbackTelemetry tel{};
        for (int rep = 0; rep < opt.repeats_timing; ++rep) {
            resetSlotCaches();
            StationTimingsMs tm{};
            if (!loadAndExecuteOnePicture(
                    opt.pair_k, opt.shift_s, "direct", parityGridNum, "", false,
                    &outY, &outUV, &bgY, &bgUV, &frIdx,
                    opt.out_dir.empty() ? nullptr : &p4Out, &tm, &tel,
                    opt.out_dir.empty() ? nullptr : &woFrIdx,
                    opt.out_dir.empty() ? nullptr : &postBFrIdx)) {
                std::cerr << "Parity run failed: " << err << "\n";
                return 4;
            }
            samples.push_back(tm);
        }
        PrintTimingSummaryAndTop3(samples, opt.film_rate, opt.display_rate);
        PrintTelemetry(tel);

        if (!opt.out_dir.empty()) {
            const std::string pfx = opt.out_dir + ((opt.out_dir.back() == '\\' || opt.out_dir.back() == '/') ? "" : "\\");
            bool wroteOk = WriteBinaryFile(pfx + "out_Y.u16", outY.data(), outY.size() * sizeof(uint16_t))
                && WriteBinaryFile(pfx + "out_UV.u16", outUV.data(), outUV.size() * sizeof(uint16_t));
            if (wroteOk && !bgY.empty()) wroteOk = WriteBinaryFile(pfx + "bg_Y.u16", bgY.data(), bgY.size() * sizeof(uint16_t));
            if (wroteOk && !bgUV.empty()) wroteOk = WriteBinaryFile(pfx + "bg_UV.u16", bgUV.data(), bgUV.size() * sizeof(uint16_t));
            if (wroteOk && !frIdx.empty()) wroteOk = WriteBinaryFile(pfx + "fr_idx.u32", frIdx.data(), frIdx.size() * sizeof(uint32_t));
            if (wroteOk && !p4Out.empty()) wroteOk = WriteBinaryFile(pfx + "p4_out.f32", p4Out.data(), p4Out.size() * sizeof(float));
            if (wroteOk && !woFrIdx.empty()) wroteOk = WriteBinaryFile(pfx + "wo_fr_idx.u32", woFrIdx.data(), woFrIdx.size() * sizeof(uint32_t));
            if (wroteOk && !postBFrIdx.empty()) wroteOk = WriteBinaryFile(pfx + "postb_fr_idx.u32", postBFrIdx.data(), postBFrIdx.size() * sizeof(uint32_t));
            if (!wroteOk) {
                std::cerr << "Parity error: failed to write one or more readback binaries to " << opt.out_dir << "\n";
                return 4;
            }
            std::cout << "[Parity] Wrote readback binaries to " << opt.out_dir << "\n";
        }
        return 0;
    }

    if (opt.mode == "clip") {
        if (opt.ffmpeg_exe.empty() || opt.out_mp4.empty()) {
            std::cerr << "Clip mode requires --ffmpeg <path> and --out-mp4 <path>.\n";
            return 2;
        }
        if (opt.film_rate <= 0.0 || opt.display_rate <= 0.0) {
            std::cerr << "Clip mode requires positive --source-hz (or --film-hz) and --display-hz.\n";
            return 2;
        }

        // Open FFmpeg 10-bit yuv420p10le pipe for local clip output.
        std::ostringstream cmd;
        cmd << "\"" << opt.ffmpeg_exe << "\" -y -f rawvideo -pix_fmt yuv420p10le"
            << " -s " << opt.dim_x << "x" << opt.dim_y
            << " -r " << std::fixed << std::setprecision(6) << opt.display_rate
            << " -i - -c:v libx265 -pix_fmt yuv420p10le -crf 14 -preset fast"
            << " \"" << opt.out_mp4 << "\"";
        FILE* ffPipe = _popen(cmd.str().c_str(), "wb");
        if (!ffPipe) {
            std::cerr << "Failed to launch FFmpeg pipe: " << cmd.str() << "\n";
            return 5;
        }

        Station1Clock clock(opt.film_rate, opt.display_rate, 0.01, 0.5, 12, 2.5e-3, sw.time_tolerance_ms);
        std::vector<StationTimingsMs> samples;
        std::vector<uint16_t> outY, outUV, planar10;
        double sumFallback = 0.0;
        double maxFallback = 0.0;

        for (int32_t shownIdx = 0; shownIdx < opt.num_shown; ++shownIdx) {
            int32_t kCur = opt.pair_k;
            double sCur = 0.0;
            std::string clockStateCur = "direct";
            if (!opt.explicit_shifts.empty()) {
                const size_t nPat = opt.explicit_shifts.size();
                kCur = opt.pair_k + static_cast<int32_t>(static_cast<size_t>(shownIdx) / nPat);
                sCur = opt.explicit_shifts[static_cast<size_t>(shownIdx) % nPat];
            } else {
                const auto tk = clock.Show(shownIdx);
                kCur = opt.pair_k + tk.film_frame_k;
                sCur = tk.shift_s;
                clockStateCur = tk.state;
            }

            StationTimingsMs tm{};
            FallbackTelemetry tel{};
            const int32_t clipGridNum = clock.HasGrid() ? clock.GridNum() : 0;
            if (!loadAndExecuteOnePicture(
                    kCur, sCur, clockStateCur, clipGridNum, opt.corner_label, true, &outY, &outUV, nullptr, nullptr, nullptr, nullptr, &tm, &tel)) {
                std::cerr << "Clip frame " << shownIdx << " (k=" << kCur << ", s=" << sCur << ") failed: " << err << "\n";
                _pclose(ffPipe);
                return 4;
            }
            samples.push_back(tm);
            sumFallback += tel.would_need_fallback_pct;
            maxFallback = std::max(maxFallback, tel.would_need_fallback_pct);

            PackYuv420p10Planar(outY, outUV, &planar10);
            for (int32_t rep = 0; rep < opt.repeat_each; ++rep) {
                const size_t wrote = std::fwrite(planar10.data(), sizeof(uint16_t), planar10.size(), ffPipe);
                if (wrote != planar10.size()) {
                    std::cerr << "FFmpeg pipe write failed at shown picture " << shownIdx << "\n";
                    _pclose(ffPipe);
                    return 5;
                }
            }
        }

        const int ffRc = _pclose(ffPipe);
        PrintTimingSummaryAndTop3(samples, opt.film_rate, opt.display_rate);
        std::cout << std::fixed << std::setprecision(4)
                  << "[Clip] Wrote " << opt.num_shown << " shown pictures (x" << opt.repeat_each
                  << " repeat) -> " << opt.out_mp4
                  << " | mean_would_need_fallback_pct=" << (sumFallback / std::max(1, opt.num_shown)) << "%"
                  << " | worst_would_need_fallback_pct=" << maxFallback << "%\n";
        return (ffRc == 0) ? 0 : 6;
    }

    std::cerr << "Unknown --mode '" << opt.mode << "'; expected 'parity' or 'clip'.\n";
    return 2;
}
