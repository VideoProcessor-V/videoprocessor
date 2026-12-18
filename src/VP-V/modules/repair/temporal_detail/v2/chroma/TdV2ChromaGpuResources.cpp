// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 Chroma GPU Resources — ChromaGpuDetail, VRAM estimators, ArenaRequests, CPU-staged ProcessChromaPlanes, private scratch.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/chroma/TdV2ChromaGpuInternal.h>

namespace TdV2
{
namespace Gpu
{
	namespace ChromaGpuDetail
	{
		std::vector<VpSkeleton::ArenaRequest> BuildChromaArenaRequests(
			int lumaW, int lumaH, ChromaSubsampling codedSubsampling, int cellPx,
			bool includeReduceScratch)
		{
			std::vector<VpSkeleton::ArenaRequest> reqs;
			if (lumaW <= 0 || lumaH <= 0)
				return reqs;
			const int effCellPx = cellPx > 0 ? cellPx : kCanonicalBlockPx;
			const int cW = ChromaDetail::SubsampledDim(lumaW, SubsampleX(codedSubsampling));
			const int cH = ChromaDetail::SubsampledDim(lumaH, SubsampleY(codedSubsampling));
			const uint32_t ucw = static_cast<uint32_t>((lumaW + effCellPx - 1) / effCellPx);
			const uint32_t uch = static_cast<uint32_t>((lumaH + effCellPx - 1) / effCellPx);
			const uint32_t ucW = static_cast<uint32_t>(cW);
			const uint32_t ucH = static_cast<uint32_t>(cH);

			auto pushReq = [&](uint32_t rw, uint32_t rh, VpSkeleton::TexFormat fmt, uint8_t count)
			{
				VpSkeleton::ArenaRequest r;
				r.scope = kChromaArenaScope;
				r.owner = kChromaArenaOwner;
				r.tier = VpSkeleton::Tier::T1;
				r.shape = VpSkeleton::TexShape{ rw, rh, fmt };
				r.count = count;
				reqs.push_back(r);
			};

			// Coded-grid RG32F (6 native YUV, or 9 when reduction scratch is needed):
			//   core (6): curL, refL[0..2], warpedUv, codedDeltaRaw
			//   optional reduce (3): reducedRec, reducedClean, reducedRef (TD-AUDIT-L2: -47..190 MiB on native YUV!)
			pushReq(ucW, ucH, VpSkeleton::TexFormat::RG32F, includeReduceScratch ? 9u : 6u);
			// Coded-grid RGBA32F (6): curMH, refMH[0..2], bandTmpCb, bandTmpCr
			pushReq(ucW, ucH, VpSkeleton::TexFormat::RGBA32F, 6);
			// Coded-grid R16 (2): refFlags[0..1]
			pushReq(ucW, ucH, VpSkeleton::TexFormat::R16, 2);
			// Cell-grid 3*cw x ch RGBA32F (5): motionGate, cellWeightsCb, cellWeightsCr, cellDiagCb, cellDiagCr
			pushReq(3u * ucw, uch, VpSkeleton::TexFormat::RGBA32F, 5);
			// Cell-grid 3*cw x 3*ch RGBA32F (2): cellStatsCb, cellStatsCr
			pushReq(3u * ucw, 3u * uch, VpSkeleton::TexFormat::RGBA32F, 2);
			// Cell-grid cw x ch RG32F (1): warpDiag
			pushReq(ucw, uch, VpSkeleton::TexFormat::RG32F, 1);
			// Cell-grid cw x ch RGBA32F (3): cellOwnGrain (sumCb2, sumCr2, nAct, 0), cellDiagFlags, guardCell
			pushReq(ucw, uch, VpSkeleton::TexFormat::RGBA32F, 3);
			return reqs;
		}

		std::vector<VpSkeleton::ArenaRequest> BuildUnidentifiedAgnosticArenaRequests(
			int lumaW, int lumaH, int cellPx)
		{
			std::vector<VpSkeleton::ArenaRequest> reqs;
			if (lumaW <= 0 || lumaH <= 0)
				return reqs;
			const int effCellPx = cellPx > 0 ? cellPx : kCanonicalBlockPx;
			const uint32_t ucw = static_cast<uint32_t>((lumaW + effCellPx - 1) / effCellPx);
			const uint32_t uch = static_cast<uint32_t>((lumaH + effCellPx - 1) / effCellPx);

			auto pushReq = [&](uint32_t rw, uint32_t rh, VpSkeleton::TexFormat fmt, uint8_t count)
			{
				VpSkeleton::ArenaRequest r;
				r.scope = kChromaArenaScope;
				r.owner = kChromaArenaOwner;
				r.tier = VpSkeleton::Tier::T1;
				r.shape = VpSkeleton::TexShape{ rw, rh, fmt };
				r.count = count;
				reqs.push_back(r);
			};

			// Deduplicate identical (cW, cH) dims (e.g. lumaW == 1 or lumaH == 1) using max(rgCount) so PlanArena
			// never double-counts mutually exclusive coded-grid pools.
			struct CodedGridSpec { uint32_t w; uint32_t h; uint8_t rgCount; };
			CodedGridSpec specs[3] = {};
			int specCount = 0;
			const ChromaSubsampling kSubs[3] = {
				ChromaSubsampling::Yuv420,
				ChromaSubsampling::Yuv422,
				ChromaSubsampling::Yuv444
			};
			const uint8_t kRgCounts[3] = { 6u, 6u, 9u };
			for (int i = 0; i < 3; ++i)
			{
				const uint32_t rw = static_cast<uint32_t>(ChromaDetail::SubsampledDim(lumaW, SubsampleX(kSubs[i])));
				const uint32_t rh = static_cast<uint32_t>(ChromaDetail::SubsampledDim(lumaH, SubsampleY(kSubs[i])));
				bool merged = false;
				for (int j = 0; j < specCount; ++j)
				{
					if (specs[j].w == rw && specs[j].h == rh)
					{
						if (kRgCounts[i] > specs[j].rgCount)
							specs[j].rgCount = kRgCounts[i];
						merged = true;
						break;
					}
				}
				if (!merged)
					specs[specCount++] = CodedGridSpec{ rw, rh, kRgCounts[i] };
			}

			for (int i = 0; i < specCount; ++i)
			{
				pushReq(specs[i].w, specs[i].h, VpSkeleton::TexFormat::RG32F, specs[i].rgCount);
				pushReq(specs[i].w, specs[i].h, VpSkeleton::TexFormat::RGBA32F, 6u);
				pushReq(specs[i].w, specs[i].h, VpSkeleton::TexFormat::R16, 2u);
			}

			// Single shared cell-grid set (identical across all delivered formats).
			pushReq(3u * ucw, uch, VpSkeleton::TexFormat::RGBA32F, 5u);
			pushReq(3u * ucw, 3u * uch, VpSkeleton::TexFormat::RGBA32F, 2u);
			pushReq(ucw, uch, VpSkeleton::TexFormat::RG32F, 1u);
			pushReq(ucw, uch, VpSkeleton::TexFormat::RGBA32F, 3u);
			return reqs;
		}

