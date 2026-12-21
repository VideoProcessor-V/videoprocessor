// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Internal shared types, helper declarations, and LiveGpuRuntime definition for split TdHostConnection TUs.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>

#ifdef _WIN32
#include <libplacebo/d3d11.h>
#endif

#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/vprenderer/GrainPreserve.h>
#include <VP-V/modules/control/config/VpvTdV2Settings.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternView.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectOverlay.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/temporal_detail/products/TdProductReads.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2CameraStep.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2GpuLateCarry.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>
#include <VP-V/modules/scaling/rebase/RebaseOwnerFills.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>


namespace TdV2
{
	const char* HorizonShortTag(HorizonLevel lv);
	ActiveRect ActiveRectFromFrame(const pl_frame& frame, int w, int h);
	YCbCrMatrixSpec MatrixSpecForColorSpace(const pl_color_repr& repr, const pl_color_space& color);
	extern const char* const kShaderUnpackLumaCodesBody;
	extern const char* const kShaderUnpackChromaCodesBody;
	extern const char* const kShaderCopyUvCodesBody;
	extern const char* const kShaderRepackLumaPlaneBody;
	extern const char* const kShaderRepackChromaPlanesBody;
	extern const char* const kShaderPackMotionAtlasBody;
	extern const char* const kShaderApplyLateCarryBody;
	extern const char* const kShaderMaterializeLazyLcDeltaBody;
	extern const char* const kShaderCopyPlaneBody;
	int ScaledRebaseDim(int size, double factor);
	bool ResolveTdPairCamera(
		Vpv::Skeleton::IExternalDemand* demand,
		const void* host,
		uint64_t pairFrom,
		uint64_t pairTo,
		bool forward,
		const ActiveRect& nativeAr,
		double scaleX,
		double scaleY,
		Homography3x3& outH);

		inline void ResolveTdPlaneCodeDomain(pl_tex tex, const pl_bit_encoding& bits, int& outBits, double& outCodeUnit)
		{
			int rawBits = bits.color_depth > 0
				? bits.color_depth
				: (bits.sample_depth > 0 ? bits.sample_depth : 10);
			pl_bit_encoding effBits = bits;
			// AUD-11: Normalize 16-bit UNORM planes (bit_shift == 0, e.g. P016) to P13 Planar16P016's 12-bit signal ceiling
			// (0..4095 codes, bit_shift = 4) so SpareHost P3 precompute and Entrance picture pass share 1:1 code domains.
			if (tex != nullptr && tex->params.format != nullptr &&
				tex->params.format->type != PL_FMT_FLOAT &&
				rawBits > 12 && effBits.sample_depth == 16 && effBits.bit_shift == 0)
			{
				rawBits = 12;
				effBits.color_depth = 12;
				effBits.bit_shift = 4;
			}
			outBits = (PeakCodeForBits(rawBits) > 0.0) ? rawBits : 10;
			outCodeUnit = VpvGpu::CodeUnit(tex, effBits, outBits);
		}

		// PROD-01: Anchor {sample_depth, color_depth} from pre-widened srcLumaTex without mutating bit_shift
		// so downstream VpvGpu::CodeUnit / ChromaCflGpu never see sample_depth == 0 on widened R16/RG16 planes.
		inline void AnchorOutputFrameBitEncoding(const pl_tex srcLumaTex, pl_bit_encoding& ioBits) noexcept
		{
			VpvGpu::AnchorOutputFrameBitEncoding(srcLumaTex, ioBits);
		}

		// PROD-03: Integer-exact affine R16/RG16 Stage-4 bridge storage code unit (stepU16(bits) / 65535.0)
		// paired with zero-point kNative16BridgeZeroNorm = 11520.0 / 65535.0 so [-28.1%, +131.9%] excursions never clamp.
		inline double ResolveNativeBridgeCodeUnit(double /*cu*/, int sourceBits) noexcept
		{
			return TdV2::Native16BridgeCodeUnit(sourceBits);
		}

		inline bool ResolveP13CodeUnitForTargetBits(
			pl_tex p13Tex, const VpSkeleton::AcquireResult& p13Res, const pl_bit_encoding& fallbackBits,
			int targetBits, double& outCu)
		{
			outCu = 0.0;
			if (p13Tex == nullptr || targetBits <= 0)
				return false;
			const Vpv::Capture::SourcePlaneSet* facts = Vpv::Capture::SourcePlanes::FactsOf(p13Res);
			if (facts != nullptr)
			{
				int planeBits = targetBits;
				double planeCu = 0.0;
				pl_bit_encoding enc = facts->repr.bits;
				if (enc.color_depth <= 0 && facts->sourceBits > 0)
					enc.color_depth = facts->sourceBits;
				if (enc.sample_depth <= 0 && p13Tex->params.format != nullptr &&
					p13Tex->params.format->type == PL_FMT_UNORM && p13Tex->params.format->component_depth[0] >= 16)
				{
					enc.sample_depth = 16;
				}
				ResolveTdPlaneCodeDomain(p13Tex, enc, planeBits, planeCu);
				if (!(planeCu > 0.0))
					return false;
				outCu = (planeBits == targetBits)
					? planeCu
					: (planeCu * std::ldexp(1.0, planeBits - targetBits));
				return outCu > 0.0;
			}
			int fbOutBits = targetBits;
			ResolveTdPlaneCodeDomain(p13Tex, fallbackBits, fbOutBits, outCu);
			if (outCu > 0.0 && fbOutBits != targetBits)
				outCu *= std::ldexp(1.0, fbOutBits - targetBits);
			return outCu > 0.0;
		}

		struct ResampledCellMasks
		{
			std::vector<uint8_t> faceMask;
			std::vector<uint8_t> focusChange;
			std::vector<double> inFocusConf;
			std::vector<uint8_t> fastObjectMask;
			const std::vector<uint8_t>* facePtr = nullptr;
			const std::vector<uint8_t>* focusChangePtr = nullptr;
			const std::vector<double>* inFocusConfPtr = nullptr;
			const std::vector<uint8_t>* fastObjPtr = nullptr;
		};

	void BuildTargetCellMasks(
		const TdHostFrameInput& in,
		int targetW,
		int targetH,
		int cellPx,
		ResampledCellMasks& out);

	void PopulateFrameInputForSeq(
		const TdHostConnection::Frame& f,
		uint64_t targetSeq,
		ITdSharedProducts* products,
		bool faceWanted,
		StandInRegistry* standIns,
		TdHostFrameInput& outInput,
		size_t* outFastObjCells,
		std::string* outFocusNote,
		std::string* outFaceNote,
		bool* outCodingValid,
		QualityPattern::View* outQpView,
		bool* outQpCausal);

