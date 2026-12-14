// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Milestone 2: Native Direct3D 11 CS 5.0 GPU Stage A (3-frame same-polarity symmetric residual,
// Sobel gradient + bilinear 2nd-order curvature Taylor truncation variance, optional half-res
// Cb/Cr 3-DOF chi^2 residual, 4x4 cell groupshared Neyman-Pearson matched-filter reduction,
// bounded InterlockedAdd active-cell compaction <= 4 KB, and 3-slot async staging readback ring).
//
// Zero Windows headers in this header (forward-declared D3D11 types + PIMPL).
// Zero static / thread_local mutable state. Strictly default-OFF (0 VRAM, 0 dispatches when OFF).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "FastObjectResidualRef.h"
#include "FastObjectTypes.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;

namespace FastObjects
{
	// GPU-side failure classification (Rule 4: zero silent fallbacks; always counted & surfaced).
	enum class GpuFailure : uint8_t
	{
		None = 0,
		Unavailable,
		ShaderCompile,
		ResourceCreate,
		InvalidInput,
		Readback,
		StagingFull,
		Count
	};

	inline const char* GpuFailureText(GpuFailure f)
	{
		switch (f)
		{
		case GpuFailure::Unavailable: return "gpu unavailable";
		case GpuFailure::ShaderCompile: return "cs_5_0 shader compile failed";
		case GpuFailure::ResourceCreate: return "gpu resource creation failed";
		case GpuFailure::InvalidInput: return "invalid gpu residual input";
		case GpuFailure::Readback: return "gpu staging readback failed";
		case GpuFailure::StagingFull: return "gpu staging ring full";
		default: return "none";
		}
	}

	// Exact 16-byte active cell record emitted by Pass 1/2 into RWStructuredBuffer.
	// Slot 0: header (cellXY = exact uncapped totalActiveCells, flagsGrow = (cellW & 0xFFFF) | (cellH << 16)).
	// Slot 1: MAD noise record (maxAbsZ = diffVarY, zCell = diffVarCb, cellXY = asuint(diffVarCr),
	//         flagsGrow = (nonZeroCnt & 0x7FFFFFFF) | (fellBackToQuant ? 0x80000000 : 0)).
	// Slots [2..compactCapacity+1]: compacted active cells (4,128 B base tier / 32,800 B expanded ceiling).
	struct GpuActiveCell
	{
		uint32_t cellXY = 0;     // Low 16 bits: cellX; High 16 bits: cellY
		uint32_t flagsGrow = 0;  // Low 16 bits: growCount; High 16 bits: cellFlags (bit 0 active, bit 1 streak, bit 2 guardOk)
		float maxAbsZ = 0.0f;    // Peak |z| (or sqrt(maxChi2) when chroma is larger)
		float zCell = 0.0f;      // Signed Neyman-Pearson matched-filter cell z-score

		uint32_t CellX() const { return cellXY & 0xFFFFu; }
		uint32_t CellY() const { return (cellXY >> 16) & 0xFFFFu; }
		uint32_t GrowCount() const { return flagsGrow & 0xFFFFu; }
		uint32_t Flags() const { return (flagsGrow >> 16) & 0xFFFFu; }
		bool IsStreakTrigger() const { return (Flags() & 2u) != 0u; }
	};
	static_assert(sizeof(GpuActiveCell) == 16, "GpuActiveCell must be 16-byte aligned for CS 5.0 StructuredBuffer");

