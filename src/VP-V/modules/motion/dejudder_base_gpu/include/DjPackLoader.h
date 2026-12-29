// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "DjPackFormat.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace VpV::DejudderBaseGpu {

struct DjPackTensorView {
    std::string name;
    uint32_t dxgi_format = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t row_pitch = 0u;
    uint64_t dep_switch_mask = 0u;
    const uint8_t* raw_bytes = nullptr;
    size_t byte_size = 0u;
};

struct LoadedDjPack {
    DjPackHeader header{};
    std::vector<uint8_t> file_bytes;
    std::vector<DjPackTensorView> tensors;
    std::unordered_map<std::string, size_t> index_by_name;

    const DjPackTensorView* FindTensor(const std::string& name) const;
};

struct LoadedDjPair {
    DjPairHeader header{};
    std::vector<uint8_t> file_bytes;
    std::vector<DjPackTensorView> tensors;
    std::unordered_map<std::string, size_t> index_by_name;

    const DjPackTensorView* FindTensor(const std::string& name) const;
};

// Fail-closed .djpack reader:
//   - Verifies magic, version, header CRC-32, non-zero dims (W4 == 2*W, H4 == 2*H),
//     reserved layer2_reserved[4] == {0}, alignment, precision-whitelisted DXGI formats,
//     non-overlapping in-bounds payload extents, required tensor names & shapes,
//     and exact switch_hash_s1_s4 match (when verify_switch_hash is true).
bool LoadDjPackFile(
    const std::string& file_path,
    uint64_t expected_switch_hash_s1_s4,
    bool verify_switch_hash,
    LoadedDjPack* out_pack,
    std::string* out_error);

// Fail-closed .djpair sidecar reader (for opt3_water_alone).
bool LoadDjPairFile(
    const std::string& file_path,
    uint64_t expected_switch_hash_s1_s4,
    bool verify_switch_hash,
    LoadedDjPair* out_pair,
    std::string* out_error);

} // namespace VpV::DejudderBaseGpu