	struct TdHostConnection::LiveGpuRuntime
	{
		struct CodeRingSlot
		{
			bool valid = false;
			uint64_t seq = Gpu::kInvalidBandRingSeq;
			int w = 0;
			int h = 0;
			int sourceBits = 0;
			bool hasClean = false;
			bool isNorm16 = false;
			double codeScale = 1.0;
			ActiveRect active{};
			uint64_t tick = 0;
			pl_tex srcTex = nullptr;  // source luma texture identity guard (prevents phase/main aliasing)
			pl_tex codeTex = nullptr; // w x h R16 (native bridge) or R32F signal codes (clean when hasClean, else received codes)
		};

		struct ChromaHistSlot
		{
			bool valid = false;
			uint64_t seq = Gpu::kInvalidBandRingSeq;
			int cw = 0;
			int ch = 0;
			int sourceBits = 0;
			bool isNorm16 = false;
			bool isAffine = false;
			double codeScale = 1.0;
			ActiveRect lumaActive{};
			pl_tex uvTex = nullptr;   // cw x ch RG16 (native bridge) or RG32F signal codes
		};

		pl_gpu ownerGpu = nullptr;
		VpSkeleton::PlTexBackend arenaBackend;
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena;
		Gpu::TdV2GpuEngine lumaEngine;
		Gpu::TdV2ChromaGpuEngine chromaEngine;
		Gpu::TdV2GpuLateCarryController lateCarry;
		TdV2SliceWork sliceWork;
		VpvGpu::ParamSsboPool bridgeSsboPool;

		VpSkeleton::SpareHost* registeredSpare = nullptr;
		Vpv::Skeleton::IExternalDemand* spareDemand = nullptr;
		const void* spareHostKey = nullptr;
		uint64_t sparePrecomputeRuns = 0;

		static constexpr size_t kCodeRingSlots = static_cast<size_t>(Gpu::TdV2GpuEngine::kBandRingSlots);
		std::array<CodeRingSlot, kCodeRingSlots> codeRing{};
		uint64_t codeRingTick = 0;
		std::array<uint64_t, 3> protectedCodeSeqs = {
			Gpu::kInvalidBandRingSeq, Gpu::kInvalidBandRingSeq, Gpu::kInvalidBandRingSeq
		};
		void SetProtectedCodeSeqs(uint64_t s0, uint64_t s1, uint64_t s2 = Gpu::kInvalidBandRingSeq)
		{
			protectedCodeSeqs[0] = s0;
			protectedCodeSeqs[1] = s1;
			protectedCodeSeqs[2] = s2;
		}
		std::array<ChromaHistSlot, 2> chromaHist{};
		int chromaHistWrite = 0;

		pl_tex motionVecAtlasTex = nullptr;   // 3*cw x ch RGBA32F
		pl_tex motionMetaAtlasTex = nullptr;  // 3*cw x ch RGBA32F
		pl_tex prevCpuVecTex = nullptr;       // cw x ch RGBA32F (CPU CellMotionField upload fallback)
		pl_tex nextCpuVecTex = nullptr;       // cw x ch RGBA32F (CPU CellMotionField upload fallback)
		pl_tex dummyFieldTex = nullptr;       // 1x1 RGBA32F (prev fallback)
		pl_tex dummyFieldTexNext = nullptr;   // 1x1 RGBA32F (distinct next fallback to prevent libplacebo duplicate-binding validation!)
		pl_tex recYScratchTex = nullptr;      // w x h R32F (used when P10 clean split separates recY from cleanY)
		pl_tex outYCodeTex = nullptr;         // w x h R32F (luma engine / late-carry code output)
		pl_tex tdDeltaTex = nullptr;          // w x h RG32F (luma engine signed delta output for H4 snapshot)
		pl_tex curUvCodeTex = nullptr;        // cw x ch RG32F (unpacked received chroma codes)
		pl_tex cleanUvCodeTex = nullptr;      // cw x ch RG32F (unpacked P10c clean chroma codes)
		pl_tex codedDeltaTex = nullptr;       // cw x ch RG32F (chroma coded-grid delta output)
		pl_tex outDelivUvTex = nullptr;       // cw x ch RGBA32F (chroma delivered UV code output)
		pl_tex wrappedFoMaskTex = nullptr;    // wrapped D3D11 shared FastObjects swept corridor mask (R8_UNORM)
#ifdef _WIN32
		ID3D11Texture2D* wrappedFoMaskSrc = nullptr;
#else
		void* wrappedFoMaskSrc = nullptr;
#endif
		pl_tex outPlanes[3][3] = {};          // [slot 0=main, 1=phase/extra, 2=crossfade][plane 0..2]

		// F2 Lazy LateCarry seed: records lightweight handles on normal on-time frames (0 B LateCarry/tdDeltaTex VRAM, 0 dispatches!)
		// and materializes prevDelta = (outY/outCuY) - (recY*inCodeScale) only if HorizonLevel::LateCarryH4 actually fires!
		bool hasLazyLcSeed = false;
		uint64_t lazyLcSeq = Gpu::kInvalidBandRingSeq;
		int lazyLcW = 0;
		int lazyLcH = 0;
		double lazyLcOutCuY = 1.0;
		double lazyLcInCodeScale = 1.0;
		double lazyLcRecCodeScale = 1.0;
		int lazyLcSourceBits = 10;
		ActiveRect lazyLcActive{};
		pl_tex lazyLcOutYTex = nullptr;
		pl_tex lazyLcRecYTex = nullptr;
		pl_tex lazyLcCleanYTex = nullptr;
		void ClearLazyLcSeed()
		{
			hasLazyLcSeed = false;
			lazyLcSeq = Gpu::kInvalidBandRingSeq;
			lazyLcW = 0;
			lazyLcH = 0;
			lazyLcOutCuY = 1.0;
			lazyLcInCodeScale = 1.0;
			lazyLcRecCodeScale = 1.0;
			lazyLcSourceBits = 10;
			lazyLcActive = ActiveRect{};
			lazyLcOutYTex = nullptr;
			lazyLcRecYTex = nullptr;
			lazyLcCleanYTex = nullptr;
		}