	// Guard bitmask flags packed into optional guardMap SRV (DXGI_FORMAT_R32_UINT, guardGridW x guardGridH).
	namespace GpuGuardBits
	{
		constexpr uint32_t kExcluded = 1u << 0;       // Bar / text-guard / P8 Overlay / CE-WATER >= 0.5 / large P8 Object interior
		constexpr uint32_t kNearLargeObj = 1u << 1;   // Within 1 block of a large P8 Label::Object
		constexpr uint32_t kOverlay = 1u << 2;        // P8 Label::Overlay
		constexpr uint32_t kWater = 1u << 3;          // CE-WATER waterProb >= 0.5
		constexpr uint32_t kNonCamera = 1u << 4;      // P8 blockLabels != Label::Camera (excluded from MAD noise floor)
		constexpr uint32_t kLargeObjBorder = 1u << 5;   // M9: outer 1-block boundary of large P8 Object w/ interior (1.5x sigma recovery)
		constexpr uint32_t kP8Split = 1u << 6;          // M9: Object block split off from large Object by P7 NVOF velocity discontinuity
		constexpr uint32_t kLargeObjInterior = 1u << 7; // M9: hard-masked interior of large P8 Object component (rejects interior-abutting player fragments)
		constexpr uint32_t kNearObjContact = 1u << 8;   // M3-02: 1-block dilated contact around ANY P8 Label::Object (includes thin racquets/sticks/bats)
	}

	// M9: 16-byte active tile descriptor for tile-only ACTIVE GPU dispatch (64x64 working-plane samples snapped to 64).
	// Flags bit 0 (kTileFlagChroma): evaluate 4:2:0 / 1:1 chroma inside this tile; 0 -> luma-only.
	// Priority: 0 = confirmed/coasting locked track (never evicted by clutter), 1 = tentative track, 2 = scout candidate.
	struct GpuActiveTile
	{
		uint32_t originX = 0;   // Working-plane sample X origin (snapped to multiple of kActiveTileSamples = 64)
		uint32_t originY = 0;   // Working-plane sample Y origin (snapped to multiple of kActiveTileSamples = 64)
		uint32_t flags = 1u;    // Bit 0: allow chroma evaluation in this tile
		uint32_t priority = 0;  // 0 = locked ball (highest), 1 = tentative track, 2 = scout
	};
	static_assert(sizeof(GpuActiveTile) == 16, "GpuActiveTile must be 16 bytes for CS 5.0 StructuredBuffer<uint4>");

	// GPU Stage A inputs (D3D11 SRVs on the caller's device; zero private copies required).
	struct GpuResidualInput
	{
		// Half-res luma triplet SRVs (zero-copy Skeleton binding: accepts DXGI_FORMAT_R8_UNORM,
		// R16_UNORM, R16_FLOAT, or R32_FLOAT directly at width x height).
		// Bidirectional: prev = Y_{t-1}, cur = Y_t, next = Y_{t+1}.
		// Causal fallback (causalTwoBack = true): prev = Y_{t-1}, cur = Y_t, next = Y_{t-2}.
		ID3D11ShaderResourceView* lumaPrevSrv = nullptr;
		ID3D11ShaderResourceView* lumaCurSrv = nullptr;
		ID3D11ShaderResourceView* lumaNextSrv = nullptr;
		int width = 0;
		int height = 0;
		float sourceScale = 2.0f;

		// Optional native chroma triplet SRVs (zero-copy: R8_UNORM / R16_UNORM / R16_FLOAT / R32_FLOAT).
		// Leave chromaWidth/chromaHeight == 0 when chroma matches the working luma plane (width x height) — e.g.
		// decoded 4:2:0 (NV12/P010/yuv420p) chroma is natively W/2 x H/2, which is already 1:1 with P1 half-res luma
		// and must NOT be double-downsampled. Set chromaWidth = width/2, chromaHeight = height/2 strictly when
		// the supplied chroma plane is truly half of the working luma plane (e.g. full-res scale=1 luma with
		// native 4:2:0 chroma, or quarter-res Q4 luma with matching 1/8-res chroma).
		ID3D11ShaderResourceView* cbPrevSrv = nullptr;
		ID3D11ShaderResourceView* cbCurSrv = nullptr;
		ID3D11ShaderResourceView* cbNextSrv = nullptr;
		ID3D11ShaderResourceView* crPrevSrv = nullptr;
		ID3D11ShaderResourceView* crCurSrv = nullptr;
		ID3D11ShaderResourceView* crNextSrv = nullptr;
		// Optional packed semi-planar CbCr triplet SRVs (NV12 R8G8_UNORM / P010 R16G16_UNORM / R16G16_FLOAT / R32G32_FLOAT).
		// Channel R = Cb, Channel G = Cr. Mutually exclusive with planar cb*/cr* SRVs: when any cbCr*Srv is non-null
		// (and chroma is enabled), all three must be non-null 2-channel Texture2D SRVs and planar cb*/cr* must be null,
		// otherwise Submit fails explicitly with GpuFailure::InvalidInput (Rule 4: zero silent fallbacks).
		ID3D11ShaderResourceView* cbCrPrevSrv = nullptr;
		ID3D11ShaderResourceView* cbCrCurSrv = nullptr;
		ID3D11ShaderResourceView* cbCrNextSrv = nullptr;
		// Neutral (zero-chroma) level of the packed cbCr SRVs as sampled, in [0,1]: NV12 128/255, P010 32768/65535,
		// float formats per the caller's convention. Chroma fades keep it fixed: offset = n * (1 - gain). Planar chroma uses 0.
		// Non-finite or outside [0,1] fails Submit with GpuFailure::InvalidInput.
		float packedChromaNeutral = 0.5f;
		int chromaWidth = 0;
		int chromaHeight = 0;

