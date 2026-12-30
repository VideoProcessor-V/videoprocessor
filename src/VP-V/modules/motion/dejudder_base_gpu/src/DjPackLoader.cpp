// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "../include/DjPackLoader.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>

namespace VpV::DejudderBaseGpu {

uint32_t ComputeCrc32(const void* data, size_t byte_count) {
    const auto* raw_bytes = static_cast<const uint8_t*>(data);
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < byte_count; ++i) {
        crc ^= static_cast<uint32_t>(raw_bytes[i]);
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = 0u - (crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

const DjPackTensorView* LoadedDjPack::FindTensor(const std::string& name) const {
    auto it = index_by_name.find(name);
    if (it == index_by_name.end()) {
        return nullptr;
    }
    return &tensors[it->second];
}

const DjPackTensorView* LoadedDjPair::FindTensor(const std::string& name) const {
    auto it = index_by_name.find(name);
    if (it == index_by_name.end()) {
        return nullptr;
    }
    return &tensors[it->second];
}

namespace {

bool ReadWholeFile(const std::string& path, std::vector<uint8_t>* out_bytes, std::string* out_error) {
    std::ifstream fh(path, std::ios::binary | std::ios::ate);
    if (!fh) {
        if (out_error) {
            *out_error = "Failed to open binary contract file: " + path;
        }
        return false;
    }
    const std::streamoff sz = fh.tellg();
    if (sz <= 0) {
        if (out_error) {
            *out_error = "Empty or unreadable binary contract file: " + path;
        }
        return false;
    }
    out_bytes->resize(static_cast<size_t>(sz));
    fh.seekg(0, std::ios::beg);
    if (!fh.read(reinterpret_cast<char*>(out_bytes->data()), sz)) {
        if (out_error) {
            *out_error = "Short read on binary contract file: " + path;
        }
        return false;
    }
    return true;
}

bool ParseTensorDirectory(
    const std::vector<uint8_t>& file_bytes,
    size_t dir_offset,
    uint32_t tensor_count,
    std::vector<DjPackTensorView>* out_tensors,
    std::unordered_map<std::string, size_t>* out_index,
    std::string* out_error) {
    if (tensor_count > 64u) {
        if (out_error) {
            *out_error = "Tensor directory count exceeds fail-closed ceiling (64)";
        }
        return false;
    }
    const size_t dir_bytes = static_cast<size_t>(tensor_count) * sizeof(DjPackTensorEntry);
    if (dir_offset + dir_bytes > file_bytes.size()) {
        if (out_error) {
            *out_error = "Truncated tensor directory in binary contract file";
        }
        return false;
    }

    out_tensors->clear();
    out_tensors->reserve(tensor_count);
    out_index->clear();

    for (uint32_t i = 0; i < tensor_count; ++i) {
        DjPackTensorEntry ent{};
        std::memcpy(&ent, file_bytes.data() + dir_offset + static_cast<size_t>(i) * sizeof(DjPackTensorEntry),
            sizeof(DjPackTensorEntry));

        // Verify null-terminated ASCII tensor name.
        size_t name_len = 0;
        while (name_len < sizeof(ent.name) && ent.name[name_len] != '\0') {
            ++name_len;
        }
        if (name_len == 0 || name_len == sizeof(ent.name)) {
            if (out_error) {
                *out_error = "Invalid non-terminated or empty tensor name in directory";
            }
            return false;
        }
        const std::string tname(ent.name, name_len);

        const uint32_t bpp = BytesPerTexelForDjFormat(ent.dxgi_format);
        if (bpp == 0u) {
            if (out_error) {
                std::ostringstream ss;
                ss << "Rejected unsupported or sub-12-bit DXGI format (" << ent.dxgi_format
                   << ") on tensor '" << tname << "'";
                *out_error = ss.str();
            }
            return false;
        }
        if (ent.width == 0u || ent.height == 0u) {
            if (out_error) {
                *out_error = "Zero dimensions on tensor '" + tname + "'";
            }
            return false;
        }
        const uint64_t min_pitch = static_cast<uint64_t>(ent.width) * static_cast<uint64_t>(bpp);
        if (static_cast<uint64_t>(ent.row_pitch) < min_pitch) {
            if (out_error) {
                *out_error = "Row pitch smaller than width*bpp on tensor '" + tname + "'";
            }
            return false;
        }
        if ((ent.byte_offset % kDjPackAlignment) != 0u) {
            if (out_error) {
                *out_error = "Unaligned payload offset on tensor '" + tname + "' (must be 64-B aligned)";
            }
            return false;
        }
        const uint64_t payload_bytes = static_cast<uint64_t>(ent.row_pitch) * static_cast<uint64_t>(ent.height);
        if (ent.byte_offset < dir_offset + dir_bytes
            || payload_bytes > static_cast<uint64_t>(file_bytes.size())
            || ent.byte_offset > static_cast<uint64_t>(file_bytes.size()) - payload_bytes) {
            if (out_error) {
                *out_error = "Out-of-bounds payload slice on tensor '" + tname + "'";
            }
            return false;
        }
        if (out_index->find(tname) != out_index->end()) {
            if (out_error) {
                *out_error = "Duplicate tensor name '" + tname + "' in directory";
            }
            return false;
        }

        DjPackTensorView view{};
        view.name = tname;
        view.dxgi_format = ent.dxgi_format;
        view.width = ent.width;
        view.height = ent.height;
        view.row_pitch = ent.row_pitch;
        view.dep_switch_mask = ent.dep_switch_mask;
        view.raw_bytes = file_bytes.data() + static_cast<size_t>(ent.byte_offset);
        view.byte_size = static_cast<size_t>(payload_bytes);

        (*out_index)[tname] = out_tensors->size();
        out_tensors->push_back(std::move(view));
    }

    // Verify all tensor payload byte ranges are strictly non-overlapping (fail-closed contract).
    struct PayloadSpan {
        uint64_t begin;
        uint64_t end;
        const char* name;
    };
    std::vector<PayloadSpan> spans;
    spans.reserve(out_tensors->size());
    for (const auto& tv : *out_tensors) {
        const uint64_t b = static_cast<uint64_t>(tv.raw_bytes - file_bytes.data());
        spans.push_back({ b, b + static_cast<uint64_t>(tv.byte_size), tv.name.c_str() });
    }
    std::sort(spans.begin(), spans.end(), [](const PayloadSpan& a, const PayloadSpan& b) {
        return (a.begin != b.begin) ? (a.begin < b.begin) : (a.end < b.end);
    });
    for (size_t i = 1; i < spans.size(); ++i) {
        if (spans[i].begin < spans[i - 1].end) {
            if (out_error) {
                std::ostringstream ss;
                ss << "Overlapping tensor payloads in directory: '" << spans[i - 1].name
                   << "' and '" << spans[i].name << "'";
                *out_error = ss.str();
            }
            return false;
        }
    }
    return true;
}

bool RequireTensor(
    const LoadedDjPack& pack,
    const std::string& name,
    uint32_t expect_fmt,
    uint32_t expect_w,
    uint32_t expect_h,
    std::string* out_error) {
    const DjPackTensorView* tv = pack.FindTensor(name);
    if (!tv) {
        if (out_error) {
            *out_error = "Missing required .djpack tensor '" + name + "'";
        }
        return false;
    }
    if (tv->dxgi_format != expect_fmt || tv->width != expect_w || tv->height != expect_h) {
        if (out_error) {
            std::ostringstream ss;
            ss << "Tensor '" << name << "' format/dims mismatch: got fmt=" << tv->dxgi_format
               << " (" << tv->width << "x" << tv->height << "), want fmt=" << expect_fmt
               << " (" << expect_w << "x" << expect_h << ")";
            *out_error = ss.str();
        }
        return false;
    }
    return true;
}

} // namespace

bool LoadDjPackFile(
    const std::string& file_path,
    uint64_t expected_switch_hash_s1_s4,
    bool verify_switch_hash,
    LoadedDjPack* out_pack,
    std::string* out_error) {
    if (!out_pack) {
        if (out_error) {
            *out_error = "Null output LoadedDjPack pointer";
        }
        return false;
    }
    *out_pack = LoadedDjPack{};

    if (!ReadWholeFile(file_path, &out_pack->file_bytes, out_error)) {
        return false;
    }
    if (out_pack->file_bytes.size() < sizeof(DjPackHeader)) {
        if (out_error) {
            *out_error = "File smaller than 128-byte DjPackHeader: " + file_path;
        }
        return false;
    }

    DjPackHeader hdr{};
    std::memcpy(&hdr, out_pack->file_bytes.data(), sizeof(DjPackHeader));

    if (std::memcmp(hdr.magic, kDjPackMagic, sizeof(kDjPackMagic)) != 0) {
        if (out_error) {
            *out_error = "Invalid .djpack magic (expected DJGPU01): " + file_path;
        }
        return false;
    }
    if (hdr.version != kDjPackVersion) {
        if (out_error) {
            *out_error = "Unsupported .djpack version (expected 1): " + file_path;
        }
        return false;
    }

    const uint32_t calc_crc = ComputeCrc32(&hdr, offsetof(DjPackHeader, header_crc32));
    if (calc_crc != hdr.header_crc32) {
        if (out_error) {
            *out_error = "Header CRC-32 mismatch on .djpack: " + file_path;
        }
        return false;
    }

    if (hdr.stage > 1u || hdr.dir > 1u) {
        if (out_error) {
            *out_error = "Invalid stage or direction value in .djpack header";
        }
        return false;
    }

    if (hdr.W == 0u || hdr.H == 0u || hdr.W4 != 2u * hdr.W || hdr.H4 != 2u * hdr.H
        || hdr.WC != hdr.W / 4u || hdr.HC != hdr.H / 4u) {
        if (out_error) {
            *out_error = "Inconsistent geometry (W4, H4, W, H, WC, HC) in .djpack header";
        }
        return false;
    }

    // Enforce reserved layer2 see_through fields are strictly zero in version 1.
    if ((hdr.flags & DjPackFlags::kReservedLayer2SeeThrough) != 0u
        || hdr.layer2_reserved[0] != 0u || hdr.layer2_reserved[1] != 0u
        || hdr.layer2_reserved[2] != 0u || hdr.layer2_reserved[3] != 0u) {
        if (out_error) {
            *out_error = "Non-zero reserved layer2_see_through header field (not supported in v1)";
        }
        return false;
    }

    if (verify_switch_hash && hdr.switch_hash_s1_s4 != expected_switch_hash_s1_s4) {
        if (out_error) {
            std::ostringstream ss;
            ss << "Fail-closed switch_hash_s1_s4 mismatch on " << file_path
               << ": file=0x" << std::hex << hdr.switch_hash_s1_s4
               << ", active=0x" << expected_switch_hash_s1_s4;
            *out_error = ss.str();
        }
        return false;
    }

    if (!ParseTensorDirectory(
            out_pack->file_bytes,
            sizeof(DjPackHeader),
            hdr.tensor_count,
            &out_pack->tensors,
            &out_pack->index_by_name,
            out_error)) {
        return false;
    }

    out_pack->header = hdr;

    // Validate required tensors (Design C Section 2).
    if (!RequireTensor(*out_pack, "fg_zone_un", DjDxgiFormat::kR8_UINT, hdr.W, hdr.H, out_error)
        || !RequireTensor(*out_pack, "wa_wb", DjDxgiFormat::kR32G32B32A32_FLOAT, hdr.W, hdr.H, out_error)
        || !RequireTensor(*out_pack, "va_vb", DjDxgiFormat::kR32G32B32A32_FLOAT, hdr.W, hdr.H, out_error)
        || !RequireTensor(*out_pack, "T_mat", DjDxgiFormat::kR32_FLOAT, hdr.W, hdr.H, out_error)) {
        return false;
    }

    // Active pair (final stage) requires fg4_pre_pull and ma_mb.
    if (hdr.stage == static_cast<uint32_t>(DjPackStage::Final)) {
        if (!RequireTensor(*out_pack, "fg4_pre_pull", DjDxgiFormat::kR8_UINT, hdr.W4, hdr.H4, out_error)
            || !RequireTensor(*out_pack, "ma_mb", DjDxgiFormat::kR32G32B32A32_FLOAT, hdr.W, hdr.H, out_error)) {
            return false;
        }
    }

    if ((hdr.flags & DjPackFlags::kHasFixBg) != 0u) {
        if (!RequireTensor(*out_pack, "fix_Y0", DjDxgiFormat::kR16_UNORM, hdr.W4, hdr.H4, out_error)
            || !RequireTensor(*out_pack, "fix_C0", DjDxgiFormat::kR16G16_UNORM, hdr.W, hdr.H, out_error)) {
            return false;
        }
    }

    if ((hdr.flags & DjPackFlags::kHasRepaired) != 0u) {
        if (!RequireTensor(*out_pack, "rep_a_v", DjDxgiFormat::kR32G32_FLOAT, hdr.W, hdr.H, out_error)
            || !RequireTensor(*out_pack, "rep_b_v", DjDxgiFormat::kR32G32_FLOAT, hdr.W, hdr.H, out_error)
            || !RequireTensor(*out_pack, "rep_flags", DjDxgiFormat::kR8_UINT, hdr.W, hdr.H, out_error)) {
            return false;
        }
    }

    // Optional unified Station 7 doubt_flags tensor (backward compatible with v1 packs without it).
    if (out_pack->FindTensor("doubt_flags") != nullptr) {
        if (!RequireTensor(*out_pack, "doubt_flags", DjDxgiFormat::kR8_UINT, hdr.W, hdr.H, out_error)) {
            return false;
        }
    }

    return true;
}

bool LoadDjPairFile(
    const std::string& file_path,
    uint64_t expected_switch_hash_s1_s4,
    bool verify_switch_hash,
    LoadedDjPair* out_pair,
    std::string* out_error) {
    if (!out_pair) {
        if (out_error) {
            *out_error = "Null output LoadedDjPair pointer";
        }
        return false;
    }
    *out_pair = LoadedDjPair{};

    if (!ReadWholeFile(file_path, &out_pair->file_bytes, out_error)) {
        return false;
    }
    if (out_pair->file_bytes.size() < sizeof(DjPairHeader)) {
        if (out_error) {
            *out_error = "File smaller than 64-byte DjPairHeader: " + file_path;
        }
        return false;
    }

    DjPairHeader hdr{};
    std::memcpy(&hdr, out_pair->file_bytes.data(), sizeof(DjPairHeader));

    if (std::memcmp(hdr.magic, kDjPairMagic, sizeof(kDjPairMagic)) != 0) {
        if (out_error) {
            *out_error = "Invalid .djpair magic (expected DJPAR01): " + file_path;
        }
        return false;
    }
    if (hdr.version != kDjPairVersion) {
        if (out_error) {
            *out_error = "Unsupported .djpair version (expected 1): " + file_path;
        }
        return false;
    }

    const uint32_t calc_crc = ComputeCrc32(&hdr, offsetof(DjPairHeader, header_crc32));
    if (calc_crc != hdr.header_crc32) {
        if (out_error) {
            *out_error = "Header CRC-32 mismatch on .djpair: " + file_path;
        }
        return false;
    }

    if (hdr.W == 0u || hdr.H == 0u || hdr.W4 != 2u * hdr.W || hdr.H4 != 2u * hdr.H) {
        if (out_error) {
            *out_error = "Inconsistent geometry in .djpair header";
        }
        return false;
    }
    if (hdr.reserved0 != 0u) {
        if (out_error) {
            *out_error = "Non-zero reserved0 field in .djpair header";
        }
        return false;
    }

    if (verify_switch_hash && hdr.switch_hash_s1_s4 != expected_switch_hash_s1_s4) {
        if (out_error) {
            std::ostringstream ss;
            ss << "Fail-closed switch_hash_s1_s4 mismatch on " << file_path
               << ": file=0x" << std::hex << hdr.switch_hash_s1_s4
               << ", active=0x" << expected_switch_hash_s1_s4;
            *out_error = ss.str();
        }
        return false;
    }

    if (!ParseTensorDirectory(
            out_pair->file_bytes,
            sizeof(DjPairHeader),
            hdr.tensor_count,
            &out_pair->tensors,
            &out_pair->index_by_name,
            out_error)) {
        return false;
    }

    out_pair->header = hdr;

    if (hdr.water_mode == static_cast<uint32_t>(DjPairWaterMode::BaseF)) {
        const DjPackTensorView* o_f = out_pair->FindTensor("O_F");
        const DjPackTensorView* c_f = out_pair->FindTensor("C_F");
        const DjPackTensorView* fr_f = out_pair->FindTensor("fr_F");
        if (!o_f || o_f->dxgi_format != DjDxgiFormat::kR16_UNORM || o_f->width != hdr.W4 || o_f->height != hdr.H4
            || !c_f || c_f->dxgi_format != DjDxgiFormat::kR16G16_UNORM || c_f->width != hdr.W || c_f->height != hdr.H
            || !fr_f || fr_f->dxgi_format != DjDxgiFormat::kR8_UINT || fr_f->width != hdr.W4 || fr_f->height != hdr.H4) {
            if (out_error) {
                *out_error = "Missing or malformed O_F / C_F / fr_F tensors in .djpair sidecar";
            }
            return false;
        }
        const DjPackTensorView* idx_f = out_pair->FindTensor("idx_F");
        const bool flag_has_idx = (hdr.flags & DjPairFlags::kHasIdxF) != 0u;
        if (flag_has_idx != (idx_f != nullptr)) {
            if (out_error) {
                *out_error = "Inconsistent DjPairFlags::kHasIdxF and idx_F tensor presence in .djpair sidecar";
            }
            return false;
        }
        if (idx_f && (idx_f->dxgi_format != DjDxgiFormat::kR32_UINT || idx_f->width != hdr.W4 || idx_f->height != hdr.H4)) {
            if (out_error) {
                *out_error = "Malformed idx_F tensor format/dims in .djpair sidecar";
            }
            return false;
        }
    }

    return true;
}

} // namespace VpV::DejudderBaseGpu