		int reservedW = 0;
		int reservedH = 0;
		int reservedCW = 0;
		int reservedCH = 0;
		Preset reservedPreset = Preset::RealTime;
		bool reservedNorm16 = false;
		bool reservedOmitChroma = false;
		bool vramDeclared = false;
		bool arenaExtraDeclared = false;
		bool hasObservedEntranceFmt = false;
		bool lastYIsFloat = false;
		bool lastCIsFloat = false;
		uint64_t lastYOutBpp = 0;
		uint64_t lastCOutBpp = 0;
		uint64_t lastDispatches = 0;
		uint64_t lastBandRingHits = 0;
		uint64_t lastBandRingMisses = 0;
		size_t lastActiveRefs = 0;
		bool lastLateCarryApplied = false;
		VpMotion::IVectorEngine* vectorEngine = nullptr;
		uint64_t lastMotionEra = 0;
		bool hasMotionEra = false;

		LiveGpuRuntime()
			: arenaBackend(nullptr)
			, arena(arenaBackend)
			, sliceWork(VpSkeleton::kTdBlocks, 10u)
		{
		}

		void UnbindSpare()
		{
			sliceWork.ClearPendingWork();
			if (registeredSpare != nullptr)
			{
				registeredSpare->Slot().Unregister(&sliceWork);
				registeredSpare = nullptr;
			}
			if (spareDemand != nullptr && spareHostKey != nullptr)
			{
				spareDemand->SetTdDeclaredSliceMs(spareHostKey, 0.0, 0);
			}
			spareDemand = nullptr;
			spareHostKey = nullptr;
		}

		void ForgetHistory(pl_gpu gpu)
		{
			const bool canDestroy = (gpu != nullptr) && (ownerGpu == nullptr || ownerGpu == gpu);
			lumaEngine.ResetCarry(canDestroy ? gpu : nullptr);
			lumaEngine.FlushBandRingCache(nullptr);
			chromaEngine.Reset();
			if (canDestroy)
			{
				lateCarry.Reset(gpu);
				if (wrappedFoMaskTex != nullptr)
					pl_tex_destroy(gpu, &wrappedFoMaskTex);
			}
			else
			{
				lateCarry.ForgetGpuHandles();
				wrappedFoMaskTex = nullptr;
			}
			wrappedFoMaskSrc = nullptr;
			ClearLazyLcSeed();
			protectedCodeSeqs = { Gpu::kInvalidBandRingSeq, Gpu::kInvalidBandRingSeq, Gpu::kInvalidBandRingSeq };
			for (CodeRingSlot& s : codeRing)
			{
				s.valid = false;
				s.seq = Gpu::kInvalidBandRingSeq;
				s.hasClean = false;
				s.srcTex = nullptr;
			}
			for (ChromaHistSlot& cs : chromaHist)
			{
				cs.valid = false;
				cs.seq = Gpu::kInvalidBandRingSeq;
			}
			sliceWork.ClearPendingWork();
		}

		static uint64_t EstimatedLumaBridgePersistentBytes(
			int w, int h, int cellPx, bool norm16 = false, uint64_t yOutBytesPerPx = 0)
		{
			if (w <= 0 || h <= 0)
				return 0;
			const int effCell = (cellPx > 0) ? cellPx : kCanonicalBlockPx;
			const uint64_t px = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
			const uint64_t mCells = static_cast<uint64_t>((w + effCell - 1) / effCell) *
				static_cast<uint64_t>((h + effCell - 1) / effCell);
			const uint64_t bY = norm16 ? 2u : 4u;
			const uint64_t bOutY = (yOutBytesPerPx > bY) ? yOutBytesPerPx : bY;
			const uint64_t ssboPoolBytes = static_cast<uint64_t>(VpvGpu::kMaxParamSsboPoolSlots) *
				static_cast<uint64_t>(VpvGpu::kMinParamSsboBytes);
			// F2 + PROD-20: kCodeRingSlots + recYScratchTex + 3 outPlanes[0] + bridgeSsboPool (outYCodeTex & tdDeltaTex are lazy-only on H4 LateCarry!).
			return (static_cast<uint64_t>(kCodeRingSlots) + 1u) * px * bY +
				3u * px * bOutY +
				(12u * mCells + 2u) * 16u +
				ssboPoolBytes;
		}

		static uint64_t EstimatedChromaBridgePersistentBytes(
			int cw, int ch, bool norm16 = false, uint64_t cOutBytesPerPx = 0)
		{
			if (cw <= 0 || ch <= 0)
				return 0;
			const uint64_t cpx = static_cast<uint64_t>(cw) * static_cast<uint64_t>(ch);
			const uint64_t bUv = norm16 ? 4u : 8u;
			const uint64_t bOutC = (cOutBytesPerPx > bUv) ? cOutBytesPerPx : bUv;
			// F2 + PROD-20: curUvCodeTex + cleanUvCodeTex + chromaHist[2] + 3 outPlanes[1..2] + codedDeltaTex (RG32F); outDelivUvTex eliminated!
			return 4u * cpx * bUv + 3u * cpx * bOutC + cpx * 8u;
		}

		static void ComputeHostVramStepEstimates(
			int w, int h, int cw, int ch,
			DeliveredChromaFormat delivFmt, ChromaSubsampling codedSub,
			const Config& cfg,
			uint64_t& outLumaBytes, uint64_t& outChromaBytes, uint64_t& outLateCarryBytes,
			bool yIsFloat = false, bool cIsFloat = false,
			uint64_t yOutBytesPerPx = 0, uint64_t cOutBytesPerPx = 0)
		{
			const bool norm16 = ShouldUseNorm16Bands(cfg);
			const bool norm16BridgeY = norm16 && !yIsFloat;
			const bool norm16BridgeC = norm16 && !cIsFloat;
			const bool bandRingOn = BandRingActiveForDims(cfg, w, h);
			const bool hasChroma = (cw > 0 && ch > 0);
			const uint64_t lumaEng = Gpu::TdV2GpuEngine::EstimatedPersistentVramBytes(
				w, h, cfg.cellPx, Gpu::Detail::BandStoragePreset(cfg), false, true, false,
				cfg.enableTwoFrameSameRoleStatsPool, cfg.enableAnchoredCarry, hasChroma && cfg.chromaReuseLumaWeights,
				cfg.enableRegionTailoring || cfg.enableRegionDeband, bandRingOn, norm16,
				false, cfg.enableAsymmetricBlindC, cfg.enableFocusMapBokehGate);
			outLumaBytes = lumaEng + EstimatedLumaBridgePersistentBytes(w, h, cfg.cellPx, norm16BridgeY, yOutBytesPerPx);
			// Bug 5: Use accurate TdV2ChromaGpuEngine::EstimatedPersistentVramBytes (fixes +78.6..+316.4 MiB governor over-estimate).
			outChromaBytes = hasChroma
				? (Gpu::TdV2ChromaGpuEngine::EstimatedPersistentVramBytes(w, h, codedSub, delivFmt, cfg, false, false, ChromaGridStatus::Identified) +
				   EstimatedChromaBridgePersistentBytes(cw, ch, norm16BridgeC, cOutBytesPerPx))
				: 0u;
			const uint64_t px = (w > 0 && h > 0) ? (static_cast<uint64_t>(w) * static_cast<uint64_t>(h)) : 0u;
			outLateCarryBytes = Gpu::TdV2GpuLateCarryController::EstimatedPersistentVramBytes(w, h, cfg.cellPx) +
				2ULL * px * 4ULL;
		}