		// Camera homographies in picture-centred source px (same convention as ResidualInput).
		CameraModel::Params camPrevToCur;
		CameraModel::Params camCurToNext;
		bool camPrevUsable = false;
		bool camNextUsable = false;
		double camSigmaPx = 0.0;

		CameraModel::Rect picture;
		bool sceneDiscontinuity = false;
		bool causalTwoBack = false;
		bool dormantCoarseMode = false; // True -> 2x2 decimated coarse wake-up pass (~1/4 threads, <= 0.06 ms @ 4K)
		bool forceLumaOnly = false;     // M9: Dormant scheduler sets true so Dormant stays strictly luma-only (default false preserves direct GPU tests)
		bool allowSteadyMadReuse = false; // True -> elide CSComputeMadAndClear on steady non-cut frames (refreshed every kSteadyMadRefreshSec)
		double dtFromPrevSec = 0.0;       // Measured pair duration (M4): the steady-MAD refresh period in frames derives from it; 0 = no reuse
		bool writeZMap = false;         // Optional R32_FLOAT half-res z-map UAV (default false: saves 8.3 MB VRAM & writes @ 4K)
		bool writeCellGrid = false;     // Optional R32G32B32A32_FLOAT cell-grid UAV (default false: saves 2.07 MB VRAM & writes @ 4K)

		// M9: Optional tile-only ACTIVE dispatch list (non-overlapping 64x64 working-plane tiles around locked tracks + top scouts).
		// Leave activeTiles == nullptr / activeTileCount == 0 for standard full-frame dispatch (exact 16,784 B VRAM unchanged).
		const GpuActiveTile* activeTiles = nullptr;
		uint32_t activeTileCount = 0;
		uint32_t activeTileCap = kDefaultActiveTileCap;
		uint32_t totalRequestedTiles = 0; // Total tiles before capping (for visible tilesDroppedCap reporting)

		// Optional P4 fade normalization.
		bool fadePrev = false;
		double fadeGainPrev = 1.0;
		double fadeOffsetPrev = 0.0;
		bool fadeNext = false;
		double fadeGainNext = 1.0;
		double fadeOffsetNext = 0.0;

		// Optional P10g per-block grain variance SRV (R32_FLOAT, grainGridW x grainGridH).
		ID3D11ShaderResourceView* grainVarSrv = nullptr;
		int grainGridW = 0;
		int grainGridH = 0;
		double grainBlockSrcPx = 16.0;
		// Optional scalar grain std (in input luma units); < 0 triggers GPU Camera-block MAD fallback when grainVarSrv == nullptr.
		double uniformGrainSigma = -1.0;
		double uniformChromaGrainSigma = -1.0; // < 0 computes GPU chroma MAD when uniformGrainSigma < 0, else reuses uniformGrainSigma

		// Optional packed guard grid SRV (DXGI_FORMAT_R32_UINT, GpuGuardBits, guardGridW x guardGridH).
		ID3D11ShaderResourceView* guardMapSrv = nullptr;
		int guardGridW = 0;
		int guardGridH = 0;
		double guardBlockSrcPx = 16.0;
	};

