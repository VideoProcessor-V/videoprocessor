// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "DjBaseConfig.h"
#include "DjPackLoader.h"
#include "Station1Clock.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;
struct ID3D11UnorderedAccessView;

namespace VpV::DejudderBaseGpu {

// Per-pass GPU timestamp identifiers (D3D11_QUERY_TIMESTAMP enabled from pass 1).
enum class GpuPassId : uint32_t {
    A1_MotionIn = 0,
    A1_HalfFrame,
    A2_BgMotionCalm,
    A2_BgMotionFill,
    A3_PrefilterLuma,
    A3_PrefilterChroma,
    A4_OutlinePull,
    A4_WoAssemble,
    A4_RimPrep,
    A5_BlackBarUpdate,
    B0_PassthroughCopy,
    B1_BgAgree,
    B1_BgAssemble,
    B1_BgHoleFill,
    B1_BgFetch,
    B2_PasteB,
    B3_PasteA,
    B3_Opt4Opt3,
    B4_BarClampLock,
    B4_TelemetryReduce,
    CornerLabelOverlay,
    Count
};

const char* GpuPassName(GpuPassId id);
int GpuPassStation(GpuPassId id);

struct StationTimingsMs {
    std::array<double, 8> station_ms{}; // indexed 1..7
    std::array<double, static_cast<size_t>(GpuPassId::Count)> pass_ms{};
    double total_gpu_ms = 0.0;
    bool disjoint_or_error = false;     // true if GPU timestamp disjoint or GetData failed
};

struct FallbackTelemetry {
    uint32_t active_px = 0u;
    uint32_t unsure_union_px = 0u;
    uint32_t bg_unseen_px = 0u;
    uint32_t bg_un_used_px = 0u;
    uint32_t fg_unk_used_px = 0u;
    uint32_t opt4_unconf_px = 0u;
    uint32_t hook_unsure_px = 0u;
    uint32_t opt3_water_unsure_px = 0u;
    uint32_t matcher_trust_low_px = 0u;
    uint32_t odd_frame_disagree_px = 0u;
    uint32_t undecided_order_px = 0u;
    uint32_t repaired_unknown_px = 0u;