		static VpSkeleton::VramUser MakeHostVramUser(
			int w, int h, int cw, int ch,
			DeliveredChromaFormat delivFmt, ChromaSubsampling codedSub,
			const Config& cfg,
			uint64_t* outLumaBytes = nullptr,
			uint64_t* outChromaBytes = nullptr,
			uint64_t* outLateCarryBytes = nullptr,
			bool yIsFloat = false,
			bool cIsFloat = false,
			uint64_t yOutBytesPerPx = 0,
			uint64_t cOutBytesPerPx = 0)
		{
			uint64_t lumaBytes = 0, chromaBytes = 0, lcBytes = 0;
			ComputeHostVramStepEstimates(
				w, h, cw, ch, delivFmt, codedSub, cfg, lumaBytes, chromaBytes, lcBytes,
				yIsFloat, cIsFloat, yOutBytesPerPx, cOutBytesPerPx);
			if (outLumaBytes != nullptr) *outLumaBytes = lumaBytes;
			if (outChromaBytes != nullptr) *outChromaBytes = chromaBytes;
			if (outLateCarryBytes != nullptr) *outLateCarryBytes = lcBytes;
			VpSkeleton::VramUser u;
			u.id = VpSkeleton::kUserTemporalDetail;
			u.name = VpSkeleton::VramUserName(VpSkeleton::kUserTemporalDetail);
			u.tier = VpSkeleton::Tier::T1;
			u.shedOrder = 0;
			u.lossless = false;
			Gpu::Detail::AppendTdVramShedLevels(u, lumaBytes, chromaBytes, lcBytes);
			return u;
		}

		uint64_t BridgeAllocatedBytes() const
		{
			uint64_t total = 0;
			for (const CodeRingSlot& s : codeRing)
				total += VpSkeleton::TexBytesOf(s.codeTex);
			for (const ChromaHistSlot& cs : chromaHist)
				total += VpSkeleton::TexBytesOf(cs.uvTex);
			total += VpSkeleton::TexBytesOf(motionVecAtlasTex);
			total += VpSkeleton::TexBytesOf(motionMetaAtlasTex);
			total += VpSkeleton::TexBytesOf(prevCpuVecTex);
			total += VpSkeleton::TexBytesOf(nextCpuVecTex);
			total += VpSkeleton::TexBytesOf(dummyFieldTex);
			total += VpSkeleton::TexBytesOf(dummyFieldTexNext);
			total += VpSkeleton::TexBytesOf(recYScratchTex);
			total += VpSkeleton::TexBytesOf(outYCodeTex);
			total += VpSkeleton::TexBytesOf(tdDeltaTex);
			total += VpSkeleton::TexBytesOf(curUvCodeTex);
			total += VpSkeleton::TexBytesOf(cleanUvCodeTex);
			total += VpSkeleton::TexBytesOf(codedDeltaTex);
			total += VpSkeleton::TexBytesOf(outDelivUvTex);
			for (int s = 0; s < 3; ++s)
				for (int p = 0; p < 3; ++p)
					total += VpSkeleton::TexBytesOf(outPlanes[s][p]);
			for (const VpvGpu::ParamSsboPool::Slot& s : bridgeSsboPool.slots)
			{
				if (s.buf != nullptr)
					total += s.buf->params.size;
			}
			return total;
		}

		uint64_t TotalAllocatedPersistentBytes() const
		{
			return lumaEngine.AllocatedPersistentVramBytes() +
				chromaEngine.AllocatedPersistentVramBytes() +
				lateCarry.AllocatedPersistentVramBytes() +
				BridgeAllocatedBytes();
		}

		bool HoldsAnyGpu() const
		{
			return ownerGpu != nullptr ||
				lumaEngine.HasReleasableGpuResources() ||
				chromaEngine.HasReleasableGpuResources() ||
				TotalAllocatedPersistentBytes() > 0u ||
				arena.ReservedBytes() > 0u ||
				bridgeSsboPool.AnyAllocated();
		}

		void WithdrawScratchArenaExtra(const void* vramOwner)
		{
			if (arenaExtraDeclared && vramOwner != nullptr)
			{
				VpSkeleton::VramUsers::Instance().Release(vramOwner, VpSkeleton::kUserScratchArenaExtra);
				arenaExtraDeclared = false;
			}
		}

		uint64_t lastArenaDemandBytes = 0u;

		static uint64_t EstimateArenaDemandBytes(pl_gpu gpu, int w, int h, int cw, int ch,
			DeliveredChromaFormat delivFmt, ChromaSubsampling codedSub, const Config& cfg)
		{
			if (gpu == nullptr || w <= 0 || h <= 0)
				return 0u;
			std::vector<VpSkeleton::ArenaRequest> allReqs =
				Gpu::TdV2GpuEngine::ArenaRequestsForConfig(gpu, w, h, cfg);
			if (cw > 0 && ch > 0)
			{
				const std::vector<VpSkeleton::ArenaRequest> chromaReqs =
					Gpu::TdV2ChromaGpuEngine::ArenaRequestsForConfig(
						gpu, w, h, codedSub, delivFmt, cfg, ChromaGridStatus::Identified);
				allReqs.insert(allReqs.end(), chromaReqs.begin(), chromaReqs.end());
			}
			return VpSkeleton::PlanArena(allReqs, VpSkeleton::Tier::T2).bytes;
		}

		void DeclareScratchArenaExtraHeld(const void* vramOwner, uint64_t demandBytes, uint64_t heldBytes)
		{
			if (vramOwner == nullptr || demandBytes == 0u)
			{
				WithdrawScratchArenaExtra(vramOwner);
				return;
			}
			lastArenaDemandBytes = demandBytes;
			VpSkeleton::VramUser extra;
			extra.id = VpSkeleton::kUserScratchArenaExtra;
			extra.name = "scratch arena (optional temporaries)";
			extra.tier = VpSkeleton::Tier::T1;
			extra.shedOrder = 0;
			extra.lossless = false;
			extra.levels.push_back(demandBytes);
			extra.levelText.push_back(nullptr);
			extra.levels.push_back(0u);
			extra.levelText.push_back("TD scratch arena shed");
			VpSkeleton::VramUsers::Instance().MarkActive(vramOwner, VpSkeleton::kUserScratchArenaExtra, true);
			VpSkeleton::VramUsers::Instance().Declare(vramOwner, extra, heldBytes);
			arenaExtraDeclared = true;
		}