		std::vector<VpSkeleton::ArenaRequest> BuildChromaArenaRequestsForConfig(
			int lumaW, int lumaH, ChromaSubsampling codedSubsampling, const Config& cfg,
			bool includeReduceScratch, bool coarseOnly,
			bool allowNorm16L, bool allowNorm16Mh)
		{
			std::vector<VpSkeleton::ArenaRequest> reqs;
			if (lumaW <= 0 || lumaH <= 0)
				return reqs;
			const int effCellPx = cfg.cellPx > 0 ? cfg.cellPx : kCanonicalBlockPx;
			const int cW = ChromaDetail::SubsampledDim(lumaW, SubsampleX(codedSubsampling));
			const int cH = ChromaDetail::SubsampledDim(lumaH, SubsampleY(codedSubsampling));
			const int cHalfW = (cW + 1) / 2;
			const int cHalfH = (cH + 1) / 2;
			const uint32_t ucw = static_cast<uint32_t>((lumaW + effCellPx - 1) / effCellPx);
			const uint32_t uch = static_cast<uint32_t>((lumaH + effCellPx - 1) / effCellPx);
			const uint32_t ucW = static_cast<uint32_t>(cW);
			const uint32_t ucH = static_cast<uint32_t>(cH);
			const uint32_t ucHalfW = static_cast<uint32_t>(cHalfW);
			const uint32_t ucHalfH = static_cast<uint32_t>(cHalfH);

			const bool halfChromaL = (!coarseOnly && cfg.preset == Preset::RealTime && cfg.enableHalfResChromaL);
			const bool norm16L = (!coarseOnly && ShouldUseNorm16Bands(cfg) && allowNorm16L);
			const bool norm16Mh = (norm16L && allowNorm16Mh);
			const VpSkeleton::TexFormat lFmt = norm16L ? VpSkeleton::TexFormat::RG16 : VpSkeleton::TexFormat::RG32F;
			const VpSkeleton::TexFormat mhFmt = norm16Mh ? VpSkeleton::TexFormat::RGBA16 : VpSkeleton::TexFormat::RGBA32F;

			auto pushOrMergeReq = [&](uint32_t rw, uint32_t rh, VpSkeleton::TexFormat fmt, uint8_t count)
			{
				const VpSkeleton::TexShape sh{ rw, rh, fmt };
				for (VpSkeleton::ArenaRequest& ex : reqs)
				{
					if (ex.shape == sh)
					{
						ex.count = static_cast<uint8_t>(ex.count + count);
						return;
					}
				}
				VpSkeleton::ArenaRequest r;
				r.scope = kChromaArenaScope;
				r.owner = kChromaArenaOwner;
				r.tier = VpSkeleton::Tier::T1;
				r.shape = sh;
				r.count = count;
				reqs.push_back(r);
			};

			// Full coded-grid RG32F: warpedUv, codedDeltaRaw (+ optional 3 reduce scratch)
			pushOrMergeReq(ucW, ucH, VpSkeleton::TexFormat::RG32F, includeReduceScratch ? 5u : 2u);
			// Chroma L bands: curL, refL[0..2] (+ halfAreaTmp when halfChromaL)
			if (halfChromaL)
				pushOrMergeReq(ucHalfW, ucHalfH, lFmt, 5u);
			else
				pushOrMergeReq(ucW, ucH, lFmt, 4u);
			// Coded-grid MH (+ bandTmpCb only when !halfChromaL): RGBA16 UNORM when SC-06 norm16 is active, else RGBA32F.
			// F3 Lean Chroma: drop dead bandTmpCb in halfChromaL mode (-15.82 MiB @ 4K 4:2:0!).
			pushOrMergeReq(ucW, ucH, mhFmt, halfChromaL ? 4u : 5u);
			// Coded-grid R16 (2): refFlags[0..1]
			pushOrMergeReq(ucW, ucH, VpSkeleton::TexFormat::R16, 2u);
			// Cell-grid 3*cw x ch RGBA32F (5): motionGate, weightsCb, weightsCr, diagCb, diagCr
			pushOrMergeReq(3u * ucw, uch, VpSkeleton::TexFormat::RGBA32F, 5u);
			// Cell-grid 3*cw x 3*ch RGBA32F (2): statsCb, statsCr
			pushOrMergeReq(3u * ucw, 3u * uch, VpSkeleton::TexFormat::RGBA32F, 2u);
			// Cell-grid cw x ch RG32F (1): warpDiag
			pushOrMergeReq(ucw, uch, VpSkeleton::TexFormat::RG32F, 1u);
			// Cell-grid cw x ch RGBA32F (3): ownGrain, diagFlags, guardCell
			pushOrMergeReq(ucw, uch, VpSkeleton::TexFormat::RGBA32F, 3u);
			return reqs;
		}

	} // namespace ChromaGpuDetail

	void TdV2ChromaGpuEngine::Reset()
	{
		a2eHistoryCb_.Reset();
		a2eHistoryCr_.Reset();
		for (auto& h : a2eHistoryCbPerRef_)
			h.Reset();
		for (auto& h : a2eHistoryCrPerRef_)
			h.Reset();
		hasChromaAnchor_ = false;
		chromaAnchorSourceTex_ = nullptr;
		chromaAnchorSeq_ = 0;
		hasChromaAnchorSeq_ = false;
		chromaAnchorW_ = 0;
		chromaAnchorH_ = 0;
		chromaAnchorAge_ = 0;
		chromaAnchorLumaActive_ = ActiveRect{};
		chElapsedSec_ = 0.0;
		chEbHistSlot_ = 0;
		chEbHistWriteIdx_ = 0;
		chEbGopEpoch_ = 0;
		chEbHistResetPending_ = true;
		chCounterSummarySlot_ = 0;
		chCounterSummaryPrimed_ = false;
		chCounterSummaryHasUnread_ = false;
		chSlotHasVetoCount_[0] = false;
		chSlotHasVetoCount_[1] = false;
		lastSeq_ = 0;
		hasLastSeq_ = false;
	}