	struct GpuTiming
	{
		bool valid = false;
		double gpuMs = 0.0;          // Total Pass 0 + Pass 1 + Pass 2 + Copy GPU time (ms) via D3D11 timestamp queries
		double clearMadMs = 0.0;     // Pass 0: CSClearHeader / CSComputeMadAndClear GPU duration (ms)
		double warpResidualMs = 0.0; // Pass 1: warp/residual/reduce (fused with blob/seed compaction) GPU duration (ms)
		double blobSeedMs = 0.0;     // Pass 2: separate blob/seed compaction GPU duration (ms; 0.0 when fused in Pass 1)
		double readbackMs = 0.0;     // GPU CopyResource to staging ring slot duration (ms)
		bool blobSeedFusedInPass1 = true;
	};

	// Compact GPU->CPU readback result (4,128 B base tier; lazily expands to <= 32,800 B ceiling on busy 1080p/4K frames).
	struct GpuReadbackResult
	{
		uint64_t frameIndex = 0;
		uint64_t submissionToken = 0;
		uint32_t totalActiveCells = 0;       // Exact uncapped count from header slot 0
		uint32_t cellCount = 0;              // min(totalActiveCells, effectiveMaxActiveCells) when !clutterOverflow
		uint32_t effectiveMaxActiveCells = kMaxActiveCells; // Area-scaled cap applied for this frame
		uint32_t cellW = 0;
		uint32_t cellH = 0;
		uint32_t abstainReason = AbstainReason::None;
		uint32_t madNonZeroSamples = 0;      // Non-P_SKIP Camera-block samples used by GPU MAD fallback
		bool madFellBackToQuant = false;     // True when < kMinMadNonZeroSamples forced quantization floor (Rule 4)
		bool madReusedFromPrev = false;      // True when steady-frame MAD elision reused prior-frame GPU MAD (Rule 4)
		bool usedNoiseStandIn = false;       // True when EVALUATION-ONLY GPU MAD noise floor set luma noise (no P10g grain)
		bool capacityUpgraded = false;       // True on transition frame that triggered 256 -> 2048 compact tier upgrade (Rule 4)
		bool clutterOverflow = false;        // True when totalActiveCells > effectiveMaxActiveCells (Rule 4)
		bool stagingDropped = false;         // True when 3-slot staging saturation rejected a Submit prior to this readback (Rule 4)
		uint32_t stagingDropsSinceLast = 0;  // Count of staging-ring saturation drops since the previous Collect (Rule 4)
		bool chromaUsed = false;
		bool packedChromaUsed = false;       // True when packed RG semi-planar CbCr SRVs (NV12/P010) were bound
		bool causalMode = false;
		bool dormantCoarse = false;
		uint32_t dispatchedTileCount = 0;    // M9: number of 64x64 active tiles dispatched (0 = full-frame or dormant)
		uint32_t activeTileCap = 0;          // M9: effective tile cap applied
		uint32_t tilesDroppedCap = 0;        // M9: excess scout tiles dropped when activeTileCap saturated (Rule 4 visible)
		bool tileOnlyActive = false;         // M9: true when compact tile-only ACTIVE dispatch executed
		bool activeTilesCapped = false;      // M9: true when requested tiles exceeded activeTileCap
		float noiseSigmaEst = 0.0f;          // Estimated baseline diff noise floor sqrt(baseDiffVarLuma) (incl. GPU MAD)
		float noiseSigmaCbEst = 0.0f;        // Estimated baseline Cb diff noise floor sqrt(baseDiffVarCb)
		float noiseSigmaCrEst = 0.0f;        // Estimated baseline Cr diff noise floor sqrt(baseDiffVarCr)
		GpuTiming timing;
		GpuActiveCell cells[kMaxActiveCellsCeiling];