		void DeclareScratchArenaExtra(const void* vramOwner)
		{
			const uint64_t arenaBytes = arena.ReservedBytes();
			DeclareScratchArenaExtraHeld(vramOwner, arenaBytes, arenaBytes);
		}

		void ReleaseChromaGpu(pl_gpu gpu)
		{
			const bool canDestroy = (gpu != nullptr) && (ownerGpu == nullptr || ownerGpu == gpu);
			if (canDestroy)
			{
				chromaEngine.Release(gpu);
				for (ChromaHistSlot& cs : chromaHist)
				{
					if (cs.uvTex != nullptr) pl_tex_destroy(gpu, &cs.uvTex);
					cs = ChromaHistSlot{};
				}
				if (curUvCodeTex != nullptr) pl_tex_destroy(gpu, &curUvCodeTex);
				if (cleanUvCodeTex != nullptr) pl_tex_destroy(gpu, &cleanUvCodeTex);
				if (codedDeltaTex != nullptr) pl_tex_destroy(gpu, &codedDeltaTex);
				if (outDelivUvTex != nullptr) pl_tex_destroy(gpu, &outDelivUvTex);
				for (int s = 0; s < 3; ++s)
				{
					for (int p = 1; p < 3; ++p)
					{
						if (outPlanes[s][p] != nullptr)
							pl_tex_destroy(gpu, &outPlanes[s][p]);
					}
				}
			}
			else
			{
				chromaEngine.Release(nullptr);
				for (ChromaHistSlot& cs : chromaHist)
					cs = ChromaHistSlot{};
				curUvCodeTex = nullptr;
				cleanUvCodeTex = nullptr;
				codedDeltaTex = nullptr;
				outDelivUvTex = nullptr;
				for (int s = 0; s < 3; ++s)
					for (int p = 1; p < 3; ++p)
						outPlanes[s][p] = nullptr;
			}
			reservedCW = 0;
			reservedCH = 0;
			reservedOmitChroma = false;
			lastCOutBpp = 0;
		}

		void ReleaseLateCarryGpu(pl_gpu gpu)
		{
			const bool canDestroy = (gpu != nullptr) && (ownerGpu == nullptr || ownerGpu == gpu);
			if (canDestroy)
			{
				lateCarry.Reset(gpu);
				if (tdDeltaTex != nullptr) pl_tex_destroy(gpu, &tdDeltaTex);
				if (outYCodeTex != nullptr) pl_tex_destroy(gpu, &outYCodeTex);
			}
			else
			{
				lateCarry.ForgetGpuHandles();
				tdDeltaTex = nullptr;
				outYCodeTex = nullptr;
			}
			ClearLazyLcSeed();
		}

		void ReleaseGpuTextures(pl_gpu gpu, const void* vramOwner)
		{
			UnbindSpare();
			const bool canDestroy = (gpu != nullptr) && (ownerGpu == nullptr || ownerGpu == gpu);
			if (canDestroy)
			{
				lumaEngine.Release(gpu);
				chromaEngine.Release(gpu);
				lateCarry.Reset(gpu);
				arenaBackend.gpu = gpu;
				arena.Release();
				for (CodeRingSlot& s : codeRing)
				{
					if (s.codeTex != nullptr) pl_tex_destroy(gpu, &s.codeTex);
					s = CodeRingSlot{};
				}
				for (ChromaHistSlot& cs : chromaHist)
				{
					if (cs.uvTex != nullptr) pl_tex_destroy(gpu, &cs.uvTex);
					cs = ChromaHistSlot{};
				}
				if (motionVecAtlasTex != nullptr) pl_tex_destroy(gpu, &motionVecAtlasTex);
				if (motionMetaAtlasTex != nullptr) pl_tex_destroy(gpu, &motionMetaAtlasTex);
				if (prevCpuVecTex != nullptr) pl_tex_destroy(gpu, &prevCpuVecTex);
				if (nextCpuVecTex != nullptr) pl_tex_destroy(gpu, &nextCpuVecTex);
				if (dummyFieldTex != nullptr) pl_tex_destroy(gpu, &dummyFieldTex);
				if (dummyFieldTexNext != nullptr) pl_tex_destroy(gpu, &dummyFieldTexNext);
				if (recYScratchTex != nullptr) pl_tex_destroy(gpu, &recYScratchTex);
				if (outYCodeTex != nullptr) pl_tex_destroy(gpu, &outYCodeTex);
				if (tdDeltaTex != nullptr) pl_tex_destroy(gpu, &tdDeltaTex);
				if (curUvCodeTex != nullptr) pl_tex_destroy(gpu, &curUvCodeTex);
				if (cleanUvCodeTex != nullptr) pl_tex_destroy(gpu, &cleanUvCodeTex);
				if (codedDeltaTex != nullptr) pl_tex_destroy(gpu, &codedDeltaTex);
				if (outDelivUvTex != nullptr) pl_tex_destroy(gpu, &outDelivUvTex);
				if (wrappedFoMaskTex != nullptr) pl_tex_destroy(gpu, &wrappedFoMaskTex);
				wrappedFoMaskSrc = nullptr;
				for (int s = 0; s < 3; ++s)
				{
					for (int p = 0; p < 3; ++p)
					{
						if (outPlanes[s][p] != nullptr)
							pl_tex_destroy(gpu, &outPlanes[s][p]);
					}
				}
				bridgeSsboPool.Destroy(gpu);
			}
			else
			{
				lumaEngine.Release(nullptr);
				chromaEngine.Release(nullptr);
				lateCarry.ForgetGpuHandles();
				arenaBackend.gpu = nullptr;
				arena.Release();
				for (CodeRingSlot& s : codeRing)
					s = CodeRingSlot{};
				for (ChromaHistSlot& cs : chromaHist)
					cs = ChromaHistSlot{};
				motionVecAtlasTex = nullptr;
				motionMetaAtlasTex = nullptr;
				prevCpuVecTex = nullptr;
				nextCpuVecTex = nullptr;
				dummyFieldTex = nullptr;
				dummyFieldTexNext = nullptr;
				recYScratchTex = nullptr;
				outYCodeTex = nullptr;
				tdDeltaTex = nullptr;
				curUvCodeTex = nullptr;
				cleanUvCodeTex = nullptr;
				codedDeltaTex = nullptr;
				outDelivUvTex = nullptr;
				wrappedFoMaskTex = nullptr;
				wrappedFoMaskSrc = nullptr;
				for (int s = 0; s < 3; ++s)
					for (int p = 0; p < 3; ++p)
						outPlanes[s][p] = nullptr;
				bridgeSsboPool.Forget();
			}
			reservedW = 0;
			reservedH = 0;
			reservedCW = 0;
			reservedCH = 0;
			reservedOmitChroma = false;
			reservedCellPx = 0;
			reservedDelivFmt = DeliveredChromaFormat::Yuv420;
			reservedCodedSub = ChromaSubsampling::Yuv420;
			reservedHalfResChromaL = false;
			reservedBandPreset = Preset::RealTime;
			reservedNeedAnchorWarpedVal = false;
			lumaFallbackEngaged = false;
			lumaFallbackReason.clear();
			chromaFallbackEngaged = false;
			chromaFallbackReason.clear();
			lateCarryFallback = FallbackCatalog::Decision{};
			lastDispatches = 0;
			lastBandRingHits = 0;
			lastBandRingMisses = 0;
			lastActiveRefs = 0;
			lastLateCarryApplied = false;
			hasObservedEntranceFmt = false;
			lastYIsFloat = false;
			lastCIsFloat = false;
			lastYOutBpp = 0;
			lastCOutBpp = 0;
			ClearLazyLcSeed();
			protectedCodeSeqs = { Gpu::kInvalidBandRingSeq, Gpu::kInvalidBandRingSeq, Gpu::kInvalidBandRingSeq };
			WithdrawScratchArenaExtra(vramOwner);
		}