    double would_need_fallback_pct = 0.0;
    double bg_unseen_pct = 0.0;
    double bg_un_pct = 0.0;
    double fg_unk_pct = 0.0;
    double opt4_unconf_pct = 0.0;
    double hook_unsure_pct = 0.0;
    double opt3_water_unsure_pct = 0.0;
    double matcher_trust_low_pct = 0.0;
    double odd_frame_disagree_pct = 0.0;
    double undecided_order_pct = 0.0;
    double repaired_unknown_pct = 0.0;
};

// Host-side 10-bit frame upload view (MSB-aligned uint16 = code10 * 64 for R16_UNORM / R16G16_UNORM).
struct HostSourceFrame16 {
    const uint16_t* y_u16 = nullptr;     // W4 x H4, row stride = y_row_stride_u16
    uint32_t y_row_stride_u16 = 0u;
    const uint16_t* uv_interleaved_u16 = nullptr; // W x H of (U, V) pairs, row stride = uv_row_stride_u16
    uint32_t uv_row_stride_u16 = 0u;
};

// Optional Station 2 cell motion upload view (WC x HC FP32).
struct HostMotionCellInput {
    const float* f_xye_tf = nullptr;     // WC x HC x 4 floats (Fx, Fy, Ferr, tf)
    const float* g_xye_tg = nullptr;     // WC x HC x 4 floats (Gx, Gy, Gerr, tg)
    const float* cam_wa_wb = nullptr;    // WC x HC x 4 floats (wa_x, wa_y, wb_x, wb_y)
};

// Active 4K box [x0, y0, x1, y1] for Station 7 opt2_black_bar.
struct ActiveBarBox4 {
    int32_t x0 = 0;
    int32_t y0 = 0;
    int32_t x1 = 0;
    int32_t y1 = 0;
};

// Injectable external output & transient scratch views (Claude 10:15 memory limit):
// Allows the player to bind its own output target and shared transient scratch pool
// (avoiding duplicate output rings and private scratch allocations; target <= 300 MiB).
struct ExternalOutputViews {
    ID3D11Texture2D* out_y_tex = nullptr;
    ID3D11ShaderResourceView* out_y_srv = nullptr;
    ID3D11UnorderedAccessView* out_y_uav = nullptr;
    ID3D11Texture2D* out_uv_tex = nullptr;
    ID3D11ShaderResourceView* out_uv_srv = nullptr;
    ID3D11UnorderedAccessView* out_uv_uav = nullptr;
};

struct ExternalScratchViews {
    ID3D11ShaderResourceView* full_f2_srv = nullptr;   // W4 x H4 R32G32_FLOAT (prefilter Y H scratch)
    ID3D11UnorderedAccessView* full_f2_uav = nullptr;
    ID3D11ShaderResourceView* half_f4_srv = nullptr;   // W x H R32G32B32A32_FLOAT (prefilter UV H scratch)
    ID3D11UnorderedAccessView* half_f4_uav = nullptr;
};

struct VramBudgetBreakdown {
    uint64_t source_ring_bytes = 0;
    uint64_t half_yuv_bytes = 0;
    uint64_t prefilter_bytes = 0;
    uint64_t motion_cells_bytes = 0;
    uint64_t masks_bytes = 0;
    uint64_t motion_fields_bytes = 0;
    uint64_t rim_data_bytes = 0;
    uint64_t fr_idx_bytes = 0;
    uint64_t output_ring_bytes = 0;
    uint64_t transient_scratch_bytes = 0;
    uint64_t total_standalone_bytes = 0;
    uint64_t player_added_estimate_bytes = 0;
};

struct StageAInputs {
    int32_t slot_A = 0;                  // ring slot index in [0..3] for closest frame k
    int32_t slot_B = 1;                  // ring slot index in [0..3] for other frame k+1
    int32_t slot_K = -1;                 // optional ring slot for k-1 (-1 if absent)
    int32_t slot_N = -1;                 // optional ring slot for k+2 (-1 if absent)
    float sc_A = 6.0f;                   // noise scale P.s of frame A
    float sc_B = 6.0f;                   // noise scale P.s of frame B
    float barp_A = 0.0f;                 // L12 bar percentage on frame A
    bool has_fix_bg_A = false;
    bool has_fix_bg_B = false;
    bool has_repaired_A = false;
    bool has_repaired_B = false;
    // Per-side repaired gates (independent ba vs bb; default true so .djpack per-side flags govern).
    bool has_repaired_A_a = true;
    bool has_repaired_A_b = true;
    bool has_repaired_B_a = true;
    bool has_repaired_B_b = true;
    bool low_other_motion_A = false;
    bool low_other_motion_B = false;
    bool has_opt4_A = false;
    bool has_opt4_B = false;
    bool has_water = false;
    bool water_hold_film = false;
    bool has_bar_box = false;
    ActiveBarBox4 bar_box4{};
};

struct StageBInputs {
    // Clean Station 1 -> Stations 2..7 boundary: ONLY the effective moment and stencil
    // availability (never source/display rate pair, cadence, clock state, or caller reason).
    StationMoment moment{};
    int32_t slot_A = 0;
    int32_t slot_B = 1;
    int32_t slot_K = -1;
    int32_t slot_N = -1;
    float sc_A = 6.0f;
    float sc_B = 6.0f;
    float barp_A = 0.0f;
    bool has_opt4 = false;
    bool has_water = false;
    bool water_hold_film = false;
    bool has_bar_box = false;
    ActiveBarBox4 bar_box4{};
    // Optional clip-only corner label (MUST stay empty during parity/scoring!).
    std::string corner_label;
};

// Standalone D3D11 compute pipeline implementing Design C (7-station Common Base).
// Zero player coupling; zero linkage into VideoProcessor-Lib.
class DjBaseGpuPipeline {
public:
    DjBaseGpuPipeline();
    ~DjBaseGpuPipeline();

    DjBaseGpuPipeline(const DjBaseGpuPipeline&) = delete;
    DjBaseGpuPipeline& operator=(const DjBaseGpuPipeline&) = delete;

    // Initialize with an existing D3D11 device/context or create a standalone D3D11 device
    // when external_device is nullptr. shader_dir points to the directory containing *.hlsl.
    bool Initialize(
        ID3D11Device* external_device,
        ID3D11DeviceContext* external_context,
        const std::string& shader_dir,
        bool prefer_warp,
        std::string* out_error);

    // Pre-allocate all persistent & transient GPU resources once for (w4, h4) and switches.
    // Fails closed if switches violate governance (e.g. opt6_v5c_check_a=true or fallback=true)
    // or if w4*h4 >= 2^23 (fr_idx 23-bit index contract).
    bool Configure(
        uint32_t full_w,
        uint32_t full_h,
        const DjBaseSwitches& switches,
        std::string* out_error);

    void Reset();

    // Upload 10-bit source Y (R16_UNORM) + UV (R16G16_UNORM) into persistent 4-slot ring [0..3],
    // and build half-res YUV I_half (R16G16B16A16_UNORM) on GPU.
    bool UploadSourceFrame(
        int32_t ring_slot,
        const HostSourceFrame16& frame,
        std::string* out_error);

    // Upload Station 2 cell motion/trust/camera into 4-slot cell ring [0..3].
    // NOTE: inputs must be pre-swapped for mirrored time (matching direction-specific .djpack exports).
    bool UploadStation2Cells(
        int32_t ring_slot,
        const HostMotionCellInput& cells,
        std::string* out_error);