	void TdV2ChromaGpuEngine::Release(pl_gpu gpu)
	{
		Reset();
		chromaEarlyHeaderCache_.Clear();
		chromaCoreHeaderCache_.Clear();
		std::vector<float>().swap(scratchMotVecBuf_);
		std::vector<float>().swap(scratchMotMetaBuf_);
		std::vector<float>().swap(scratchFloatBuf_);
		std::vector<float>().swap(scratchDiagBuf_);
		std::vector<float>().swap(scratchGuardBuf_);
		std::vector<float>().swap(scratchWarpBuf_);
		const bool sameGpu = (gpu != nullptr) && (ownerGpu_ == nullptr || ownerGpu_ == gpu);
		if (sameGpu)
		{
			DestroyPrivateScratch(gpu);
			for (pl_tex* t : {
				&inRecUvTex_, &inRecRgbTex_, &inCleanUvTex_, &inRefUvTex_, &chromaAnchorUvTex_,
				&inMotionVecTex_, &inMotionMetaTex_, &inCellPriorTex_, &inFaceMaskTex_, &inFastObjectMaskTex_,
				&outCodedDeltaTex_, &outDelivUvTex_, &outDelivRgbTex_, &outDelivDeltaTex_,
				&outDiagFlagsTex_, &outGuardCellTex_, &outWarpDiagTex_, &chCounterSummaryTex_, &chCounterSummaryAsyncTex_, &ebPriorTex_, &ebPriorRawTex_,
				&chEbHistTex_[0], &chEbHistTex_[1], &ebScratchTex_, &chProjIrTex_, &chRefEnergyTex_, &inLumaCellWeightsTex_, &inLumaCellDiagCTex_,
				&chFocusMapTex_, &inLumaFocusMapTex_, &inP11FocusTex_ })
			{
				if (*t != nullptr)
					pl_tex_destroy(gpu, t);
			}
			paramSsboPool_.Destroy(gpu);
		}
		else
		{
			for (pl_tex* t : {
				&privCurL_, &privRefL_[0], &privRefL_[1], &privRefL_[2], &privHalfAreaTmp_,
				&privWarpedUv_, &privCodedDeltaRaw_, &privReducedRec_, &privReducedClean_, &privReducedRef_,
				&privCurMH_, &privRefMH_[0], &privRefMH_[1], &privRefMH_[2], &privBandTmpCb_,
				&privRefFlags_[0], &privRefFlags_[1],
				&privMotionGate_, &privWeightsCb_, &privWeightsCr_, &privDiagCb_, &privDiagCr_,
				&privStatsCb_, &privStatsCr_, &privOwnGrain_, &privWarpDiag_, &privDiagFlags_, &privGuardCell_,
				&inRecUvTex_, &inRecRgbTex_, &inCleanUvTex_, &inRefUvTex_, &chromaAnchorUvTex_,
				&inMotionVecTex_, &inMotionMetaTex_, &inCellPriorTex_, &inFaceMaskTex_, &inFastObjectMaskTex_,
				&outCodedDeltaTex_, &outDelivUvTex_, &outDelivRgbTex_, &outDelivDeltaTex_,
				&outDiagFlagsTex_, &outGuardCellTex_, &outWarpDiagTex_, &chCounterSummaryTex_, &chCounterSummaryAsyncTex_, &ebPriorTex_, &ebPriorRawTex_,
				&chEbHistTex_[0], &chEbHistTex_[1], &ebScratchTex_, &chProjIrTex_, &chRefEnergyTex_, &inLumaCellWeightsTex_, &inLumaCellDiagCTex_,
				&chFocusMapTex_, &inLumaFocusMapTex_, &inP11FocusTex_ })
			{
				*t = nullptr;
			}
			paramSsboPool_.Forget();
		}
		ownerGpu_ = nullptr;
		renderKeyArmed_ = false;
		armedRenderKey_ = UINT64_MAX;
	}

	uint64_t TdV2ChromaGpuEngine::AllocatedPersistentVramBytes() const
	{
		uint64_t total = 0;
		for (pl_tex t : {
			inRecUvTex_, inRecRgbTex_, inCleanUvTex_, inRefUvTex_, chromaAnchorUvTex_,
			inMotionVecTex_, inMotionMetaTex_, inCellPriorTex_, inFaceMaskTex_, inFastObjectMaskTex_,
			outCodedDeltaTex_, outDelivUvTex_, outDelivRgbTex_, outDelivDeltaTex_,
			outDiagFlagsTex_, outGuardCellTex_, outWarpDiagTex_, chCounterSummaryTex_, chCounterSummaryAsyncTex_, ebPriorTex_, ebPriorRawTex_,
			chEbHistTex_[0], chEbHistTex_[1], ebScratchTex_, chProjIrTex_, chRefEnergyTex_, inLumaCellWeightsTex_, inLumaCellDiagCTex_,
			chFocusMapTex_, inLumaFocusMapTex_, inP11FocusTex_ })
		{
			total += VpSkeleton::TexBytesOf(t);
		}
		return total;
	}

	bool TdV2ChromaGpuEngine::HasReleasableGpuResources() const
	{
		if (AllocatedPersistentVramBytes() > 0u || paramSsboPool_.AnyAllocated())
			return true;
		for (pl_tex t : {
			privCurL_, privRefL_[0], privRefL_[1], privRefL_[2], privHalfAreaTmp_,
			privWarpedUv_, privCodedDeltaRaw_, privReducedRec_, privReducedClean_, privReducedRef_,
			privCurMH_, privRefMH_[0], privRefMH_[1], privRefMH_[2], privBandTmpCb_,
			privRefFlags_[0], privRefFlags_[1],
			privMotionGate_, privWeightsCb_, privWeightsCr_, privDiagCb_, privDiagCr_,
			privStatsCb_, privStatsCr_, privOwnGrain_, privWarpDiag_, privDiagFlags_, privGuardCell_ })
		{
			if (t != nullptr)
				return true;
		}
		return false;
	}