		pl_tex ResolveSharedFastObjectMaskTex(pl_gpu gpu, ID3D11Texture2D* d3dTex, int expectedCw, int expectedCh)
		{
#ifdef _WIN32
			if (gpu == nullptr || d3dTex == nullptr || expectedCw <= 0 || expectedCh <= 0)
			{
				if (wrappedFoMaskTex != nullptr && gpu != nullptr && (ownerGpu == nullptr || ownerGpu == gpu))
					pl_tex_destroy(gpu, &wrappedFoMaskTex);
				else
					wrappedFoMaskTex = nullptr;
				wrappedFoMaskSrc = nullptr;
				return nullptr;
			}
			if (wrappedFoMaskTex != nullptr && (ownerGpu == nullptr || ownerGpu == gpu) && wrappedFoMaskSrc == d3dTex &&
				wrappedFoMaskTex->params.w == expectedCw && wrappedFoMaskTex->params.h == expectedCh)
			{
				return wrappedFoMaskTex;
			}
			if (wrappedFoMaskTex != nullptr)
			{
				if (ownerGpu == nullptr || ownerGpu == gpu)
					pl_tex_destroy(gpu, &wrappedFoMaskTex);
				else
					wrappedFoMaskTex = nullptr;
			}
			wrappedFoMaskSrc = nullptr;
			pl_d3d11_wrap_params wp{};
			wp.tex = reinterpret_cast<ID3D11Resource*>(d3dTex);
			pl_tex wrapped = pl_d3d11_wrap(gpu, &wp);
			if (wrapped == nullptr || !wrapped->params.sampleable ||
				wrapped->params.w != expectedCw || wrapped->params.h != expectedCh)
			{
				if (wrapped != nullptr)
					pl_tex_destroy(gpu, &wrapped);
				return nullptr;
			}
			wrappedFoMaskTex = wrapped;
			wrappedFoMaskSrc = d3dTex;
			return wrappedFoMaskTex;
#else
			(void)gpu; (void)d3dTex; (void)expectedCw; (void)expectedCh;
			return nullptr;
#endif
		}

		pl_tex UploadCpuMotionField(pl_gpu gpu, pl_fmt fmtRGBA32, pl_tex& ioTex, const CellMotionField* mf)
		{
			if (gpu == nullptr || fmtRGBA32 == nullptr || mf == nullptr || mf->cellsW <= 0 || mf->cellsH <= 0 ||
				!mf->IsWellFormed(mf->cellsW, mf->cellsH))
			{
				return nullptr;
			}
			if (!Gpu::Detail::EnsureTex(gpu, ioTex, mf->cellsW, mf->cellsH, fmtRGBA32, true, false, true, false))
				return nullptr;
			const size_t n = static_cast<size_t>(mf->cellsW) * static_cast<size_t>(mf->cellsH);
			std::vector<float> buf(n * 4u, 0.0f);
			for (size_t i = 0; i < n; ++i)
			{
				if (mf->valid[i] == 0u || !std::isfinite(mf->vx[i]) || !std::isfinite(mf->vy[i]))
					continue;
				const double conf = (mf->confidence.size() == n && std::isfinite(mf->confidence[i]))
					? (std::max)(0.06, (std::min)(1.0, mf->confidence[i]))
					: 1.0;
				buf[i * 4u + 0u] = static_cast<float>(mf->vx[i]);
				buf[i * 4u + 1u] = static_cast<float>(mf->vy[i]);
				buf[i * 4u + 2u] = static_cast<float>(conf);
				buf[i * 4u + 3u] = 0.0f;
			}
			if (!Gpu::Detail::UploadFloats(gpu, ioTex, buf.data()))
				return nullptr;
			return ioTex;
		}

		pl_tex UploadFlowRgbaField(
			pl_gpu gpu,
			pl_fmt fmtRGBA32,
			pl_tex& ioTex,
			int cellsW,
			int cellsH,
			const std::vector<float>& rgba)
		{
			if (gpu == nullptr || fmtRGBA32 == nullptr || cellsW <= 0 || cellsH <= 0)
				return nullptr;
			const size_t expected = static_cast<size_t>(cellsW) * static_cast<size_t>(cellsH) * 4u;
			if (rgba.size() != expected)
				return nullptr;
			if (!Gpu::Detail::EnsureTex(gpu, ioTex, cellsW, cellsH, fmtRGBA32, true, false, true, false))
				return nullptr;
			if (!Gpu::Detail::UploadFloats(gpu, ioTex, rgba.data()))
				return nullptr;
			return ioTex;
		}

		void ReleaseAll(pl_gpu gpu, const void* vramOwner)
		{
			ReleaseGpuTextures(gpu, vramOwner);
			arenaBackend.gpu = nullptr;
			ownerGpu = nullptr;
			if (vramDeclared && vramOwner != nullptr)
			{
				VpSkeleton::VramUsers::Instance().Release(vramOwner, VpSkeleton::kUserTemporalDetail);
				vramDeclared = false;
			}
		}

