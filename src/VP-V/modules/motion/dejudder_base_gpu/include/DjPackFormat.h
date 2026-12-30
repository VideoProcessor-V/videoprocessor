// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>

namespace VpV::DejudderBaseGpu {

// Binary format magic strings (8 bytes each, null-terminated).
constexpr char kDjPackMagic[8] = { 'D', 'J', 'G', 'P', 'U', '0', '1', '\0' };
constexpr char kDjPairMagic[8] = { 'D', 'J', 'P', 'A', 'R', '0', '1', '\0' };
constexpr uint32_t kDjPackVersion = 1u;
constexpr uint32_t kDjPairVersion = 1u;
constexpr uint32_t kDjPackAlignment = 64u;

enum class DjPackStage : uint32_t {
    Round0 = 0u,
    Final = 1u,
};

enum class DjPackDirection : uint32_t {
    Forward = 0u,
    Mirrored = 1u,
};

enum class DjPairWaterMode : uint32_t {
    Off = 0u,
    BaseF = 1u,
    HoldFilm = 2u,
};

// DjPackHeader::flags bits (Design C Section 2).
namespace DjPackFlags {
constexpr uint32_t kMirrored = 1u << 0;
constexpr uint32_t kHasFixBg = 1u << 1;
constexpr uint32_t kHasOpt4 = 1u << 2;
constexpr uint32_t kHasWater = 1u << 3;
constexpr uint32_t kHasRepaired = 1u << 4;
constexpr uint32_t kHasHookUnsure = 1u << 5;
constexpr uint32_t kLowOtherMotion = 1u << 6;
constexpr uint32_t kReservedLayer2SeeThrough = 1u << 7; // Reserved for future see_through 2nd layer; MUST be 0 now
} // namespace DjPackFlags

// DjPackHeader::flags_ext bits.
namespace DjPackFlagsExt {
constexpr uint32_t kWaterModeHoldFilm = 1u << 0;
constexpr uint32_t kHasRepairedA = 1u << 1; // rep.a is populated independently of rep.b
constexpr uint32_t kHasRepairedB = 1u << 2; // rep.b is populated independently of rep.a
constexpr uint32_t kHasRepUnMark = 1u << 3; // rep_flags bit 4 (kUnMark) holds explicit rep.un_mark; suppress kUnScene fallback when set
} // namespace DjPackFlagsExt

// DjPairHeader::flags bits.
namespace DjPairFlags {
constexpr uint32_t kHasWaterUnsure = 1u << 0;
constexpr uint32_t kHasIdxF = 1u << 1;
} // namespace DjPairFlags

// Per-tensor dependency bitmask over Station 1..4 switches (Claude 10:05 revision #7).
// Changing a Station 3 or 4 switch requires re-exporting ONLY tensors whose dep_switch_mask
// intersects the changed switch bit(s).
namespace DjSwitchDepMask {
constexpr uint64_t kTimeToleranceMs = 1ULL << 0;
constexpr uint64_t kMotionSource = 1ULL << 1;
constexpr uint64_t kOpt4UnsureNoVote = 1ULL << 2;
constexpr uint64_t kOpt4Scale = 1ULL << 3;
constexpr uint64_t kOpt4Hold = 1ULL << 4;
constexpr uint64_t kOpt6bPieceChecks = 1ULL << 5;
constexpr uint64_t kOpt6fFoldRule = 1ULL << 6;
constexpr uint64_t kOpt6nBorrow = 1ULL << 7;
constexpr uint64_t kOpt3WaterAlone = 1ULL << 8;
constexpr uint64_t kOpt3Scale = 1ULL << 9;
constexpr uint64_t kOpt3Hold = 1ULL << 10;
constexpr uint64_t kThingOutlierRule = 1ULL << 11;
constexpr uint64_t kBgNoVoteInThing = 1ULL << 12;
constexpr uint64_t kThingStiffReferee = 1ULL << 13;
constexpr uint64_t kFutureRounds = 1ULL << 14;
constexpr uint64_t kFutureFrontFixed = 1ULL << 15;
constexpr uint64_t kFutureSeeThrough = 1ULL << 16;
constexpr uint64_t kOpt6bScale = 1ULL << 17;
constexpr uint64_t kOpt6fScale = 1ULL << 18;
constexpr uint64_t kOpt6nThr = 1ULL << 19;
constexpr uint64_t kBendSmooth = 1ULL << 20;
constexpr uint64_t kBendSmoothScale = 1ULL << 21;

constexpr uint64_t kStation2All = kMotionSource | kOpt4UnsureNoVote | kOpt4Scale | kOpt4Hold;
constexpr uint64_t kStation3CutAll = kOpt6bPieceChecks | kOpt6bScale | kOpt6fFoldRule | kOpt6fScale
    | kOpt6nBorrow | kOpt6nThr | kFutureRounds | kFutureFrontFixed | kFutureSeeThrough;
constexpr uint64_t kStation3WaterAll = kOpt3WaterAlone | kOpt3Scale | kOpt3Hold;
constexpr uint64_t kStation4All = kThingOutlierRule | kBgNoVoteInThing | kThingStiffReferee
    | kBendSmooth | kBendSmoothScale;
} // namespace DjSwitchDepMask

// Bit masks inside R8_UINT tensor `fg_zone_un` (W x H).
namespace FgZoneUnBits {
constexpr uint8_t kFg = 1u << 0;
constexpr uint8_t kZone = 1u << 1;
constexpr uint8_t kUn = 1u << 2;
constexpr uint8_t kBar = 1u << 3;
constexpr uint8_t kUnk = 1u << 4;
constexpr uint8_t kUnconfFg = 1u << 5;
constexpr uint8_t kRepBgOn = 1u << 6;
constexpr uint8_t kWaterMask = 1u << 7;
} // namespace FgZoneUnBits

// Bit masks inside R8_UINT tensor `fg4_pre_pull` (W4 x H4).
namespace Fg4PrePullBits {
constexpr uint8_t kFg4PrePull = 1u << 0;
constexpr uint8_t kFixKnown = 1u << 1;
constexpr uint8_t kHookUnsure4 = 1u << 2;
constexpr uint8_t kOpt4UnconfFg4 = 1u << 3;
constexpr uint8_t kUndecidedOrder4 = 1u << 4;
} // namespace Fg4PrePullBits

// Bit masks inside R8_UINT tensor `rep_flags` (W x H).
namespace RepFlagsBits {
constexpr uint8_t kOnA = 1u << 0;
constexpr uint8_t kOnB = 1u << 1;
constexpr uint8_t kUnScene = 1u << 2;
constexpr uint8_t kThingIs0 = 1u << 3;
constexpr uint8_t kUnMark = 1u << 4;
} // namespace RepFlagsBits

// Bit masks inside optional half-res R8_UINT tensor `doubt_flags` (W x H) for unified Station 7 doubt telemetry.
namespace DoubtFlagsBits {
constexpr uint8_t kMatcherTrustLow = 1u << 0; // Block-matcher trust < 0.5 at this frame's source pixel
constexpr uint8_t kUndecidedOrder  = 1u << 1; // Undecided front/behind order (|P.q| < 0.3 or |P.D| < 0.3)
constexpr uint8_t kRepairedUnknown = 1u << 2; // Repaired motion "unknown" mark (rep.un_mark ?? rep.un_scene)
constexpr uint8_t kHookUnsure      = 1u << 3; // Per-cut half-res cut_obj.hook_unsure
} // namespace DoubtFlagsBits

// Allowed DXGI_FORMAT numeric constants in .djpack/.djpair (12-bit+ precision compliant).
// Values match <dxgiformat.h> without requiring Windows headers in pure-format code.
namespace DjDxgiFormat {
constexpr uint32_t kR32G32B32A32_FLOAT = 2u;
constexpr uint32_t kR16G16B16A16_UNORM = 11u;
constexpr uint32_t kR16G16B16A16_SNORM = 13u;
constexpr uint32_t kR32G32_FLOAT = 16u;
constexpr uint32_t kR16G16_UNORM = 35u;
constexpr uint32_t kR16G16_SNORM = 37u;
constexpr uint32_t kR32_FLOAT = 41u;
constexpr uint32_t kR32_UINT = 42u;
constexpr uint32_t kR16_UNORM = 56u;
constexpr uint32_t kR8_UINT = 62u;
} // namespace DjDxgiFormat

inline uint32_t BytesPerTexelForDjFormat(uint32_t dxgi_format) {
    switch (dxgi_format) {
    case DjDxgiFormat::kR32G32B32A32_FLOAT: return 16u;
    case DjDxgiFormat::kR16G16B16A16_UNORM:
    case DjDxgiFormat::kR16G16B16A16_SNORM:
    case DjDxgiFormat::kR32G32_FLOAT: return 8u;
    case DjDxgiFormat::kR16G16_UNORM:
    case DjDxgiFormat::kR16G16_SNORM:
    case DjDxgiFormat::kR32_FLOAT:
    case DjDxgiFormat::kR32_UINT: return 4u;
    case DjDxgiFormat::kR16_UNORM: return 2u;
    case DjDxgiFormat::kR8_UINT: return 1u;
    default: return 0u;
    }
}

#pragma pack(push, 1)

// Exact 128-byte little-endian .djpack header (Design C Section 2 + Claude 10:05 revision #7).
struct DjPackHeader {
    char magic[8];                //   0..7   "DJGPU01\0"
    uint32_t version;             //   8..11  1
    int32_t frame_idx;            //  12..15  effective film frame index
    int32_t pair_k;               //  16..19  original pair_k
    uint32_t stage;               //  20..23  DjPackStage (0=round0, 1=final)
    uint32_t dir;                 //  24..27  DjPackDirection (0=fwd, 1=mir)
    uint32_t flags;               //  28..31  DjPackFlags bitfield
    uint32_t W4;                  //  32..35  full-res width (2 * W)
    uint32_t H4;                  //  36..39  full-res height (2 * H)
    uint32_t W;                   //  40..43  half-res width
    uint32_t H;                   //  44..47  half-res height
    uint32_t WC;                  //  48..51  cell width (W / 4)
    uint32_t HC;                  //  52..55  cell height (H / 4)
    float sc;                     //  56..59  noise scale P.s
    float barp;                   //  60..63  percentage of frame covered by black bar
    int32_t bar_box4[4];          //  64..79  active 4K rect [x0, y0, x1, y1]
    uint64_t switch_hash_s1_s4;   //  80..87  canonical FNV-1a hash over S1..S4 switches
    uint32_t layer2_reserved[4];  //  88..103 reserved for future see_through 2nd motion layer (MUST be 0)
    uint32_t tensor_count;        // 104..107 directory entry count
    uint32_t flags_ext;           // 108..111 DjPackFlagsExt bitfield
    uint32_t reserved_pad[3];     // 112..123 reserved (MUST be 0)
    uint32_t header_crc32;        // 124..127 IEEE 802.3 CRC-32 over bytes 0..123
};

// Exact 48-byte tensor directory entry (Design C Section 2 + Claude 10:05 revision #7).
struct DjPackTensorEntry {
    char name[16];                //  0..15  null-terminated ASCII tensor name
    uint32_t dxgi_format;         // 16..19  DjDxgiFormat value (precision-whitelisted)
    uint32_t width;               // 20..23  width in texels
    uint32_t height;              // 24..27  height in texels
    uint32_t row_pitch;           // 28..31  row pitch in bytes (>= width * bpp)
    uint64_t dep_switch_mask;     // 32..39  DjSwitchDepMask bitmask
    uint64_t byte_offset;         // 40..47  64-byte aligned file offset
};

// Exact 64-byte .djpair sidecar header for opt3_water_alone.
struct DjPairHeader {
    char magic[8];                //  0..7   "DJPAR01\0"
    uint32_t version;             //  8..11  1
    int32_t pair_k;               // 12..15  pair index k
    int32_t s_milli;              // 16..19  round(s * 1000)
    uint32_t water_mode;          // 20..23  DjPairWaterMode
    uint32_t W4;                  // 24..27  full-res width
    uint32_t H4;                  // 28..31  full-res height
    uint32_t W;                   // 32..35  half-res width
    uint32_t H;                   // 36..39  half-res height
    uint64_t switch_hash_s1_s4;   // 40..47  canonical FNV-1a hash over S1..S4 switches
    uint32_t tensor_count;        // 48..51  directory entry count
    uint32_t flags;               // 52..55  DjPairFlags bitfield
    uint32_t reserved0;           // 56..59  reserved (MUST be 0)
    uint32_t header_crc32;        // 60..63  IEEE 802.3 CRC-32 over bytes 0..59
};

#pragma pack(pop)

static_assert(sizeof(DjPackHeader) == 128, "DjPackHeader must be exactly 128 bytes");
static_assert(sizeof(DjPackTensorEntry) == 48, "DjPackTensorEntry must be exactly 48 bytes");
static_assert(sizeof(DjPairHeader) == 64, "DjPairHeader must be exactly 64 bytes");

// Standard IEEE 802.3 CRC-32 (polynomial 0xEDB88320).
uint32_t ComputeCrc32(const void* data, size_t byte_count);

} // namespace VpV::DejudderBaseGpu