    // Upload tensors from a loaded .djpack into the target ring slot (0..3) and active pair slot
    // (pair_slot: 0 = frame A / closest, 1 = frame B / other, -1 = K/N round0 ring-only slot).
    bool UploadDjPackFrame(
        int32_t ring_slot,
        int32_t pair_slot,
        const LoadedDjPack& pack,
        std::string* out_error);

    // Upload optional .djpair sidecar (opt3_water_alone) for Stage B.
    bool UploadDjPairSidecar(
        const LoadedDjPair& pair_sidecar,
        std::string* out_error);

    // Upload canonical stationary bar reference frame (opt2_black_bar still-bar lock).
    bool UploadCanonicalBarRef(
        const HostSourceFrame16& bar_ref,
        std::string* out_error);

    // Stage A (once per film pair): Station 2 cell upsample, Station 5 bg motion (ba/bb),
    // optional Station 6 2-copy B-spline prefilter, Station 6 outline_pull + Wo + rim prep,
    // Station 7 bar state.
    bool RunStageA(const StageAInputs& inputs, std::string* out_error);

    // Stage B (per shown picture): Station 1 passthrough check, Station 5 bg assemble + fetch,
    // Station 6 paste B then paste A + opt4/opt3, Station 7 bar clamp/lock + telemetry reduce.
    bool RunStageB(const StageBInputs& inputs, std::string* out_error);

    // Readback final 10-bit output (MSB-aligned uint16: code10 * 64) for parity verification
    // or clip pipe output.
    bool ReadbackFrame(
        std::vector<uint16_t>* out_y_u16,
        std::vector<uint16_t>* out_uv_interleaved_u16,
        std::string* out_error);

    // Optional readback of packed 32-bit fr_idx map (for parity verification).
    bool ReadbackFrIdx(std::vector<uint32_t>* out_fr_idx, std::string* out_error);

    // Optional readback of intermediate Station 5 O_bg/C_bg or ba/bb (for per-station parity).
    bool ReadbackBackgroundPlate(
        std::vector<uint16_t>* out_y_bg_u16,
        std::vector<uint16_t>* out_uv_bg_u16,
        std::string* out_error);

    // Parity-only diagnostic: enable GPU p4 coordinate UAV dump after Initialize() and before Configure().
    // Allocates zero bytes when disabled (default false; zero playback/benchmark overhead).
    void SetEnableParityP4Dump(bool enable);

    // Optional readback of final GPU source coordinates (2 * W4 * H4 interleaved float32 (p4_x, p4_y)).
    // Requires SetEnableParityP4Dump(true) before Configure().
    bool ReadbackP4Out(std::vector<float>* out_p4_xy, std::string* out_error);

    // Parity-only readback of Station 6 Wo_fr_idx (W4 * H4 packed uint32, bit26=seen) and post-PasteB
    // fr_idx (before PasteA overwrites it) for strict 3-way rim-pixel matching with zero normal-mode cost.
    // Requires SetEnableParityP4Dump(true) before Configure().
    bool ReadbackParityWoFrIdx(std::vector<uint32_t>* out_fr_idx, std::string* out_error);
    bool ReadbackParityPostBFrIdx(std::vector<uint32_t>* out_fr_idx, std::string* out_error);

    // Query resolved GPU timestamps from the last Stage A + Stage B execution.
    StationTimingsMs GetStationTimingsMs() const;

    // Query exact Station 7 unsure fallback telemetry from the last Stage B execution.
    FallbackTelemetry GetFallbackTelemetry() const;

    // Optional player integration hooks (Claude 10:15 memory limit):
    // Inject player-owned output target or shared transient scratch pool (pass nullptr to revert to owned).
    void BindExternalOutputTargets(const ExternalOutputViews* external_out);
    void BindExternalScratchPool(const ExternalScratchViews* external_scratch);

    // Total allocated VRAM bytes & per-category breakdown tracked by Configure().
    uint64_t GetAllocatedVramBytes() const;
    VramBudgetBreakdown GetVramBudgetBreakdown() const;

    // Active D3D11 adapter description (e.g. discrete GPU name or WARP driver).
    std::string GetAdapterName() const;

    // Non-empty when hardware device creation succeeded only after skipping/failing earlier adapter(s).
    std::string GetAdapterFallbackWarnings() const;

    // Live bitmask (bits 0..3 = ring slots 0..3) of slots currently holding valid doubt_flags.
    uint32_t GetDoubtFlagsValidMask() const;

    // Current configured geometry & switches.
    uint32_t FullW() const;
    uint32_t FullH() const;
    uint32_t HalfW() const;
    uint32_t HalfH() const;
    const DjBaseSwitches& Switches() const;

    // Expose output textures for zero-copy integration testing (read-only raw pointers).
    ID3D11Texture2D* OutputYTexture() const;
    ID3D11Texture2D* OutputUVTexture() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace VpV::DejudderBaseGpu