		bool EnsureDeviceMatch(pl_gpu gpu, const void* vramOwner)
		{
			(void)vramOwner;
			if (ownerGpu != nullptr && ownerGpu != gpu)
				return false;
			ownerGpu = gpu;
			arenaBackend.gpu = gpu;
			return true;
		}

		int reservedCellPx = 0;
		DeliveredChromaFormat reservedDelivFmt = DeliveredChromaFormat::Yuv420;
		ChromaSubsampling reservedCodedSub = ChromaSubsampling::Yuv420;
		bool reservedHalfResChromaL = false;
		Preset reservedBandPreset = Preset::RealTime;
		bool reservedNeedAnchorWarpedVal = false;
		bool lumaFallbackEngaged = false;
		std::string lumaFallbackReason;
		bool chromaFallbackEngaged = false;
		std::string chromaFallbackReason;
		FallbackCatalog::Decision lateCarryFallback{};

		bool EnsureArenaReserved(pl_gpu gpu, int w, int h, int cw, int ch,
			DeliveredChromaFormat delivFmt, ChromaSubsampling codedSub, const Config& cfg,
			const void* vramOwner = nullptr, bool omitChromaForTest = false)
		{
			const bool norm16 = ShouldUseNorm16Bands(cfg);
			const bool needAnchorWarpedVal = cfg.enableDpbDetailBankV2 && cfg.enableAnchoredCarry && cfg.enableDpbKalmanAccum;
			if (reservedW == w && reservedH == h && reservedCW == cw && reservedCH == ch &&
				reservedPreset == cfg.preset && reservedNorm16 == norm16 &&
				reservedCellPx == cfg.cellPx && reservedDelivFmt == delivFmt &&
				reservedCodedSub == codedSub && reservedHalfResChromaL == cfg.enableHalfResChromaL &&
				reservedBandPreset == Gpu::Detail::BandStoragePreset(cfg) &&
				reservedNeedAnchorWarpedVal == needAnchorWarpedVal &&
				reservedOmitChroma == omitChromaForTest && arena.ReservedBytes() > 0u)
			{
				DeclareScratchArenaExtra(vramOwner);
				return true;
			}
			std::vector<VpSkeleton::ArenaRequest> allReqs =
				Gpu::TdV2GpuEngine::ArenaRequestsForConfig(gpu, w, h, cfg);
			if (cw > 0 && ch > 0 && !omitChromaForTest)
			{
				const std::vector<VpSkeleton::ArenaRequest> chromaReqs =
					Gpu::TdV2ChromaGpuEngine::ArenaRequestsForConfig(
						gpu, w, h, codedSub, delivFmt, cfg, ChromaGridStatus::Identified);
				allReqs.insert(allReqs.end(), chromaReqs.begin(), chromaReqs.end());
			}
			if (!arena.Reserve(VpSkeleton::PlanArena(allReqs, VpSkeleton::Tier::T2)))
			{
				DeclareScratchArenaExtra(vramOwner);
				return false;
			}
			reservedW = w;
			reservedH = h;
			reservedCW = cw;
			reservedCH = ch;
			reservedPreset = cfg.preset;
			reservedNorm16 = norm16;
			reservedCellPx = cfg.cellPx;
			reservedDelivFmt = delivFmt;
			reservedCodedSub = codedSub;
			reservedHalfResChromaL = cfg.enableHalfResChromaL;
			reservedBandPreset = Gpu::Detail::BandStoragePreset(cfg);
			reservedNeedAnchorWarpedVal = needAnchorWarpedVal;
			reservedOmitChroma = omitChromaForTest;
			DeclareScratchArenaExtra(vramOwner);
			return true;
		}

		// Find or unpack a frame's luma R16/R32F signal-code plane into the 6-slot codeRing (shared 1:1 between P3 spare and Entrance!).
		pl_tex EnsureCodeRingLuma(
			pl_gpu gpu,
			pl_dispatch dispatch,
			uint64_t seq,
			pl_tex srcYTex,
			int sourceBits,
			double codeUnit,
			const GrainSplit::Gpu::Frame* p10Frame,
			pl_tex recYOutScratch,
			bool& outHasClean,
			int& ioDispatches,
			bool allowRingCache = true,
			bool useNorm16 = false,
			double nativeCodeUnit = 1.0,
			const ActiveRect& active = ActiveRect{})
		{
			outHasClean = false;
			if (!gpu || !dispatch || !srcYTex || srcYTex->params.w <= 0 || srcYTex->params.h <= 0 || !(codeUnit > 0.0))
				return nullptr;
			const int w = srcYTex->params.w;
			const int h = srcYTex->params.h;
			const ActiveRect effAr = active.Empty() ? ActiveRect::Full(w, h) : active.ClampedTo(w, h);
			const pl_fmt fmtR16 = useNorm16 ? VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16) : nullptr;
			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
			const bool effNorm16 = (useNorm16 && fmtR16 != nullptr && nativeCodeUnit > 0.0);
			const pl_fmt ringFmt = effNorm16 ? fmtR16 : fmtR32;
			if (!ringFmt)
				return nullptr;
			const double storeScale = effNorm16 ? nativeCodeUnit : 1.0;
			const double expectedCodeScale = effNorm16 ? TdV2::Native16BridgeCodeScale(sourceBits) : 1.0;
			float uStoreScale = static_cast<float>(storeScale);

			// SEAM-01: Per-picture phase passes unpack directly into recYOutScratch without reading or overwriting codeRing.
			if (!allowRingCache)
			{
				if (recYOutScratch == nullptr)
				{
					if (!Gpu::Detail::EnsureTex(gpu, recYScratchTex, w, h, ringFmt, true, true, false, false))
						return nullptr;
					recYOutScratch = recYScratchTex;
				}
				std::string hdr = VpvGpu::DefineInt("TD_BR_W", w) + VpvGpu::DefineInt("TD_BR_H", h);
				if (effNorm16)
					hdr += VpvGpu::DefineInt("TD_BR_REC_RAW_UNORM", 1);
				pl_shader_desc descs[2] = {
					VpvGpu::Sampled("src_plane", srcYTex),
					VpvGpu::Storage("out_rec_y", recYOutScratch)
				};
				float uCu = static_cast<float>(codeUnit);
				pl_shader_var vars[2] = {
					VpvGpu::Var("u_code_unit", &uCu),
					VpvGpu::Var("u_store_scale", &uStoreScale)
				};
				if (!VpvGpu::PassWithParamSsboOverflow(
					gpu, dispatch, bridgeSsboPool, "td_stage4_unpack_luma_codes", hdr, kShaderUnpackLumaCodesBody,
					descs, 2, vars, 2,
					Gpu::Detail::GroupsFor(w, 16), Gpu::Detail::GroupsFor(h, 16), 0, 16, 16))
				{
					return nullptr;
				}
				++ioDispatches;
				outHasClean = false;
				return recYOutScratch;
			}