		void Clear()
		{
			frameIndex = 0;
			submissionToken = 0;
			totalActiveCells = 0;
			cellCount = 0;
			effectiveMaxActiveCells = kMaxActiveCells;
			cellW = 0;
			cellH = 0;
			abstainReason = AbstainReason::None;
			madNonZeroSamples = 0;
			madFellBackToQuant = false;
			madReusedFromPrev = false;
			usedNoiseStandIn = false;
			capacityUpgraded = false;
			clutterOverflow = false;
			stagingDropped = false;
			stagingDropsSinceLast = 0;
			chromaUsed = false;
			packedChromaUsed = false;
			causalMode = false;
			dormantCoarse = false;
			dispatchedTileCount = 0;
			activeTileCap = 0;
			tilesDroppedCap = 0;
			tileOnlyActive = false;
			activeTilesCapped = false;
			noiseSigmaEst = 0.0f;
			noiseSigmaCbEst = 0.0f;
			noiseSigmaCrEst = 0.0f;
			timing = GpuTiming{};
		}
	};

	// Returns the exact HLSL CS 5.0 source compiled by FastObjectGpu (for inspection / standalone compile tests).
	std::string FastObjectGpuHlslSource();

	// Builds the packed uint32 guard grid (GpuGuardBits) from P8 labels/excluded/CE-WATER maps,
	// matching FastObjectResidualRef's large-object connected-component exclusion (and M9 P7 NVOF split / border recovery) exactly.
	void BuildGpuGuardGrid(
		const ResidualInput& in,
		double maxMinorAxisFrac,
		std::vector<uint32_t>& outGuardGrid,
		bool enableP8NvofSplit = true);

	// Sparse CPU blob moment extractor operating strictly over the <= 256 active 4x4 cells returned by GPU Pass 2
	// (+ 1-cell border halo for hysteresis connectivity). Produces exact BlobCandidates matching DetectFastObjectBlobs
	// while touching 0 pixels on quiet/overflow frames and < 0.02% of a 4K frame on active sports frames.
	bool ExtractBlobsFromGpuCells(
		const Config& cfg,
		const ResidualInput& cpuIn,
		const GpuReadbackResult& gpuRes,
		ResidualWorkspace& ws,
		ResidualOutput& out);

	// Input descriptor for the shared 16x16-cell (240x135 @ 4K = 32.4 KiB) R8_UNORM GPU bidirectional
	// swept-corridor protection mask (CSBuildFastObjectSweptMask, 1/14 CBVs).
	struct GpuSweptMaskInput
	{
		const FastObjectTrackSet* tracks = nullptr;
		int activeWidth = 0;
		int activeHeight = 0;
		int cellPx = 16;
		float cropOriginX = 0.0f;
		float cropOriginY = 0.0f;
		float baseDilationPx = 2.0f;
	};

	// Native Direct3D 11 CS 5.0 Stage A residual & 4x4 cell compaction engine.
	// Owns its compiled shaders, transient UAVs, and 3-slot async staging readback ring on one ID3D11Device.
	// Not thread-safe; call from the device context's owning thread.
	class FastObjectGpu
	{
	public:
		using GpuSweptMaskInput = FastObjects::GpuSweptMaskInput;
		static constexpr int kStagingRingSlots = 3;

		FastObjectGpu();
		~FastObjectGpu();

		// Compiles all 3 CS 5.0 kernels on `device`. Returns false with diagnostic reason in `why` on failure.
		// Does NOT allocate frame-sized UAV textures until the first enabled Submit (0 VRAM when OFF).
		bool Init(ID3D11Device* device, std::string* why = nullptr);
		bool Available() const { return ready_; }

		// Explicitly releases all COM resources (textures, UAVs, staging buffers, queries, shaders).
		// Guaranteed 0 VRAM leaks across create / resize / destroy cycles.
		void Release();
		void AbandonDevice();

		// Explicit VRAM accounting helper (bytes) for VpSkeleton::VramUsers.
		// Returns 0 when enabled == false or dimensions <= 0.
		// With default writeZMap=false, writeCellGrid=false, compactCapacity=256: allocates 16,784 B (16.39 KiB) even at 4K!
		// With expanded compactCapacity=2048 (multi-player 1080p/4K ceiling): allocates 131,472 B (128.39 KiB).
		static size_t EstimatedVramBytes(
			int width,
			int height,
			bool writeZMap = false,
			bool enabled = true,
			bool writeCellGrid = false,
			uint32_t compactCapacity = kMaxActiveCells,
			uint32_t activeTileBufCap = 0u,
			int sweptMaskActiveWidth = 0,
			int sweptMaskActiveHeight = 0,
			int sweptMaskCellPx = 16);