	uint64_t TdV2ChromaGpuEngine::EstimatedPersistentVramBytes(
		int lumaW, int lumaH, ChromaSubsampling codedSubsampling, DeliveredChromaFormat deliveredFormat,
		const Config& cfg,
		bool includeCpuStaging,
		bool includeDiagnosticReadback,
		ChromaGridStatus gridStatus,
		bool includeFastObjectMask)
	{
		if (lumaW <= 0 || lumaH <= 0)
			return 0;
		const int effCellPx = cfg.cellPx > 0 ? cfg.cellPx : kCanonicalBlockPx;
		const ChromaSubsampling delivSub = DeliveredSubsampling(deliveredFormat);
		const bool coarseOnly = (gridStatus == ChromaGridStatus::Unidentified);
		const ChromaSubsampling effCodedSub = coarseOnly ? delivSub : codedSubsampling;
		const uint64_t cW = static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaW, SubsampleX(effCodedSub)));
		const uint64_t cH = static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaH, SubsampleY(effCodedSub)));
		const uint64_t dW = static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaW, SubsampleX(delivSub)));
		const uint64_t dH = static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaH, SubsampleY(delivSub)));
		const uint64_t cw = static_cast<uint64_t>((lumaW + effCellPx - 1) / effCellPx);
		const uint64_t ch = static_cast<uint64_t>((lumaH + effCellPx - 1) / effCellPx);
		const uint64_t cPx = cW * cH;
		const uint64_t dPx = dW * dH;
		const uint64_t cells = cw * ch;

		const uint64_t bR32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::R32F);
		const uint64_t bRG32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RG32F);
		const uint64_t bRGBA32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RGBA32F);

		uint64_t total = 0;
		const bool leanSkipC2 = (!coarseOnly && cfg.chromaReuseLumaWeights && cfg.enableLeanChromaLumaReuse);
		if (!leanSkipC2)
		{
			const uint64_t ebRefMul = cfg.enableAsymmetricBlindC ? static_cast<uint64_t>(kMaxGpuEbRoles) : 1u;
			total += (6u * ebRefMul * 2u) * bRGBA32;                // ebPriorTex_
			total += (3u * cw * 2u * ebRefMul * ch) * bRGBA32;      // ebScratchTex_
			total += (2u * cw * 2u * ch) * bRGBA32;                 // chProjIrTex_
			total += (2u * cw * 4u * ch) * bRGBA32;                 // chRefEnergyTex_ (Pass 4 H4 Parseval deficit + PROD-07 allValid rows)
			if (!includeDiagnosticReadback && cfg.preset == Preset::RealTime)
			{
				total += (6u * ebRefMul * 2u) * bRGBA32;            // ebPriorRawTex_
				total += (2u * 32u * 12u * ebRefMul) * bRGBA32;     // chEbHistTex_[0..1]
			}
		}
		if (cfg.enableDpbDetailBankV2 && cfg.enableAnchoredCarry)
			total += cPx * bRG32;                        // chromaAnchorUvTex_
		if (cfg.enableFocusMapBokehGate)
			total += cells * bRGBA32;                    // chFocusMapTex_ (cw x ch RGBA32F)
		if (includeDiagnosticReadback)
			total += cells * (bRG32 + 2u * bRGBA32);     // outWarpDiagTex_, outDiagFlagsTex_, outGuardCellTex_
		if (includeDiagnosticReadback || cfg.enableGpuCounterSummary)
			total += ((cfg.enableGpuCounterSummary && cfg.preset == Preset::RealTime) ? 2ull : 1ull) * static_cast<uint64_t>(kChCounterTexW) * bRGBA32; // chCounterSummaryTex_ (texel 2 = P-TD2 D1 veto count)
		if (includeCpuStaging)
		{
			const bool isRgb = (deliveredFormat == DeliveredChromaFormat::Rgb444);
			total += (3u * cells) * (2u * bRGBA32);      // inMotionVecTex_, inMotionMetaTex_
			total += cells * (bRGBA32 + bR32);           // inCellPriorTex_, inFaceMaskTex_
			if (cfg.enableFocusMapBokehGate)
				total += cells * (bRGBA32 + bR32);       // inLumaFocusMapTex_, inP11FocusTex_
			if (includeFastObjectMask)
				total += cells * bR32;                   // inFastObjectMaskTex_ (B3: lazily allocated)
			total += dPx * (isRgb ? bRGBA32 : bRG32);    // inRecRgbTex_ or inRecUvTex_
			total += dPx * bRG32;                        // inCleanUvTex_
			total += cPx * bRG32;                        // outCodedDeltaTex_
			total += dPx * (bRGBA32 + bRG32);            // outDelivUvTex_/outDelivRgbTex_, outDelivDeltaTex_
			if (cfg.chromaReuseLumaWeights)
			{
				total += (3u * cells) * bRGBA32;         // inLumaCellWeightsTex_
				if (cfg.enableLeanChromaLumaReuse)
					total += (3u * cells) * bRGBA32;     // inLumaCellDiagCTex_
			}
		}
		return total;
	}

	std::vector<VpSkeleton::ArenaRequest> TdV2ChromaGpuEngine::ArenaRequests(
		pl_gpu gpu, int lumaW, int lumaH, ChromaSubsampling codedSubsampling, int cellPx,
		ChromaGridStatus gridStatus)
	{
		if (!gpu || lumaW <= 0 || lumaH <= 0)
			return {};
		if (!VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F))
		{
			return {};
		}
		// OPUS-M1: When gridStatus == Unidentified and deliveredFormat is unspecified, emit the deduplicated union of
		// {Yuv420, Yuv422, Yuv444/Rgb444} coded-grid shapes (ScratchArena::Acquire matches TexShape by exact equality)
		// so arena-backed Unidentified frames of ANY delivered format never hit GpuScratchShortage.
		if (gridStatus == ChromaGridStatus::Unidentified)
			return ChromaGpuDetail::BuildUnidentifiedAgnosticArenaRequests(lumaW, lumaH, cellPx);
		return ChromaGpuDetail::BuildChromaArenaRequests(lumaW, lumaH, codedSubsampling, cellPx, true);
	}

	std::vector<VpSkeleton::ArenaRequest> TdV2ChromaGpuEngine::ArenaRequests(
		pl_gpu gpu, int lumaW, int lumaH, ChromaSubsampling codedSubsampling,
		DeliveredChromaFormat deliveredFormat, int cellPx,
		ChromaGridStatus gridStatus)
	{
		if (!gpu || lumaW <= 0 || lumaH <= 0)
			return {};
		if (!VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F))
		{
			return {};
		}
		const ChromaSubsampling delivSub = DeliveredSubsampling(deliveredFormat);
		const ChromaSubsampling effCodedSub =
			(gridStatus == ChromaGridStatus::Unidentified) ? delivSub : codedSubsampling;
		const bool needReduce = (deliveredFormat == DeliveredChromaFormat::Rgb444) || (effCodedSub != delivSub);
		return ChromaGpuDetail::BuildChromaArenaRequests(lumaW, lumaH, effCodedSub, cellPx, needReduce);
	}

	uint64_t TdV2ChromaGpuEngine::EstimatedScratchVramBytes(
		int lumaW, int lumaH, ChromaSubsampling codedSubsampling, int cellPx,
		ChromaGridStatus gridStatus)
	{
		const std::vector<VpSkeleton::ArenaRequest> reqs =
			(gridStatus == ChromaGridStatus::Unidentified)
				? ChromaGpuDetail::BuildUnidentifiedAgnosticArenaRequests(lumaW, lumaH, cellPx)
				: ChromaGpuDetail::BuildChromaArenaRequests(lumaW, lumaH, codedSubsampling, cellPx, true);
		uint64_t total = 0;
		for (const VpSkeleton::ArenaRequest& r : reqs)
			total += VpSkeleton::ShapeBytes(r.shape) * static_cast<uint64_t>(r.count);
		return total;
	}

	uint64_t TdV2ChromaGpuEngine::EstimatedScratchVramBytesFor(
		int lumaW, int lumaH, ChromaSubsampling codedSubsampling,
		DeliveredChromaFormat deliveredFormat, int cellPx,
		ChromaGridStatus gridStatus)
	{
		const ChromaSubsampling delivSub = DeliveredSubsampling(deliveredFormat);
		const ChromaSubsampling effCodedSub =
			(gridStatus == ChromaGridStatus::Unidentified) ? delivSub : codedSubsampling;
		const bool needReduce = (deliveredFormat == DeliveredChromaFormat::Rgb444) || (effCodedSub != delivSub);
		uint64_t total = 0;
		for (const VpSkeleton::ArenaRequest& r : ChromaGpuDetail::BuildChromaArenaRequests(lumaW, lumaH, effCodedSub, cellPx, needReduce))
			total += VpSkeleton::ShapeBytes(r.shape) * static_cast<uint64_t>(r.count);
		return total;
	}

	std::vector<VpSkeleton::ArenaRequest> TdV2ChromaGpuEngine::ArenaRequestsForConfig(
		pl_gpu gpu, int lumaW, int lumaH, ChromaSubsampling codedSubsampling,
		DeliveredChromaFormat deliveredFormat, const Config& cfg,
		ChromaGridStatus gridStatus)
	{
		if (!gpu || lumaW <= 0 || lumaH <= 0)
			return {};
		if (!VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F))
			return {};
		const ChromaSubsampling delivSub = DeliveredSubsampling(deliveredFormat);
		const bool coarseOnly = (gridStatus == ChromaGridStatus::Unidentified);
		const ChromaSubsampling effCodedSub = coarseOnly ? delivSub : codedSubsampling;
		const bool needReduce = (deliveredFormat == DeliveredChromaFormat::Rgb444) || (effCodedSub != delivSub);
		const bool allowNorm16L = (VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16) != nullptr);
		const bool allowNorm16Mh = allowNorm16L && (VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA16) != nullptr);
		return ChromaGpuDetail::BuildChromaArenaRequestsForConfig(
			lumaW, lumaH, effCodedSub, cfg, needReduce, coarseOnly, allowNorm16L, allowNorm16Mh);
	}

	uint64_t TdV2ChromaGpuEngine::EstimatedScratchVramBytesForConfig(
		int lumaW, int lumaH, ChromaSubsampling codedSubsampling,
		DeliveredChromaFormat deliveredFormat, const Config& cfg,
		ChromaGridStatus gridStatus)
	{
		const ChromaSubsampling delivSub = DeliveredSubsampling(deliveredFormat);
		const bool coarseOnly = (gridStatus == ChromaGridStatus::Unidentified);
		const ChromaSubsampling effCodedSub = coarseOnly ? delivSub : codedSubsampling;
		const bool needReduce = (deliveredFormat == DeliveredChromaFormat::Rgb444) || (effCodedSub != delivSub);
		uint64_t total = 0;
		for (const VpSkeleton::ArenaRequest& r : ChromaGpuDetail::BuildChromaArenaRequestsForConfig(
			lumaW, lumaH, effCodedSub, cfg, needReduce, coarseOnly))
		{
			total += VpSkeleton::ShapeBytes(r.shape) * static_cast<uint64_t>(r.count);
		}
		return total;
	}

	ChromaGpuProcessResult TdV2ChromaGpuEngine::ProcessChromaPlanes(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const ChromaProcessInput& in,
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
		StandInRegistry* standIns)
	{
		ChromaGpuProcessResult res;
		const bool isRgb = (in.deliveredFormat == DeliveredChromaFormat::Rgb444);
		if (isRgb)
		{
			res.outputR = in.receivedR;
			res.outputG = in.receivedG;
			res.outputB = in.receivedB;
		}
		else
		{
			res.outputCb = in.receivedCb;
			res.outputCr = in.receivedCr;
		}

		if (gpu != nullptr && ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);

		if (!cfg_.IsEnabled())
		{
			res.succeeded = true;
			return res;
		}

		auto failRes = [&](const std::string& msg, StandInKind kind) -> ChromaGpuProcessResult
		{
			lastError_ = msg;
			res.lastError = msg;
			res.succeeded = false;
			++failures_;
			if (standIns != nullptr) standIns->Engage(kind, msg.c_str());
			return res;
		};

		if (!gpu || !dispatch || in.lumaW <= 0 || in.lumaH <= 0)
			return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes invalid args", StandInKind::GpuDispatchFailed);
		if (ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);
		ownerGpu_ = gpu;

		const ChromaSubsampling delivSub = DeliveredSubsampling(in.deliveredFormat);
		const ChromaSubsampling effCodedSub = (in.gridStatus == ChromaGridStatus::Unidentified) ? delivSub : in.codedSubsampling;
		const int dW = ChromaDetail::SubsampledDim(in.lumaW, SubsampleX(delivSub));
		const int dH = ChromaDetail::SubsampledDim(in.lumaH, SubsampleY(delivSub));
		const int cW = ChromaDetail::SubsampledDim(in.lumaW, SubsampleX(effCodedSub));
		const int cH = ChromaDetail::SubsampledDim(in.lumaH, SubsampleY(effCodedSub));

		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (!fmtRG32 || !fmtRGBA32)
			return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes FP32 formats unsupported", StandInKind::GpuDispatchFailed);

		auto uploadUvPair = [&](pl_tex& tex, const TdV2Plane& cb, const TdV2Plane& cr) -> bool
		{
			if (cb.Empty() || cr.Empty() || cb.w != cr.w || cb.h != cr.h)
				return false;
			if (!Detail::EnsureTex(gpu, tex, cb.w, cb.h, fmtRG32, true, false, true, false))
				return false;
			std::vector<float> buf(cb.v.size() * 2u, 0.0f);
			for (size_t i = 0; i < cb.v.size(); ++i)
			{
				buf[i * 2u + 0u] = static_cast<float>(cb.v[i]);
				buf[i * 2u + 1u] = static_cast<float>(cr.v[i]);
			}
			return Detail::UploadFloats(gpu, tex, buf.data());
		};

		ChromaGpuInput gIn{};
		gIn.seq = in.seq;
		gIn.lumaW = in.lumaW;
		gIn.lumaH = in.lumaH;
		gIn.deliveredFormat = in.deliveredFormat;
		gIn.codedSubsampling = in.codedSubsampling;
		gIn.gridStatus = in.gridStatus;
		gIn.siting = in.siting;
		gIn.matrix = in.matrix;
		gIn.activeRect = in.activeRect;
		gIn.hasCleanSplit = in.hasCleanSplit;
		gIn.retainedGrainVarCb = in.retainedGrainVarCb;
		gIn.retainedGrainVarCr = in.retainedGrainVarCr;
		gIn.cellStepScale = in.cellStepScale;
		gIn.explicitFocusChangeCells = in.explicitFocusChangeCells;
		gIn.explicitDefocusedCells = in.explicitDefocusedCells;
		gIn.p11FocusConfidence = in.p11FocusConfidence;
		gIn.lumaFocusChangeCells = in.lumaFocusChangeCells;
		gIn.lumaBokehFocusConf = in.lumaBokehFocusConf;
		gIn.faceMask = in.faceMask;
		gIn.fastObjectMask = in.fastObjectMask;
		gIn.hasAnchorMotion = in.hasAnchorReadMotion;
		gIn.anchorLumaMotion = in.hasAnchorReadMotion ? &in.anchorReadMotion : nullptr;
		gIn.anchorFrameSpan = in.anchorFrameSpan;
		gIn.hasStepPrior = in.hasStepPrior;
		gIn.transformIdentified8x8 = in.transformIdentified8x8;
		gIn.estimatedStepDelta = in.estimatedStepDelta;
		gIn.deadZonePhi = in.deadZonePhi;
		gIn.zeroCoeffFraction = in.zeroCoeffFraction;
		gIn.isCutOrSpanInvalid = in.isCutOrSpanInvalid;
		gIn.fadeKeep = in.fadeKeep;
		gIn.isFlash = in.isFlash;
		gIn.isResync = in.isResync;
		gIn.isPulldownRepeat = in.isPulldownRepeat;
		gIn.isAnchorFrame = in.isAnchorFrame;
		gIn.psdShape = in.psdShape;
		gIn.lumaRefRoles = in.lumaRefRoles;
		gIn.lumaActiveRefCount = in.lumaActiveRefCount;
		gIn.frameRole = in.frameRole;

		// RED-BUG-6 + PROD-15: Keep persistent luma weight/diagC staging strictly aligned with EstimatedPersistentVramBytes!
		if (!cfg_.chromaReuseLumaWeights && inLumaCellWeightsTex_ != nullptr)
			pl_tex_destroy(gpu, &inLumaCellWeightsTex_);
		if ((!cfg_.chromaReuseLumaWeights || !cfg_.enableLeanChromaLumaReuse) && inLumaCellDiagCTex_ != nullptr)
			pl_tex_destroy(gpu, &inLumaCellDiagCTex_);
		if (cfg_.chromaReuseLumaWeights && in.lumaCellWeights != nullptr)
		{
			const int cellPxUpload = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
			const int uCw = (in.lumaW + cellPxUpload - 1) / cellPxUpload;
			const int uCh = (in.lumaH + cellPxUpload - 1) / cellPxUpload;
			const size_t nCells = static_cast<size_t>(uCw) * static_cast<size_t>(uCh);
			if (uCw > 0 && uCh > 0)
			{
				if (!Detail::EnsureTex(gpu, inLumaCellWeightsTex_, 3 * uCw, uCh, fmtRGBA32, true, false, true, false))
					return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes lumaCellWeights alloc failed", StandInKind::GpuDispatchFailed);
				scratchFloatBuf_.assign(static_cast<size_t>(3 * uCw) * static_cast<size_t>(uCh) * 4u, 0.0f);
				for (int b = 0; b < 3; ++b)
				{
					for (int k = 0; k < 3 && k < kMaxBlendRefs; ++k)
					{
						const auto& srcW = (*in.lumaCellWeights)[b][k];
						if (srcW.size() != nCells)
							continue;
						for (int cy = 0; cy < uCh; ++cy)
						{
							for (int cx = 0; cx < uCw; ++cx)
							{
								const size_t srcIdx = static_cast<size_t>(cy) * uCw + cx;
								const size_t dst = static_cast<size_t>(cy) * (3 * uCw) + static_cast<size_t>(b * uCw + cx);
								scratchFloatBuf_[dst * 4u + static_cast<size_t>(k)] = static_cast<float>(srcW[srcIdx]);
							}
						}
					}
				}
				if (!Detail::UploadFloats(gpu, inLumaCellWeightsTex_, scratchFloatBuf_.data()))
					return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes lumaCellWeights upload failed", StandInKind::GpuDispatchFailed);
				gIn.lumaCellWeightsTex = inLumaCellWeightsTex_;
			}
		}
		if (cfg_.chromaReuseLumaWeights && cfg_.enableLeanChromaLumaReuse &&
		    in.lumaCellWeights != nullptr && in.lumaCellDiagC != nullptr)
		{
			const int cellPxUpload = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
			const int uCw = (in.lumaW + cellPxUpload - 1) / cellPxUpload;
			const int uCh = (in.lumaH + cellPxUpload - 1) / cellPxUpload;
			const size_t nCells = static_cast<size_t>(uCw) * static_cast<size_t>(uCh);
			if (uCw > 0 && uCh > 0)
			{
				if (!Detail::EnsureTex(gpu, inLumaCellDiagCTex_, 3 * uCw, uCh, fmtRGBA32, true, false, true, false))
					return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes lumaCellDiagC alloc failed", StandInKind::GpuDispatchFailed);
				scratchFloatBuf_.assign(static_cast<size_t>(3 * uCw) * static_cast<size_t>(uCh) * 4u, 0.0f);
				for (int b = 0; b < 3; ++b)
				{
					for (int k = 0; k < 3 && k < kMaxBlendRefs; ++k)
					{
						const auto& srcD = (*in.lumaCellDiagC)[b][k];
						if (srcD.size() != nCells)
							continue;
						for (int cy = 0; cy < uCh; ++cy)
						{
							for (int cx = 0; cx < uCw; ++cx)
							{
								const size_t srcIdx = static_cast<size_t>(cy) * uCw + cx;
								const size_t dst = static_cast<size_t>(cy) * (3 * uCw) + static_cast<size_t>(b * uCw + cx);
								scratchFloatBuf_[dst * 4u + static_cast<size_t>(k)] = static_cast<float>(srcD[srcIdx]);
							}
						}
					}
				}
				if (!Detail::UploadFloats(gpu, inLumaCellDiagCTex_, scratchFloatBuf_.data()))
					return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes lumaCellDiagC upload failed", StandInKind::GpuDispatchFailed);
				gIn.lumaCellDiagCTex = inLumaCellDiagCTex_;
			}
		}

		if (isRgb)
		{
			if (in.receivedR.w != dW || in.receivedR.h != dH || in.receivedG.w != dW || in.receivedG.h != dH || in.receivedB.w != dW || in.receivedB.h != dH)
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes RGB dimension mismatch", StandInKind::GpuDispatchFailed);
			if (!Detail::EnsureTex(gpu, inRecRgbTex_, dW, dH, fmtRGBA32, true, false, true, false))
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes RGB alloc failed", StandInKind::GpuDispatchFailed);
			std::vector<float> buf(in.receivedR.v.size() * 4u, 0.0f);
			for (size_t i = 0; i < in.receivedR.v.size(); ++i)
			{
				buf[i * 4u + 0u] = static_cast<float>(in.receivedR.v[i]);
				buf[i * 4u + 1u] = static_cast<float>(in.receivedG.v[i]);
				buf[i * 4u + 2u] = static_cast<float>(in.receivedB.v[i]);
			}
			if (!Detail::UploadFloats(gpu, inRecRgbTex_, buf.data()))
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes RGB upload failed", StandInKind::GpuDispatchFailed);
			gIn.receivedTex = inRecRgbTex_;
		}
		else
		{
			if (in.receivedCb.w != dW || in.receivedCb.h != dH || in.receivedCr.w != dW || in.receivedCr.h != dH)
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes YUV dimension mismatch", StandInKind::GpuDispatchFailed);
			if (!uploadUvPair(inRecUvTex_, in.receivedCb, in.receivedCr))
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes YUV upload failed", StandInKind::GpuDispatchFailed);
			gIn.receivedTex = inRecUvTex_;
		}

		if (in.hasCleanSplit && !in.cleanCb.Empty() && !in.cleanCr.Empty())
		{
			if (!uploadUvPair(inCleanUvTex_, in.cleanCb, in.cleanCr))
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes clean upload failed", StandInKind::GpuDispatchFailed);
			gIn.cleanUvTex = inCleanUvTex_;
		}

		pl_tex tmpPrevTex = nullptr;
		pl_tex tmpNextTex = nullptr;
		auto cleanupTempRefs = [&]()
		{
			if (tmpPrevTex) pl_tex_destroy(gpu, &tmpPrevTex);
			if (tmpNextTex) pl_tex_destroy(gpu, &tmpNextTex);
		};

		if (in.prevPeak.cleanCb != nullptr && in.prevPeak.cleanCr != nullptr)
		{
			if (!uploadUvPair(tmpPrevTex, *in.prevPeak.cleanCb, *in.prevPeak.cleanCr))
			{
				cleanupTempRefs();
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes prevPeak upload failed", StandInKind::GpuDispatchFailed);
			}
			gIn.prevPeak.cleanUvTex = tmpPrevTex;
			gIn.prevPeak.lumaMotion = in.prevPeak.lumaMotion;
			gIn.prevPeak.isExactCopyOfCurrent = in.prevPeak.isExactCopyOfCurrent;
			gIn.prevPeak.cameraHomography = in.prevPeak.ResolvedCameraHomography();
			gIn.prevPeak.hasCameraHomography = in.prevPeak.HasCameraHomography();
			gIn.prevPeak.frameSpan = in.prevPeak.frameSpan;
		}
		if (in.nextPeak.cleanCb != nullptr && in.nextPeak.cleanCr != nullptr)
		{
			if (!uploadUvPair(tmpNextTex, *in.nextPeak.cleanCb, *in.nextPeak.cleanCr))
			{
				cleanupTempRefs();
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes nextPeak upload failed", StandInKind::GpuDispatchFailed);
			}
			gIn.nextPeak.cleanUvTex = tmpNextTex;
			gIn.nextPeak.lumaMotion = in.nextPeak.lumaMotion;
			gIn.nextPeak.isExactCopyOfCurrent = in.nextPeak.isExactCopyOfCurrent;
			gIn.nextPeak.cameraHomography = in.nextPeak.ResolvedCameraHomography();
			gIn.nextPeak.hasCameraHomography = in.nextPeak.HasCameraHomography();
			gIn.nextPeak.frameSpan = in.nextPeak.frameSpan;
		}

		if (!Detail::EnsureTex(gpu, outCodedDeltaTex_, cW, cH, fmtRG32, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outDelivDeltaTex_, dW, dH, fmtRG32, true, true, false, true))
		{
			cleanupTempRefs();
			return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes output alloc failed", StandInKind::GpuDispatchFailed);
		}
		if (!isRgb && !Detail::EnsureTex(gpu, outDelivUvTex_, dW, dH, fmtRGBA32, true, true, false, true))
		{
			cleanupTempRefs();
			return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes outUv alloc failed", StandInKind::GpuDispatchFailed);
		}
		if (isRgb && !Detail::EnsureTex(gpu, outDelivRgbTex_, dW, dH, fmtRGBA32, true, true, false, true))
		{
			cleanupTempRefs();
			return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes outRgb alloc failed", StandInKind::GpuDispatchFailed);
		}

		ChromaGpuOutput gOut{};
		gOut.outCodedDeltaTex = outCodedDeltaTex_;
		gOut.outDeliveredUvTex = (!isRgb && cfg_.ModifiesPixels()) ? outDelivUvTex_ : nullptr;
		gOut.outDeliveredRgbTex = (isRgb && cfg_.ModifiesPixels()) ? outDelivRgbTex_ : nullptr;
		gOut.outDeliveredDeltaTex = cfg_.ModifiesPixels() ? outDelivDeltaTex_ : nullptr;
		gOut.readbackCellDiagnostics = true;

		const bool ok = ProcessChromaGpu(gpu, dispatch, gIn, gOut, arena, standIns);
		cleanupTempRefs();

		res.cellsW = gOut.cellsW;
		res.cellsH = gOut.cellsH;
		res.codedW = gOut.codedW;
		res.codedH = gOut.codedH;
		res.activeRefCount = gOut.activeRefCount;
		res.dispatchCount = gOut.dispatchCount;
		res.guardViolationCells = gOut.guardViolationCells;
		res.guardUnreachableCells = gOut.guardUnreachableCells;
		res.anchorHeldOutVetoCells = gOut.anchorHeldOutVetoCells;
		res.focusVetoCells = gOut.focusVetoCells;
		res.faceMaskedCells = gOut.faceMaskedCells;
		res.nonFiniteCells = gOut.nonFiniteCells;
		res.a2InvalidCells = gOut.a2InvalidCells;
		res.singularCells = gOut.singularCells;
		res.singleRefA2Cells = gOut.singleRefA2Cells;
		res.motionStandInRefs = gOut.motionStandInRefs;
		res.borderBilinearPixels = gOut.borderBilinearPixels;
		res.coarseBandOnly = gOut.coarseBandOnly;
		res.usedHalfResChromaL = gOut.usedHalfResChromaL;
		res.usedNorm16ChromaL = gOut.usedNorm16ChromaL;
		res.usedNorm16ChromaMH = gOut.usedNorm16ChromaMH;
		res.usedLeanLumaReuse = gOut.usedLeanLumaReuse;
		res.reusedLumaMotionGate = gOut.reusedLumaMotionGate;
		res.reusedLumaFocusMap = gOut.reusedLumaFocusMap;
		res.anchorReset = gOut.anchorReset;
		res.flashAbstained = gOut.flashAbstained;
		res.resyncReset = gOut.resyncReset;
		res.fadeFrozenAnchor = gOut.fadeFrozenAnchor;
		res.pulldownRepeatSkipped = gOut.pulldownRepeatSkipped;
		res.realTimeLmOnlyActive = gOut.realTimeLmOnlyActive;
		res.noSplitCarrySkips = gOut.noSplitCarrySkips;
		res.noSplitFineBandUntouched = gOut.noSplitFineBandUntouched;
		res.fastObjectMaskedCells = gOut.fastObjectMaskedCells;
		res.scratchShort = gOut.scratchShort;
		res.lastError = gOut.lastError;
		if (!ok)
		{
			res.succeeded = false;
			return res;
		}

		std::vector<float> cdBuf(static_cast<size_t>(cW) * static_cast<size_t>(cH) * 2u, 0.0f);
		if (!Detail::DownloadFloats(gpu, outCodedDeltaTex_, cdBuf.data()))
			return failRes("TdV2ChromaGpuEngine codedDelta download failed", StandInKind::GpuDispatchFailed);
		res.codedDeltaCb = TdV2Plane(cW, cH, 0.0);
		res.codedDeltaCr = TdV2Plane(cW, cH, 0.0);
		for (size_t i = 0; i < res.codedDeltaCb.v.size(); ++i)
		{
			res.codedDeltaCb.v[i] = static_cast<double>(cdBuf[i * 2u + 0u]);
			res.codedDeltaCr.v[i] = static_cast<double>(cdBuf[i * 2u + 1u]);
		}

		if (cfg_.ModifiesPixels())
		{
			std::vector<float> ddBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 2u, 0.0f);
			if (!Detail::DownloadFloats(gpu, outDelivDeltaTex_, ddBuf.data()))
				return failRes("TdV2ChromaGpuEngine deliveredDelta download failed", StandInKind::GpuDispatchFailed);
			res.deliveredDeltaCb = TdV2Plane(dW, dH, 0.0);
			res.deliveredDeltaCr = TdV2Plane(dW, dH, 0.0);
			for (size_t i = 0; i < res.deliveredDeltaCb.v.size(); ++i)
			{
				res.deliveredDeltaCb.v[i] = static_cast<double>(ddBuf[i * 2u + 0u]);
				res.deliveredDeltaCr.v[i] = static_cast<double>(ddBuf[i * 2u + 1u]);
			}

			std::vector<float> outBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 4u, 0.0f);
			if (!isRgb)
			{
				if (!Detail::DownloadFloats(gpu, outDelivUvTex_, outBuf.data()))
					return failRes("TdV2ChromaGpuEngine outUv download failed", StandInKind::GpuDispatchFailed);
				res.outputCb = TdV2Plane(dW, dH, 0.0);
				res.outputCr = TdV2Plane(dW, dH, 0.0);
				for (size_t i = 0; i < res.outputCb.v.size(); ++i)
				{
					// Preserve bit-exact double passthrough when GPU delivered delta is strictly 0.0f (face/focus/zero-conf parity).
					res.outputCb.v[i] = (ddBuf[i * 2u + 0u] == 0.0f && std::isfinite(in.receivedCb.v[i])) ? in.receivedCb.v[i] : static_cast<double>(outBuf[i * 4u + 0u]);
					res.outputCr.v[i] = (ddBuf[i * 2u + 1u] == 0.0f && std::isfinite(in.receivedCr.v[i])) ? in.receivedCr.v[i] : static_cast<double>(outBuf[i * 4u + 1u]);
				}
			}
			else
			{
				if (!Detail::DownloadFloats(gpu, outDelivRgbTex_, outBuf.data()))
					return failRes("TdV2ChromaGpuEngine outRgb download failed", StandInKind::GpuDispatchFailed);
				res.outputR = TdV2Plane(dW, dH, 0.0);
				res.outputG = TdV2Plane(dW, dH, 0.0);
				res.outputB = TdV2Plane(dW, dH, 0.0);
				for (size_t i = 0; i < res.outputR.v.size(); ++i)
				{
					const bool zeroD = (ddBuf[i * 2u + 0u] == 0.0f && ddBuf[i * 2u + 1u] == 0.0f) &&
					                   std::isfinite(in.receivedR.v[i]) && std::isfinite(in.receivedG.v[i]) && std::isfinite(in.receivedB.v[i]);
					res.outputR.v[i] = zeroD ? in.receivedR.v[i] : static_cast<double>(outBuf[i * 4u + 0u]);
					res.outputG.v[i] = zeroD ? in.receivedG.v[i] : static_cast<double>(outBuf[i * 4u + 1u]);
					res.outputB.v[i] = zeroD ? in.receivedB.v[i] : static_cast<double>(outBuf[i * 4u + 2u]);
				}
			}
		}
		else
		{
			res.deliveredDeltaCb = TdV2Plane(dW, dH, 0.0);
			res.deliveredDeltaCr = TdV2Plane(dW, dH, 0.0);
		}

		res.succeeded = true;
		return res;
	}

	bool TdV2ChromaGpuEngine::EnsurePrivateScratch(pl_gpu gpu, int cW, int cH, int lTexW, int lTexH, int cw, int ch,
	                          pl_fmt fmtR16, pl_fmt fmtChromaL, pl_fmt fmtRG32, pl_fmt fmtChromaMH, pl_fmt fmtRGBA32,
	                          bool needReduceRec, bool needReduceClean, bool needReduceRef,
	                          bool needHalfArea, bool needBandTmp, ChromaScratchSet& out)
	{
		bool ok = Detail::EnsureTex(gpu, privCurL_, lTexW, lTexH, fmtChromaL, true, true, false, false) &&
		          (!needHalfArea || Detail::EnsureTex(gpu, privHalfAreaTmp_, lTexW, lTexH, fmtChromaL, true, true, false, false)) &&
		          Detail::EnsureTex(gpu, privWarpedUv_, cW, cH, fmtRG32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privCodedDeltaRaw_, cW, cH, fmtRG32, true, true, false, false) &&
		          (!needReduceRec || Detail::EnsureTex(gpu, privReducedRec_, cW, cH, fmtRG32, true, true, false, false)) &&
		          (!needReduceClean || Detail::EnsureTex(gpu, privReducedClean_, cW, cH, fmtRG32, true, true, false, false)) &&
		          (!needReduceRef || Detail::EnsureTex(gpu, privReducedRef_, cW, cH, fmtRG32, true, true, false, false)) &&
		          Detail::EnsureTex(gpu, privCurMH_, cW, cH, fmtChromaMH, true, true, false, false) &&
		          (!needBandTmp || Detail::EnsureTex(gpu, privBandTmpCb_, cW, cH, fmtChromaMH, true, true, false, false)) &&
		          Detail::EnsureTex(gpu, privRefFlags_[0], cW, cH, fmtR16, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privRefFlags_[1], cW, cH, fmtR16, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privMotionGate_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privWeightsCb_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privWeightsCr_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privDiagCb_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privDiagCr_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privStatsCb_, 3 * cw, 3 * ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privStatsCr_, 3 * cw, 3 * ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privOwnGrain_, cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privWarpDiag_, cw, ch, fmtRG32, true, true, false, true) &&
		          Detail::EnsureTex(gpu, privDiagFlags_, cw, ch, fmtRGBA32, true, true, false, true) &&
		          Detail::EnsureTex(gpu, privGuardCell_, cw, ch, fmtRGBA32, true, true, false, true);
		for (int i = 0; i < kMaxChromaGpuRefs && ok; ++i)
		{
			ok = Detail::EnsureTex(gpu, privRefL_[i], lTexW, lTexH, fmtChromaL, true, true, false, false) &&
			     Detail::EnsureTex(gpu, privRefMH_[i], cW, cH, fmtChromaMH, true, true, false, false);
		}
		if (!ok) return false;
		out.curL = privCurL_;
		out.halfAreaTmp = needHalfArea ? privHalfAreaTmp_ : nullptr;
		out.warpedUv = privWarpedUv_;
		out.codedDeltaRaw = privCodedDeltaRaw_;
		out.reducedRec = needReduceRec ? privReducedRec_ : nullptr;
		out.reducedClean = needReduceClean ? privReducedClean_ : nullptr;
		out.reducedRef = needReduceRef ? privReducedRef_ : nullptr;
		out.curMH = privCurMH_;
		out.bandTmpCb = needBandTmp ? privBandTmpCb_ : nullptr;
		out.refFlags[0] = privRefFlags_[0];
		out.refFlags[1] = privRefFlags_[1];
		out.motionGate = privMotionGate_;
		out.weightsCb = privWeightsCb_;
		out.weightsCr = privWeightsCr_;
		out.diagCb = privDiagCb_;
		out.diagCr = privDiagCr_;
		out.statsCb = privStatsCb_;
		out.statsCr = privStatsCr_;
		out.ownGrain = privOwnGrain_;
		out.warpDiag = privWarpDiag_;
		out.diagFlags = privDiagFlags_;
		out.guardCell = privGuardCell_;
		for (int i = 0; i < kMaxChromaGpuRefs; ++i)
		{
			out.refL[i] = privRefL_[i];
			out.refMH[i] = privRefMH_[i];
		}
		return true;
	}

	void TdV2ChromaGpuEngine::DestroyPrivateScratch(pl_gpu gpu)
	{
		if (!gpu) return;
		for (pl_tex* t : {
			&privCurL_, &privRefL_[0], &privRefL_[1], &privRefL_[2], &privHalfAreaTmp_,
			&privWarpedUv_, &privCodedDeltaRaw_, &privReducedRec_, &privReducedClean_, &privReducedRef_,
			&privCurMH_, &privRefMH_[0], &privRefMH_[1], &privRefMH_[2], &privBandTmpCb_,
			&privRefFlags_[0], &privRefFlags_[1],
			&privMotionGate_, &privWeightsCb_, &privWeightsCr_, &privDiagCb_, &privDiagCr_,
			&privStatsCb_, &privStatsCr_, &privOwnGrain_, &privWarpDiag_, &privDiagFlags_, &privGuardCell_ })
		{
			if (*t != nullptr) pl_tex_destroy(gpu, t);
		}
	}

} // namespace Gpu
} // namespace TdV2