			// P1: Allow clean-only codeRing population in SpareHost & cold refs even when recYOutScratch == nullptr.
			const bool wantClean = (p10Frame != nullptr);
			int sameSeqPick = -1;
			for (size_t i = 0; i < codeRing.size(); ++i)
			{
				CodeRingSlot& s = codeRing[i];
				if (s.valid && s.seq == seq)
				{
					if (s.srcTex == srcYTex && s.w == w && s.h == h &&
					    s.sourceBits == sourceBits && s.isNorm16 == effNorm16 &&
					    s.active == effAr &&
					    std::fabs(s.codeScale - expectedCodeScale) <= 1e-4 && s.codeTex != nullptr)
					{
						sameSeqPick = static_cast<int>(i);
						if (!wantClean || s.hasClean)
						{
							s.tick = ++codeRingTick;
							outHasClean = s.hasClean;
							if (recYOutScratch == nullptr)
								return s.codeTex;
						}
						break;
					}
					if (sameSeqPick < 0)
						sameSeqPick = static_cast<int>(i);
				}
			}

			auto isProtectedSeq = [&](uint64_t candSeq) -> bool
			{
				if (candSeq == Gpu::kInvalidBandRingSeq || candSeq == seq)
					return false;
				for (uint64_t ps : protectedCodeSeqs)
				{
					if (ps != Gpu::kInvalidBandRingSeq && ps == candSeq)
						return true;
				}
				return false;
			};

			int pick = sameSeqPick;
			if (pick < 0)
			{
				uint64_t oldestUnprot = UINT64_MAX;
				int pickUnprot = -1;
				uint64_t oldestAny = UINT64_MAX;
				int pickAny = 0;
				for (size_t i = 0; i < codeRing.size(); ++i)
				{
					if (!codeRing[i].valid)
					{
						pickUnprot = static_cast<int>(i);
						break;
					}
					if (codeRing[i].tick < oldestAny)
					{
						oldestAny = codeRing[i].tick;
						pickAny = static_cast<int>(i);
					}
					if (!isProtectedSeq(codeRing[i].seq) && codeRing[i].tick < oldestUnprot)
					{
						oldestUnprot = codeRing[i].tick;
						pickUnprot = static_cast<int>(i);
					}
				}
				pick = (pickUnprot >= 0) ? pickUnprot : pickAny;
			}

			CodeRingSlot& slot = codeRing[static_cast<size_t>(pick)];
			const bool sameContent = slot.valid && slot.seq == seq && slot.srcTex == srcYTex &&
				slot.w == w && slot.h == h && slot.sourceBits == sourceBits &&
				slot.hasClean == wantClean && slot.isNorm16 == effNorm16 &&
				slot.active == effAr &&
				std::fabs(slot.codeScale - expectedCodeScale) <= 1e-4;
			if (!sameContent)
			{
				if (slot.valid && slot.seq != Gpu::kInvalidBandRingSeq)
					lumaEngine.InvalidateBandRingSeq(slot.seq);
				lumaEngine.InvalidateBandRingSeq(seq);
				if (slot.codeTex != nullptr)
					lumaEngine.InvalidateBandRingTex(slot.codeTex);
			}
			if (!Gpu::Detail::EnsureTex(gpu, slot.codeTex, w, h, ringFmt, true, true, false, false))
				return nullptr;

			const bool cleanOnlyUnpack = (p10Frame != nullptr && recYOutScratch == nullptr);
			const bool recRawUnorm = (!cleanOnlyUnpack && recYOutScratch != nullptr && effNorm16);
			const bool cleanFromSrc = (recRawUnorm && p10Frame == nullptr && !sameContent);
			pl_tex recTarget = (recYOutScratch != nullptr) ? recYOutScratch : slot.codeTex;
			std::string hdr = VpvGpu::DefineInt("TD_BR_W", w) + VpvGpu::DefineInt("TD_BR_H", h);
			std::vector<pl_shader_desc> descs;
			if (!cleanOnlyUnpack)
			{
				descs.push_back(VpvGpu::Sampled("src_plane", srcYTex));
				descs.push_back(VpvGpu::Storage("out_rec_y", recTarget));
				if (recRawUnorm)
					hdr += VpvGpu::DefineInt("TD_BR_REC_RAW_UNORM", 1);
				if (cleanFromSrc)
				{
					hdr += VpvGpu::DefineInt("TD_BR_CLEAN_FROM_SRC", 1);
					descs.push_back(VpvGpu::Storage("out_clean_y", slot.codeTex));
				}
			}
			else
			{
				hdr += VpvGpu::DefineInt("TD_BR_CLEAN_ONLY", 1);
			}
			if (p10Frame != nullptr)
			{
				hdr += VpvGpu::DefineInt("TD_BR_HAS_P10", 1);
				hdr += GrainSplit::Gpu::ViewGlsl(p10Frame->storage, p10Frame->codeUnit);
				GrainSplit::Gpu::BindView(*p10Frame, descs);
				descs.push_back(VpvGpu::Storage("out_clean_y", slot.codeTex));
			}
			float uCu = static_cast<float>(codeUnit);
			pl_shader_var vars[2] = {
				VpvGpu::Var("u_code_unit", &uCu),
				VpvGpu::Var("u_store_scale", &uStoreScale)
			};
			if (!VpvGpu::PassWithParamSsboOverflow(
				gpu, dispatch, bridgeSsboPool, "td_stage4_unpack_luma_codes", hdr, kShaderUnpackLumaCodesBody,
				descs.data(), static_cast<int>(descs.size()), vars, 2,
				Gpu::Detail::GroupsFor(w, 16), Gpu::Detail::GroupsFor(h, 16), 0, 16, 16))
			{
				slot.valid = false;
				slot.srcTex = nullptr;
				return nullptr;
			}
			++ioDispatches;
			slot.valid = true;
			slot.seq = seq;
			slot.w = w;
			slot.h = h;
			slot.sourceBits = sourceBits;
			slot.hasClean = (p10Frame != nullptr);
			slot.isNorm16 = effNorm16;
			slot.codeScale = expectedCodeScale;
			slot.active = effAr;
			slot.srcTex = srcYTex;
			slot.tick = ++codeRingTick;
			outHasClean = slot.hasClean;
			return slot.codeTex;
		}
	};
} // namespace TdV2