		void EnableTiming(bool on) { timingEnabled_ = on; }
		bool TimingEnabled() const { return timingEnabled_; }

		// Queues Pass 0 (clear header) + Pass 1 (3-frame residual & 4x4 groupshared reduce) +
		// Pass 2 (InterlockedAdd active-cell compaction) + async CopyResource into the next staging ring slot.
		// When cfg.enabled == false or cfg.originalPathway == true: returns false immediately (0 VRAM, 0 dispatches).
		bool Submit(
			ID3D11DeviceContext* context,
			const Config& cfg,
			const GpuResidualInput& in,
			uint64_t frameIndex = 0,
			uint64_t submissionToken = 0);

		// Collects the oldest in-flight staging ring slot.
		// If `wait == false` and the GPU has not completed that slot yet, returns false without blocking.
		// If `wait == true`, blocks until the GPU completes that slot and populates `out`.
		bool Collect(ID3D11DeviceContext* context, bool wait, GpuReadbackResult& out);
		// Flushes queued D3D11 immediate-context commands so async staging readbacks begin retiring immediately.
		void Flush(ID3D11DeviceContext* context);

		// Convenience synchronous path for unit/parity tests and GPU timing harnesses (Submit + Collect(wait=true)).
		bool RunSync(
			ID3D11DeviceContext* context,
			const Config& cfg,
			const GpuResidualInput& in,
			GpuReadbackResult& out,
			uint64_t frameIndex = 0);

		int PendingCount() const;
		uint32_t StagingDrops() const;
		size_t AllocatedVramBytes() const { return allocatedVramBytes_; }
		uint32_t CompactCapacity() const;
		uint32_t CapacityUpgradeCount() const;
		uint32_t MadReuseCount() const;
		void ResetMadState();
		GpuFailure LastFailure() const { return lastFailure_; }
		const std::string& LastError() const { return lastError_; }

		// Read-only SRV accessors for transient UAV outputs (for downstream GPU consumers / parity tests).
		ID3D11ShaderResourceView* ZMapSrv() const;
		ID3D11ShaderResourceView* CellGridSrv() const;

		// Builds one shared cellsW x cellsH (240x135 @ 4K) R8_UNORM GPU bidirectional swept-corridor protection
		// mask (1.0 = protected, 0.0 = unprotected) matching IsProtectedForTemporalDetail 1:1. When 0 protectable
		// tracks exist, returns true with outMaskSrv = nullptr and 0 compute dispatches.
		bool BuildSweptCorridorMask(
			ID3D11DeviceContext* context,
			const GpuSweptMaskInput& in,
			ID3D11ShaderResourceView*& outMaskSrv,
			ID3D11Texture2D** outMaskTex = nullptr,
			uint32_t* outActiveTrackCount = nullptr);
		ID3D11ShaderResourceView* SweptCorridorMaskSrv() const;
		ID3D11Texture2D* SweptCorridorMaskTexture() const;
		size_t SweptCorridorMaskVramBytes() const;

		// Sanctioned 1x1 D3D11 probe texture helper (owned by allow-listed FastObjectGpu.cpp) and SRV view builder
		// for zero-copy binding of shared Skeleton pl_tex resources without private ring duplication.
		static bool CreateProbeTexture1x1(ID3D11Device* device, ID3D11Texture2D*& outTex);
		static bool CreateZeroCopySrvForResource(ID3D11Device* device, ID3D11Texture2D* tex2d,
			int numComponents, ID3D11ShaderResourceView*& outSrv);

	private:
		FastObjectGpu(const FastObjectGpu&) = delete;
		FastObjectGpu& operator=(const FastObjectGpu&) = delete;

		bool EnsureFrameResources(int width, int height, bool writeZMap, bool writeCellGrid);
		void SetFailure(GpuFailure f, const std::string& msg);

		struct Impl;
		Impl* impl_ = nullptr;
		bool ready_ = false;
		bool timingEnabled_ = false;
		size_t allocatedVramBytes_ = 0;
		GpuFailure lastFailure_ = GpuFailure::None;
		std::string lastError_;
	};

	// Convenience D3D11 upload helper for CPU planes (float triplet Upload() for parity tests/blind eval,
	// and 3-slot rotating DXGI_FORMAT_R16_UNORM ring UploadLumaRingU16() for live playback).
	class FastObjectGpuUploader
	{
	public:
		static constexpr int kLumaRingSlots = 3;
		static constexpr int kChromaRingSlots = 6;

		FastObjectGpuUploader();
		~FastObjectGpuUploader();

		bool Init(ID3D11Device* device, std::string* why = nullptr);
		void Release();
		void AbandonDevice();

		bool Upload(
			ID3D11DeviceContext* context,
			const Config& cfg,
			const ResidualInput& cpuIn,
			GpuResidualInput& outGpuIn,
			std::string* why = nullptr);

		// M2: Uploads a triplet of native uint16_t luma planes (prev, cur, next) through a 3-slot rotating
		// DXGI_FORMAT_R16_UNORM texture ring, uploading each newly seen sequence ID at most once (6x fewer
		// bytes/frame than 3x R32_FLOAT at 4K) and skipping re-upload when already resident in the ring.
		bool UploadLumaRingU16(
			ID3D11DeviceContext* context,
			const Config& cfg,
			const ResidualInput& cpuIn,
			uint64_t prevSeq,
			const uint16_t* prevU16,
			uint64_t curSeq,
			const uint16_t* curU16,
			uint64_t nextSeq,
			const uint16_t* nextU16,
			GpuResidualInput& outGpuIn,
			std::string* why = nullptr);

		// Uploads only auxiliary P10g grain-variance and P8 guard-grid maps (releasing any private luma ring)
		// when zero-copy D3D11 luma SRVs are bound directly from shared Skeleton products.
		bool UploadAuxMapsOnly(
			ID3D11DeviceContext* context,
			const Config& cfg,
			const ResidualInput& cpuIn,
			GpuResidualInput& outGpuIn,
			std::string* why = nullptr);

		void ResetLumaRing();

		bool LookupChromaRingSrv(
			uint64_t seq,
			ID3D11ShaderResourceView*& outSrv,
			int& outCw,
			int& outCh,
			float& outNeutral);
		bool AcquireChromaRingTarget(
			uint64_t seq,
			int cw,
			int ch,
			float neutral,
			ID3D11Texture2D*& outTex,
			ID3D11ShaderResourceView*& outSrv,
			std::string* why = nullptr);
		bool UploadPackedChromaSlot(
			ID3D11DeviceContext* context,
			uint64_t seq,
			int cw,
			int ch,
			const uint16_t* packedRg16,
			float neutral,
			ID3D11ShaderResourceView*& outSrv,
			std::string* why = nullptr);
		bool InspectAndStagePackedChromaSrv(
			ID3D11DeviceContext* context,
			uint64_t seq,
			ID3D11ShaderResourceView* srv,
			int& outCw,
			int& outCh,
			float& outNeutral,
			std::string* why = nullptr);
		bool TryReadStagedChroma(
			ID3D11DeviceContext* context,
			uint64_t seq,
			std::vector<float>& outCb,
			std::vector<float>& outCr,
			int& outCw,
			int& outCh);

		size_t AllocatedVramBytes() const { return allocatedVramBytes_; }
		uint64_t LumaRingPlaneUploads() const;
		uint64_t LumaRingUploadedBytes() const;
		uint64_t LegacyFloatUploadedBytes() const;
		// Read-only access to the packed GpuGuardBits grid built during Upload / UploadLumaRingU16 (zero-copy reuse in ExtractBlobsFromGpuCells).
		const uint32_t* LastGuardGrid() const;
		size_t LastGuardGridSize() const;

	private:
		FastObjectGpuUploader(const FastObjectGpuUploader&) = delete;
		FastObjectGpuUploader& operator=(const FastObjectGpuUploader&) = delete;

		struct Impl;
		Impl* impl_ = nullptr;
		size_t allocatedVramBytes_ = 0;
	};
}
