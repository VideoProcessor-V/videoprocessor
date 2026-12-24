// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 GPU Pass Runner — ExecuteGpuCore (Pass 1A..5 compute dispatch orchestration).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/gpu/TdV2GpuInternal.h>

namespace TdV2
{
namespace Gpu
{
	namespace
	{
		bool ClearTexZeroRgba32(pl_gpu gpu, pl_tex tex, const float* fallbackZeros)
		{
			if (!gpu || !tex)
				return false;
			if (tex->params.blit_dst)
			{
				const float zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				pl_tex_clear(gpu, tex, zero4);
				return true;
			}
			return Detail::UploadFloats(gpu, tex, fallbackZeros);
		}
	} // namespace

	bool TdV2GpuEngine::ExecuteGpuCore(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const CoreDispatchParams& p,
		const ActiveRefSpec* refSpecs,
		int refCount,
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
		CoreDispatchOutcome& oc,
		StandInRegistry* standIns)
	{
		const int w = p.w;
		const int h = p.h;
		const int cw = p.cellsW;
		const int ch = p.cellsH;
		const int wHalf = (w + 1) / 2;
		const int hHalf = (h + 1) / 2;
		const size_t numCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);
		const int K = refCount;
		const bool compactBands = Detail::UseCompactHalfLow(cfg_);

		auto resetCarryIfActive = [&]()
		{
			const bool hadCarry = hasCarry_;
			ResetCarry(gpu);
			oc.carryReset = oc.carryReset || hadCarry;
		};

		auto failCore = [&](const std::string& msg, StandInKind kind) -> bool
		{
			lastLumaFocusMapValid_ = false;
			lastError_ = msg;
			++failures_;
			if (standIns != nullptr)
				standIns->Engage(kind, msg.c_str());
			return false;
		};

		const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16);
		const pl_fmt fmtRG16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
		const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		const pl_fmt fmtTdMaps = VpSkeleton::PlTexBackend::FindFormat(gpu, kTdMapsTexFormat);
		if (!fmtR16 || !fmtR32 || !fmtRG32 || !fmtRGBA32 || !fmtTdMaps)
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine required FP32/R16/tdMaps texture formats unsupported on pl_gpu", StandInKind::GpuDispatchFailed);
		}
		const bool useNorm16Bands = compactBands && ShouldUseNorm16Bands(cfg_) && (fmtRG16 != nullptr);
		const pl_fmt fmtBandRG = useNorm16Bands ? fmtRG16 : fmtRG32;
		const VpSkeleton::TexFormat texFmtBandRG = useNorm16Bands ? VpSkeleton::TexFormat::RG16 : VpSkeleton::TexFormat::RG32F;
		oc.usedNorm16Bands = useNorm16Bands;

		const bool runDctPocsPre = p.transformIdentified8x8 && (p.codecModelPbTex != nullptr);
		const bool wantDeltaPackedR32F = compactBands && useNorm16Bands && !runDctPocsPre && (p.outDeltaTex == nullptr);

		// Acquire per-frame scratch via RAII ArenaScopeGuard (or private fallback ONLY when arena == nullptr).
		Detail::ArenaScopeGuard scopeGuard(arena, kArenaScope);
		ScratchSet sc{};
		if (arena != nullptr)
		{
			DestroyPrivateScratch(gpu);

			const uint32_t uw = static_cast<uint32_t>(w);
			const uint32_t uh = static_cast<uint32_t>(h);
			const uint32_t uwH = static_cast<uint32_t>(wHalf);
			const uint32_t uhH = static_cast<uint32_t>(hHalf);
			const uint32_t ucw = static_cast<uint32_t>(cw);
			const uint32_t uch = static_cast<uint32_t>(ch);

			const VpSkeleton::TexShape shFullRGBA{ uw, uh, VpSkeleton::TexFormat::RGBA32F };
			const VpSkeleton::TexShape shHalfBand{ uwH, uhH, texFmtBandRG };
			const VpSkeleton::TexShape shFullBand{ uw, uh, texFmtBandRG };
			const VpSkeleton::TexShape shFullRG{ uw, uh, VpSkeleton::TexFormat::RG32F };
			const VpSkeleton::TexShape shFullR32{ uw, uh, VpSkeleton::TexFormat::R32F };
			const VpSkeleton::TexShape shFullR16{ uw, uh, VpSkeleton::TexFormat::R16 };
			const VpSkeleton::TexShape shCell3RGBA{ 3u * ucw, uch, VpSkeleton::TexFormat::RGBA32F };
			const VpSkeleton::TexShape shCellStats{ 3u * ucw, 3u * uch, VpSkeleton::TexFormat::RGBA32F };
			const VpSkeleton::TexShape shCellRGBA{ ucw, uch, VpSkeleton::TexFormat::RGBA32F };

			bool ok = scopeGuard.opened;
			if (ok)
			{
				if (compactBands)
				{
					// H7 + SC-06: FP32 RG32F by default; optional 16-bit normalized integer RG16 in RealTime for sourceBits <= 12 (NEVER FP16!).
					sc.curBandsMH = arena->Acquire(kArenaOwner, shFullBand);
					for (int i = 0; i < kMaxGpuRefs; ++i)
						sc.refBandsMH[i] = arena->Acquire(kArenaOwner, shFullBand);
					sc.curBandsLD3 = arena->Acquire(kArenaOwner, shHalfBand);
					for (int i = 0; i < kMaxGpuRefs; ++i)
						sc.refBandsLD3[i] = arena->Acquire(kArenaOwner, shHalfBand);
					sc.bandHalfTmp = arena->Acquire(kArenaOwner, shHalfBand);
				}
				else
				{
					sc.curBands = arena->Acquire(kArenaOwner, shFullRGBA);
					for (int i = 0; i < kMaxGpuRefs; ++i)
						sc.refBands[i] = arena->Acquire(kArenaOwner, shFullRGBA);
					sc.bandTmpH = arena->Acquire(kArenaOwner, shFullRGBA);
				}
				const bool needAnchorWarpedVal = cfg_.enableDpbDetailBankV2 && cfg_.enableAnchoredCarry && cfg_.enableDpbKalmanAccum;
				sc.warpedVal = compactBands
					? (needAnchorWarpedVal ? arena->Acquire(kArenaOwner, useNorm16Bands ? shFullR16 : shFullR32) : nullptr)
					: arena->Acquire(kArenaOwner, shFullR32);
				sc.refFlags[0] = arena->Acquire(kArenaOwner, shFullR16);
				sc.refFlags[1] = arena->Acquire(kArenaOwner, shFullR16);
				if (useNorm16Bands)
				{
					// Phase 2A (Stage-2 V-10): Arena R32F fineDiffScratch + FTZ-safe 2-LSB R32F deltaScratch (-63.28 MiB @ 4K!).
					// Bypassed cleanly when runDctPocs (p.codecModelPbTex != nullptr) or caller supplies RG32F outDeltaTex.
					sc.fineDiffScratch = arena->Acquire(kArenaOwner, shFullR32);
					if (wantDeltaPackedR32F)
					{
						sc.deltaScratch = arena->Acquire(kArenaOwner, shFullR32);
						sc.deltaScratchIsPackedR32F = (sc.deltaScratch != nullptr);
					}
					else if (!runDctPocsPre && p.outDeltaTex != nullptr)
					{
						sc.deltaScratch = p.outDeltaTex;
					}
					else if (Detail::EnsureTex(gpu, privDeltaPocsScratch_, w, h, fmtRG32, true, true, false, false))
					{
						sc.deltaScratch = privDeltaPocsScratch_;
					}
				}
				else
				{
					sc.deltaScratch = arena->Acquire(kArenaOwner, shFullRG);
				}
				sc.motionGate = arena->Acquire(kArenaOwner, shCell3RGBA);
				sc.cellWeights = arena->Acquire(kArenaOwner, shCell3RGBA);
				sc.cellDiagC = arena->Acquire(kArenaOwner, shCell3RGBA);
				sc.cellStats = arena->Acquire(kArenaOwner, shCellStats);
				sc.cellFocus = arena->Acquire(kArenaOwner, shCellRGBA);
				ok = sc.AllNonNull(compactBands) && (!useNorm16Bands || sc.fineDiffScratch != nullptr);
			}
			if (!ok)
			{
				resetCarryIfActive();
				scratchShort_ = true;
				oc.scratchShort = true;
				return failCore("GPU scratch arena shortage (frame skipped visibly)", StandInKind::GpuScratchShortage);
			}
		}
		else
		{
			// LOW-2 / Rule 4: Private scratch fallback (arena == nullptr) MUST NEVER be silent.
			if (standIns != nullptr)
				standIns->Engage(StandInKind::GpuPrivateScratchFallback, "TdV2GpuEngine arena == nullptr; using owned priv* scratch textures");
			if (!EnsurePrivateScratch(gpu, w, h, wHalf, hHalf, cw, ch, compactBands, useNorm16Bands,
			                          fmtR16, fmtR32, fmtBandRG, fmtRG32, fmtRGBA32, sc))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine private scratch texture allocation failed", StandInKind::GpuDispatchFailed);
			}
			if (useNorm16Bands && (runDctPocsPre || p.outDeltaTex != nullptr))
			{
				if (!Detail::EnsureTex(gpu, privDeltaPocsScratch_, w, h, fmtRG32, true, true, false, false))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine private RG32F delta scratch alloc failed", StandInKind::GpuDispatchFailed);
				}
				sc.deltaScratch = privDeltaPocsScratch_;
				sc.deltaScratchIsPackedR32F = false;
			}
		}

		// P-TD C8/C8b (owner 12-05 O2): without an upstream split no carry/anchor/bank write happens and the fine band is untouched.
		const bool carryWritesAllowed = p.hasCleanSplit;
		const bool lmOnlyThisFrame = cfg_.realTimeLmOnly || p.auto4k60LmOnlyActive || !p.hasCleanSplit;
		const bool phaseAEarlyOut = cfg_.enablePhaseATileEarlyOut;
		const bool needCarryClean = !phaseAEarlyOut || cfg_.enableCarryForward || cfg_.enableAnchoredCarry;
		const bool needOutClean = (p.outCleanTex != nullptr) || !phaseAEarlyOut || (p.isConfirmedPeak && cfg_.enableAnchoredCarry);

		// Speedup #5: Skip allocating persistent carryCleanTex_ / outCleanTex_ in RealTime Phase-A when carry & outClean are unused (-66.4 MiB VRAM @ 4K!).
		if (needCarryClean && !Detail::EnsureTex(gpu, carryCleanTex_, w, h, fmtR32, true, true, true, false))
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine carryCleanTex_ allocation failed", StandInKind::GpuDispatchFailed);
		}

		// Resolve or lazily allocate fallback output targets (zero unnecessary allocation when caller supplies pl_tex!).
		pl_tex dstOutClean = p.outCleanTex;
		if (!dstOutClean && needOutClean)
		{
			if (!Detail::EnsureTex(gpu, outCleanTex_, w, h, fmtR32, true, true, false, p.readbackCellDiag))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine outCleanTex_ alloc failed", StandInKind::GpuDispatchFailed);
			}
			dstOutClean = outCleanTex_;
		}
		pl_tex dstOutDelta = p.outDeltaTex;
		if (!dstOutDelta)
		{
			// Zero-copy RealTime (tdDeltaTex == nullptr): reuse arena/R32_UINT scratch instead of leaking persistent
			// outDeltaTex_ (saves 63.28 MiB persistent VRAM at 4K and honors includeRealTimeInternalOutputs == false!).
			if (compactBands && !runDctPocsPre && sc.deltaScratch != nullptr)
			{
				dstOutDelta = sc.deltaScratch;
			}
			else
			{
				if (!Detail::EnsureTex(gpu, outDeltaTex_, w, h, fmtRG32, true, true, false, p.readbackCellDiag))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine outDeltaTex_ alloc failed", StandInKind::GpuDispatchFailed);
				}
				dstOutDelta = outDeltaTex_;
			}
		}
		pl_tex dstTdMaps = p.outTdMapsTex;
		if (!dstTdMaps)
		{
			if (!Detail::EnsureTex(gpu, outTdMapsTex_, cw, 3 * ch, fmtTdMaps, true, true, false, p.readbackCellDiag))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine outTdMapsTex_ alloc failed", StandInKind::GpuDispatchFailed);
			}
			dstTdMaps = outTdMapsTex_;
		}
		pl_tex dstDiagFlags = p.outDiagFlagsTex;
		if (!dstDiagFlags)
		{
			if (!Detail::EnsureTex(gpu, outDiagFlagsTex_, cw, ch, fmtRGBA32, true, true, false, p.readbackCellDiag))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine outDiagFlagsTex_ alloc failed", StandInKind::GpuDispatchFailed);
			}
			dstDiagFlags = outDiagFlagsTex_;
		}
		pl_tex dstGuardCell = p.outGuardCellTex;
		if (!dstGuardCell)
		{
			if (!Detail::EnsureTex(gpu, outGuardCellTex_, cw, ch, fmtRG32, true, true, false, p.readbackCellDiag))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine outGuardCellTex_ alloc failed", StandInKind::GpuDispatchFailed);
			}
			dstGuardCell = outGuardCellTex_;
		}
		pl_tex dstWarpDiag = p.outWarpDiagTex;
		if (!dstWarpDiag)
		{
			if (!Detail::EnsureTex(gpu, outWarpDiagTex_, cw, ch, fmtRG32, true, true, false, p.readbackCellDiag))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine outWarpDiagTex_ alloc failed", StandInKind::GpuDispatchFailed);
			}
			dstWarpDiag = outWarpDiagTex_;
		}
		// In Mode::Shadow, kPass4FusedApplyGuard skips out_y store completely; bind dead sc.warpedVal if null (zero UAV aliasing).
		pl_tex dstOutY = p.outYTex;
		if (!dstOutY)
		{
			if (!cfg_.ModifiesPixels())
			{
				dstOutY = sc.warpedVal
					? sc.warpedVal
					: (sc.fineDiffScratch
						? sc.fineDiffScratch
						: sc.refBandsMH[Detail::SelectP4ScratchRefSlot(p.anchoredCarryRefIdx)]);
			}
			else
			{
				if (!Detail::EnsureTex(gpu, outYTex_, w, h, fmtR32, true, true, false, true))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine outYTex_ alloc failed", StandInKind::GpuDispatchFailed);
				}
				dstOutY = outYTex_;
			}
		}

		// Upload motion & cellPrior ONLY when caller did not supply pre-packed GPU textures.
		lastLumaFocusMapValid_ = false;
		pl_tex motionVecTex = p.motionVecTex;
		pl_tex motionMetaTex = p.motionMetaTex;
		int motionMetaFbMask = 0;
		const bool stagedMotion = (!motionVecTex || !motionMetaTex);
		if (stagedMotion)
		{
			if (!Detail::EnsureTex(gpu, inMotionVecTex_, 3 * cw, ch, fmtRGBA32, true, false, true, false) ||
			    !Detail::EnsureTex(gpu, inMotionMetaTex_, 3 * cw, ch, fmtRGBA32, true, false, true, false))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine motion staging alloc failed", StandInKind::GpuDispatchFailed);
			}
			scratchMotVecBuf_.assign(static_cast<size_t>(3 * cw) * static_cast<size_t>(ch) * 4u, 0.0f);
			scratchMotMetaBuf_.assign(static_cast<size_t>(3 * cw) * static_cast<size_t>(ch) * 4u, 0.0f);
			for (int k = 0; k < K; ++k)
			{
				const CellMotionField& mf = *refSpecs[static_cast<size_t>(k)].motion;
				// H5: pack each reference into its FIXED motion slot (0=prevPeak, 1=nextPeak, 2=carry)
				// matching prepacked GPU motion layout identically!
				const int slot = (std::max)(0, (std::min)(2, refSpecs[static_cast<size_t>(k)].motionSlot));
				const bool hasConf = !mf.confidence.empty();
				const bool hasFb = !mf.fbErrorPx.empty();
				if (hasFb)
					motionMetaFbMask |= (1 << slot);
				for (int cy = 0; cy < ch; ++cy)
				{
					for (int cx = 0; cx < cw; ++cx)
					{
						const size_t srcIdx = static_cast<size_t>(cy) * cw + cx;
						const size_t dstTexel = static_cast<size_t>(cy) * (3 * cw) + static_cast<size_t>(slot * cw + cx);
						scratchMotVecBuf_[dstTexel * 4u + 0u] = static_cast<float>(mf.vx[srcIdx]);
						scratchMotVecBuf_[dstTexel * 4u + 1u] = static_cast<float>(mf.vy[srcIdx]);
						scratchMotVecBuf_[dstTexel * 4u + 2u] = static_cast<float>(mf.camVx[srcIdx]);
						scratchMotVecBuf_[dstTexel * 4u + 3u] = static_cast<float>(mf.camVy[srcIdx]);
						scratchMotMetaBuf_[dstTexel * 4u + 0u] = static_cast<float>(static_cast<int>(mf.cls[srcIdx]));
						scratchMotMetaBuf_[dstTexel * 4u + 1u] = mf.valid[srcIdx] ? 1.0f : 0.0f;
						scratchMotMetaBuf_[dstTexel * 4u + 2u] = hasConf ? static_cast<float>(mf.confidence[srcIdx]) : 1.0f;
						scratchMotMetaBuf_[dstTexel * 4u + 3u] = hasFb ? static_cast<float>(mf.fbErrorPx[srcIdx]) : 0.0f;
					}
				}
			}
			if (!Detail::UploadFloats(gpu, inMotionVecTex_, scratchMotVecBuf_.data()) ||
			    !Detail::UploadFloats(gpu, inMotionMetaTex_, scratchMotMetaBuf_.data()))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine motion upload failed", StandInKind::GpuDispatchFailed);
			}
			motionVecTex = inMotionVecTex_;
			motionMetaTex = inMotionMetaTex_;
		}
		// Preserve full backwards compatibility when callers supply legacy 2-channel RG32F motionMetaTex (.z=1.0, .w=0.0).
		const bool motionMetaHasConf = (motionMetaTex->params.format != nullptr && motionMetaTex->params.format->num_components >= 3);
		const bool motionMetaHasFb = (motionMetaTex->params.format != nullptr && motionMetaTex->params.format->num_components >= 4);
		if (!stagedMotion)
			motionMetaFbMask = motionMetaHasFb ? static_cast<int>(p.motionMetaFbSlotMask & 0x7u) : 0;
		const float uMotionMetaHasConf = motionMetaHasConf ? 1.0f : 0.0f;
		const float uMotionMetaHasFb = static_cast<float>(motionMetaFbMask);
		const float uEnableHardFbGate = cfg_.enableHardFbOcclusionGate ? 1.0f : 0.0f;
		const float uEnableSmoothWarp = cfg_.enableSmoothWarpVectors ? 1.0f : 0.0f;

		pl_tex cellPriorTex = p.cellPriorTex;
		if (!cellPriorTex)
		{
			if (!Detail::EnsureTex(gpu, inCellPriorTex_, cw, ch, fmtRGBA32, true, false, true, false))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine cellPrior staging alloc failed", StandInKind::GpuDispatchFailed);
			}
			const int gW = (w + p.grainCellPx - 1) / p.grainCellPx;
			scratchFloatBuf_.resize(numCells * 4u);
			bool grainPriorOutOfRange = false;
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					const size_t cIdx = static_cast<size_t>(cy) * cw + cx;
					float gv = 0.0f;
					if (p.retainedGrainVar != nullptr && !p.retainedGrainVar->empty())
					{
						const int gcx = MapCellToGrainGrid(cx, p.cellPx, p.grainCellPx);
						const int gcy = MapCellToGrainGrid(cy, p.cellPx, p.grainCellPx);
						const size_t gIdx = static_cast<size_t>(gcy) * static_cast<size_t>(gW) + static_cast<size_t>(gcx);
						if (gIdx < p.retainedGrainVar->size())
							gv = static_cast<float>((*p.retainedGrainVar)[gIdx]);
						else
							grainPriorOutOfRange = true;
					}
					float expFc = 0.0f;
					if (p.explicitFocusChangeCells != nullptr && cIdx < p.explicitFocusChangeCells->size() &&
					    (*p.explicitFocusChangeCells)[cIdx] != 0u)
					{
						expFc += 1.0f;
					}
					if (p.explicitDefocusedCells != nullptr && cIdx < p.explicitDefocusedCells->size() &&
					    (*p.explicitDefocusedCells)[cIdx] != 0u)
					{
						expFc += 2.0f;
					}
					float stepScale = 1.0f;
					if (p.cellStepScale != nullptr && cIdx < p.cellStepScale->size())
						stepScale = static_cast<float>((*p.cellStepScale)[cIdx]);
					scratchFloatBuf_[cIdx * 4u + 0u] = gv;
					scratchFloatBuf_[cIdx * 4u + 1u] = expFc;
					scratchFloatBuf_[cIdx * 4u + 2u] = stepScale;
					scratchFloatBuf_[cIdx * 4u + 3u] = 0.0f;
				}
			}
			if (grainPriorOutOfRange && standIns != nullptr)
				standIns->Engage(StandInKind::GrainPriorOutOfRange, "TdV2GpuEngine retainedGrainVar undersized for cell grid");
			if (!Detail::UploadFloats(gpu, inCellPriorTex_, scratchFloatBuf_.data()))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine cell prior upload failed", StandInKind::GpuDispatchFailed);
			}
			cellPriorTex = inCellPriorTex_;
		}
		// Preserve full backwards compatibility when callers supply legacy 2-channel RG32F cellPriorTex (.z defaults to 1.0).
		const bool cellPriorHasStepScale = (cellPriorTex->params.format != nullptr && cellPriorTex->params.format->num_components >= 3);
		const float uCellPriorHasStepScale = cellPriorHasStepScale ? 1.0f : 0.0f;

		// H13: Optional Pass-1 face / non-rigid mask texture (zero upload when absent).
		// Reject dimension-mismatched explicit faceMaskTex visibly (never sample OOB);
		// engage FaceMaskSizeMismatch when CPU faceMask size mismatches numCells (masking trailing cells fail-closed when undersized).
		pl_tex faceMaskTex = p.faceMaskTex;
		if (faceMaskTex != nullptr && (faceMaskTex->params.w != cw || faceMaskTex->params.h != ch))
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine faceMaskTex dimension mismatch (expected cellsW x cellsH)", StandInKind::FaceMaskSizeMismatch);
		}
		bool hasFaceMask = (faceMaskTex != nullptr);
		size_t cpuFaceMaskedCount = 0;
		if (!hasFaceMask && p.faceMask != nullptr && !p.faceMask->empty())
		{
			if (p.faceMask->size() != numCells && standIns != nullptr)
			{
				standIns->Engage(
					StandInKind::FaceMaskSizeMismatch,
					p.faceMask->size() < numCells
						? "TdV2GpuEngine faceMask undersized vs cell grid; masking trailing cells fail-closed"
						: "TdV2GpuEngine faceMask oversized vs cell grid");
			}
			scratchFloatBuf_.assign(numCells, 0.0f);
			for (size_t i = 0; i < numCells; ++i)
			{
				if (i >= p.faceMask->size() || (*p.faceMask)[i] != 0u)
				{
					scratchFloatBuf_[i] = 1.0f;
					++cpuFaceMaskedCount;
				}
			}
			if (cpuFaceMaskedCount > 0)
			{
				if (!Detail::EnsureTex(gpu, inFaceMaskTex_, cw, ch, fmtR32, true, false, true, false) ||
				    !Detail::UploadFloats(gpu, inFaceMaskTex_, scratchFloatBuf_.data()))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine faceMask upload failed", StandInKind::GpuDispatchFailed);
				}
				faceMaskTex = inFaceMaskTex_;
				hasFaceMask = true;
			}
		}
		const float uHasFaceMask = hasFaceMask ? 1.0f : 0.0f;
		pl_tex faceMaskBind = hasFaceMask ? faceMaskTex : sc.cellDiagC; // Distinct dummy SRV when unused

		// Pass 4 (Fix 2): Optional per-cell fast-object veto mask (zero upload when absent).
		pl_tex fastObjMaskTex = p.fastObjectMaskTex;
		if (fastObjMaskTex != nullptr && (fastObjMaskTex->params.w != cw || fastObjMaskTex->params.h != ch))
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine fastObjectMaskTex dimension mismatch (expected cellsW x cellsH)", StandInKind::NonFiniteClosure);
		}
		bool hasFastObjMask = (fastObjMaskTex != nullptr);
		size_t cpuFastObjCount = 0;
		if (!hasFastObjMask && p.fastObjectMask != nullptr && !p.fastObjectMask->empty())
		{
			scratchFloatBuf_.assign(numCells, 0.0f);
			const size_t fomN = (std::min)(numCells, p.fastObjectMask->size());
			for (size_t i = 0; i < fomN; ++i)
			{
				if ((*p.fastObjectMask)[i] != 0u)
				{
					scratchFloatBuf_[i] = 1.0f;
					++cpuFastObjCount;
				}
			}
			if (cpuFastObjCount > 0)
			{
				if (!Detail::EnsureTex(gpu, inFastObjectMaskTex_, cw, ch, fmtR32, true, false, true, false) ||
				    !Detail::UploadFloats(gpu, inFastObjectMaskTex_, scratchFloatBuf_.data()))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine fastObjectMask upload failed", StandInKind::GpuDispatchFailed);
				}
				fastObjMaskTex = inFastObjectMaskTex_;
				hasFastObjMask = true;
			}
		}
		oc.fastObjectMaskedCells = cpuFastObjCount;
		if ((cpuFastObjCount > 0 || p.fastObjectMaskTex != nullptr) && standIns != nullptr)
			standIns->Engage(StandInKind::FastObjectMaskActive, "TdV2GpuEngine fast-object mask hard-zeroed moving subject cells");
		const float uHasFastObjMask = hasFastObjMask ? 1.0f : 0.0f;
		const float uEnableTrajDilation = cfg_.enableTrajectoryMotionDilation ? 1.0f : 0.0f;
		const float uSkipFineInBokeh = BokehFineRuleActive(cfg_) ? 1.0f : 0.0f;
		const float uRealTimeLmOnly = lmOnlyThisFrame ? 1.0f : 0.0f;
		oc.realTimeLmOnlyActive = lmOnlyThisFrame;
		oc.noSplitFineBandUntouched = !p.hasCleanSplit;
		if ((cfg_.realTimeLmOnly || p.auto4k60LmOnlyActive) && standIns != nullptr)
			standIns->Engage(StandInKind::RealTimeLmOnlyActive,
				p.auto4k60LmOnlyActive
					? "TdV2GpuEngine F6 4K60 overload tier realTimeLmOnly active (L+M only, H bit-exact, Layer-4 skipped)"
					: "TdV2GpuEngine RealTime L+M-only tier active (H-band untouched)");

		if (!Detail::EnsureTex(gpu, cellRefBandEnergyTex_, 2 * cw, 2 * ch, fmtRGBA32, true, true, false, false) ||
		    !Detail::EnsureTex(gpu, bandRingFiniteTex_, kBandRingSlots, 1, fmtR32, true, true, true, false) ||
		    !EnsureDummySampledTex(gpu, fmtRGBA32))
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine cellRefBandEnergyTex/bandRingFiniteTex/dummySampledTex alloc failed", StandInKind::GpuDispatchFailed);
		}

		// Stage A4-1: Optional shared per-region inputs (P11 focus confidence, P12 texture density, kEdgeMap).
		// Strictly lazy-allocated ONLY when an A4-1 toggle is ON and caller supplies CPU fallback vectors (0 VRAM when OFF!).
		const double effBokehMatchDelta = ClampBokehMatchDelta(cfg_.bokehMatchDelta);
		const bool anyRegionFeature = cfg_.enableRegionTailoring || (effBokehMatchDelta > 0.0) || cfg_.enableRegionDeband;
		const float uEnableRegionTailoring = cfg_.enableRegionTailoring ? 1.0f : 0.0f;
		const float uBokehMatchDelta = static_cast<float>(effBokehMatchDelta);
		const float uEnableRegionDeband = cfg_.enableRegionDeband ? 1.0f : 0.0f;
		const float uHasStepPrior = p.hasStepPrior ? 1.0f : 0.0f;
		pl_tex regionFocusTex = p.regionFocusTex;
		pl_tex regionPriorsTex = p.regionPriorsTex;
		pl_tex edgeMapTex = p.edgeMapTex;
		bool hasRegionFocus = (regionFocusTex != nullptr);
		bool hasRegionPriors = (regionPriorsTex != nullptr);
		bool hasEdgeMapPlane = (edgeMapTex != nullptr);
		bool hasEdgeMapCells = hasRegionPriors;
		if (anyRegionFeature)
		{
			// M1: Lazily allocate cellRegionAuxTex_ ONLY when A4-1 features are active (0 scratch VRAM when default OFF!).
			if (!Detail::EnsureTex(gpu, cellRegionAuxTex_, 2 * cw, ch, fmtRGBA32, true, true, false, false))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine cellRegionAuxTex_ allocation failed", StandInKind::GpuDispatchFailed);
			}
		}
		if (anyRegionFeature || BokehFineRuleActive(cfg_))
		{
			bool anyCpuRefFocus = false;
			if (anyRegionFeature)
			{
				for (int k = 0; k < K; ++k)
					if (refSpecs[static_cast<size_t>(k)].focusConfidence != nullptr && !refSpecs[static_cast<size_t>(k)].focusConfidence->empty())
						anyCpuRefFocus = true;
			}
			if (!hasRegionFocus && ((p.p11FocusConfidence != nullptr && !p.p11FocusConfidence->empty()) || anyCpuRefFocus))
			{
				if (!Detail::EnsureTex(gpu, inRegionFocusTex_, cw, ch, fmtRGBA32, true, false, true, false))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine regionFocus staging alloc failed", StandInKind::GpuDispatchFailed);
				}
				scratchFloatBuf_.assign(numCells * 4u, -1.0f);
				for (size_t ci = 0; ci < numCells; ++ci)
				{
					if (p.p11FocusConfidence != nullptr && ci < p.p11FocusConfidence->size())
						scratchFloatBuf_[ci * 4u + 0u] = static_cast<float>((*p.p11FocusConfidence)[ci]);
					if (anyRegionFeature)
					{
						for (int k = 0; k < K; ++k)
						{
							const auto* fv = refSpecs[static_cast<size_t>(k)].focusConfidence;
							if (fv != nullptr && ci < fv->size())
								scratchFloatBuf_[ci * 4u + static_cast<size_t>(1 + k)] = static_cast<float>((*fv)[ci]);
						}
					}
				}
				if (!Detail::UploadFloats(gpu, inRegionFocusTex_, scratchFloatBuf_.data()))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine regionFocus upload failed", StandInKind::GpuDispatchFailed);
				}
				regionFocusTex = inRegionFocusTex_;
				hasRegionFocus = true;
			}
		}
		if (anyRegionFeature)
		{
			const bool hasCpuP12 = (p.p12TextureDensity != nullptr && !p.p12TextureDensity->empty());
			const bool hasCpuEdgeC = (p.edgeMapCells != nullptr && !p.edgeMapCells->empty());
			if (!hasRegionPriors && (hasCpuP12 || hasCpuEdgeC))
			{
				if (!Detail::EnsureTex(gpu, inRegionPriorsTex_, cw, ch, fmtRGBA32, true, false, true, false))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine regionPriors staging alloc failed", StandInKind::GpuDispatchFailed);
				}
				scratchFloatBuf_.assign(numCells * 4u, -1.0f);
				for (size_t ci = 0; ci < numCells; ++ci)
				{
					if (hasCpuP12 && ci < p.p12TextureDensity->size())
						scratchFloatBuf_[ci * 4u + 0u] = static_cast<float>((*p.p12TextureDensity)[ci]);
					if (hasCpuEdgeC && ci < p.edgeMapCells->size())
						scratchFloatBuf_[ci * 4u + 1u] = static_cast<float>((*p.edgeMapCells)[ci]);
				}
				if (!Detail::UploadFloats(gpu, inRegionPriorsTex_, scratchFloatBuf_.data()))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine regionPriors upload failed", StandInKind::GpuDispatchFailed);
				}
				regionPriorsTex = inRegionPriorsTex_;
				hasRegionPriors = true;
				hasEdgeMapCells = hasCpuEdgeC;
			}
			if (!hasEdgeMapPlane && p.edgeMapPlane != nullptr && !p.edgeMapPlane->Empty() &&
			    p.edgeMapPlane->w == w && p.edgeMapPlane->h == h)
			{
				if (!Detail::EnsureTex(gpu, inEdgeMapTex_, w, h, fmtR32, true, false, true, false) ||
				    !Detail::UploadPlaneR32F(gpu, inEdgeMapTex_, *p.edgeMapPlane))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine edgeMap upload failed", StandInKind::GpuDispatchFailed);
				}
				edgeMapTex = inEdgeMapTex_;
				hasEdgeMapPlane = true;
			}
			if (standIns != nullptr)
			{
				const bool missingP11 = !hasRegionFocus;
				const bool missingP12 = (p.regionPriorsTex == nullptr && (p.p12TextureDensity == nullptr || p.p12TextureDensity->size() < numCells));
				// H3: Stage 2B uses cell-level edgeMapCells/regionPriorsTex; report RegionMapsDerived honestly when absent.
				const bool missingEdge = (p.regionPriorsTex == nullptr && (p.edgeMapCells == nullptr || p.edgeMapCells->size() < numCells));
				if (missingP11 || ((cfg_.enableRegionTailoring || cfg_.enableRegionDeband) && (missingP12 || missingEdge)))
					standIns->Engage(StandInKind::RegionMapsDerived, "TdV2GpuEngine deriving missing P11/P12/kEdgeMap from clean bands");
			}
		}
		const float uHasRegionFocus = hasRegionFocus ? 1.0f : 0.0f;
		const float uHasRegionPriors = hasRegionPriors ? 1.0f : 0.0f;
		const float uHasEdgeMapPlane = hasEdgeMapPlane ? 1.0f : 0.0f;
		const float uHasEdgeMapCells = hasEdgeMapCells ? 1.0f : 0.0f;

		// Derived physics & pre-validated coding step prior (resolved upfront in ProcessFrame / ProcessFrameGpu).
		const LumaStaticPhysics& phys = GetLumaStaticPhysics();
		const double effTopSigma = ClampHBandTopSigma(cfg_.hBandTopSigma);
		const double effStepDelta = p.a2.effStepDelta;
		const double effPhi = p.a2.effPhi;
		const bool validPhi = std::isfinite(effPhi) && effPhi > 0.0 && effPhi < 1.0;
		const RoundingCellStats& a2Stats = p.a2.stats;
		const BandWhiteNoiseGains gains = (effTopSigma > 0.0) ? ComputeBandWhiteNoiseGains(effTopSigma) : phys.gains;
		const double gainMD3 = phys.gainMD3;
		const double depthScale = DepthScale(cfg_.sourceBits);
		const double baseQuantVar = (depthScale * depthScale) / 12.0;
		const double stepNoiseVar = a2Stats.valid ? (std::max)(0.0, a2Stats.totalVar) : 0.0;
		const double effNoiseVar = (std::max)(baseQuantVar, stepNoiseVar);
		const double structureFloor = 2.0 * gainMD3 * effNoiseVar;
		const double fSharp = phys.fSharp;
		const double fDefocus = phys.fDefocus;
		const double fShiftDelta = phys.fShiftDelta;
		const double hmPeakF = phys.hmPeakF;
		const double a2PeakMidSq = phys.a2PeakMidSq;

		// Active rect & half-res active rect UBOs (zero recompiles on aspect-ratio/bar changes!).
		const ActiveRect& ar = p.active;
		const int hax0 = (std::max)(0, (std::min)(wHalf, ar.x0 / 2));
		const int hay0 = (std::max)(0, (std::min)(hHalf, ar.y0 / 2));
		const int hax1 = (std::max)(hax0, (std::min)(wHalf, (ar.x1 + 1) / 2));
		const int hay1 = (std::max)(hay0, (std::min)(hHalf, (ar.y1 + 1) / 2));

		const int bxStart = ((ar.x0 + 7) / 8) * 8;
		const int byStart = ((ar.y0 + 7) / 8) * 8;
		const int bxEnd = (ar.x1 / 8) * 8;
		const int byEnd = (ar.y1 / 8) * 8;
		// TD-U3 (H-1): 8x8 DCT STRICT/CELL POCS runs ONLY when a real encoder prediction `codecModelPbTex` is supplied;
		// the warped-peak substitute refs[0].clean is removed and absent P_B falls back visibly to the statistical limit.
		const bool hasExplicitPb = (p.codecModelPbTex != nullptr);
		const bool runDctPocs = p.transformIdentified8x8 && hasExplicitPb && (effStepDelta > 0.0) && (bxStart < bxEnd) && (byStart < byEnd);
		if (p.transformIdentified8x8 && !hasExplicitPb && standIns != nullptr)
			standIns->Engage(StandInKind::CodecModelPbStandIn, "TdV2GpuEngine Field B P_B absent; falling back to statistical limit (no warped-peak substitute)");
		const double maxAllowedStepScale = cfg_.enableAqStepScaling ? kCellStepScaleMax : 1.0;

		const float uK = static_cast<float>(K);
		const float uAx0 = static_cast<float>(ar.x0);
		const float uAy0 = static_cast<float>(ar.y0);
		const float uAx1 = static_cast<float>(ar.x1);
		const float uAy1 = static_cast<float>(ar.y1);
		const float uHAx0 = static_cast<float>(hax0);
		const float uHAy0 = static_cast<float>(hay0);
		const float uHAx1 = static_cast<float>(hax1);
		const float uHAy1 = static_cast<float>(hay1);
		const float uBx0 = static_cast<float>(bxStart);
		const float uBy0 = static_cast<float>(byStart);
		const float uBx1 = static_cast<float>(bxEnd);
		const float uBy1 = static_cast<float>(byEnd);
		const float uXform8x8 = runDctPocs ? 1.0f : 0.0f;
		const float uPixelBoundKappa = static_cast<float>(ClampPixelBoundKappa(cfg_.pixelBoundKappa));
		const float uEnableJointBound = cfg_.enableJointCrossBandBound ? 1.0f : 0.0f;
		const float uUseEmpiricalU = (cfg_.enableA2eEmpiricalPrior && !p.transformIdentified8x8) ? 1.0f : 0.0f;
		const float uUseA2ePrior = (cfg_.enableA2eEmpiricalPrior && !p.transformIdentified8x8 && !p.hasStepPrior) ? 1.0f : 0.0f;
		const float uPocsIters = static_cast<float>((std::max)(1, (std::min)(2, cfg_.cellProjIterations)));
		const float uResidualMode = (cfg_.residualMode == ResidualMode::Strict) ? 1.0f : 0.0f;
		const float uPoolRL = static_cast<float>(cfg_.PoolRadiusForBand(0));
		const float uPoolRM = static_cast<float>(cfg_.PoolRadiusForBand(1));
		const float uPoolRH = static_cast<float>(cfg_.PoolRadiusForBand(2));
		const float uEnableEbShrink = cfg_.enableEmpiricalBayesShrinkage ? 1.0f : 0.0f;
		const float uActivityTexFloor = static_cast<float>(2.0 * (gains.mid + gains.fine) * baseQuantVar);
		const float uEstimator = static_cast<float>(static_cast<int>(cfg_.estimator));
		const float uRefMotionSlot0 = (K > 0) ? static_cast<float>(refSpecs[0].motionSlot) : 0.0f;
		const float uRefMotionSlot1 = (K > 1) ? static_cast<float>(refSpecs[1].motionSlot) : 0.0f;
		const float uRefMotionSlot2 = (K > 2) ? static_cast<float>(refSpecs[2].motionSlot) : 2.0f;
		const float uRefRole0 = (K > 0) ? static_cast<float>(refSpecs[0].refRole) : 0.0f;
		const float uRefRole1 = (K > 1) ? static_cast<float>(refSpecs[1].refRole) : 1.0f;
		const float uRefRole2 = (K > 2) ? static_cast<float>(refSpecs[2].refRole) : 2.0f;
		const float uExactCopy0 = (K > 0 && refSpecs[0].isExactCopy) ? 1.0f : 0.0f;
		const float uExactCopy1 = (K > 1 && refSpecs[1].isExactCopy) ? 1.0f : 0.0f;
		const float uExactCopy2 = (K > 2 && refSpecs[2].isExactCopy) ? 1.0f : 0.0f;
		const float uHasCleanSplit = p.hasCleanSplit ? 1.0f : 0.0f;
		const float uShadowMode = cfg_.ModifiesPixels() ? 0.0f : 1.0f;
		const float uBokehMode = (cfg_.bokehMode == BokehMode::LowMidCellOnly)
			? 2.0f
			: ((cfg_.bokehMode == BokehMode::LowBandCellOnly) ? 1.0f : 0.0f);
		const float uEnableHuber = cfg_.enablePerCornerHuber ? 1.0f : 0.0f;
		const float uEnableSubpixelHDebias = cfg_.enableSubpixelHAttenuationDebias ? 1.0f : 0.0f;
		const float uEnableEdgeAwareUpsample = cfg_.enableEdgeAwareWeightUpsample ? 1.0f : 0.0f;
		const float uEnableNbrSoftClamp = cfg_.enableNeighborhoodSoftClamp ? 1.0f : 0.0f;
		const float uPsdLow = static_cast<float>(p.psdShape.bandShareLow);
		const float uPsdMid = static_cast<float>(p.psdShape.bandShareMid);
		const float uPsdFine = static_cast<float>(p.psdShape.bandShareFine);
		const float uFadeKeep = static_cast<float>(p.fadeKeep);
		const float uStepNoiseVar = static_cast<float>(stepNoiseVar > 0.0 ? effNoiseVar : 0.0);
		const float uStructureFloor = static_cast<float>(structureFloor);
		const float uA2Valid = a2Stats.valid ? 1.0f : 0.0f;
		const float uA2SigmaSent = a2Stats.valid ? static_cast<float>(a2Stats.sigmaSentSq) : 0.0f;
		const float uA2SigmaZero = a2Stats.valid ? static_cast<float>(a2Stats.sigmaZeroSq) : 0.0f;
		const float uA2TotalVar = a2Stats.valid ? static_cast<float>(a2Stats.totalVar) : 0.0f;
		const float uStepDelta = static_cast<float>(effStepDelta);
		const float uDeadZonePhi = validPhi ? static_cast<float>(effPhi) : -1.0f;
		const float uPeakCode = static_cast<float>(PeakCodeForBits(cfg_.sourceBits));

		const bool checkerboardStats = cfg_.enableCheckerboardCellStats;
		// Phase 3 (P4): Opt-in 4-tap Catmull-Rom bicubic warp in Preset::RealTime (2.01x half-pel H-band retention).
		const bool bilinearWarp = (cfg_.preset == Preset::RealTime) && cfg_.enableBilinearHardwareWarp && !cfg_.enableBicubicRealTimeWarp;
		const bool needLumaStats = (cfg_.enableEdgeAwareWeightUpsample || cfg_.enableRegionTailoring || cfg_.enableRegionDeband);
		const bool hasExtFocus = (!anyRegionFeature && hasRegionFocus);
		const bool wantExportFocusMap = cfg_.enableFocusMapBokehGate || (p.outLumaFocusMapTex != nullptr);
		pl_tex dstLumaFocusMap = p.outLumaFocusMapTex;
		if (wantExportFocusMap && !dstLumaFocusMap)
		{
			if (!Detail::EnsureTex(gpu, outLumaFocusMapTex_, cw, ch, fmtRGBA32, true, true, false, false))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine outLumaFocusMapTex_ allocation failed", StandInKind::GpuDispatchFailed);
			}
			dstLumaFocusMap = outLumaFocusMapTex_;
		}
		const bool useDeltaPackedR32F = sc.deltaScratchIsPackedR32F && !runDctPocs && (dstOutDelta == sc.deltaScratch);
		const bool useSmoothR32F = compactBands && useNorm16Bands && (sc.fineDiffScratch != nullptr);
		const bool useInCodeScale = (std::fabs(p.inputCodeScale - 1.0) > 1e-9);
		const bool useInCodeAffine = p.inputCodeAffine;
		const bool useRecCodeScale = std::isfinite(p.receivedInputCodeScale) && (p.receivedInputCodeScale > 0.0);
		const bool useOutCodeScale = (std::fabs(p.outputCodeScale - 1.0) > 1e-9);
		const float uInCodeScale = static_cast<float>(p.inputCodeScale);
		const float uRecCodeScale = useRecCodeScale ? static_cast<float>(p.receivedInputCodeScale) : 1.0f;
		const float uOutCodeScale = static_cast<float>(p.outputCodeScale);
		const CoreHeaderKey coreHdrKey{
			w, h, cw, ch, p.cellPx, cfg_.sourceBits,
			compactBands, useNorm16Bands, phaseAEarlyOut, bilinearWarp, checkerboardStats,
			cfg_.enableAqStepScaling, needLumaStats, anyRegionFeature, hasExtFocus,
			cfg_.enableActiveCornerHuberRenorm, cfg_.enableFocusMapBokehGate, wantExportFocusMap,
			useDeltaPackedR32F, useSmoothR32F, useInCodeScale, useInCodeAffine, useRecCodeScale, useOutCodeScale,
			effTopSigma
		};
		if (!coreHeaderCache_.valid || !(coreHeaderCache_.key == coreHdrKey))
		{
			coreHeaderCache_.Clear();
			coreHeaderCache_.valid = true;
			coreHeaderCache_.key = coreHdrKey;
			coreHeaderCache_.staticGeom = Detail::StaticGeomDefines(w, h, cw, ch, p.cellPx);
			if (useNorm16Bands)
			{
				coreHeaderCache_.norm16Defines += VpvGpu::DefineInt("TD_BAND_NORM16", 1);
				coreHeaderCache_.norm16Defines += VpvGpu::Define("TD_NORM16_PEAK", PeakCodeForBits(cfg_.sourceBits));
			}
			if (phaseAEarlyOut)
				coreHeaderCache_.phaseADefine = VpvGpu::DefineInt("TD_PHASE_A_EARLY_OUT", 1);
		}
		const std::string& staticGeom = coreHeaderCache_.staticGeom;
		const std::string& norm16Defines = coreHeaderCache_.norm16Defines;
		const std::string& phaseADefine = coreHeaderCache_.phaseADefine;
		const int rFine = phys.rFine;
		const int rLow = phys.rLow;
		const int rHLow = phys.rHLow;

		if (renderKeyArmed_)
			paramSsboPool_.BeginRenderFrame(armedRenderKey_);
		else
			paramSsboPool_.BeginFrame();
		int dispatches = 0;
		auto runPass = [&](const char* desc, const std::string& hdr, const char* body,
		                   const pl_shader_desc* descs, int nDescs,
		                   const pl_shader_var* vars, int nVars,
		                   int gx, int gy, int gw = 16, int gh = 16, size_t shmem = 0) -> bool
		{
			if (!VpvGpu::PassWithParamSsboOverflow(gpu, dispatch, paramSsboPool_, desc, hdr, body, descs, nDescs, vars, nVars, gx, gy, shmem, gw, gh))
				return false;
			++dispatches;
			return true;
		};

		// Zero-image-change direct export safety check for caller-supplied luma export targets (3*cw x ch RGBA32F).
		auto isSafeDirectExportTarget = [&](pl_tex target) -> bool
		{
			if (!target || target->params.w != 3 * cw || target->params.h != ch ||
			    !target->params.sampleable || !target->params.storable || target->params.format != fmtRGBA32)
				return false;
			const pl_tex forbidden[] = {
				p.recYTex, p.curCleanTex, p.codecModelPbTex, p.curLowBandTex,
				motionVecTex, motionMetaTex, cellPriorTex, faceMaskTex, fastObjMaskTex,
				regionFocusTex, regionPriorsTex, edgeMapTex,
				carryCleanTex_, anchorCleanTex_, cellDriftTex_, cellRegionAuxTex_, cellRefBandEnergyTex_,
				dstOutY, dstOutClean, dstOutDelta, dstTdMaps, dstDiagFlags, dstGuardCell, dstWarpDiag,
				sc.motionGate, sc.cellWeights, sc.cellDiagC, sc.cellStats, sc.cellFocus,
				sc.warpedVal, sc.refFlags[0], sc.refFlags[1], sc.deltaScratch, sc.fineDiffScratch,
				sc.curBands, sc.bandTmpH, sc.curBandsMH, sc.curBandsLD3, sc.bandHalfTmp
			};
			for (pl_tex f : forbidden)
				if (f != nullptr && f == target)
					return false;
			for (int k = 0; k < K; ++k)
				if (refSpecs[static_cast<size_t>(k)].gpuCleanTex == target)
					return false;
			return true;
		};

		const int fullGx = Detail::GroupsFor(w, 16);
		const int fullGy = Detail::GroupsFor(h, 16);
		const int halfGx = Detail::GroupsFor(wHalf, 16);
		const int halfGy = Detail::GroupsFor(hHalf, 16);
		const int cellGx8 = Detail::GroupsFor(cw, 8);
		const int cellGy8 = Detail::GroupsFor(ch, 8);

		// P1-05: Hoist bandRingActive (with backing-slot EnsureTex readiness), preserveWarpedAnchorForKalman, and
		// ringWarpCommutatorSafe above Pass 1A so u_band_ring_ref_mask sets (1 << rk) iff Pass 1B serves rk from bandRing_.
		bool bandRingReady = BandRingActiveForDims(cfg_, w, h) && (cfg_.sourceBits >= 8 && cfg_.sourceBits <= 16) &&
			(PeakCodeForBits(cfg_.sourceBits) > 0.0) &&
			(p.curCleanTex != inRecYTex_ && p.curCleanTex != inCleanYTex_ && p.curCleanTex != inRefCleanTex_);
		const bool isAuxCorePassEarly = (p.seq == kInvalidBandRingSeq);
		lastProcessedW_ = w;
		lastProcessedH_ = h;
		if (!isAuxCorePassEarly)
			lastProcessedActive_ = ar;
		if (!bandRingReady)
		{
			FlushBandRingCache(gpu);
		}
		else
		{
			for (BandRingSlot& s : bandRing_)
			{
				const double effInScaleSlot = useInCodeScale ? static_cast<double>(uInCodeScale) : 1.0;
				const bool effInAffineSlot = useInCodeScale ? useInCodeAffine : true;
				if (s.valid && (s.w != w || s.h != h || s.sourceBits != cfg_.sourceBits ||
				                s.compact != compactBands || s.norm16 != useNorm16Bands ||
				                std::fabs(s.topSigma - effTopSigma) > 1e-6 ||
				                std::fabs(s.inCodeScale - effInScaleSlot) > 1e-4 ||
				                s.inCodeAffine != effInAffineSlot ||
				                s.active.x0 != ar.x0 || s.active.y0 != ar.y0 || s.active.x1 != ar.x1 || s.active.y1 != ar.y1))
				{
					s.valid = false; s.srcTex = nullptr; s.seq = 0; s.sourceBits = 0;
				}
				if (compactBands)
				{
					if (s.fullTex != nullptr) pl_tex_destroy(gpu, &s.fullTex);
				}
				else
				{
					if (s.mhTex != nullptr) pl_tex_destroy(gpu, &s.mhTex);
					if (s.ld3Tex != nullptr) pl_tex_destroy(gpu, &s.ld3Tex);
				}
				const bool okTex = compactBands
					? (Detail::EnsureTex(gpu, s.mhTex, w, h, fmtBandRG, true, true, false, false) &&
					   Detail::EnsureTex(gpu, s.ld3Tex, wHalf, hHalf, fmtBandRG, true, true, false, false))
					: Detail::EnsureTex(gpu, s.fullTex, w, h, fmtRGBA32, true, true, false, false);
				if (!okTex) { bandRingReady = false; break; }
			}
		}
		const bool bandRingActive = bandRingReady;
		const bool preserveWarpedAnchorForKalman =
			((effTopSigma > 0.0) || useNorm16Bands) && p.isConfirmedPeak && cfg_.enableAnchoredCarry &&
			cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
			p.anchoredCarryRefIdx >= 0 && p.anchoredCarryRefIdx < K;
		auto ringWarpCommutatorSafe = [&](const ActiveRefSpec& r) -> bool
		{
			if (r.cpuMotionOverriddenByPrepacked) return false;
			const bool hasPrepackedTex = (p.motionVecTex != nullptr || p.motionMetaTex != nullptr);
			if (hasPrepackedTex && r.motion != nullptr) return false;
			const bool prepackedGpuOnly = (r.motion == nullptr) && hasPrepackedTex;
			if (r.cameraHomography.valid)
			{
				const double h8 = r.cameraHomography.h[8];
				if (!std::isfinite(h8) || std::fabs(h8) <= kHomographyDenominatorFloor) return false;
				const double invH8 = 1.0 / h8;
				const double h0 = r.cameraHomography.h[0] * invH8, h1 = r.cameraHomography.h[1] * invH8;
				const double h2 = r.cameraHomography.h[2] * invH8, h3 = r.cameraHomography.h[3] * invH8;
				const double h4 = r.cameraHomography.h[4] * invH8, h5 = r.cameraHomography.h[5] * invH8;
				const double h6 = r.cameraHomography.h[6] * invH8, h7 = r.cameraHomography.h[7] * invH8;
				if (!std::isfinite(h0) || !std::isfinite(h1) || !std::isfinite(h2) || !std::isfinite(h3) ||
				    !std::isfinite(h4) || !std::isfinite(h5) || !std::isfinite(h6) || !std::isfinite(h7))
					return false;
				if (prepackedGpuOnly)
				{
					const double strain = (std::max)({ std::fabs(h0 - 1.0), std::fabs(h4 - 1.0),
						std::fabs(h1), std::fabs(h3), std::fabs(h6) * static_cast<double>(w), std::fabs(h7) * static_cast<double>(h) });
					return std::isfinite(strain) && (strain <= (1.0 / 16.0));
				}
				if (std::fabs(h6) * static_cast<double>(w) + std::fabs(h7) * static_cast<double>(h) > 0.0) return false;
				if (std::fabs(h0 - 1.0) > 1e-6 || std::fabs(h1) > 1e-6 || std::fabs(h2) > 1e-6 ||
				    std::fabs(h3) > 1e-6 || std::fabs(h4 - 1.0) > 1e-6 || std::fabs(h5) > 1e-6)
					return false;
			}
			if (prepackedGpuOnly) return true;
			if (r.motion == nullptr || !r.motion->IsWellFormed(cw, ch)) return false;
			for (size_t i = 0; i < numCells; ++i)
				if (r.motion->valid[i] == 0u || !std::isfinite(r.motion->vx[i]) || !std::isfinite(r.motion->vy[i]) ||
				    std::fabs(r.motion->vx[i]) > 1e-6 || std::fabs(r.motion->vy[i]) > 1e-6)
					return false;
			return true;
		};
		int ringMaskBits = 0;
		if (bandRingActive)
		{
			for (int rk = 0; rk < K; ++rk)
			{
				const ActiveRefSpec& r = refSpecs[static_cast<size_t>(rk)];
				if (!r.useGpuCarry && !(preserveWarpedAnchorForKalman && rk == p.anchoredCarryRefIdx) &&
				    r.cleanSeq != kInvalidBandRingSeq && r.gpuCleanTex != nullptr && r.gpuCleanTex != inRefCleanTex_ &&
				    ringWarpCommutatorSafe(r))
					ringMaskBits |= (1 << rk);
			}
		}

		// ---- PASS 1A: Camera-Relative Motion Gate + C^1 Trajectory Silhouette Dilation + C^1 FB Occlusion Gate (Pass 4) ----
		pl_tex activeMotionGate = sc.motionGate;
		{
			const bool wantExportMg = (cfg_.chromaReuseLumaWeights && cfg_.enableLeanChromaLumaReuse) || p.outLumaMotionGateTex != nullptr;
			pl_tex dstMg = p.outLumaMotionGateTex;
			if (wantExportMg && !dstMg && Detail::EnsureTex(gpu, outLumaMotionGateTex_, 3 * cw, ch, fmtRGBA32, true, true, false, false))
				dstMg = outLumaMotionGateTex_;
			const bool directMg = wantExportMg && isSafeDirectExportTarget(dstMg) &&
			                      dstMg != p.outLumaCellWeightsTex &&
			                      dstMg != p.outLumaCellDiagCTex;
			if (directMg)
				activeMotionGate = dstMg;

			const float uFrameSpan0 = static_cast<float>((K > 0) ? NormalizeFrameSpan(refSpecs[0].frameSpan) : 1);
			const float uFrameSpan1 = static_cast<float>((K > 1) ? NormalizeFrameSpan(refSpecs[1].frameSpan) : 1);
			const float uFrameSpan2 = static_cast<float>((K > 2) ? NormalizeFrameSpan(refSpecs[2].frameSpan) : 1);
			pl_tex fastObjBind = hasFastObjMask ? fastObjMaskTex : dummySampledTex_[0];
			if (coreHeaderCache_.motionGateHdr.empty())
			{
				std::string& hdr = coreHeaderCache_.motionGateHdr;
				hdr = staticGeom;
				if (bilinearWarp)
					hdr += VpvGpu::DefineInt("TD_BILINEAR_WARP", 1);
				hdr += VpvGpu::DefineInt("TD_HAS_BAND_RING_MASK", 1);
				hdr += VpvGpu::DefineInt("TD_HAS_MG_WARP_GAIN", 1);
				hdr += VpvGpu::DefineInt("TD_CLS_OBJECT", static_cast<int>(RegionMotionClass::Object));
				hdr += VpvGpu::DefineInt("TD_CLS_OVERLAY", static_cast<int>(RegionMotionClass::Overlay));
				hdr += VpvGpu::DefineInt("TD_CLS_DYN_TEX", static_cast<int>(RegionMotionClass::DynamicTexture));
				hdr += VpvGpu::DefineInt("TD_MAX_TRAJ_CELLS", kMaxTrajectoryDilationCells);
				hdr += VpvGpu::Define("TD_STILL_SPEED", kStillObjectSpeedPx);
				hdr += VpvGpu::Define("TD_FAST_CUTOFF", kFastObjectCutoffPx);
				hdr += VpvGpu::Define("TD_FAST_FINE_CUTOFF", kFastFineCutoffPx);
				hdr += VpvGpu::Define("TD_HARD_FB_OCCLUSION_PX", kHardFbOcclusionPx);
				hdr += Shaders::CachedBandTapsHeader();
				hdr += Shaders::kCoreHelpers;
				hdr += Shaders::kPass1MotionGateHeader;
			}
			pl_shader_desc d[4] = {
				VpvGpu::Sampled("motion_vec", motionVecTex),
				VpvGpu::Sampled("motion_meta", motionMetaTex),
				VpvGpu::Sampled("fast_object_mask", fastObjBind),
				VpvGpu::Storage("motion_gate", activeMotionGate)
			};
			const float uBandRingRefMask = static_cast<float>(ringMaskBits);
			const float uEnableEvidenceMotionGate = cfg_.enableEvidenceMotionGate ? 1.0f : 0.0f;
			pl_shader_var v[14] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_ref_motion_slot_0", &uRefMotionSlot0),
				VpvGpu::Var("u_ref_motion_slot_1", &uRefMotionSlot1),
				VpvGpu::Var("u_ref_motion_slot_2", &uRefMotionSlot2),
				VpvGpu::Var("u_frame_span_0", &uFrameSpan0),
				VpvGpu::Var("u_frame_span_1", &uFrameSpan1),
				VpvGpu::Var("u_frame_span_2", &uFrameSpan2),
				VpvGpu::Var("u_motion_meta_has_conf", &uMotionMetaHasConf),
				VpvGpu::Var("u_motion_meta_has_fb", &uMotionMetaHasFb),
				VpvGpu::Var("u_enable_hard_fb_gate", &uEnableHardFbGate),
				VpvGpu::Var("u_enable_traj_dilation", &uEnableTrajDilation),
				VpvGpu::Var("u_has_fast_obj_mask", &uHasFastObjMask),
				VpvGpu::Var("u_enable_evidence_motion_gate", &uEnableEvidenceMotionGate),
				VpvGpu::Var("u_band_ring_ref_mask", &uBandRingRefMask)
			};
			if (!runPass("td_v2_p1_motion_gate", coreHeaderCache_.motionGateHdr, Shaders::kPass1MotionGate, d, 4, v, 14,
			             Detail::GroupsFor(K * cw, 16), Detail::GroupsFor(ch, 16), 16, 16))
			{
				resetCarryIfActive();
				return failCore("td_v2_p1_motion_gate dispatch failed", StandInKind::GpuDispatchFailed);
			}
			// Fallback copy ONLY when caller supplied a non-directable external lumaMotionGateTex.
			if (wantExportMg && !directMg && dstMg != nullptr && dstMg->params.w == 3 * cw && dstMg->params.h == ch)
			{
				pl_shader_desc dmg[2] = {
					VpvGpu::Sampled("src_weights", activeMotionGate),
					VpvGpu::Storage("dst_weights", dstMg)
				};
				if (!runPass("td_v2_p1_copy_motion_gate", staticGeom, Shaders::kPass2CopyCellWeights, dmg, 2, nullptr, 0,
				             Detail::GroupsFor(3 * cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_copy_motion_gate dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}
		}

		// ---- PASS 1C Helper: Reference (LDS single-loop H+V) OR RealTime (half-res L/D3 + 1-pass LDS M/H, optional SC-06 RG16) ----
		if (standIns != nullptr)
			standIns->Engage(StandInKind::BandMemoW2);

		const std::string inCodeScaleDef = useInCodeScale
			? (VpvGpu::DefineInt("TD_IN_CODE_SCALE", 1) + (!useInCodeAffine ? VpvGpu::DefineInt("TD_IN_CODE_NO_ZERO", 1) : std::string()))
			: std::string();
		const std::string recCodeScaleDef = useRecCodeScale ? VpvGpu::DefineInt("TD_REC_CODE_SCALE", 1) : std::string();
		const std::string outCodeScaleDef = useOutCodeScale ? VpvGpu::DefineInt("TD_OUT_CODE_SCALE", 1) : std::string();
		auto getRefBandHdrH = [&]() -> const std::string&
		{
			if (coreHeaderCache_.refBandHdrH.empty())
				coreHeaderCache_.refBandHdrH = staticGeom + inCodeScaleDef + Shaders::BuildBandTapsHeader(effTopSigma) + Shaders::kCoreHelpers + Shaders::kPass1BandHHeader;
			return coreHeaderCache_.refBandHdrH;
		};
		auto getRefBandHdrHTrack = [&]() -> const std::string&
		{
			if (coreHeaderCache_.refBandHdrHTrack.empty())
				coreHeaderCache_.refBandHdrHTrack = VpvGpu::DefineInt("TD_RING_TRACK_NONFINITE", 1) + getRefBandHdrH();
			return coreHeaderCache_.refBandHdrHTrack;
		};
		auto getRefBandHdrV = [&]() -> const std::string&
		{
			if (coreHeaderCache_.refBandHdrV.empty())
				coreHeaderCache_.refBandHdrV = staticGeom + Shaders::BuildBandTapsHeader(effTopSigma) + Shaders::kPass1BandVHeader;
			return coreHeaderCache_.refBandHdrV;
		};
		auto getRtCurFineHdr = [&]() -> const std::string&
		{
			if (coreHeaderCache_.rtCurFineHdr.empty())
				coreHeaderCache_.rtCurFineHdr = staticGeom + norm16Defines + phaseADefine + inCodeScaleDef + Shaders::BuildFineTapHeader(effTopSigma) + Shaders::kCoreHelpers + Shaders::kPass1FullMHHeader;
			return coreHeaderCache_.rtCurFineHdr;
		};
		auto getRtCurFineHdrWarped = [&]() -> const std::string&
		{
			if (coreHeaderCache_.rtCurFineHdrWarped.empty())
				coreHeaderCache_.rtCurFineHdrWarped = VpvGpu::DefineInt("TD_SRC_NORM16", 1) + getRtCurFineHdr();
			return coreHeaderCache_.rtCurFineHdrWarped;
		};
		auto getRtCurFineHdrTrack = [&]() -> const std::string&
		{
			if (coreHeaderCache_.rtCurFineHdrTrack.empty())
				coreHeaderCache_.rtCurFineHdrTrack = VpvGpu::DefineInt("TD_RING_TRACK_NONFINITE", 1) + getRtCurFineHdr();
			return coreHeaderCache_.rtCurFineHdrTrack;
		};
		auto getRtHalf2DHdr = [&]() -> const std::string&
		{
			if (coreHeaderCache_.rtHalf2DHdr.empty())
				coreHeaderCache_.rtHalf2DHdr = staticGeom + norm16Defines + phaseADefine + Shaders::CachedHalfBandTapsHeader() + Shaders::kCoreHelpers + Shaders::kPass1Half2DHeader;
			return coreHeaderCache_.rtHalf2DHdr;
		};

		const size_t shmemBandH = static_cast<size_t>(16 * (16 + 2 * rLow)) * sizeof(float);
		const size_t shmemBandV = static_cast<size_t>((16 + 2 * rLow) * 16) * 4u * sizeof(float);
		const size_t fineTileDim = static_cast<size_t>(16 + 2 * rFine);
		const size_t shmemCurFineDown = (fineTileDim * (fineTileDim + 1u) + fineTileDim * 17u) * sizeof(float);
		const size_t halfTileDim = static_cast<size_t>(16 + 2 * rHLow);
		const size_t shmemHalf2D = (halfTileDim * (halfTileDim + 1u) + halfTileDim * 17u * 2u) * sizeof(float);

		auto runHalf2D = [&](pl_tex halfAreaIn, pl_tex dstRtLD3) -> bool
		{
			pl_shader_var halfRectV[4] = {
				VpvGpu::Var("u_hax0", &uHAx0),
				VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1),
				VpvGpu::Var("u_hay1", &uHAy1)
			};
			pl_shader_desc dh2d[2] = {
				VpvGpu::Sampled("half_area_in", halfAreaIn),
				VpvGpu::Storage("bands_ld3_out", dstRtLD3)
			};
			return runPass("td_v2_p1_half_2d", getRtHalf2DHdr(), Shaders::kPass1Half2D, dh2d, 2, halfRectV, 4, halfGx, halfGy, 16, 16, shmemHalf2D);
		};

		auto runBandDecomp = [&](pl_tex srcTex, float srcCodeScale, pl_tex dstRefFull, pl_tex dstRtMH, pl_tex dstRtLD3, int ringSlot = -1) -> bool
		{
			// Always bind a distinct pl_tex to cur_fallback when srcTex == p.curCleanTex so libplacebo sh_desc
			// never deduplicates src_tex & cur_fallback into one descriptor!
			const bool sameSrcCur = (srcTex == p.curCleanTex);
			float uSameSrcCur = sameSrcCur ? 1.0f : 0.0f;
			pl_tex curFallbackBind = sameSrcCur ? sc.cellFocus : p.curCleanTex;
			const bool trackRing = (ringSlot >= 0 && ringSlot < kBandRingSlots && bandRingFiniteTex_ != nullptr);
			float uRingSlotF = static_cast<float>(trackRing ? ringSlot : 0);
			if (trackRing)
			{
				float zeroSlot = 0.0f;
				pl_tex_transfer_params tp{};
				tp.tex = bandRingFiniteTex_;
				tp.rc.x0 = ringSlot;
				tp.rc.x1 = ringSlot + 1;
				tp.rc.y0 = 0;
				tp.rc.y1 = 1;
				tp.rc.z0 = 0;
				tp.rc.z1 = 1;
				tp.ptr = &zeroSlot;
				pl_tex_upload(gpu, &tp);
			}
			if (!compactBands)
			{
				pl_shader_var rectV[7] = {
					VpvGpu::Var("u_ax0", &uAx0),
					VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1),
					VpvGpu::Var("u_ay1", &uAy1),
					VpvGpu::Var("u_same_src_cur", &uSameSrcCur),
					VpvGpu::Var("u_ring_slot", &uRingSlotF),
					VpvGpu::Var("u_in_code_scale", &srcCodeScale)
				};
				int nRectV = trackRing ? 6 : 5;
				if (useInCodeScale)
				{
					if (!trackRing)
						rectV[5] = VpvGpu::Var("u_in_code_scale", &srcCodeScale);
					++nRectV;
				}
				pl_shader_desc dh[4] = {
					VpvGpu::Sampled("src_tex", srcTex),
					VpvGpu::Sampled("cur_fallback", curFallbackBind),
					VpvGpu::Storage("band_tmp_h", sc.bandTmpH),
					VpvGpu::Storage("ring_nonfinite_out", bandRingFiniteTex_)
				};
				if (!runPass(trackRing ? "td_v2_p1_band_h_track" : "td_v2_p1_band_h",
				             trackRing ? getRefBandHdrHTrack() : getRefBandHdrH(), Shaders::kPass1BandH,
				             dh, trackRing ? 4 : 3, rectV, nRectV, fullGx, fullGy, 16, 16, shmemBandH))
					return false;
				pl_shader_desc dv[2] = {
					VpvGpu::Sampled("band_tmp_h", sc.bandTmpH),
					VpvGpu::Storage("bands_out", dstRefFull)
				};
				return runPass("td_v2_p1_band_v", getRefBandHdrV(), Shaders::kPass1BandV, dv, 2, rectV, 4, fullGx, fullGy, 16, 16, shmemBandV);
			}

			// Luma Fusion 2 (TD-GPU-OPT-2): 1-pass full-res G_fine + 2x2 area downsample -> 1-pass 2D half-res (L, D3).
			// Stores (gFine, H) in FP32 RG32F dstRtMH; M = gFine - L computed in 1 ALU op at read time (eliminates p1_full_mh!).
			pl_shader_var rectAllV[11] = {
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_hax0", &uHAx0),
				VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1),
				VpvGpu::Var("u_hay1", &uHAy1),
				VpvGpu::Var("u_same_src_cur", &uSameSrcCur),
				VpvGpu::Var("u_ring_slot", &uRingSlotF),
				VpvGpu::Var("u_in_code_scale", &srcCodeScale)
			};
			int nRectAllV = trackRing ? 10 : 9;
			if (useInCodeScale)
			{
				if (!trackRing)
					rectAllV[9] = VpvGpu::Var("u_in_code_scale", &srcCodeScale);
				++nRectAllV;
			}
			pl_shader_desc dcf[5] = {
				VpvGpu::Sampled("src_tex", srcTex),
				VpvGpu::Sampled("cur_fallback", curFallbackBind),
				VpvGpu::Storage("bands_mh_out", dstRtMH),
				VpvGpu::Storage("half_area_out", sc.bandHalfTmp),
				VpvGpu::Storage("ring_nonfinite_out", bandRingFiniteTex_)
			};
			const bool srcIsNorm16Warp = (useNorm16Bands && srcTex == sc.warpedVal);
			const std::string& curFineHdrUse = trackRing
				? getRtCurFineHdrTrack()
				: (srcIsNorm16Warp ? getRtCurFineHdrWarped() : getRtCurFineHdr());
			if (!runPass(trackRing ? "td_v2_p1_cur_fine_down_track" : "td_v2_p1_cur_fine_down",
			             curFineHdrUse, Shaders::kPass1CurFineDown,
			             dcf, trackRing ? 5 : 4, rectAllV, nRectAllV, fullGx, fullGy, 16, 16, shmemCurFineDown))
				return false;
			return runHalf2D(sc.bandHalfTmp, dstRtLD3);
		};

		// B2 + Speedup #3 + Stage 4: TRUE pre-warp 4-slot (DelayBudget::kDesignDepth) decoded-frame band ring cache
		// with sourceBits verification, bound-slot protection, and GPU-resident non-finite flag.

		int boundRingSlotForCur = -1;
		int boundRingSlotForRef[kMaxGpuRefs] = { -1, -1, -1 };
		struct BandRingRenderGuard
		{
			BandRingSlot* slots = nullptr;
			~BandRingRenderGuard()
			{
				if (slots != nullptr)
					for (int i = 0; i < kBandRingSlots; ++i)
						slots[i].boundInRender = false;
			}
		} bandRingRenderGuard{ bandRing_ };
		auto ringSlotAlreadyBound = [&](int slotIdx) -> bool
		{
			if (slotIdx < 0) return true;
			if (bandRing_[slotIdx].boundInRender) return true;
			if (boundRingSlotForCur == slotIdx) return true;
			for (int j = 0; j < kMaxGpuRefs; ++j)
				if (boundRingSlotForRef[j] == slotIdx) return true;
			return false;
		};
		const double effInScaleSlot = useInCodeScale ? static_cast<double>(uInCodeScale) : 1.0;
		const bool effInAffineSlot = useInCodeScale ? useInCodeAffine : true;
		auto matchesBandRingSlot = [&](const BandRingSlot& s, pl_tex srcTex, uint64_t seqKey) -> bool
		{
			if (!s.valid || s.srcTex != srcTex || s.seq != seqKey ||
			    s.w != w || s.h != h || s.sourceBits != cfg_.sourceBits ||
			    s.compact != compactBands || s.norm16 != useNorm16Bands ||
			    std::fabs(s.topSigma - effTopSigma) > 1e-6 ||
			    std::fabs(s.inCodeScale - effInScaleSlot) > 1e-4 ||
			    s.inCodeAffine != effInAffineSlot ||
			    s.active.x0 != ar.x0 || s.active.y0 != ar.y0 ||
			    s.active.x1 != ar.x1 || s.active.y1 != ar.y1)
			{
				return false;
			}
			return compactBands
				? (s.mhTex != nullptr && s.ld3Tex != nullptr &&
				   s.mhTex->params.w == w && s.mhTex->params.h == h &&
				   s.ld3Tex->params.w == wHalf && s.ld3Tex->params.h == hHalf)
				: (s.fullTex != nullptr && s.fullTex->params.w == w && s.fullTex->params.h == h);
		};
		auto findBandRingSlot = [&](pl_tex srcTex, uint64_t seqKey) -> int
		{
			if (!bandRingActive || srcTex == nullptr || seqKey == kInvalidBandRingSeq)
				return -1;
			for (int i = 0; i < kBandRingSlots; ++i)
			{
				if (matchesBandRingSlot(bandRing_[i], srcTex, seqKey))
				{
					bandRing_[i].lruTick = ++bandRingTick_;
					bandRing_[i].boundInRender = true;
					return i;
				}
			}
			return -1;
		};
		// Upfront pre-bind any already-warm current/reference slots so cold-ref allocation never evicts a sibling warm ref!
		if (bandRingActive)
		{
			if (p.curLowBandTex == nullptr && p.curCleanTex != nullptr && p.seq != kInvalidBandRingSeq)
			{
				for (int i = 0; i < kBandRingSlots; ++i)
				{
					if (matchesBandRingSlot(bandRing_[i], p.curCleanTex, p.seq))
					{
						bandRing_[i].boundInRender = true;
						break;
					}
				}
			}
			for (int rk = 0; rk < K; ++rk)
			{
				const ActiveRefSpec& rs = refSpecs[static_cast<size_t>(rk)];
				if (rs.useGpuCarry || rs.gpuCleanTex == nullptr || rs.cleanSeq == kInvalidBandRingSeq)
					continue;
				for (int i = 0; i < kBandRingSlots; ++i)
				{
					if (matchesBandRingSlot(bandRing_[i], rs.gpuCleanTex, rs.cleanSeq))
					{
						bandRing_[i].boundInRender = true;
						break;
					}
				}
			}
		}
		auto isSeqProtectedInRender = [&](const BandRingSlot& s) -> bool
		{
			if (!s.valid)
				return false;
			for (size_t pi = 0; pi < protectedBandRingCount_; ++pi)
			{
				if (protectedBandRingSeqs_[pi] != kInvalidBandRingSeq && s.seq == protectedBandRingSeqs_[pi])
					return true;
			}
			return false;
		};
		auto allocBandRingSlot = [&](pl_tex srcTex, uint64_t seqKey) -> int
		{
			if (!bandRingActive || srcTex == nullptr || seqKey == kInvalidBandRingSeq)
				return -1;
			int pick = -1;
			uint64_t bestTick = UINT64_MAX;
			for (int pass = 0; pass < 2 && pick < 0; ++pass)
			{
				for (int i = 0; i < kBandRingSlots; ++i)
				{
					if (ringSlotAlreadyBound(i)) continue;
					if (pass == 0 && isSeqProtectedInRender(bandRing_[i])) continue;
					if (!bandRing_[i].valid) { pick = i; break; }
					if (bandRing_[i].lruTick < bestTick) { bestTick = bandRing_[i].lruTick; pick = i; }
				}
			}
			if (pick < 0)
				return -1;
			BandRingSlot& slot = bandRing_[pick];
			bool okAlloc = false;
			if (compactBands)
			{
				okAlloc = Detail::EnsureTex(gpu, slot.mhTex, w, h, fmtBandRG, true, true, false, false) &&
				          Detail::EnsureTex(gpu, slot.ld3Tex, wHalf, hHalf, fmtBandRG, true, true, false, false);
			}
			else
			{
				okAlloc = Detail::EnsureTex(gpu, slot.fullTex, w, h, fmtRGBA32, true, true, false, false);
			}
			if (!okAlloc)
			{
				slot.valid = false;
				slot.srcTex = nullptr;
				slot.seq = 0;
				slot.sourceBits = 0;
				return -1;
			}
			slot.valid = false; // Marked valid only after runBandDecomp succeeds!
			slot.srcTex = srcTex;
			slot.seq = seqKey;
			slot.w = w;
			slot.h = h;
			slot.sourceBits = cfg_.sourceBits;
			slot.active = ar;
			slot.compact = compactBands;
			slot.norm16 = useNorm16Bands;
			slot.topSigma = ClampHBandTopSigma(cfg_.hBandTopSigma);
			slot.inCodeScale = useInCodeScale ? static_cast<double>(uInCodeScale) : 1.0;
			slot.inCodeAffine = useInCodeScale ? useInCodeAffine : true;
			slot.boundInRender = true;
			slot.lruTick = ++bandRingTick_;
			return pick;
		};

		// Preserve arena-owned curBandsMH handle BEFORE bandRing_ aliasing so Pass 4 smooth-guard scratch
		// NEVER overwrites a persistent bandRing_[slot].mhTex!
		pl_tex arenaCurBandsMH = sc.curBandsMH;

		// Decompose current frame grain-free clean into curBands.
		// SOTA #10 (kBandMemo): when caller supplies a valid precomputed low band L = G(kSigmaBase),
		// skip the current-frame coarse low-band H+V blur passes in ONE single fused shader pass!
		if (p.curLowBandTex != nullptr)
		{
			const bool memoIsHalf = (p.curLowBandTex->params.w == wHalf && p.curLowBandTex->params.h == hHalf &&
			                         (wHalf != w || hHalf != h));
			// OPUS-L1: In Preset::Reference with full-res curLowBandTex, compute exact full-res G(sqrt(6.0^2 - 2.5^2)) D3
			// directly in LDS (16.2 KB) instead of 2x2 box downsampling!
			const bool memoFullD3 = (!compactBands && !memoIsHalf);
			size_t shmemMemo = 0;
			if (memoFullD3)
			{
				const size_t fDiffDim = static_cast<size_t>(16 + 2 * phys.rFDiff);
				shmemMemo = (fineTileDim * fineTileDim + fineTileDim * 16u +
				             fDiffDim * fDiffDim + fDiffDim * 16u) * sizeof(float);
			}
			else
			{
				const size_t hDiffDim = static_cast<size_t>(10 + 2 * phys.rHDiff);
				shmemMemo = (fineTileDim * fineTileDim + fineTileDim * 16u +
				             hDiffDim * hDiffDim + hDiffDim * 10u + 100u) * sizeof(float);
			}

			std::string& memoHdr = coreHeaderCache_.memoHdr[memoIsHalf ? 1u : 0u];
			if (memoHdr.empty())
			{
				memoHdr = staticGeom + norm16Defines + inCodeScaleDef;
				memoHdr += VpvGpu::DefineInt("TD_MEMO_COMPACT", compactBands ? 1 : 0);
				memoHdr += VpvGpu::DefineInt("TD_MEMO_IS_HALF", memoIsHalf ? 1 : 0);
				memoHdr += VpvGpu::DefineInt("TD_MEMO_FULL_D3", memoFullD3 ? 1 : 0);
				memoHdr += Shaders::BuildFineTapHeader(effTopSigma);
				memoHdr += memoFullD3 ? Shaders::CachedFullDiffTapHeader() : Shaders::CachedHalfDiffTapHeader();
				memoHdr += Shaders::kCoreHelpers;
				memoHdr += Shaders::kHalfBandSamplerHelper;
				memoHdr += Shaders::kPass1BandFromMemoHeader;
			}

			pl_shader_var rectAllV[9] = {
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_hax0", &uHAx0),
				VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1),
				VpvGpu::Var("u_hay1", &uHAy1),
				VpvGpu::Var("u_in_code_scale", &uInCodeScale)
			};
			const int nMemoV = useInCodeScale ? 9 : 8;
			bool memoOk = false;
			if (!compactBands)
			{
				pl_shader_desc dm[3] = {
					VpvGpu::Sampled("src_tex", p.curCleanTex),
					VpvGpu::Sampled("cur_low_band", p.curLowBandTex),
					VpvGpu::Storage("bands_out", sc.curBands)
				};
				memoOk = runPass("td_v2_p1_band_from_memo", memoHdr, Shaders::kPass1BandFromMemo,
				                 dm, 3, rectAllV, nMemoV, fullGx, fullGy, 16, 16, shmemMemo);
			}
			else
			{
				pl_shader_desc dm[4] = {
					VpvGpu::Sampled("src_tex", p.curCleanTex),
					VpvGpu::Sampled("cur_low_band", p.curLowBandTex),
					VpvGpu::Storage("bands_mh_out", sc.curBandsMH),
					VpvGpu::Storage("bands_ld3_out", sc.curBandsLD3)
				};
				memoOk = runPass("td_v2_p1_band_from_memo", memoHdr, Shaders::kPass1BandFromMemo,
				                 dm, 4, rectAllV, nMemoV, fullGx, fullGy, 16, 16, shmemMemo);
			}
			if (!memoOk)
			{
				resetCarryIfActive();
				return failCore("td_v2_p1_band_from_memo current clean dispatch failed", StandInKind::GpuDispatchFailed);
			}
			oc.usedExternalBandMemo = true;
		}
		else
		{
			const int curRingHit = p.cacheCurBandsInRing ? findBandRingSlot(p.curCleanTex, p.seq) : -1;
			if (curRingHit >= 0)
			{
				boundRingSlotForCur = curRingHit;
				if (compactBands) { sc.curBandsMH = bandRing_[curRingHit].mhTex; sc.curBandsLD3 = bandRing_[curRingHit].ld3Tex; }
				else              { sc.curBands = bandRing_[curRingHit].fullTex; }
				++oc.bandRingHits;
			}
			else
			{
				const int curRingNew = p.cacheCurBandsInRing ? allocBandRingSlot(p.curCleanTex, p.seq) : -1;
				if (curRingNew >= 0)
				{
					pl_tex dstFull = compactBands ? sc.curBands : bandRing_[curRingNew].fullTex;
					pl_tex dstMH = compactBands ? bandRing_[curRingNew].mhTex : sc.curBandsMH;
					pl_tex dstLD3 = compactBands ? bandRing_[curRingNew].ld3Tex : sc.curBandsLD3;
					if (!runBandDecomp(p.curCleanTex, uInCodeScale, dstFull, dstMH, dstLD3, curRingNew))
					{
						resetCarryIfActive();
						return failCore("td_v2_p1_band current clean dispatch failed", StandInKind::GpuDispatchFailed);
					}
					bandRing_[curRingNew].valid = true;
					boundRingSlotForCur = curRingNew;
					if (compactBands) { sc.curBandsMH = dstMH; sc.curBandsLD3 = dstLD3; }
					else              { sc.curBands = dstFull; }
				}
				else if (!runBandDecomp(p.curCleanTex, uInCodeScale, sc.curBands, sc.curBandsMH, sc.curBandsLD3))
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_band current clean dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}
		}

		// ---- PASS 1B + 1C: Reverse-Order Warp (k = K-1 .. 0) + Band Decomp ----
		// Hardware-profiled RTX 3050 Ti optimal: separate p1_warp (zero halo duplication) + 2-pass p1_cur_fine_down/p1_half_2d,
		// OR when enableBandRingCache is active (B2 + Speedup #3): TRUE pre-warp 3-frame band ring (1 band split per unique frame!).
		auto getWarpHdr = [&]() -> const std::string&
		{
			if (coreHeaderCache_.warpHdr.empty())
			{
				coreHeaderCache_.warpHdr = staticGeom + norm16Defines + phaseADefine + inCodeScaleDef +
					(bilinearWarp ? VpvGpu::DefineInt("TD_BILINEAR_WARP", 1) : std::string()) + (cfg_.enableBimodalWarpSelector ? VpvGpu::DefineInt("TD_BIMODAL_WARP_SEL", 1) : std::string()) +
					VpvGpu::DefineInt("TD_CLS_CAMERA", static_cast<int>(RegionMotionClass::Camera)) +
					Shaders::kCoreHelpers + Shaders::kPass1WarpHeader;
			}
			return coreHeaderCache_.warpHdr;
		};
		auto getWarpFineDownHdr = [&]() -> const std::string&
		{
			if (coreHeaderCache_.warpFineDownHdr.empty())
			{
				coreHeaderCache_.warpFineDownHdr = staticGeom + norm16Defines + phaseADefine + inCodeScaleDef +
					(bilinearWarp ? VpvGpu::DefineInt("TD_BILINEAR_WARP", 1) : std::string()) +
					(cfg_.enableBimodalWarpSelector ? VpvGpu::DefineInt("TD_BIMODAL_WARP_SEL", 1) : std::string()) +
					VpvGpu::DefineInt("TD_CLS_CAMERA", static_cast<int>(RegionMotionClass::Camera)) +
					Shaders::BuildFineTapHeader(effTopSigma) + Shaders::kCoreHelpers + Shaders::kPass1WarpFineDownHeader;
			}
			return coreHeaderCache_.warpFineDownHdr;
		};
		auto getWarpBandHdr = [&]() -> const std::string&
		{
			if (coreHeaderCache_.warpBandHdr.empty())
			{
				coreHeaderCache_.warpBandHdr = staticGeom + norm16Defines + phaseADefine +
					(bilinearWarp ? VpvGpu::DefineInt("TD_BILINEAR_WARP", 1) : std::string()) + (cfg_.enableBimodalWarpSelector ? VpvGpu::DefineInt("TD_BIMODAL_WARP_SEL", 1) : std::string()) +
					VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0) +
					VpvGpu::DefineInt("TD_CLS_CAMERA", static_cast<int>(RegionMotionClass::Camera)) +
					Shaders::kCoreHelpers;
			}
			return coreHeaderCache_.warpBandHdr;
		};
		const size_t shmemWarp = (24u * 25u + 33u) * sizeof(float);
		const size_t shmemWarpFineDown = (30u * 31u + fineTileDim * (fineTileDim + 1u) + fineTileDim * 17u + 42u) * sizeof(float);
		int curFlagsSlot = 0;

		int pass1bOrder[kMaxGpuRefs] = { 0, 1, 2 };
		int nPass1bOrder = 0;
		for (int k = K - 1; k >= 0; --k)
		{
			if (preserveWarpedAnchorForKalman && k == p.anchoredCarryRefIdx)
				continue;
			pass1bOrder[nPass1bOrder++] = k;
		}
		if (preserveWarpedAnchorForKalman)
			pass1bOrder[nPass1bOrder++] = p.anchoredCarryRefIdx;

		bool warpedValHoldsAnchorClean = false;
		for (int ordIdx = 0; ordIdx < nPass1bOrder; ++ordIdx)
		{
			const int k = pass1bOrder[ordIdx];
			const ActiveRefSpec& rSpec = refSpecs[static_cast<size_t>(k)];
			pl_tex refSrcTex = rSpec.gpuCleanTex;
			if (refSrcTex == nullptr)
			{
				if (!Detail::EnsureTex(gpu, inRefCleanTex_, w, h, fmtR32, true, false, true, false) ||
				    !Detail::UploadPlaneR32F(gpu, inRefCleanTex_, *rSpec.cpuClean))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine ref clean upload failed", StandInKind::GpuDispatchFailed);
				}
				refSrcTex = inRefCleanTex_;
			}

			const bool isFirst = (ordIdx == 0);
			const int dstFlagsSlot = isFirst ? 0 : (1 - curFlagsSlot);
			const int srcFlagsSlot = isFirst ? 1 : curFlagsSlot; // Always distinct from dstFlagsSlot (zero SRV/UAV alias!)
			const bool sameRefCur = (refSrcTex == p.curCleanTex);
			const float uRefIdx = static_cast<float>(k);
			const float uMotionSlot = static_cast<float>(rSpec.motionSlot);
			const float uFlagsClear = isFirst ? 1.0f : 0.0f;
			const float uSameRefCur = sameRefCur ? 1.0f : 0.0f;
			const float uUseH = rSpec.cameraHomography.valid ? 1.0f : 0.0f;
			const float uH[9] = {
				static_cast<float>(rSpec.cameraHomography.h[0]),
				static_cast<float>(rSpec.cameraHomography.h[1]),
				static_cast<float>(rSpec.cameraHomography.h[2]),
				static_cast<float>(rSpec.cameraHomography.h[3]),
				static_cast<float>(rSpec.cameraHomography.h[4]),
				static_cast<float>(rSpec.cameraHomography.h[5]),
				static_cast<float>(rSpec.cameraHomography.h[6]),
				static_cast<float>(rSpec.cameraHomography.h[7]),
				static_cast<float>(rSpec.cameraHomography.h[8])
			};

			const bool refIsInternalCodeTex =
				rSpec.useGpuCarry || (refSrcTex == anchorCleanTex_) || (refSrcTex == carryCleanTex_) || (refSrcTex == inRefCleanTex_);
			float uRefCodeScale = refIsInternalCodeTex ? 1.0f : uInCodeScale;

			// B2 + BLOCKER-1 + Speedup #3 + C22: Pre-warp 3-frame decoded-frame band ring cache (only when identity-exact!).
			const bool ringEligible = bandRingActive && !rSpec.useGpuCarry &&
			                          !(preserveWarpedAnchorForKalman && k == p.anchoredCarryRefIdx) &&
			                          rSpec.cleanSeq != kInvalidBandRingSeq &&
			                          refSrcTex != nullptr && refSrcTex != inRefCleanTex_ && refSrcTex != anchorCleanTex_;
			const bool ringExact = ((ringMaskBits & (1 << k)) != 0);
			if (ringEligible && !ringExact)
				++oc.bandRingWarpFallbackRefs;
			if (ringExact)
			{
				int rSlot = findBandRingSlot(refSrcTex, rSpec.cleanSeq);
				if (rSlot >= 0)
				{
					++oc.bandRingHits;
				}
				else
				{
					rSlot = allocBandRingSlot(refSrcTex, rSpec.cleanSeq);
					if (rSlot >= 0)
					{
						BandRingSlot& slot = bandRing_[rSlot];
						++oc.bandRingMisses;
						pl_tex dstFull = compactBands ? sc.refBands[k] : slot.fullTex;
						pl_tex dstMH = compactBands ? slot.mhTex : sc.refBandsMH[k];
						pl_tex dstLD3 = compactBands ? slot.ld3Tex : sc.refBandsLD3[k];
						if (!runBandDecomp(refSrcTex, uRefCodeScale, dstFull, dstMH, dstLD3, rSlot))
						{
							resetCarryIfActive();
							return failCore("td_v2_p1_band ring ref dispatch failed", StandInKind::GpuDispatchFailed);
						}
						slot.valid = true;
					}
				}
				if (rSlot >= 0)
				{
					++oc.bandRingServedRefs;
					boundRingSlotForRef[k] = rSlot;
					const float uRingSlotWarp = static_cast<float>(rSlot);
					const float uRingCheckNonFinite = (bandRingFiniteTex_ != nullptr) ? 1.0f : 0.0f;
					pl_tex ringNfBind = (bandRingFiniteTex_ != nullptr) ? bandRingFiniteTex_ : dummySampledTex_[0];
					pl_shader_var wbv[24] = {
						VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
						VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
						VpvGpu::Var("u_ref_idx", &uRefIdx),
						VpvGpu::Var("u_motion_slot", &uMotionSlot),
						VpvGpu::Var("u_flags_clear", &uFlagsClear),
						VpvGpu::Var("u_use_homography", &uUseH),
						VpvGpu::Var("u_enable_smooth_warp", &uEnableSmoothWarp),
						VpvGpu::Var("u_ring_slot", &uRingSlotWarp),
						VpvGpu::Var("u_ring_check_nonfinite", &uRingCheckNonFinite),
						VpvGpu::Var("u_h0", &uH[0]), VpvGpu::Var("u_h1", &uH[1]), VpvGpu::Var("u_h2", &uH[2]),
						VpvGpu::Var("u_h3", &uH[3]), VpvGpu::Var("u_h4", &uH[4]), VpvGpu::Var("u_h5", &uH[5]),
						VpvGpu::Var("u_h6", &uH[6]), VpvGpu::Var("u_h7", &uH[7]), VpvGpu::Var("u_h8", &uH[8]),
						VpvGpu::Var("u_hax0", &uHAx0), VpvGpu::Var("u_hay0", &uHAy0),
						VpvGpu::Var("u_hax1", &uHAx1), VpvGpu::Var("u_hay1", &uHAy1)
					};
					pl_shader_desc dwb[12] = {
						VpvGpu::Sampled(compactBands ? "src_bands_mh" : "src_bands_full",
						                compactBands ? bandRing_[rSlot].mhTex : bandRing_[rSlot].fullTex),
						VpvGpu::Sampled(compactBands ? "cur_bands_mh" : "cur_bands_full",
						                compactBands ? sc.curBandsMH : sc.curBands),
						VpvGpu::Sampled("ref_clean", refSrcTex),
						VpvGpu::Sampled("ring_nonfinite", ringNfBind),
						VpvGpu::Sampled("motion_vec", motionVecTex),
						VpvGpu::Sampled("motion_meta", motionMetaTex),
						VpvGpu::Sampled("ref_flags_in", sc.refFlags[srcFlagsSlot]),
						VpvGpu::Storage(compactBands ? "dst_bands_mh" : "dst_bands_full",
						                compactBands ? sc.refBandsMH[k] : sc.refBands[k]),
						VpvGpu::Storage("ref_flags_out", sc.refFlags[dstFlagsSlot]),
						VpvGpu::Sampled("src_bands_ld3", compactBands ? bandRing_[rSlot].ld3Tex : dummySampledTex_[0]),
						VpvGpu::Sampled("cur_bands_ld3", compactBands ? sc.curBandsLD3 : dummySampledTex_[0]),
						VpvGpu::Storage("dst_bands_ld3", compactBands ? sc.refBandsLD3[k] : sc.refBands[k])
					};
					if (!runPass("td_v2_p1_warp_bands", getWarpBandHdr(), Shaders::CachedPass1WarpBandsBody().c_str(),
					             dwb, compactBands ? 12 : 9, wbv, compactBands ? 24 : 20, fullGx, fullGy, 16, 16))
					{
						resetCarryIfActive();
						return failCore("td_v2_p1_warp_bands dispatch failed", StandInKind::GpuDispatchFailed);
					}
					curFlagsSlot = dstFlagsSlot;
					continue;
				}
			}

			const bool useFusedWarpFineDown = compactBands && !(preserveWarpedAnchorForKalman && k == p.anchoredCarryRefIdx);
			if (useFusedWarpFineDown)
			{
				pl_shader_desc dwfd[8] = {
					VpvGpu::Sampled("ref_clean", refSrcTex),
					VpvGpu::Sampled("cur_clean", sameRefCur ? sc.cellFocus : p.curCleanTex),
					VpvGpu::Sampled("motion_vec", motionVecTex),
					VpvGpu::Sampled("motion_meta", motionMetaTex),
					VpvGpu::Sampled("ref_flags_in", sc.refFlags[srcFlagsSlot]),
					VpvGpu::Storage("bands_mh_out", sc.refBandsMH[k]),
					VpvGpu::Storage("half_area_out", sc.bandHalfTmp),
					VpvGpu::Storage("ref_flags_out", sc.refFlags[dstFlagsSlot])
				};
				pl_shader_var wvfd[25] = {
					VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
					VpvGpu::Var("u_hax0", &uHAx0), VpvGpu::Var("u_hay0", &uHAy0),
					VpvGpu::Var("u_hax1", &uHAx1), VpvGpu::Var("u_hay1", &uHAy1),
					VpvGpu::Var("u_ref_idx", &uRefIdx),
					VpvGpu::Var("u_motion_slot", &uMotionSlot),
					VpvGpu::Var("u_flags_clear", &uFlagsClear),
					VpvGpu::Var("u_same_ref_cur", &uSameRefCur),
					VpvGpu::Var("u_use_homography", &uUseH),
					VpvGpu::Var("u_enable_smooth_warp", &uEnableSmoothWarp),
					VpvGpu::Var("u_h0", &uH[0]), VpvGpu::Var("u_h1", &uH[1]), VpvGpu::Var("u_h2", &uH[2]),
					VpvGpu::Var("u_h3", &uH[3]), VpvGpu::Var("u_h4", &uH[4]), VpvGpu::Var("u_h5", &uH[5]),
					VpvGpu::Var("u_h6", &uH[6]), VpvGpu::Var("u_h7", &uH[7]), VpvGpu::Var("u_h8", &uH[8]),
					VpvGpu::Var("u_in_code_scale", &uInCodeScale),
					VpvGpu::Var("u_ref_code_scale", &uRefCodeScale)
				};
				if (!runPass("td_v2_p1_warp_fine_down", getWarpFineDownHdr(), Shaders::CachedPass1WarpFineDownBody().c_str(),
				             dwfd, 8, wvfd, useInCodeScale ? 25 : 23, fullGx, fullGy, 16, 16, shmemWarpFineDown))
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_warp_fine_down dispatch failed", StandInKind::GpuDispatchFailed);
				}
				curFlagsSlot = dstFlagsSlot;
				if (!runHalf2D(sc.bandHalfTmp, sc.refBandsLD3[k]))
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_half_2d ref dispatch failed", StandInKind::GpuDispatchFailed);
				}
				continue;
			}

			if (sc.warpedVal == nullptr)
			{
				if (!Detail::EnsureTex(gpu, privWarpedVal_, w, h, useNorm16Bands ? fmtR16 : fmtR32, true, true, false, false))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine lazy warpedVal alloc failed", StandInKind::GpuDispatchFailed);
				}
				sc.warpedVal = privWarpedVal_;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::GpuPrivateScratchFallback, "TdV2GpuEngine lazy privWarpedVal_ fallback");
			}
			pl_shader_desc dw[7] = {
				VpvGpu::Sampled("ref_clean", refSrcTex),
				VpvGpu::Sampled("cur_clean", sameRefCur ? sc.cellFocus : p.curCleanTex),
				VpvGpu::Sampled("motion_vec", motionVecTex),
				VpvGpu::Sampled("motion_meta", motionMetaTex),
				VpvGpu::Sampled("ref_flags_in", sc.refFlags[srcFlagsSlot]),
				VpvGpu::Storage("warped_val", sc.warpedVal),
				VpvGpu::Storage("ref_flags_out", sc.refFlags[dstFlagsSlot])
			};
			pl_shader_var wv[21] = {
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_ref_idx", &uRefIdx),
				VpvGpu::Var("u_motion_slot", &uMotionSlot),
				VpvGpu::Var("u_flags_clear", &uFlagsClear),
				VpvGpu::Var("u_same_ref_cur", &uSameRefCur),
				VpvGpu::Var("u_use_homography", &uUseH),
				VpvGpu::Var("u_enable_smooth_warp", &uEnableSmoothWarp),
				VpvGpu::Var("u_h0", &uH[0]), VpvGpu::Var("u_h1", &uH[1]), VpvGpu::Var("u_h2", &uH[2]),
				VpvGpu::Var("u_h3", &uH[3]), VpvGpu::Var("u_h4", &uH[4]), VpvGpu::Var("u_h5", &uH[5]),
				VpvGpu::Var("u_h6", &uH[6]), VpvGpu::Var("u_h7", &uH[7]), VpvGpu::Var("u_h8", &uH[8]),
				VpvGpu::Var("u_in_code_scale", &uInCodeScale),
				VpvGpu::Var("u_ref_code_scale", &uRefCodeScale)
			};
			if (!runPass("td_v2_p1_warp", getWarpHdr(), Shaders::CachedPass1WarpAndGateBody().c_str(), dw, 7, wv, useInCodeScale ? 21 : 19, fullGx, fullGy, 16, 16, shmemWarp))
			{
				resetCarryIfActive();
				return failCore("td_v2_p1_warp dispatch failed", StandInKind::GpuDispatchFailed);
			}
			curFlagsSlot = dstFlagsSlot;

			auto refWarpIsExactIdentity = [&](const ActiveRefSpec& r) -> bool
			{
				if (r.useGpuCarry || refSrcTex == nullptr || r.cpuMotionOverriddenByPrepacked)
					return false;
				if (p.motionVecTex != nullptr || p.motionMetaTex != nullptr)
					return false;
				if (r.cameraHomography.valid)
				{
					const double h8 = r.cameraHomography.h[8];
					if (!std::isfinite(h8) || std::fabs(h8) <= kHomographyDenominatorFloor)
						return false;
					const double invH8 = 1.0 / h8;
					if (r.cameraHomography.h[0] * invH8 != 1.0 || r.cameraHomography.h[4] * invH8 != 1.0 ||
					    r.cameraHomography.h[1] * invH8 != 0.0 || r.cameraHomography.h[2] * invH8 != 0.0 ||
					    r.cameraHomography.h[3] * invH8 != 0.0 || r.cameraHomography.h[5] * invH8 != 0.0 ||
					    r.cameraHomography.h[6] * invH8 != 0.0 || r.cameraHomography.h[7] * invH8 != 0.0)
						return false;
				}
				if (r.motion == nullptr || !r.motion->IsWellFormed(cw, ch))
					return false;
				for (size_t i = 0; i < numCells; ++i)
				{
					if (r.motion->valid[i] == 0u ||
					    !std::isfinite(r.motion->vx[i]) || !std::isfinite(r.motion->vy[i]) ||
					    r.motion->vx[i] != 0.0 || r.motion->vy[i] != 0.0)
						return false;
				}
				return true;
			};
			const bool isIdentityRef = refWarpIsExactIdentity(rSpec);
			pl_tex decompSrc = isIdentityRef ? refSrcTex : sc.warpedVal;
			const float decompSrcScale = isIdentityRef ? uRefCodeScale : (useNorm16Bands ? uInCodeScale : 1.0f);
			if (!runBandDecomp(decompSrc, decompSrcScale, sc.refBands[k], sc.refBandsMH[k], sc.refBandsLD3[k]))
			{
				resetCarryIfActive();
				return failCore("td_v2_p1_band ref dispatch failed", StandInKind::GpuDispatchFailed);
			}
			warpedValHoldsAnchorClean = (k == p.anchoredCarryRefIdx);
		}
		pl_tex finalRefFlagsTex = sc.refFlags[curFlagsSlot];

		// ---- PASS 1-ANC & PASS 1-DRIFT (UPG-BLKR-3 / H-4 / PROD-GPU-BUG-2): GPU Anchored Carry Held-Out & Real kDrift ----
		bool hasCellDriftTex = false;
		int anchorDriftMode = 0;
		if (p.anchoredCarryRefIdx >= 0 || p.isConfirmedPeak)
		{
			const bool r32Blittable = ((fmtR32->caps & PL_FMT_CAP_BLITTABLE) != 0);
			const bool needClearBar0 = (anchorBarredTex_[0] == nullptr || anchorBarredTex_[0]->params.w != cw ||
			                            anchorBarredTex_[0]->params.h != ch || anchorBarredTex_[0]->params.blit_dst != r32Blittable);
			const bool needClearBar1 = (anchorBarredTex_[1] == nullptr || anchorBarredTex_[1]->params.w != cw ||
			                            anchorBarredTex_[1]->params.h != ch || anchorBarredTex_[1]->params.blit_dst != r32Blittable);
			const bool barReady =
				Detail::EnsureTex(gpu, anchorBarredTex_[0], cw, ch, fmtR32, true, true, true, false, r32Blittable) &&
				Detail::EnsureTex(gpu, anchorBarredTex_[1], cw, ch, fmtR32, true, true, true, false, r32Blittable) &&
				Detail::EnsureTex(gpu, cellDriftTex_, cw, ch, fmtRG32, true, true, false, false);
			if (!barReady)
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine anchorBarred/cellDrift alloc failed", StandInKind::GpuDispatchFailed);
			}
			if (needClearBar0)
				Detail::ClearTexZeroR32WithScratch(gpu, anchorBarredTex_[0], cw, ch, scratchZeroBuf_);
			if (needClearBar1)
				Detail::ClearTexZeroR32WithScratch(gpu, anchorBarredTex_[1], cw, ch, scratchZeroBuf_);
			// PROD-GPU-BUG-2: Always reset anchorBarredTex_[ancBarSlot_] to 0.0 on seed/re-anchor peaks without
			// active anchoredCarryRefIdx (matches CPU TdV2ReferenceEngine.h:3110-3111 even when hasAnchorComposedMotion == false).
			if (p.isConfirmedPeak && p.anchoredCarryRefIdx < 0)
				Detail::ClearTexZeroR32WithScratch(gpu, anchorBarredTex_[ancBarSlot_], cw, ch, scratchZeroBuf_);

			// Speedup #5: Prepare kDrift mode first so anchored-carry frames fuse Held-Out + Drift into ONE single dispatch!
			int driftMode = 0;
			if (p.isConfirmedPeak && p.hasAnchorComposedMotion && p.anchorComposedMotion != nullptr &&
			    p.anchorComposedMotion->IsWellFormed(cw, ch))
			{
				if (Detail::EnsureTex(gpu, inAnchorCompMvTex_, cw, ch, fmtRGBA32, true, false, true, false))
				{
					scratchFloatBuf_.assign(numCells * 4u, 0.0f);
					for (size_t i = 0; i < numCells; ++i)
					{
						scratchFloatBuf_[i * 4u + 0u] = static_cast<float>(p.anchorComposedMotion->vx[i]);
						scratchFloatBuf_[i * 4u + 1u] = static_cast<float>(p.anchorComposedMotion->vy[i]);
						scratchFloatBuf_[i * 4u + 2u] = p.anchorComposedMotion->valid[i] ? 1.0f : 0.0f;
					}
					if (Detail::UploadFloats(gpu, inAnchorCompMvTex_, scratchFloatBuf_.data()))
					{
						if (p.hasDirectPeakToPeakMotion && p.directPeakToPeakMotion != nullptr &&
						    p.directPeakToPeakMotion->IsWellFormed(cw, ch) &&
						    Detail::EnsureTex(gpu, inDirectP2pMvTex_, cw, ch, fmtRGBA32, true, false, true, false))
						{
							scratchFloatBuf_.assign(numCells * 4u, 0.0f);
							for (size_t i = 0; i < numCells; ++i)
							{
								scratchFloatBuf_[i * 4u + 0u] = static_cast<float>(p.directPeakToPeakMotion->vx[i]);
								scratchFloatBuf_[i * 4u + 1u] = static_cast<float>(p.directPeakToPeakMotion->vy[i]);
								scratchFloatBuf_[i * 4u + 2u] = p.directPeakToPeakMotion->valid[i] ? 1.0f : 0.0f;
							}
							if (Detail::UploadFloats(gpu, inDirectP2pMvTex_, scratchFloatBuf_.data()))
								driftMode = 1;
						}
						else if (hasAnchor_ && anchorCleanTex_ != nullptr && anchorW_ == w && anchorH_ == h)
						{
							driftMode = 2;
							oc.driftReducedSearchUsed = true;
							if (standIns != nullptr)
								standIns->Engage(StandInKind::LongPairDrift, "drift: reduced (GPU seeded bilinear search around composed trail)");
						}
					}
				}
			}
			const int srcBarSlot = ancBarSlot_;
			const int dstBarSlot = 1 - srcBarSlot;
			const float uDriftMode = static_cast<float>(driftMode);

			if (p.anchoredCarryRefIdx >= 0 && p.anchoredCarryRefIdx < K)
			{
				// Fused Held-Out Structure Check + Drift Audit in ONE dispatch (12 SRVs non-peak / 16 SRVs peak, 2 UAVs <= CS 5.0!).
				const float uAncIdx = static_cast<float>(p.anchoredCarryRefIdx);
				const float uMidNoiseF = static_cast<float>(2.0 * gains.mid * baseQuantVar);
				const float uBaseQuantF = static_cast<float>(baseQuantVar);
				std::string& ancHdr = coreHeaderCache_.ancHdr[driftMode > 0 ? 1u : 0u];
				if (ancHdr.empty())
				{
					ancHdr = staticGeom + norm16Defines + inCodeScaleDef;
					ancHdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
					ancHdr += VpvGpu::DefineInt("TD_ANCHOR_HAS_DRIFT", driftMode > 0 ? 1 : 0);
					ancHdr += VpvGpu::Define("TD_GAIN_LOW", gains.low);
					ancHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
					ancHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
					ancHdr += VpvGpu::Define("TD_ANCHOR_DRIFT_BAR_PX", kAnchorDriftBarPx);
					ancHdr += VpvGpu::Define("TD_CORR_AREA_M", 2.0 * kDctPi * VpUnit::BandFromBase::kSigmaFine * VpUnit::BandFromBase::kSigmaFine);
					ancHdr += VpvGpu::Define("TD_CORR_AREA_L", 2.0 * kDctPi * VpUnit::BandFromBase::kSigmaBase * VpUnit::BandFromBase::kSigmaBase);
					ancHdr += VpvGpu::Define("TD_ANC_NCC_CAP", kAnchorHeldOutNccCap);
					ancHdr += VpvGpu::Define("TD_ANC_NCC_GAMMA", std::sqrt(kHuberKneeSq));
					ancHdr += Shaders::kCoreHelpers;
					if (compactBands)
						ancHdr += Shaders::kHalfBandSamplerHelper;
					ancHdr += Shaders::kBandFetchHelpers;
					ancHdr += Shaders::kPassAnchorHeldOutHeader;
				}

				const float uEnableAsymAnc = cfg_.enableAsymmetricBlindC ? 1.0f : 0.0f;
				pl_shader_var van[17] = {
					VpvGpu::Var("u_anchor_ref_idx", &uAncIdx),
					VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
					VpvGpu::Var("u_hax0", &uHAx0), VpvGpu::Var("u_hay0", &uHAy0),
					VpvGpu::Var("u_hax1", &uHAx1), VpvGpu::Var("u_hay1", &uHAy1),
					VpvGpu::Var("u_mid_noise_floor", &uMidNoiseF),
					VpvGpu::Var("u_base_quant_var", &uBaseQuantF),
					VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
					VpvGpu::Var("u_kappa", &uPixelBoundKappa),
					VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
					VpvGpu::Var("u_drift_mode", &uDriftMode),
					VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymAnc),
					VpvGpu::Var("u_in_code_scale", &uInCodeScale)
				};
				const size_t shAnc = (256u * 6u + 4u) * sizeof(float);
				pl_shader_desc dan[18] = {};
				int nDan = 0;
				if (!compactBands)
				{
					dan[nDan++] = VpvGpu::Sampled("cur_bands", sc.curBands);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_0", sc.refBands[0]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_1", sc.refBands[1]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_2", sc.refBands[2]);
				}
				else
				{
					dan[nDan++] = VpvGpu::Sampled("cur_bands_mh", sc.curBandsMH);
					dan[nDan++] = VpvGpu::Sampled("cur_bands_ld3", sc.curBandsLD3);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_mh_0", sc.refBandsMH[0]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_mh_1", sc.refBandsMH[1]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_mh_2", sc.refBandsMH[2]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_ld3_0", sc.refBandsLD3[0]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_ld3_1", sc.refBandsLD3[1]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_ld3_2", sc.refBandsLD3[2]);
				}
				dan[nDan++] = VpvGpu::Sampled("ref_flags", finalRefFlagsTex);
				dan[nDan++] = VpvGpu::Sampled("motion_gate_in", activeMotionGate);
				dan[nDan++] = VpvGpu::Sampled("anchor_barred_in", anchorBarredTex_[srcBarSlot]);
				dan[nDan++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
				if (driftMode > 0)
				{
					dan[nDan++] = VpvGpu::Sampled("anchor_comp_mv", inAnchorCompMvTex_ ? inAnchorCompMvTex_ : dummySampledTex_[0]);
					dan[nDan++] = VpvGpu::Sampled("direct_p2p_mv", inDirectP2pMvTex_ ? inDirectP2pMvTex_ : dummySampledTex_[1]);
					dan[nDan++] = VpvGpu::Sampled("cur_clean", p.curCleanTex);
					dan[nDan++] = VpvGpu::Sampled("anchor_clean", (anchorCleanTex_ != nullptr) ? anchorCleanTex_ : dummySampledTex_[2]);
				}
				dan[nDan++] = VpvGpu::Storage("cell_drift_out", cellDriftTex_);
				dan[nDan++] = VpvGpu::Storage("anchor_barred_out", anchorBarredTex_[dstBarSlot]);
				if (!runPass("td_v2_p1_anchor_audit_fused", ancHdr, Shaders::CachedPassAnchorAuditFusedBody().c_str(),
				             dan, nDan, van, useInCodeScale ? 17 : 16, cw, ch, 16, 16, shAnc))
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_anchor_audit_fused dispatch failed", StandInKind::GpuDispatchFailed);
				}
				ancBarSlot_ = dstBarSlot;
			}
			else
			{
				if (coreHeaderCache_.drHdr.empty())
					coreHeaderCache_.drHdr = staticGeom + inCodeScaleDef + VpvGpu::Define("TD_ANCHOR_DRIFT_BAR_PX", kAnchorDriftBarPx) + Shaders::kCoreHelpers;
				pl_shader_desc ddr[7] = {
					VpvGpu::Sampled("anchor_comp_mv", inAnchorCompMvTex_ ? inAnchorCompMvTex_ : dummySampledTex_[0]),
					VpvGpu::Sampled("direct_p2p_mv", inDirectP2pMvTex_ ? inDirectP2pMvTex_ : dummySampledTex_[1]),
					VpvGpu::Sampled("cur_clean", p.curCleanTex),
					VpvGpu::Sampled("anchor_clean", (anchorCleanTex_ != nullptr) ? anchorCleanTex_ : dummySampledTex_[2]),
					VpvGpu::Sampled("anchor_barred_in", anchorBarredTex_[srcBarSlot]),
					VpvGpu::Storage("cell_drift_out", cellDriftTex_),
					VpvGpu::Storage("anchor_barred_out", anchorBarredTex_[dstBarSlot])
				};
				pl_shader_var vdr[6] = {
					VpvGpu::Var("u_drift_mode", &uDriftMode),
					VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
					VpvGpu::Var("u_in_code_scale", &uInCodeScale)
				};
				if (!runPass("td_v2_p1_anchor_drift", coreHeaderCache_.drHdr, Shaders::kPassAnchorDriftAudit,
				             ddr, 7, vdr, useInCodeScale ? 6 : 5, cellGx8, cellGy8, 8, 8))
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_anchor_drift dispatch failed", StandInKind::GpuDispatchFailed);
				}
				if (driftMode != 0)
					ancBarSlot_ = dstBarSlot;
			}
			anchorDriftMode = driftMode;
			hasCellDriftTex = true;
		}

		// ---- PASS 2A (Speedup 2 + PROD-GPU-BUG-5): Coalesced 16x16 LDS Cell-Moment Reduction + Fused Focus Guard ----
		if (standIns != nullptr)
			standIns->Engage(StandInKind::FocusMapK32);
		const float uAnchorRefIdx = static_cast<float>(p.anchoredCarryRefIdx);
		const float uHasCellDrift = hasCellDriftTex ? 1.0f : 0.0f;
		pl_tex cellDriftBind = hasCellDriftTex ? cellDriftTex_ : dummySampledTex_[1];
		const bool sameCleanRec = (p.curCleanTex == p.recYTex);
		const float uSameCleanRec = sameCleanRec ? 1.0f : 0.0f;
		const size_t kIdx = static_cast<size_t>((std::max)(1, (std::min)(kMaxGpuRefs, K)) - 1);
		{
			std::string& p2aHdr = coreHeaderCache_.p2aHdr[kIdx];
			if (p2aHdr.empty())
			{
				p2aHdr = staticGeom + norm16Defines + phaseADefine + inCodeScaleDef + recCodeScaleDef;
				p2aHdr += VpvGpu::DefineInt("TD_REF_K", (std::max)(1, (std::min)(kMaxGpuRefs, K)));
				if (checkerboardStats)
					p2aHdr += VpvGpu::DefineInt("TD_CHECKERBOARD_STATS", 1);
				p2aHdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_NEED_LUMA_STATS", needLumaStats ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_NEED_REGION_AUX", anyRegionFeature ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_HAS_EXT_FOCUS", hasExtFocus ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_FOCUS_MAP_BOKEH_GATE", cfg_.enableFocusMapBokehGate ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_EXPORT_FOCUS_MAP", wantExportFocusMap ? 1 : 0);
				p2aHdr += VpvGpu::Define("TD_BOKEH_FOCUS_LO", cfg_.enableFocusMapBokehGate ? kBokehFocusLo : 0.15);
				p2aHdr += VpvGpu::Define("TD_BOKEH_FOCUS_HI", cfg_.enableFocusMapBokehGate ? kBokehFocusHi : 0.25);
				p2aHdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				p2aHdr += VpvGpu::Define("TD_GAIN_D3", gains.d3);
				p2aHdr += VpvGpu::Define("TD_F_SHARP", fSharp);
				p2aHdr += VpvGpu::Define("TD_F_DEFOCUS", fDefocus);
				p2aHdr += VpvGpu::Define("TD_F_SHIFT_DELTA", fShiftDelta);
				p2aHdr += VpvGpu::Define("TD_HM_PEAK", hmPeakF);
				p2aHdr += VpvGpu::Define("TD_PIXEL_BOUND_SIGMA", phys.pixelBoundSigma);
				p2aHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
				p2aHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				p2aHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				p2aHdr += Shaders::kCoreHelpers;
				if (compactBands)
					p2aHdr += Shaders::kHalfBandSamplerHelper;
				p2aHdr += Shaders::kBandFetchHelpers;
				p2aHdr += Shaders::kPass2CellStatsHeader;
			}

			const float uEnableFocusStandInFeed =
				(cfg_.enableFocusStandInFeed || cfg_.bokehMode == BokehMode::LowMidCellOnly) ? 1.0f : 0.0f;
			pl_shader_var v2a[27] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_hax0", &uHAx0),
				VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1),
				VpvGpu::Var("u_hay1", &uHAy1),
				VpvGpu::Var("u_step_noise_var", &uStepNoiseVar),
				VpvGpu::Var("u_structure_floor", &uStructureFloor),
				VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_has_clean_split", &uHasCleanSplit),
				VpvGpu::Var("u_same_clean_rec", &uSameCleanRec),
				VpvGpu::Var("u_bokeh_mode", &uBokehMode),
				VpvGpu::Var("u_bokeh_match_delta", &uBokehMatchDelta),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
				VpvGpu::Var("u_has_cell_drift", &uHasCellDrift),
				VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
				VpvGpu::Var("u_a2_valid", &uA2Valid),
				VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
				VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh),
				VpvGpu::Var("u_enable_focus_standin_feed", &uEnableFocusStandInFeed),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
				VpvGpu::Var("u_has_region_focus", &uHasRegionFocus)
			};
			const bool p2aBindRegionFocus = anyRegionFeature || hasRegionFocus;
			int nV2a = p2aBindRegionFocus ? 25 : 24;
			if (useInCodeScale)
				v2a[nV2a++] = VpvGpu::Var("u_in_code_scale", &uInCodeScale);
			if (useRecCodeScale)
				v2a[nV2a++] = VpvGpu::Var("u_rec_code_scale", &uRecCodeScale);
			const size_t shmemP2a = (1950u + 64u + 12u) * sizeof(float);
			// Distinct dummy texture (sc.cellWeights is unused in Pass 2A) when curCleanTex aliases recYTex.
			pl_tex p2aCurCleanBind = sameCleanRec ? sc.cellWeights : p.curCleanTex;
			pl_tex p2aRegionFocusBind = hasRegionFocus ? regionFocusTex : dummySampledTex_[2];

			bool ok2a = false;
			pl_shader_desc d2a[22] = {};
			int nD2a = 0;
			if (!compactBands)
			{
				d2a[nD2a++] = VpvGpu::Sampled("cur_bands", sc.curBands);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_0", sc.refBands[0]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_1", sc.refBands[1]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_2", sc.refBands[2]);
			}
			else
			{
				d2a[nD2a++] = VpvGpu::Sampled("cur_bands_mh", sc.curBandsMH);
				d2a[nD2a++] = VpvGpu::Sampled("cur_bands_ld3", sc.curBandsLD3);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_mh_0", sc.refBandsMH[0]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_mh_1", sc.refBandsMH[1]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_mh_2", sc.refBandsMH[2]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_ld3_0", sc.refBandsLD3[0]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_ld3_1", sc.refBandsLD3[1]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_ld3_2", sc.refBandsLD3[2]);
			}
			d2a[nD2a++] = VpvGpu::Sampled("ref_flags", finalRefFlagsTex);
			d2a[nD2a++] = VpvGpu::Sampled("motion_gate", activeMotionGate);
			d2a[nD2a++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
			d2a[nD2a++] = VpvGpu::Sampled("face_mask", faceMaskBind);
			d2a[nD2a++] = VpvGpu::Sampled("rec_y", p.recYTex);
			d2a[nD2a++] = VpvGpu::Sampled("cur_clean", p2aCurCleanBind);
			d2a[nD2a++] = VpvGpu::Sampled("cell_drift", cellDriftBind);
			if (p2aBindRegionFocus)
				d2a[nD2a++] = VpvGpu::Sampled("region_focus_in", p2aRegionFocusBind); // SRV #16 in compact (<= 16 CS 5.0!)
			d2a[nD2a++] = VpvGpu::Storage("cell_focus", sc.cellFocus);
			if (anyRegionFeature)
				d2a[nD2a++] = VpvGpu::Storage("cell_region_aux", cellRegionAuxTex_);
			d2a[nD2a++] = VpvGpu::Storage("cell_ref_energy", cellRefBandEnergyTex_);
			d2a[nD2a++] = VpvGpu::Storage("warp_diag", dstWarpDiag);
			d2a[nD2a++] = VpvGpu::Storage("cell_stats", sc.cellStats);
			if (wantExportFocusMap)
				d2a[nD2a++] = VpvGpu::Storage("luma_focus_map_out", dstLumaFocusMap); // UAV #6 max (<= 8 CS 5.0!)
			ok2a = runPass("td_v2_p2a_cell_stats", coreHeaderCache_.p2aHdr[kIdx], Shaders::CachedPass2CellStatsBody().c_str(), d2a, nD2a, v2a, nV2a, cw, ch, 16, 4, shmemP2a);
			if (!ok2a)
			{
				resetCarryIfActive();
				return failCore("td_v2_p2a_cell_stats dispatch failed", StandInKind::GpuDispatchFailed);
			}
			if (wantExportFocusMap && dstLumaFocusMap == outLumaFocusMapTex_ && outLumaFocusMapTex_ != nullptr)
				lastLumaFocusMapValid_ = true;
		}

		// Optional default-OFF 2-frame same-role statistics-only pooling (TD-U4 / Owner D4(b) / PROD-GPU-BUG-4):
		// Computed BEFORE Pass 2-EB so BOTH Pass 2-EB and Pass 2B see the exact same 2-frame merged moments (1:1 with CPU)!
		// M1: Freeze elapsedSec_ on 3:2 pulldown repeats so temporal cadence/history horizons do not advance on duplicate fields!
		const double frameHzGpu = (std::isfinite(cfg_.sourceHz) && cfg_.sourceHz > 0.0) ? cfg_.sourceHz : kDefaultSourceHz;
		if (!p.isPulldownRepeat)
			elapsedSec_ += (1.0 / frameHzGpu);
		int roleSlot = -1;
		if (p.fadeKeep < 1.0)
		{
			for (int r = 0; r < 3; ++r)
				hasPrevRoleStats_[r] = false;
		}
		else if (cfg_.enableTwoFrameSameRoleStatsPool)
		{
			switch (p.frameRole)
			{
			case QualityPattern::FrameRole::Peak:         roleSlot = 0; break;
			case QualityPattern::FrameRole::Reference:    roleSlot = 1; break;
			case QualityPattern::FrameRole::NonReference: roleSlot = 2; break;
			case QualityPattern::FrameRole::Unknown:
			case QualityPattern::FrameRole::ExactCopy:
			default:                                      roleSlot = -1; break;
			}
		}
		bool roleSlotRolesMatch = (roleSlot >= 0 && hasPrevRoleStats_[roleSlot] && prevRoleStatsTex_[roleSlot] != nullptr &&
		                           prevRoleRefEnergyTex_[roleSlot] != nullptr &&
		                           prevRoleStatsCw_[roleSlot] == cw && prevRoleStatsCh_[roleSlot] == ch &&
		                           prevRoleStatsK_[roleSlot] == K &&
		                           (elapsedSec_ - prevRoleStatsTimeSec_[roleSlot]) <= kA2eHistoryHorizonSec);
		if (roleSlotRolesMatch)
		{
			for (int i = 0; i < K; ++i)
			{
				if (prevRoleStatsRoles_[roleSlot][i] != refSpecs[static_cast<size_t>(i)].refRole)
				{
					roleSlotRolesMatch = false;
					break;
				}
			}
		}
		const bool canMergePrevRoleStats = roleSlotRolesMatch;
		const float uMergePrevStats = canMergePrevRoleStats ? 1.0f : 0.0f;
		pl_tex prevStatsBind = canMergePrevRoleStats ? prevRoleStatsTex_[roleSlot] : dummySampledTex_[0];
		pl_tex prevRefEnergyBind = canMergePrevRoleStats ? prevRoleRefEnergyTex_[roleSlot] : dummySampledTex_[2];

		// ---- PASS 2-EB (TD-U4 / PROD-GPU-BUG-4): Band-Pooled Exact Order-Statistic Median (Torben 24-Step) + Centered tau^2 ----
		const bool asymBlindC = cfg_.enableAsymmetricBlindC;
		const float uEnableAsymBlindC = asymBlindC ? 1.0f : 0.0f;
		const int ebPriorW = asymBlindC ? (3 * kMaxGpuEbRoles) : 3;
		const int ebScratchH = asymBlindC ? (kMaxGpuEbRoles * ch) : ch;
		const int ebHistH = asymBlindC ? (6 * kMaxGpuEbRoles) : 6;
		const bool rgba32Blittable = ((fmtRGBA32->caps & PL_FMT_CAP_BLITTABLE) != 0);
		const bool ebPriorRecreated = (ebPriorTex_ == nullptr || ebPriorTex_->params.w != ebPriorW ||
		                               ebPriorTex_->params.h != 2 || ebPriorTex_->params.blit_dst != rgba32Blittable);
		if (!Detail::EnsureTex(gpu, ebPriorTex_, ebPriorW, 2, fmtRGBA32, true, true, true, true, rgba32Blittable) ||
		    !Detail::EnsureTex(gpu, ebScratchTex_, 3 * cw, ebScratchH, fmtRGBA32, true, true, false, false))
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine ebPriorTex/ebScratchTex alloc failed", StandInKind::GpuDispatchFailed);
		}
		if (ebPriorRecreated)
			ebPriorIsZeroed_ = false;
		static const float kZeroEbHist[32u * static_cast<size_t>(6 * kMaxGpuEbRoles) * 4u] = {};
		if (compactBands)
		{
			// Pre-warm compact RealTime GPU EB-history & counter-summary ring once (1:1 with EstimatedPersistentVramBytes).
			const bool needClearHist0Pre = (ebHistTex_[0] == nullptr || ebHistTex_[0]->params.w != 32 ||
			                                ebHistTex_[0]->params.h != ebHistH || ebHistTex_[0]->params.blit_dst != rgba32Blittable);
			const bool needClearHist1Pre = (ebHistTex_[1] == nullptr || ebHistTex_[1]->params.w != 32 ||
			                                ebHistTex_[1]->params.h != ebHistH || ebHistTex_[1]->params.blit_dst != rgba32Blittable);
			if (Detail::EnsureTex(gpu, ebPriorRawTex_, ebPriorW, 2, fmtRGBA32, true, true, false, false) &&
			    Detail::EnsureTex(gpu, ebHistTex_[0], 32, ebHistH, fmtRGBA32, true, true, true, false, rgba32Blittable) &&
			    Detail::EnsureTex(gpu, ebHistTex_[1], 32, ebHistH, fmtRGBA32, true, true, true, false, rgba32Blittable) &&
			    Detail::EnsureTex(gpu, counterSummaryTex_[0], 3, 1, fmtRGBA32, true, true, false, true) &&
			    Detail::EnsureTex(gpu, counterSummaryTex_[1], 3, 1, fmtRGBA32, true, true, false, true))
			{
				if (needClearHist0Pre)
					ClearTexZeroRgba32(gpu, ebHistTex_[0], kZeroEbHist);
				if (needClearHist1Pre)
					ClearTexZeroRgba32(gpu, ebHistTex_[1], kZeroEbHist);
			}
		}
		pl_tex activeCellWeights = sc.cellWeights;
		pl_tex activeCellDiagC = sc.cellDiagC;
		{
			if (coreHeaderCache_.p2bSharedHdr.empty())
			{
				std::string& p2bSharedHdr = coreHeaderCache_.p2bSharedHdr;
				p2bSharedHdr = staticGeom;
				p2bSharedHdr += VpvGpu::DefineInt("TD_NEED_REGION_AUX", anyRegionFeature ? 1 : 0);
				p2bSharedHdr += VpvGpu::Define("TD_GAIN_LOW", gains.low);
				p2bSharedHdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				p2bSharedHdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				p2bSharedHdr += VpvGpu::Define("TD_GAIN_D3", gains.d3);
				p2bSharedHdr += VpvGpu::Define("TD_F_SHARP", fSharp);
				p2bSharedHdr += VpvGpu::Define("TD_F_DEFOCUS", fDefocus);
				p2bSharedHdr += VpvGpu::Define("TD_ORIGIN_LOW", gains.originLow);
				p2bSharedHdr += VpvGpu::Define("TD_ORIGIN_MID", gains.originMid);
				p2bSharedHdr += VpvGpu::Define("TD_ORIGIN_FINE", gains.originFine);
				p2bSharedHdr += VpvGpu::Define("TD_A2_PEAK_MID_SQ", a2PeakMidSq);
				p2bSharedHdr += VpvGpu::Define("TD_MIN_VAR_RETENTION", TdGuardPort::kMinVarianceRetention);
				p2bSharedHdr += VpvGpu::Define("TD_TRACE_REG", kDefaultTraceRegScale);
				p2bSharedHdr += VpvGpu::Define("TD_SOLVE_FLOOR", kSolveNumericalFloor);
				p2bSharedHdr += VpvGpu::Define("TD_PIVOT_FLOOR", kSolvePivotFloor);
				p2bSharedHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				p2bSharedHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				p2bSharedHdr += VpvGpu::Define("TD_DEPTH_SCALE", depthScale);
				if (bilinearWarp)
					p2bSharedHdr += VpvGpu::DefineInt("TD_BILINEAR_WARP", 1);
				p2bSharedHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
				p2bSharedHdr += Shaders::BuildBandTapsHeader(effTopSigma);
				p2bSharedHdr += Shaders::kCoreHelpers;
				p2bSharedHdr += Shaders::CachedPass2MergeSolveHeader();
			}
			const std::string& p2bSharedHdr = coreHeaderCache_.p2bSharedHdr;

			const bool needEbPrior = cfg_.enableEmpiricalBayesShrinkage || cfg_.enableA2eEmpiricalPrior;
			const bool useGpuEbHist = !p.readbackCellDiag && compactBands;
			float ebBuf[static_cast<size_t>(3 * kMaxGpuEbRoles) * 2u * 4u] = {}; // Up to 12 slots (4 canonical EB role slots x 3 bands) x 2 activity classes x 4 floats (U, tauSq, valid, cnt)
			bool ebPriorUpdatedOnGpu = false;
			if (needEbPrior)
			{
				ebPriorIsZeroed_ = false;
				// 1) Parallel per-cell band-pooled + 2-frame merged c_IV prep -> ebScratchTex_.
				pl_tex ebRegionPriorsBind = hasRegionPriors ? regionPriorsTex : dummySampledTex_[3];
				pl_shader_desc dEbPrep[12] = {};
				int nDEbPrep = 0;
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_stats", sc.cellStats);
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("prev_cell_stats", prevStatsBind);
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_focus", sc.cellFocus);
				if (anyRegionFeature)
				{
					dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_region_aux", cellRegionAuxTex_);
					dEbPrep[nDEbPrep++] = VpvGpu::Sampled("region_priors_in", ebRegionPriorsBind);
				}
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_ref_energy", cellRefBandEnergyTex_);
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("prev_cell_ref_energy", prevRefEnergyBind);
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("motion_gate", activeMotionGate);
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("motion_vec", motionVecTex);
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_drift", cellDriftBind);
				dEbPrep[nDEbPrep++] = VpvGpu::Storage("eb_scratch", ebScratchTex_);
				pl_shader_var vEbPrep[30] = {
					VpvGpu::Var("u_k", &uK),
					VpvGpu::Var("u_pool_r_l", &uPoolRL),
					VpvGpu::Var("u_pool_r_m", &uPoolRM),
					VpvGpu::Var("u_pool_r_h", &uPoolRH),
					VpvGpu::Var("u_merge_prev_stats", &uMergePrevStats),
					VpvGpu::Var("u_enable_subpixel_h_debias", &uEnableSubpixelHDebias),
					VpvGpu::Var("u_ref_role_0", &uRefRole0),
					VpvGpu::Var("u_ref_role_1", &uRefRole1),
					VpvGpu::Var("u_ref_role_2", &uRefRole2),
					VpvGpu::Var("u_ref_motion_slot_0", &uRefMotionSlot0),
					VpvGpu::Var("u_ref_motion_slot_1", &uRefMotionSlot1),
					VpvGpu::Var("u_ref_motion_slot_2", &uRefMotionSlot2),
					VpvGpu::Var("u_exact_copy_0", &uExactCopy0),
					VpvGpu::Var("u_exact_copy_1", &uExactCopy1),
					VpvGpu::Var("u_exact_copy_2", &uExactCopy2),
					VpvGpu::Var("u_bokeh_mode", &uBokehMode),
					VpvGpu::Var("u_psd_low", &uPsdLow),
					VpvGpu::Var("u_psd_mid", &uPsdMid),
					VpvGpu::Var("u_psd_fine", &uPsdFine),
					VpvGpu::Var("u_activity_tex_floor", &uActivityTexFloor),
					VpvGpu::Var("u_has_cell_drift", &uHasCellDrift),
					VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
					VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
					VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh),
					VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
					VpvGpu::Var("u_a2_valid", &uA2Valid),
					VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
					VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymBlindC),
					VpvGpu::Var("u_has_clean_split", &uHasCleanSplit),
					VpvGpu::Var("u_has_region_priors", &uHasRegionPriors)
				};
				const int nVEbPrep = anyRegionFeature ? 30 : 29;
				if (!runPass("td_v2_p2_eb_prep", p2bSharedHdr, Shaders::CachedPass2EbPriorPrepBody().c_str(), dEbPrep, nDEbPrep, vEbPrep, nVEbPrep, cellGx8, cellGy8, 8, 8))
				{
					resetCarryIfActive();
					return failCore("td_v2_p2_eb_prep dispatch failed", StandInKind::GpuDispatchFailed);
				}

				// 2) Parallel (ebPriorW x 2) 1-slice-per-WG radix exact median + centered tau^2.
				// Speedup #2: In live zero-copy RealTime mode, keep A2ePriorHistory 100% GPU-resident via kPass2EbHistoryUpdate
				// (ZERO mid-frame pl_tex_download/upload pipeline stall!).
				bool gpuHistReady = false;
				if (useGpuEbHist)
				{
					if (ebPriorRawTex_ != nullptr && ebHistTex_[0] != nullptr && ebHistTex_[1] != nullptr &&
					    ebPriorRawTex_->params.w == ebPriorW && ebPriorRawTex_->params.h == 2 &&
					    ebHistTex_[0]->params.w == 32 && ebHistTex_[0]->params.h == ebHistH &&
					    ebHistTex_[1]->params.w == 32 && ebHistTex_[1]->params.h == ebHistH)
					{
						gpuHistReady = true;
					}
					else
					{
						const bool needClearHist0 = (ebHistTex_[0] == nullptr || ebHistTex_[0]->params.w != 32 ||
						                             ebHistTex_[0]->params.h != ebHistH || ebHistTex_[0]->params.blit_dst != rgba32Blittable);
						const bool needClearHist1 = (ebHistTex_[1] == nullptr || ebHistTex_[1]->params.w != 32 ||
						                             ebHistTex_[1]->params.h != ebHistH || ebHistTex_[1]->params.blit_dst != rgba32Blittable);
						if (Detail::EnsureTex(gpu, ebPriorRawTex_, ebPriorW, 2, fmtRGBA32, true, true, false, false) &&
						    Detail::EnsureTex(gpu, ebHistTex_[0], 32, ebHistH, fmtRGBA32, true, true, true, false, rgba32Blittable) &&
						    Detail::EnsureTex(gpu, ebHistTex_[1], 32, ebHistH, fmtRGBA32, true, true, true, false, rgba32Blittable))
						{
							if (needClearHist0)
								ClearTexZeroRgba32(gpu, ebHistTex_[0], kZeroEbHist);
							if (needClearHist1)
								ClearTexZeroRgba32(gpu, ebHistTex_[1], kZeroEbHist);
							gpuHistReady = true;
						}
					}
				}

				if (coreHeaderCache_.ebRedHdr.empty())
					coreHeaderCache_.ebRedHdr = staticGeom + Shaders::kPass2EbPriorReduceHeader;
				pl_shader_desc deb[2] = {
					VpvGpu::Sampled("eb_scratch", ebScratchTex_),
					VpvGpu::Storage("eb_prior_out", gpuHistReady ? ebPriorRawTex_ : ebPriorTex_)
				};
				const size_t shmemEb = (256u * 8u + 14u) * sizeof(float);
				if (!runPass("td_v2_p2_eb_prior", coreHeaderCache_.ebRedHdr, Shaders::kPass2EbPriorReduce, deb, 2, nullptr, 0, ebPriorW, 2, 16, 16, shmemEb))
				{
					resetCarryIfActive();
					return failCore("td_v2_p2_eb_prior dispatch failed", StandInKind::GpuDispatchFailed);
				}

				if (gpuHistReady)
				{
					const int srcHist = ebHistSlot_;
					const int dstHist = 1 - srcHist;
					const bool freezeHist = (p.fadeKeep < 1.0) || p.isPulldownRepeat;
					const float uResetCut = ebHistResetPending_ ? 1.0f : 0.0f;
					const float uFreezeHist = freezeHist ? 1.0f : 0.0f;
					const float uElapsedSec = static_cast<float>(elapsedSec_);
					const float uHorizonSec = static_cast<float>(kA2eHistoryHorizonSec);
					if (ebHistResetPending_)
						ebGopEpoch_ = 0;
					else if (!freezeHist && (p.frameRole == QualityPattern::FrameRole::Peak || p.isConfirmedPeak))
						ebGopEpoch_ = (ebGopEpoch_ + 1u) & 0xFFFFu;
					const float uFrameRoleF = static_cast<float>(static_cast<int>(p.frameRole));
					const float uWriteSlot = static_cast<float>(ebHistWriteIdx_);
					const float uCapFactor = static_cast<float>(kA2eOverEstimateCapFactor);
					const float uEbHistSlots = static_cast<float>(ebHistH);
					const float uGopEpoch = static_cast<float>(ebGopEpoch_ & 0xFFFFu);
					pl_shader_desc dh[4] = {
						VpvGpu::Sampled("eb_prior_in", ebPriorRawTex_),
						VpvGpu::Sampled("eb_hist_in", ebHistTex_[srcHist]),
						VpvGpu::Storage("eb_hist_out", ebHistTex_[dstHist]),
						VpvGpu::Storage("eb_prior_out", ebPriorTex_)
					};
					pl_shader_var vh[9] = {
						VpvGpu::Var("u_reset_cut", &uResetCut),
						VpvGpu::Var("u_freeze_hist", &uFreezeHist),
						VpvGpu::Var("u_elapsed_sec", &uElapsedSec),
						VpvGpu::Var("u_horizon_sec", &uHorizonSec),
						VpvGpu::Var("u_frame_role", &uFrameRoleF),
						VpvGpu::Var("u_write_slot", &uWriteSlot),
						VpvGpu::Var("u_cap_factor", &uCapFactor),
						VpvGpu::Var("u_eb_hist_slots", &uEbHistSlots),
						VpvGpu::Var("u_gop_epoch", &uGopEpoch)
					};
					if (coreHeaderCache_.ebHistHdr.empty())
						coreHeaderCache_.ebHistHdr = staticGeom + Shaders::kCoreHelpers;
					if (!runPass("td_v2_p2_eb_hist", coreHeaderCache_.ebHistHdr, Shaders::kPass2EbHistoryUpdate,
					             dh, 4, vh, 9, 1, 1, ebHistH, 1))
					{
						resetCarryIfActive();
						return failCore("td_v2_p2_eb_hist dispatch failed", StandInKind::GpuDispatchFailed);
					}
					ebHistSlot_ = dstHist;
					ebHistResetPending_ = false;
					if (!freezeHist)
					{
						ebHistWriteIdx_ = (ebHistWriteIdx_ + 1) & 31;
						gpuEbHistoryWarm_ = true;
					}
					ebPriorUpdatedOnGpu = true;
				}
				else
				{
					// Reference / readback path: CPU-identical empty-class fallback + A2ePriorHistory rolling-median cap!
					if (Detail::DownloadFloats(gpu, ebPriorTex_, ebBuf))
					{
						const int nRefSlots = asymBlindC ? kMaxGpuEbRoles : 1;
						for (int rs = 0; rs < nRefSlots; ++rs)
						{
							EmpiricalOwnErrorPrior rawA2e;
							float tauGrid[3][2] = {};
							bool anyV = false;
							for (int ac = 0; ac < 2; ++ac)
							{
								for (int b = 0; b < 3; ++b)
								{
									const size_t slotX = static_cast<size_t>(rs * 3 + b);
									const size_t idx = (static_cast<size_t>(ac) * static_cast<size_t>(ebPriorW) + slotX) * 4u;
									const float uVal = ebBuf[idx + 0u];
									const float tVal = ebBuf[idx + 1u];
									const float vFlag = ebBuf[idx + 2u];
									const float cVal = ebBuf[idx + 3u];
									if (vFlag > 0.5f && std::isfinite(uVal) && uVal >= 0.0f)
									{
										rawA2e.U[b][ac] = static_cast<double>(uVal);
										rawA2e.cellCount[b][ac] = static_cast<uint32_t>(Detail::NonNegRoundToSize(cVal));
										tauGrid[b][ac] = (std::isfinite(tVal) && tVal > 0.0f) ? tVal : 0.0f;
										anyV = true;
									}
								}
							}
							for (int b = 0; b < 3; ++b)
							{
								if (rawA2e.cellCount[b][0] == 0 && rawA2e.cellCount[b][1] > 0)
									rawA2e.U[b][0] = rawA2e.U[b][1];
								else if (rawA2e.cellCount[b][1] == 0 && rawA2e.cellCount[b][0] > 0)
									rawA2e.U[b][1] = rawA2e.U[b][0];
								if (rawA2e.cellCount[b][0] < 2 && rawA2e.cellCount[b][1] >= 2)
									tauGrid[b][0] = tauGrid[b][1];
								else if (rawA2e.cellCount[b][1] < 2 && rawA2e.cellCount[b][0] >= 2)
									tauGrid[b][1] = tauGrid[b][0];
							}
							rawA2e.valid = anyV;
							A2ePriorHistory& histRef = asymBlindC ? a2eHistoryPerRef_[static_cast<size_t>(rs)] : a2eHistory_;
							const EmpiricalOwnErrorPrior effA2e = histRef.ApplyCapAndRecord(
								rawA2e, p.frameRole, cfg_.sourceHz, (p.fadeKeep < 1.0) || p.isPulldownRepeat, false, p.isPulldownRepeat, p.isConfirmedPeak);
							for (int ac = 0; ac < 2; ++ac)
							{
								for (int b = 0; b < 3; ++b)
								{
									const size_t slotX = static_cast<size_t>(rs * 3 + b);
									const size_t idx = (static_cast<size_t>(ac) * static_cast<size_t>(ebPriorW) + slotX) * 4u;
									ebBuf[idx + 0u] = effA2e.valid ? static_cast<float>(effA2e.ForBandClass(b, ac)) : 0.0f;
									ebBuf[idx + 1u] = (effA2e.valid && !effA2e.heldFromHistory && std::isfinite(tauGrid[b][ac]) && tauGrid[b][ac] > 0.0f)
										? tauGrid[b][ac] : 0.0f;
									ebBuf[idx + 2u] = effA2e.valid ? 1.0f : 0.0f;
									ebBuf[idx + 3u] = static_cast<float>(effA2e.cellCount[b][ac]);
								}
							}
						}
					}
					else
					{
						const int numRefSlots = asymBlindC ? kMaxGpuEbRoles : 1;
						for (int rs = 0; rs < numRefSlots; ++rs)
						{
							A2ePriorHistory& histRef = asymBlindC ? a2eHistoryPerRef_[static_cast<size_t>(rs)] : a2eHistory_;
							const EmpiricalOwnErrorPrior effA2e = histRef.ApplyCapAndRecord(
								EmpiricalOwnErrorPrior{}, p.frameRole, cfg_.sourceHz, (p.fadeKeep < 1.0) || p.isPulldownRepeat, false, p.isPulldownRepeat, p.isConfirmedPeak);
							for (int ac = 0; ac < 2; ++ac)
							{
								for (int b = 0; b < 3; ++b)
								{
									const size_t slotX = static_cast<size_t>(rs * 3 + b);
									const size_t idx = (static_cast<size_t>(ac) * static_cast<size_t>(ebPriorW) + slotX) * 4u;
									ebBuf[idx + 0u] = effA2e.valid ? static_cast<float>(effA2e.ForBandClass(b, ac)) : 0.0f;
									ebBuf[idx + 1u] = 0.0f;
									ebBuf[idx + 2u] = effA2e.valid ? 1.0f : 0.0f;
									ebBuf[idx + 3u] = static_cast<float>(effA2e.cellCount[b][ac]);
								}
							}
						}
					}
				}
			}
			// Always initialize ebPriorTex_ when not already written by GPU kPass2EbHistoryUpdate.
			if (!ebPriorUpdatedOnGpu)
			{
				if (needEbPrior)
				{
					ebPriorIsZeroed_ = false;
					if (!Detail::UploadFloats(gpu, ebPriorTex_, ebBuf))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine ebPriorTex upload failed", StandInKind::GpuDispatchFailed);
					}
				}
				else if (!ebPriorIsZeroed_)
				{
					static const float kZeroEbPrior[static_cast<size_t>(3 * kMaxGpuEbRoles) * 2u * 4u] = {};
					if (!ClearTexZeroRgba32(gpu, ebPriorTex_, kZeroEbPrior))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine ebPriorTex upload failed", StandInKind::GpuDispatchFailed);
					}
					ebPriorIsZeroed_ = true;
				}
			}
			else
			{
				ebPriorIsZeroed_ = false;
			}

			// ---- PASS 2B (Speedup 2 + TD-U2/U3/U4 + UPG-BLKR-3/4): Band-Dependent Merge + EB + Active-Set Solve + TdMaps ----
			const bool wantExportLw = cfg_.chromaReuseLumaWeights || p.outLumaCellWeightsTex != nullptr;
			pl_tex dstLw = p.outLumaCellWeightsTex;
			if (wantExportLw && !dstLw && Detail::EnsureTex(gpu, outLumaCellWeightsTex_, 3 * cw, ch, fmtRGBA32, true, true, false, false))
				dstLw = outLumaCellWeightsTex_;
			const bool wantExportLd = (cfg_.chromaReuseLumaWeights && cfg_.enableLeanChromaLumaReuse) || p.outLumaCellDiagCTex != nullptr;
			pl_tex dstLd = p.outLumaCellDiagCTex;
			if (wantExportLd && !dstLd && Detail::EnsureTex(gpu, outLumaCellDiagCTex_, 3 * cw, ch, fmtRGBA32, true, true, false, false))
				dstLd = outLumaCellDiagCTex_;
			const bool directLw = wantExportLw && isSafeDirectExportTarget(dstLw) &&
			                      dstLw != activeMotionGate && dstLw != dstLd;
			const bool directLd = wantExportLd && isSafeDirectExportTarget(dstLd) &&
			                      dstLd != activeMotionGate && dstLd != dstLw;
			if (directLw)
				activeCellWeights = dstLw;
			if (directLd)
				activeCellDiagC = dstLd;

			if (coreHeaderCache_.p2bHdr.empty())
				coreHeaderCache_.p2bHdr = p2bSharedHdr + VpvGpu::Define("TD_ANCHOR_DRIFT_BAR_PX", kAnchorDriftBarPx) + Shaders::CachedPass2SolverHeader();
			float uSolverMode = (cfg_.solverMode == SolverMode::LegacyClipRescale) ? 1.0f : 0.0f;

			pl_tex regionPriorsBind = hasRegionPriors ? regionPriorsTex : dummySampledTex_[3];
			pl_shader_desc d2b[16] = {};
			int nD2b = 0;
			d2b[nD2b++] = VpvGpu::Sampled("cell_stats", sc.cellStats);
			d2b[nD2b++] = VpvGpu::Sampled("prev_cell_stats", prevStatsBind);
			d2b[nD2b++] = VpvGpu::Sampled("eb_prior", ebPriorTex_);
			d2b[nD2b++] = VpvGpu::Sampled("cell_focus", sc.cellFocus);
			if (anyRegionFeature)
			{
				d2b[nD2b++] = VpvGpu::Sampled("cell_region_aux", cellRegionAuxTex_);
				d2b[nD2b++] = VpvGpu::Sampled("region_priors_in", regionPriorsBind);
			}
			d2b[nD2b++] = VpvGpu::Sampled("cell_ref_energy", cellRefBandEnergyTex_);
			d2b[nD2b++] = VpvGpu::Sampled("prev_cell_ref_energy", prevRefEnergyBind);
			d2b[nD2b++] = VpvGpu::Sampled("motion_gate", activeMotionGate);
			d2b[nD2b++] = VpvGpu::Sampled("motion_vec", motionVecTex);
			d2b[nD2b++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
			d2b[nD2b++] = VpvGpu::Sampled("cell_drift", cellDriftBind);
			d2b[nD2b++] = VpvGpu::Storage("cell_weights", activeCellWeights);
			d2b[nD2b++] = VpvGpu::Storage("cell_diag_c", activeCellDiagC);
			d2b[nD2b++] = VpvGpu::Storage("td_maps", dstTdMaps);
			d2b[nD2b++] = VpvGpu::Storage("cell_diag_flags", dstDiagFlags);
			const float uEnableDpbBankV2 = cfg_.enableDpbDetailBankV2 ? 1.0f : 0.0f;
			const float uEnableDpbVoter = (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbAgreementVoter) ? 1.0f : 0.0f;
			pl_shader_var v2b[45] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_pool_r_l", &uPoolRL),
				VpvGpu::Var("u_pool_r_m", &uPoolRM),
				VpvGpu::Var("u_pool_r_h", &uPoolRH),
				VpvGpu::Var("u_estimator", &uEstimator),
				VpvGpu::Var("u_solver_mode", &uSolverMode),
				VpvGpu::Var("u_enable_eb_shrink", &uEnableEbShrink),
				VpvGpu::Var("u_merge_prev_stats", &uMergePrevStats),
				VpvGpu::Var("u_activity_tex_floor", &uActivityTexFloor),
				VpvGpu::Var("u_ref_role_0", &uRefRole0),
				VpvGpu::Var("u_ref_role_1", &uRefRole1),
				VpvGpu::Var("u_ref_role_2", &uRefRole2),
				VpvGpu::Var("u_ref_motion_slot_0", &uRefMotionSlot0),
				VpvGpu::Var("u_ref_motion_slot_1", &uRefMotionSlot1),
				VpvGpu::Var("u_ref_motion_slot_2", &uRefMotionSlot2),
				VpvGpu::Var("u_exact_copy_0", &uExactCopy0),
				VpvGpu::Var("u_exact_copy_1", &uExactCopy1),
				VpvGpu::Var("u_exact_copy_2", &uExactCopy2),
				VpvGpu::Var("u_a2_valid", &uA2Valid),
				VpvGpu::Var("u_a2_sigma_sent", &uA2SigmaSent),
				VpvGpu::Var("u_a2_sigma_zero", &uA2SigmaZero),
				VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
				VpvGpu::Var("u_has_clean_split", &uHasCleanSplit),
				VpvGpu::Var("u_bokeh_mode", &uBokehMode),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
				VpvGpu::Var("u_enable_subpixel_h_debias", &uEnableSubpixelHDebias),
				VpvGpu::Var("u_psd_low", &uPsdLow),
				VpvGpu::Var("u_psd_mid", &uPsdMid),
				VpvGpu::Var("u_psd_fine", &uPsdFine),
				VpvGpu::Var("u_fade_keep", &uFadeKeep),
				VpvGpu::Var("u_use_empirical_u", &uUseEmpiricalU),
				VpvGpu::Var("u_use_a2e_prior", &uUseA2ePrior),
				VpvGpu::Var("u_has_cell_drift", &uHasCellDrift),
				VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
				VpvGpu::Var("u_enable_region_tailoring", &uEnableRegionTailoring),
				VpvGpu::Var("u_bokeh_match_delta", &uBokehMatchDelta),
				VpvGpu::Var("u_enable_region_deband", &uEnableRegionDeband),
				VpvGpu::Var("u_has_step_prior", &uHasStepPrior),
				VpvGpu::Var("u_step_delta", &uStepDelta),
				VpvGpu::Var("u_enable_dpb_bank_v2", &uEnableDpbBankV2),
				VpvGpu::Var("u_enable_dpb_voter", &uEnableDpbVoter),
				VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
				VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymBlindC),
				VpvGpu::Var("u_has_region_priors", &uHasRegionPriors)
			};
			const int nV2b = anyRegionFeature ? 45 : 44;
			if (!runPass("td_v2_p2b_merge_solve", coreHeaderCache_.p2bHdr, Shaders::CachedPass2MergeAndSolveBody().c_str(), d2b, nD2b, v2b, nV2b, cellGx8, cellGy8, 8, 8))
			{
				resetCarryIfActive();
				return failCore("td_v2_p2b_merge_solve dispatch failed", StandInKind::GpuDispatchFailed);
			}

			// Plan 6.6 / CHR-HIGH-3: Export lifetime-safe persistent luma cell weights & explicit RefRole metadata.
			lastLumaActiveRefCount_ = K;
			for (int i = 0; i < 3; ++i)
				lastLumaRefRoles_[i] = (i < K) ? refSpecs[static_cast<size_t>(i)].refRole : -1;
			if (wantExportLw && !directLw && dstLw != nullptr && dstLw->params.w == 3 * cw && dstLw->params.h == ch)
			{
				pl_shader_desc dlw[2] = {
					VpvGpu::Sampled("src_weights", activeCellWeights),
					VpvGpu::Storage("dst_weights", dstLw)
				};
				if (!runPass("td_v2_p2_copy_weights", staticGeom, Shaders::kPass2CopyCellWeights, dlw, 2, nullptr, 0,
				             Detail::GroupsFor(3 * cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
				{
					resetCarryIfActive();
					return failCore("td_v2_p2_copy_weights dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}
			if (wantExportLd && !directLd && dstLd != nullptr && dstLd->params.w == 3 * cw && dstLd->params.h == ch)
			{
				pl_shader_desc dld[2] = {
					VpvGpu::Sampled("src_weights", activeCellDiagC),
					VpvGpu::Storage("dst_weights", dstLd)
				};
				if (!runPass("td_v2_p2_copy_diagc", staticGeom, Shaders::kPass2CopyCellWeights, dld, 2, nullptr, 0,
				             Detail::GroupsFor(3 * cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
				{
					resetCarryIfActive();
					return failCore("td_v2_p2_copy_diagc dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}

			// Save unmerged current frame cell statistics & grain snapshot for optional 2-frame same-role pooling (NEVER chains recursively!).
			if (roleSlot >= 0)
			{
				if (Detail::EnsureTex(gpu, prevRoleStatsTex_[roleSlot], 3 * cw, 3 * ch, fmtRGBA32, true, true, false, false) &&
				    Detail::EnsureTex(gpu, prevRoleRefEnergyTex_[roleSlot], 3 * cw, ch, fmtRGBA32, true, true, false, false))
				{
					static constexpr const char* kCopyAllValidRefEnergy = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= 3 * TD_CW || p.y >= TD_CH)
    return;
if (p.x < 2 * TD_CW)
{
    imageStore(dst_energy, p, texelFetch(src_energy, ivec2(p.x, TD_CH + p.y), 0));
    return;
}
ivec2 c = ivec2(p.x - 2 * TD_CW, p.y);
vec4 pr = texelFetch(cell_prior, c, 0);
float rawRetG = (td_is_bad(pr.x) || pr.x < 0.0) ? 0.0 : pr.x;
float ownGL = 0.0;
if (u_has_clean_split > 0.5)
{
    float fiY = texelFetch(cell_focus, c, 0).y;
    if (!td_is_bad(fiY) && fiY > 0.0) ownGL = fiY;
}
float gg = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, ownGL + rawRetG);
float lowG = rawRetG * gg;
if (u_has_clean_split > 0.5 && TD_GAIN_LOW > 0.0 && (1.0 - TD_GAIN_LOW) > TD_NUM_FLOOR &&
    rawRetG * (1.0 - TD_GAIN_LOW) < TD_GAIN_LOW * ownGL)
{
    lowG = gg * (rawRetG + (ownGL / (1.0 - TD_GAIN_LOW)));
}
imageStore(dst_energy, p, vec4(lowG, rawRetG * gg, 0.0, 0.0));
)GLSL";
					std::string copyRefEnergyHdr = staticGeom +
						VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar) +
						VpvGpu::Define("TD_GAIN_LOW", gains.low) +
						Shaders::kCoreHelpers;
					pl_shader_desc dcp[2] = {
						VpvGpu::Sampled("src_stats", sc.cellStats),
						VpvGpu::Storage("dst_stats", prevRoleStatsTex_[roleSlot])
					};
					pl_shader_desc dce[4] = {
						VpvGpu::Sampled("src_energy", cellRefBandEnergyTex_),
						VpvGpu::Sampled("cell_prior", cellPriorTex),
						VpvGpu::Sampled("cell_focus", sc.cellFocus),
						VpvGpu::Storage("dst_energy", prevRoleRefEnergyTex_[roleSlot])
					};
					pl_shader_var vce[1] = { VpvGpu::Var("u_has_clean_split", &uHasCleanSplit) };
					if (runPass("td_v2_p2_copy_stats", staticGeom, Shaders::kPass2CopyCellStats, dcp, 2, nullptr, 0,
					            Detail::GroupsFor(3 * cw, 8), Detail::GroupsFor(3 * ch, 8), 8, 8) &&
					    runPass("td_v2_p2_copy_ref_energy", copyRefEnergyHdr, kCopyAllValidRefEnergy, dce, 4, vce, 1,
					            Detail::GroupsFor(3 * cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
					{
						hasPrevRoleStats_[roleSlot] = true;
						prevRoleStatsCw_[roleSlot] = cw;
						prevRoleStatsCh_[roleSlot] = ch;
						prevRoleStatsK_[roleSlot] = K;
						prevRoleStatsTimeSec_[roleSlot] = elapsedSec_;
						for (int i = 0; i < 3; ++i)
							prevRoleStatsRoles_[roleSlot][i] = (i < K) ? refSpecs[static_cast<size_t>(i)].refRole : -1;
					}
				}
			}
		}

		// ---- PASS 3A: Spatial-Only Weight Interpolation + 3-Sigma Huber Taper + Honest Output Limit (TD-U3) ----
		// Hardware-profiled RTX 3050 Ti optimal: separate p3_blend_bound (2,468 B default-OFF LDS = 100% SM occupancy!)
		// + p4_fused_apply_guard (6,856 B LDS when sameCleanRec = 4 WGs/SM!) — zero 22x22 halo blend duplication!
		const bool runSmoothGuard = cfg_.enableSmoothLayer4Guard && cfg_.ModifiesPixels() && !lmOnlyThisFrame;
		{
			const bool enableDpbEnvClamp = cfg_.enableDpbDetailBankV2 && cfg_.enableDpbNeighborhoodEnvelopeClamp;
			const float uEnableDpbEnvClamp = enableDpbEnvClamp ? 1.0f : 0.0f;
			const bool needNbrClamp = cfg_.enableNeighborhoodSoftClamp || (enableDpbEnvClamp && p.anchoredCarryRefIdx >= 0);
			const bool needDerivedPxEdge = cfg_.enableRegionTailoring && !hasEdgeMapPlane;
			const int effRefK = (std::max)(1, (std::min)(kMaxGpuRefs, K));
			const size_t bHdrIdx =
				static_cast<size_t>(effRefK - 1) * 16u +
				((needNbrClamp ? 1u : 0u) |
				 (needDerivedPxEdge ? 2u : 0u) |
				 (cfg_.enableRegionTailoring ? 4u : 0u) |
				 (cfg_.enableEdgeAwareWeightUpsample ? 8u : 0u));
			std::string& bHdr = coreHeaderCache_.bHdr[bHdrIdx];
			if (bHdr.empty())
			{
				bHdr = staticGeom + norm16Defines + phaseADefine;
				bHdr += VpvGpu::DefineInt("TD_REF_K", effRefK);
				bHdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
				bHdr += VpvGpu::DefineInt("TD_NEED_NBR_CLAMP", needNbrClamp ? 1 : 0);
				bHdr += VpvGpu::DefineInt("TD_NEED_DERIVED_PX_EDGE", needDerivedPxEdge ? 1 : 0);
				bHdr += VpvGpu::DefineInt("TD_P3_REGION_TAILORING", cfg_.enableRegionTailoring ? 1 : 0);
				bHdr += VpvGpu::DefineInt("TD_P3_EDGE_AWARE", cfg_.enableEdgeAwareWeightUpsample ? 1 : 0);
				bHdr += VpvGpu::DefineInt("TD_ACTIVE_CORNER_HUBER_RENORM", cfg_.enableActiveCornerHuberRenorm ? 1 : 0);
				if (useDeltaPackedR32F)
					bHdr += VpvGpu::DefineInt("TD_DELTA_PACKED_R32F", 1);
				bHdr += VpvGpu::Define("TD_GAIN_LOW", gains.low);
				bHdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				bHdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				bHdr += VpvGpu::Define("TD_A2_PEAK_MID_SQ", a2PeakMidSq);
				bHdr += VpvGpu::Define("TD_HUBER_KNEE_SQ", kHuberKneeSq);
				bHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
				bHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				bHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				bHdr += Shaders::kCoreHelpers;
				if (compactBands)
					bHdr += Shaders::kHalfBandSamplerHelper;
				bHdr += Shaders::kPass3BlendHeader;
			}

			pl_shader_var bv[29] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_hax0", &uHAx0),
				VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1),
				VpvGpu::Var("u_hay1", &uHAy1),
				VpvGpu::Var("u_bx0", &uBx0),
				VpvGpu::Var("u_by0", &uBy0),
				VpvGpu::Var("u_bx1", &uBx1),
				VpvGpu::Var("u_by1", &uBy1),
				VpvGpu::Var("u_xform_8x8", &uXform8x8),
				VpvGpu::Var("u_a2_valid", &uA2Valid),
				VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
				VpvGpu::Var("u_enable_per_corner_huber", &uEnableHuber),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
				VpvGpu::Var("u_enable_edge_aware_upsample", &uEnableEdgeAwareUpsample),
				VpvGpu::Var("u_enable_nbr_soft_clamp", &uEnableNbrSoftClamp),
				VpvGpu::Var("u_enable_dpb_env_clamp", &uEnableDpbEnvClamp),
				VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
				VpvGpu::Var("u_pixel_bound_kappa", &uPixelBoundKappa),
				VpvGpu::Var("u_enable_joint_bound", &uEnableJointBound),
				VpvGpu::Var("u_enable_region_tailoring", &uEnableRegionTailoring),
				VpvGpu::Var("u_enable_region_deband", &uEnableRegionDeband),
				VpvGpu::Var("u_has_edge_map_plane", &uHasEdgeMapPlane),
				VpvGpu::Var("u_has_edge_map_cells", &uHasEdgeMapCells),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly)
			};

			// M1/OPT: td_sh_mh & td_p3_clean_y are compiled out when OFF; td_p3_l sized to (1 + effRefK) * 100!
			const size_t shmemP3a = (18u * 18u * ((needNbrClamp ? 2u : 0u) + (needDerivedPxEdge ? 1u : 0u)) +
			                         (compactBands ? static_cast<size_t>(1 + effRefK) * 100u : 0u) + 27u * 8u + 14u) * sizeof(float);
			pl_tex deltaTarget = runDctPocs ? sc.deltaScratch : dstOutDelta;
			pl_tex edgeMapBind = hasEdgeMapPlane ? edgeMapTex : dummySampledTex_[0];
			pl_tex regionPriorsBind3 = hasEdgeMapCells ? regionPriorsTex : dummySampledTex_[1];
			const char* const p3aBody = Shaders::CachedPass3BlendAndBoundBody().c_str();
			bool ok3a = false;
			if (!compactBands)
			{
				pl_shader_desc db[11] = {
					VpvGpu::Sampled("cur_bands", sc.curBands),
					VpvGpu::Sampled("ref_bands_0", sc.refBands[0]),
					VpvGpu::Sampled("ref_bands_1", sc.refBands[1]),
					VpvGpu::Sampled("ref_bands_2", sc.refBands[2]),
					VpvGpu::Sampled("ref_flags", finalRefFlagsTex),
					VpvGpu::Sampled("cell_weights", activeCellWeights),
					VpvGpu::Sampled("cell_diag_c", activeCellDiagC),
					VpvGpu::Sampled("cell_prior", cellPriorTex),
					VpvGpu::Sampled("edge_map", edgeMapBind),
					VpvGpu::Sampled("region_priors", regionPriorsBind3),
					VpvGpu::Storage("delta_out", deltaTarget)
				};
				ok3a = runPass("td_v2_p3_blend_bound", bHdr, p3aBody, db, 11, bv, 29, fullGx, fullGy, 16, 16, shmemP3a);
			}
			else
			{
				pl_shader_desc db[15] = {
					VpvGpu::Sampled("cur_bands_mh", sc.curBandsMH),
					VpvGpu::Sampled("cur_bands_ld3", sc.curBandsLD3),
					VpvGpu::Sampled("ref_bands_mh_0", sc.refBandsMH[0]),
					VpvGpu::Sampled("ref_bands_mh_1", sc.refBandsMH[1]),
					VpvGpu::Sampled("ref_bands_mh_2", sc.refBandsMH[2]),
					VpvGpu::Sampled("ref_bands_ld3_0", sc.refBandsLD3[0]),
					VpvGpu::Sampled("ref_bands_ld3_1", sc.refBandsLD3[1]),
					VpvGpu::Sampled("ref_bands_ld3_2", sc.refBandsLD3[2]),
					VpvGpu::Sampled("ref_flags", finalRefFlagsTex),
					VpvGpu::Sampled("cell_weights", activeCellWeights),
					VpvGpu::Sampled("cell_diag_c", activeCellDiagC),
					VpvGpu::Sampled("cell_prior", cellPriorTex),
					VpvGpu::Sampled("edge_map", edgeMapBind),
					VpvGpu::Sampled("region_priors", regionPriorsBind3),
					VpvGpu::Storage("delta_out", deltaTarget)
				};
				ok3a = runPass("td_v2_p3_blend_bound", bHdr, p3aBody, db, 15, bv, 29, fullGx, fullGy, 16, 16, shmemP3a);
			}
			if (!ok3a)
			{
				resetCarryIfActive();
				return failCore("td_v2_p3_blend_bound dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}

		// ---- PASS 3B: Optional Codec-Grid-Aligned 8x8 DCT-II STRICT/CELL POCS (strictly requires real P_B, TD-U3) ----
		if (runDctPocs)
		{
			const float uHasExplicitPb = 1.0f;

			if (coreHeaderCache_.p3bDctHdr.empty())
			{
				std::string& pHdr = coreHeaderCache_.p3bDctHdr;
				pHdr = staticGeom + inCodeScaleDef;
				pHdr += VpvGpu::DefineInt("TD_POCS_HAS_STEP_SCALE", 1);
				pHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				pHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				pHdr += Shaders::CachedDctBasisHeader();
				pHdr += Shaders::kCoreHelpers;
				pHdr += Shaders::kPass3bDctHeader;
			}
			pl_shader_desc dp[7] = {
				VpvGpu::Sampled("delta_in", sc.deltaScratch),
				VpvGpu::Sampled("cur_clean", p.curCleanTex),
				VpvGpu::Sampled("pred_clean", p.codecModelPbTex),
				VpvGpu::Sampled("cell_focus", sc.cellFocus),
				VpvGpu::Sampled("ref_flags", finalRefFlagsTex),
				VpvGpu::Sampled("cell_prior", cellPriorTex),
				VpvGpu::Storage("delta_out", dstOutDelta)
			};
			pl_shader_var pv[12] = {
				VpvGpu::Var("u_bx0", &uBx0),
				VpvGpu::Var("u_by0", &uBy0),
				VpvGpu::Var("u_bx1", &uBx1),
				VpvGpu::Var("u_by1", &uBy1),
				VpvGpu::Var("u_pocs_iters", &uPocsIters),
				VpvGpu::Var("u_residual_mode", &uResidualMode),
				VpvGpu::Var("u_step_delta", &uStepDelta),
				VpvGpu::Var("u_deadzone_phi", &uDeadZonePhi),
				VpvGpu::Var("u_peak_code", &uPeakCode),
				VpvGpu::Var("u_has_explicit_pb", &uHasExplicitPb),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
				VpvGpu::Var("u_in_code_scale", &uInCodeScale)
			};
			const size_t shmemBytes = (5u * 64u) * sizeof(float);
			if (!runPass("td_v2_p3_dct_pocs", coreHeaderCache_.p3bDctHdr, Shaders::kPass3bDctPocs, dp, 7, pv, useInCodeScale ? 12 : 11,
			             Detail::GroupsFor(w, 8), Detail::GroupsFor(h, 8), 8, 8, shmemBytes))
			{
				resetCarryIfActive();
				return failCore("td_v2_p3_dct_pocs dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}

		// ---- PASS 4 (Speedup 4 + Speedup #4b + M1 + Fable L-3 + Pass 4 realTimeLmOnly): Fused Recompose + Layer-4 Guard ----
		const bool p4WriteOutClean = needOutClean && (dstOutClean != nullptr);
		const bool p4WriteCarryClean = !p.isPulldownRepeat && needCarryClean && carryWritesAllowed && (carryCleanTex_ != nullptr);
		if (!carryWritesAllowed && !p.isPulldownRepeat && needCarryClean)
			++oc.noSplitCarrySkips; // P-TD C8: carry not written with grain-bearing receivedY
		const bool needSmoothProj = useSmoothR32F || (runSmoothGuard && p.cellPx > 16 && !sameCleanRec);
		const size_t p4HdrIdx = (sameCleanRec ? 1u : 0u) | (p4WriteOutClean ? 2u : 0u) | (p4WriteCarryClean ? 4u : 0u) | (needSmoothProj ? 8u : 0u);
		// P-TD C1: scratch is a refBandsMH slot (never curBandsMH or bandRing_) when dstOutDelta == sc.deltaScratch so Pass 4 can
		// read curBandsMH with zero aliasing. Invariant: after P4 the only reader of refBandsMH is the Kalman update at
		// p.anchoredCarryRefIdx, so the scratch slot must differ from it (at K=1 the anchor index is 0).
		const int p4ScratchSlot = Detail::SelectP4ScratchRefSlot(p.anchoredCarryRefIdx);
		pl_tex p4SmoothTex = useSmoothR32F
			? sc.fineDiffScratch
			: ((dstOutDelta == sc.deltaScratch && compactBands && !useNorm16Bands && sc.refBandsMH[p4ScratchSlot] != nullptr)
				? sc.refBandsMH[p4ScratchSlot]
				: sc.deltaScratch);
		if (lmOnlyThisFrame)
		{
			// Pass 4 (Workstream 4 / Owner Option 4): H-band is untouched -> skip Layer-4 G_fine blur & smooth guard!
			std::string& lmHdr = coreHeaderCache_.lmHdr[p4HdrIdx & 7u];
			if (lmHdr.empty())
			{
				lmHdr = staticGeom + inCodeScaleDef + recCodeScaleDef + outCodeScaleDef;
				if (useDeltaPackedR32F)
					lmHdr += VpvGpu::DefineInt("TD_DELTA_PACKED_R32F", 1);
				lmHdr += VpvGpu::DefineInt("TD_SAME_CLEAN_REC", sameCleanRec ? 1 : 0);
				lmHdr += VpvGpu::DefineInt("TD_P4_WRITE_OUT_CLEAN", p4WriteOutClean ? 1 : 0);
				lmHdr += VpvGpu::DefineInt("TD_P4_WRITE_CARRY_CLEAN", p4WriteCarryClean ? 1 : 0);
				lmHdr += Shaders::kCoreHelpers;
				lmHdr += Shaders::kPass4ApplyLmOnlyHeader;
			}

			pl_shader_desc dlm[9] = {};
			int nDlm = 0;
			dlm[nDlm++] = VpvGpu::Sampled("rec_y", p.recYTex);
			if (!sameCleanRec)
				dlm[nDlm++] = VpvGpu::Sampled("cur_clean", p.curCleanTex);
			dlm[nDlm++] = VpvGpu::Sampled("delta_in", dstOutDelta);
			dlm[nDlm++] = VpvGpu::Sampled("cell_focus", sc.cellFocus);
			dlm[nDlm++] = VpvGpu::Sampled("cell_diag_flags", dstDiagFlags);
			if (p4WriteOutClean)
				dlm[nDlm++] = VpvGpu::Storage("out_clean", dstOutClean);
			if (p4WriteCarryClean)
				dlm[nDlm++] = VpvGpu::Storage("carry_clean", carryCleanTex_);
			dlm[nDlm++] = VpvGpu::Storage("guard_cell", dstGuardCell);
			dlm[nDlm++] = VpvGpu::Storage("out_y", dstOutY);

			pl_shader_var vlm[9] = {
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_shadow_mode", &uShadowMode),
				VpvGpu::Var("u_fade_keep", &uFadeKeep)
			};
			int nVlm = 6;
			if (useInCodeScale) vlm[nVlm++] = VpvGpu::Var("u_in_code_scale", &uInCodeScale);
			if (useRecCodeScale) vlm[nVlm++] = VpvGpu::Var("u_rec_code_scale", &uRecCodeScale);
			if (useOutCodeScale) vlm[nVlm++] = VpvGpu::Var("u_out_code_scale", &uOutCodeScale);
			if (!runPass("td_v2_p4_apply_lm_only", lmHdr, Shaders::kPass4ApplyLmOnly,
			             dlm, nDlm, vlm, nVlm, cw, ch, 16, 16, 256u * sizeof(uint32_t)))
			{
				resetCarryIfActive();
				return failCore("td_v2_p4_apply_lm_only dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}
		else
		{
			const float uSmoothGuard = runSmoothGuard ? 1.0f : 0.0f;
			pl_tex p4OutY = runSmoothGuard ? p4SmoothTex : dstOutY;
			const bool p4HasTdMaps = phaseAEarlyOut;

			std::string& p4Hdr = coreHeaderCache_.p4Hdr[p4HdrIdx];
			if (p4Hdr.empty())
			{
				p4Hdr = staticGeom + norm16Defines + phaseADefine + inCodeScaleDef + recCodeScaleDef + outCodeScaleDef;
				if (useDeltaPackedR32F)
					p4Hdr += VpvGpu::DefineInt("TD_DELTA_PACKED_R32F", 1);
				if (useSmoothR32F)
					p4Hdr += VpvGpu::DefineInt("TD_SMOOTH_GUARD_R32F", 1);
				if (needSmoothProj && !useSmoothR32F)
					p4Hdr += VpvGpu::DefineInt("TD_SMOOTH_GUARD_WRITE_PROJ", 1);
				p4Hdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
				p4Hdr += VpvGpu::DefineInt("TD_SAME_CLEAN_REC", sameCleanRec ? 1 : 0);
				p4Hdr += VpvGpu::DefineInt("TD_P4_WRITE_OUT_CLEAN", p4WriteOutClean ? 1 : 0);
				p4Hdr += VpvGpu::DefineInt("TD_P4_WRITE_CARRY_CLEAN", p4WriteCarryClean ? 1 : 0);
				p4Hdr += VpvGpu::DefineInt("TD_P4_HAS_TD_MAPS", p4HasTdMaps ? 1 : 0);
				p4Hdr += Shaders::BuildFineTapHeader(effTopSigma);
				p4Hdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				p4Hdr += VpvGpu::Define("TD_MIN_VAR_RETENTION", TdGuardPort::kMinVarianceRetention);
				p4Hdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
				p4Hdr += VpvGpu::Define("TD_HUBER_KNEE_SQ", kHuberKneeSq);
				p4Hdr += Shaders::kCoreHelpers;
				p4Hdr += Shaders::kGuardAddBackLawGlsl;
				p4Hdr += Shaders::kPass4FusedApplyGuardHeader;
			}

			pl_shader_desc d4[13] = {};
			int nD4 = 0;
			d4[nD4++] = VpvGpu::Sampled("rec_y", p.recYTex);
			d4[nD4++] = VpvGpu::Sampled("cur_clean", sameCleanRec ? sc.motionGate : p.curCleanTex);
			d4[nD4++] = VpvGpu::Sampled("delta_tex", dstOutDelta);
			d4[nD4++] = VpvGpu::Sampled(compactBands ? "cur_bands_mh" : "cur_bands",
			                            compactBands ? sc.curBandsMH : sc.curBands);
			d4[nD4++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
			d4[nD4++] = VpvGpu::Sampled("cell_focus", sc.cellFocus);
			d4[nD4++] = VpvGpu::Sampled("cell_diag_flags", dstDiagFlags);
			if (p4HasTdMaps)
				d4[nD4++] = VpvGpu::Sampled("td_maps_in", dstTdMaps);
			if (p4WriteOutClean)
				d4[nD4++] = VpvGpu::Storage("out_clean", dstOutClean);
			if (p4WriteCarryClean)
				d4[nD4++] = VpvGpu::Storage("carry_clean", carryCleanTex_);
			d4[nD4++] = VpvGpu::Storage("guard_cell", dstGuardCell);
			if (needSmoothProj)
				d4[nD4++] = VpvGpu::Storage("proj_scale_out", sc.cellStats);
			d4[nD4++] = VpvGpu::Storage("out_y", p4OutY);

			pl_shader_var v4[13] = {
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_has_clean_split", &uHasCleanSplit),
				VpvGpu::Var("u_same_clean_rec", &uSameCleanRec),
				VpvGpu::Var("u_shadow_mode", &uShadowMode),
				VpvGpu::Var("u_fade_keep", &uFadeKeep),
				VpvGpu::Var("u_smooth_guard", &uSmoothGuard),
				VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh)
			};
			int nV4 = 10;
			if (useInCodeScale) v4[nV4++] = VpvGpu::Var("u_in_code_scale", &uInCodeScale);
			if (useRecCodeScale) v4[nV4++] = VpvGpu::Var("u_rec_code_scale", &uRecCodeScale);
			if (useOutCodeScale) v4[nV4++] = VpvGpu::Var("u_out_code_scale", &uOutCodeScale);
			const size_t nP4Blurs = sameCleanRec ? 1u : 2u;
			const size_t p4TileSlots = (std::max)(static_cast<size_t>(512u), fineTileDim * fineTileDim);
			const size_t shmemP4 = (nP4Blurs * p4TileSlots +
			                        nP4Blurs * fineTileDim * 17u +
			                        256u + 5u) * sizeof(float);
			if (!runPass("td_v2_p4_fused_apply_guard", p4Hdr, Shaders::CachedPass4FusedApplyGuardBody().c_str(),
			             d4, nD4, v4, nV4, cw, ch, 16, 16, shmemP4))
			{
				resetCarryIfActive();
				return failCore("td_v2_p4_fused_apply_guard dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}

		if (runSmoothGuard)
		{
			// P-TD C7: dilate the per-cell fractions 3x3 before the bilinear interpolation (owner 12-05).
			if (!Detail::EnsureTex(gpu, guardDilTex_, cw, ch, fmtR32, true, true, false, false))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine guardDilTex_ alloc failed", StandInKind::GpuDispatchFailed);
			}
			if (coreHeaderCache_.dilGuardHdr.empty())
				coreHeaderCache_.dilGuardHdr = staticGeom + Shaders::kCoreHelpers;
			pl_shader_desc ddl[2] = {
				VpvGpu::Sampled("guard_cell", dstGuardCell),
				VpvGpu::Storage("guard_dil", guardDilTex_)
			};
			if (!runPass("td_v2_p4c_dilate_guard", coreHeaderCache_.dilGuardHdr, Shaders::kPass4DilateGuard,
			             ddl, 2, nullptr, 0, Detail::GroupsFor(cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
			{
				resetCarryIfActive();
				return failCore("td_v2_p4c_dilate_guard dispatch failed", StandInKind::GpuDispatchFailed);
			}
			std::string& sgHdr = coreHeaderCache_.sgHdr[needSmoothProj ? 1u : 0u];
			if (sgHdr.empty())
			{
				sgHdr = staticGeom +
					(needSmoothProj ? (useRecCodeScale ? recCodeScaleDef : inCodeScaleDef) : std::string()) +
					outCodeScaleDef +
					(useDeltaPackedR32F ? VpvGpu::DefineInt("TD_DELTA_PACKED_R32F", 1) : std::string()) +
					(useSmoothR32F ? VpvGpu::DefineInt("TD_SMOOTH_GUARD_R32F", 1) : std::string()) +
					((needSmoothProj && !useSmoothR32F) ? VpvGpu::DefineInt("TD_SMOOTH_GUARD_WRITE_PROJ", 1) : std::string()) +
					VpvGpu::DefineInt("TD_FOCUS_MAP_BOKEH_GATE", cfg_.enableFocusMapBokehGate ? 1 : 0) +
					Shaders::kCoreHelpers + Shaders::kPass4SmoothGuardHeader;
			}
			pl_shader_desc dsg[8] = {};
			int nDsg = 0;
			dsg[nDsg++] = VpvGpu::Sampled("cand_fdiff", p4SmoothTex);
			dsg[nDsg++] = VpvGpu::Sampled("guard_dil", guardDilTex_);
			dsg[nDsg++] = VpvGpu::Sampled("cell_focus", sc.cellFocus);
			dsg[nDsg++] = VpvGpu::Sampled("cell_diag_flags", dstDiagFlags);
			if (useSmoothR32F)
			{
				dsg[nDsg++] = VpvGpu::Sampled("rec_y", p.recYTex);
				dsg[nDsg++] = VpvGpu::Sampled("delta_tex", dstOutDelta);
				dsg[nDsg++] = VpvGpu::Sampled("proj_scale_in", sc.cellStats);
			}
			else if (needSmoothProj)
			{
				dsg[nDsg++] = VpvGpu::Sampled("rec_y", p.recYTex);
				dsg[nDsg++] = VpvGpu::Sampled("proj_scale_in", sc.cellStats);
			}
			dsg[nDsg++] = VpvGpu::Storage("out_y", dstOutY);
			pl_shader_var vsg[6] = {
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1)
			};
			int nVsg = 4;
			if (needSmoothProj)
			{
				if (useRecCodeScale)
					vsg[nVsg++] = VpvGpu::Var("u_rec_code_scale", &uRecCodeScale);
				else if (useInCodeScale)
					vsg[nVsg++] = VpvGpu::Var("u_in_code_scale", &uInCodeScale);
			}
			if (useOutCodeScale) vsg[nVsg++] = VpvGpu::Var("u_out_code_scale", &uOutCodeScale);
			const size_t shmemSg = (useSmoothR32F ? 12u : 10u) * sizeof(float);
			if (!runPass("td_v2_p4b_smooth_guard", sgHdr, Shaders::kPass4SmoothGuardApply,
			             dsg, nDsg, vsg, nVsg, fullGx, fullGy, 16, 16, shmemSg))
			{
				resetCarryIfActive();
				return failCore("td_v2_p4b_smooth_guard dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}

		// Update persistent carry tracking (strictly grain-free carryCleanTex_; M1: untouched on pulldown repeat!).
		const bool isAuxCorePass = (p.seq == kInvalidBandRingSeq);
		if (p4WriteCarryClean && !isAuxCorePass)
		{
			hasCarry_ = true;
			carryW_ = w;
			carryH_ = h;
			carryActive_ = ar;
			carrySeq_ = p.seq;
		}
		// UPG-BLKR-3 + Pass 3C: Progressive multi-keyframe grain-free Kalman bank update or clean peak re-anchor!
		// Frozen during active U7 fade; untouched on 3:2 pulldown repeats!
		const bool coreFadeActive = (p.fadeKeep > 0.0 && p.fadeKeep < 1.0);
		if (p.isConfirmedPeak && cfg_.enableAnchoredCarry)
		{
			if (coreFadeActive)
			{
				oc.fadeFrozenBank = true;
			}
			else if (!carryWritesAllowed)
			{
				// P-TD C8: no upstream split -> bank and anchor frozen (counted); anchor age continues so it expires normally.
				if (!p.isPulldownRepeat && !isAuxCorePass)
					++oc.noSplitCarrySkips;
				if (hasAnchor_ && !p.isPulldownRepeat && !isAuxCorePass)
					++anchorAgeFrames_;
			}
			else if (!p.isPulldownRepeat && !isAuxCorePass && Detail::EnsureTex(gpu, anchorCleanTex_, w, h, fmtR32, true, true, false, false))
			{
				const bool canKalmanGpu = cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
					hasAnchor_ && anchorW_ == w && anchorH_ == h &&
					p.anchoredCarryRefIdx >= 0 && p.anchoredCarryRefIdx < K &&
					anchorPrecTex_[anchorPrecSlot_] != nullptr &&
					Detail::EnsureTex(gpu, anchorPrecTex_[1 - anchorPrecSlot_], cw, ch, fmtRG32, true, true, true, true);
				bool updatedOk = false;
				if (canKalmanGpu)
				{
					const int nextSlot = 1 - anchorPrecSlot_;
					const int maxAgeBank = cfg_.maxDpbBankAgeFrames > 0 ? cfg_.maxDpbBankAgeFrames : 4 * kContractBackRefs;
					const float uMaxBankPrec = (baseQuantVar > 1e-12)
						? static_cast<float>(static_cast<double>(maxAgeBank) / baseQuantVar)
						: 32.0f;
					const bool kalmanUseDirectWarp = ((effTopSigma > 0.0) || useNorm16Bands) && warpedValHoldsAnchorClean && (sc.warpedVal != nullptr);
					std::string& kHdr = kalmanUseDirectWarp ? coreHeaderCache_.dpbKalmanDirectHdr : coreHeaderCache_.dpbKalmanHdr;
					if (kHdr.empty())
					{
						kHdr = staticGeom + norm16Defines;
						kHdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
						kHdr += VpvGpu::DefineInt("TD_KALMAN_DIRECT_WARP", kalmanUseDirectWarp ? 1 : 0);
						kHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
						kHdr += VpvGpu::Define("TD_ANCHOR_DRIFT_BAR_PX", kAnchorDriftBarPx);
						kHdr += Shaders::kCoreHelpers;
					}
					pl_shader_var kv[10] = {
						VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
						VpvGpu::Var("u_ax0", &uAx0),
						VpvGpu::Var("u_ay0", &uAy0),
						VpvGpu::Var("u_ax1", &uAx1),
						VpvGpu::Var("u_ay1", &uAy1),
						VpvGpu::Var("u_hax0", &uHAx0),
						VpvGpu::Var("u_hay0", &uHAy0),
						VpvGpu::Var("u_hax1", &uHAx1),
						VpvGpu::Var("u_hay1", &uHAy1),
						VpvGpu::Var("u_max_bank_prec", &uMaxBankPrec)
					};
					pl_tex refAncTex = kalmanUseDirectWarp
						? sc.warpedVal
						: (compactBands ? sc.refBandsMH[p.anchoredCarryRefIdx] : sc.refBands[p.anchoredCarryRefIdx]);
					const char* refAncName = kalmanUseDirectWarp
						? "warped_anchor_clean"
						: (compactBands ? "ref_bands_mh_anc" : "ref_bands_anc");
					pl_shader_desc dk[10] = {
						VpvGpu::Sampled("cur_clean", dstOutClean),
						VpvGpu::Sampled(refAncName, refAncTex),
						VpvGpu::Sampled("ref_flags", finalRefFlagsTex),
						VpvGpu::Sampled("anchor_prec_in", anchorPrecTex_[anchorPrecSlot_]),
						VpvGpu::Sampled("cell_drift", cellDriftBind),
						VpvGpu::Sampled("cell_weights", activeCellWeights),
						VpvGpu::Sampled("cell_diag_c", activeCellDiagC),
						VpvGpu::Sampled("cell_diag_flags", dstDiagFlags),
						VpvGpu::Sampled("motion_gate", activeMotionGate),
						VpvGpu::Storage("anchor_clean_out", anchorCleanTex_)
					};
					// Bind 2nd UAV anchor_prec_out (11 total descriptors: 9 SRVs <= 16, 2 UAVs <= 8).
					pl_shader_desc dkAll[11] = {
						dk[0], dk[1], dk[2], dk[3], dk[4], dk[5], dk[6], dk[7], dk[8], dk[9],
						VpvGpu::Storage("anchor_prec_out", anchorPrecTex_[nextSlot])
					};
					if (runPass("td_v2_p4_dpb_kalman_update", kHdr, Shaders::kPassDpbKalmanUpdate, dkAll, 11, kv, 10, fullGx, fullGy, 16, 16))
					{
						anchorPrecSlot_ = nextSlot;
						updatedOk = true;
						if (p.readbackCellDiag)
						{
							scratchFloatBuf_.assign(numCells * 2u, 0.0f);
							if (Detail::DownloadFloats(gpu, anchorPrecTex_[anchorPrecSlot_], scratchFloatBuf_.data()))
							{
								for (size_t ci = 0; ci < numCells; ++ci)
									if (scratchFloatBuf_[ci * 2u + 1u] > 0.5f) ++oc.dpbKalmanUpdatedCells;
							}
						}
					}
				}
				else
				{
					if (coreHeaderCache_.anchorUpdateHdr.empty())
						coreHeaderCache_.anchorUpdateHdr = staticGeom + Shaders::kCoreHelpers;
					pl_shader_desc da[2] = {
						VpvGpu::Sampled("src_plane", dstOutClean),
						VpvGpu::Storage("dst_plane", anchorCleanTex_)
					};
					if (runPass("td_v2_p4_anchor_update", coreHeaderCache_.anchorUpdateHdr, Shaders::kPassCopyPlaneR32, da, 2, nullptr, 0, fullGx, fullGy, 16, 16))
					{
						updatedOk = true;
						if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
						    Detail::EnsureTex(gpu, anchorPrecTex_[0], cw, ch, fmtRG32, true, true, true, true))
						{
							anchorPrecSlot_ = 0;
							if (coreHeaderCache_.dpbInitPrecHdr.empty())
								coreHeaderCache_.dpbInitPrecHdr = staticGeom + VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar) + Shaders::kCoreHelpers;
							float uHasCellU = 1.0f;
							pl_shader_var pv[1] = { VpvGpu::Var("u_has_cell_u", &uHasCellU) };
							pl_shader_desc dp[3] = {
								VpvGpu::Sampled("cell_weights", activeCellWeights),
								VpvGpu::Sampled("cell_diag_c", activeCellDiagC),
								VpvGpu::Storage("anchor_prec_out", anchorPrecTex_[0])
							};
							if (!runPass("td_v2_p4_dpb_init_prec", coreHeaderCache_.dpbInitPrecHdr, Shaders::kPassDpbInitPrecision, dp, 3, pv, 1, cellGx8, cellGy8, 8, 8))
							{
								resetCarryIfActive();
								return failCore("td_v2_p4_dpb_init_prec dispatch failed", StandInKind::GpuDispatchFailed);
							}
						}
					}
				}
				if (updatedOk)
				{
					hasAnchor_ = true;
					anchorW_ = w;
					anchorH_ = h;
					anchorActive_ = ar;
					anchorAgeFrames_ = 1;
					anchorSeq_ = p.seq;
					anchorHomography_ = AnchorHomographyAtReanchor(p.stepCameraHomography);
					anchorSourceTex_ = p.curCleanTex;
					// PROD-GPU-BUG-2: When re-anchoring at a confirmed peak without composed drift audit
					// (anchorDriftMode == 0), clear anchorBarredTex_[ancBarSlot_] to 0.0 for the new span!
					if (anchorDriftMode == 0 && anchorBarredTex_[ancBarSlot_] != nullptr)
						Detail::ClearTexZeroR32WithScratch(gpu, anchorBarredTex_[ancBarSlot_], cw, ch, scratchZeroBuf_);
				}
			}
		}
		else if (hasAnchor_ && !p.isPulldownRepeat && !isAuxCorePass)
		{
			++anchorAgeFrames_;
		}
		if (!isAuxCorePass && !p.isPulldownRepeat)
		{
			hasLastSeq_ = true;
			lastSeq_ = p.seq;
		}
		oc.dispatches = dispatches;
		lastDispatchCount_ = dispatches;

		if (!p.readbackCellDiag)
		{
			// Fable M-9 + Speedup #2 + HIGH-3: Compact 3-texel (12-float = 48-byte) live GPU counter summary readback!
			// Texel (2,0).x counts exact post-motion/post-face/post-focus valid cells (td_maps kValidity > 0.5) for zero-copy coverage-adaptive K!
			bool summaryRead = false;
			const bool useAsyncCsum = phaseAEarlyOut && compactBands;
			const int writeCsumSlot = useAsyncCsum ? csumSlot_ : 0;
			const bool csumAllocOk = cfg_.enableGpuCounterSummary &&
				Detail::EnsureTex(gpu, counterSummaryTex_[writeCsumSlot], 3, 1, fmtRGBA32, true, true, false, true) &&
				(!useAsyncCsum || Detail::EnsureTex(gpu, counterSummaryTex_[1 - writeCsumSlot], 3, 1, fmtRGBA32, true, true, false, true));
			if (csumAllocOk)
			{
				if (coreHeaderCache_.csumHdr.empty())
					coreHeaderCache_.csumHdr = staticGeom + Shaders::kPassCounterSummaryReduceHeader;
				pl_shader_desc dcs[6] = {
					VpvGpu::Sampled("cell_diag_flags", dstDiagFlags),
					VpvGpu::Sampled("guard_cell", dstGuardCell),
					VpvGpu::Sampled("warp_diag", dstWarpDiag),
					VpvGpu::Sampled("cell_focus", sc.cellFocus),
					VpvGpu::Sampled("td_maps", dstTdMaps),
					VpvGpu::Storage("counter_summary", counterSummaryTex_[writeCsumSlot])
				};
				const size_t shmemCs = (256u * 12u) * sizeof(float);
				if (runPass("td_v2_p5_counter_summary", coreHeaderCache_.csumHdr, Shaders::kPassCounterSummaryReduce,
				            dcs, 6, nullptr, 0, 1, 1, 16, 16, shmemCs))
				{
					oc.dispatches = dispatches;
					lastDispatchCount_ = dispatches;
					pl_tex readCsumTex = useAsyncCsum
						? (csumPrevReady_ ? counterSummaryTex_[1 - writeCsumSlot] : nullptr)
						: counterSummaryTex_[writeCsumSlot];
					if (useAsyncCsum)
					{
						csumSlot_ = 1 - writeCsumSlot;
						csumPrevReady_ = true;
					}
					float sBuf[12] = {};
					if (readCsumTex != nullptr && Detail::DownloadFloats(gpu, readCsumTex, sBuf))
					{
						oc.focusVetoCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[0])));
						oc.nonFiniteCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[1])));
						oc.guardViolationCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[2])));
						oc.cellsLimited = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[3])));
						oc.singularCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[4])));
						oc.singleRefA2Cells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[5])));
						oc.faceMaskedCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[6])));
						oc.borderBilinearPixels = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[7])));
						const size_t activeValidCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[8])));
						oc.tdMapsResidualSaturatedCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[11])));
						oc.guardUnreachableCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[9]))); // a2.y
						oc.voterCarryVetoCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[10]))); // a2.z
						summaryRead = true;
						if (numCells > 0)
						{
							lastActiveCellFraction_ = RampMath::Clamp01(
								static_cast<double>(activeValidCells) / static_cast<double>(numCells));
						}
						if (standIns != nullptr)
						{
							if (oc.nonFiniteCells > 0)
								standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine live summary: non-finite cell(s)");
							if (oc.singularCells > 0)
								standIns->Engage(StandInKind::SingularSolveClosure, "TdV2GpuEngine live summary: singular covariance cell(s)");
							if (oc.singleRefA2Cells > 0)
								standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
							if (oc.borderBilinearPixels > 0)
								standIns->Engage(StandInKind::BorderBilinearFallback);
							if (oc.cellsLimited > 0)
								standIns->Engage(StandInKind::TransformUnknownBound);
							if (oc.faceMaskedCells > 0)
								standIns->Engage(StandInKind::FaceNonRigidMask);
							if (oc.guardUnreachableCells > 0)
								standIns->Engage(StandInKind::GuardTargetUnreachable, "TdV2GpuEngine live summary: add-back target unreachable");
							if (oc.voterCarryVetoCells > 0)
								standIns->Engage(StandInKind::VoterCarryVetoed);
						}
					}
				}
			}

			// Zero-copy realtime path: engage ALL host-deterministic StandInRegistry tokens cleanly (Rule 4)!
			if (standIns != nullptr)
			{
				const bool hasActiveArea = !ar.Empty();
				// 1. Pass 4 always evaluates Layer-4 TdGuardPort on active cells when K > 0.
				if (K > 0 && hasActiveArea)
					standIns->Engage(StandInKind::GrainGuardW4c);

				// 2. Single-ref / role-unpartnered A1->A2 fallback (mirrors td_find_independent_a1_partner in Pass 2B 1:1).
				if (cfg_.estimator != VarianceEstimator::A2_RoundingCells && K > 0 && hasActiveArea)
				{
					bool anyRefLacksA1Partner = (K == 1);
					if (!anyRefLacksA1Partner)
					{
						for (int k = 0; k < K; ++k)
						{
							const int myRole = refSpecs[static_cast<size_t>(k)].refRole;
							bool foundPartner = false;
							for (int j = 0; j < K; ++j)
							{
								if (j == k)
									continue;
								const int other = refSpecs[static_cast<size_t>(j)].refRole;
								// PROD-GPU-BUG-3: Canonical RefRole (0=PrevPeak, 1=NextPeak, 2=PrevPeak2, 3=Carry);
								// Carry (3) NEVER instruments another ref in A1!
								if (other == 3)
									continue;
								if ((myRole == 0 && (other == 1 || other == 2)) ||
								    (myRole == 1 && (other == 0 || other == 2)) ||
								    (myRole == 2 && (other == 1 || other == 0)) ||
								    (myRole == 3 && other == 1))
								{
									foundPartner = true;
									break;
								}
							}
							if (!foundPartner)
							{
								anyRefLacksA1Partner = true;
								break;
							}
						}
					}
					if (anyRefLacksA1Partner)
						standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
				}

				// 3. TransformUnknownBound: engaged when Pass 3B did not run OR when non-8-aligned remainder strips exist.
				const bool hasRemainderStrips =
					(bxStart > ar.x0) || (bxEnd < ar.x1) || (byStart > ar.y0) || (byEnd < ar.y1);
				if (hasActiveArea && (!runDctPocs || hasRemainderStrips))
					standIns->Engage(StandInKind::TransformUnknownBound);

				// 4. Pass-1 face / non-rigid mask visibility.
				if (p.faceMaskTex != nullptr || cpuFaceMaskedCount > 0)
					standIns->Engage(StandInKind::FaceNonRigidMask);

				// 5. Degenerate or non-finite P7 cameraHomography visibility (Rule 4 / SOTA8-HIGH-1).
				for (int k = 0; k < K; ++k)
				{
					const ActiveRefSpec& rs = refSpecs[static_cast<size_t>(k)];
					if (!rs.cameraHomography.HasDegenerateProjection(ar.x0, ar.y0, ar.x1, ar.y1))
						continue;
					bool mayHaveCamera = (rs.motion == nullptr || rs.motion->cls.empty());
					if (!mayHaveCamera)
					{
						for (RegionMotionClass c : rs.motion->cls)
							if (c == RegionMotionClass::Camera) { mayHaveCamera = true; break; }
					}
					if (mayHaveCamera)
					{
						standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine degenerate or non-finite cameraHomography");
						break;
					}
				}
			}
			if (!summaryRead)
				oc.faceMaskedCells = cpuFaceMaskedCount;
			return true;
		}

		// Read back tiny cell-grid diagnostics & U19 TdMaps.
		oc.tdMaps.resize(numCells);
		scratchMapsBuf_.assign(numCells * 3u * 4u, 0.0f);
		scratchDiagBuf_.assign(numCells * 4u, 0.0f);
		scratchGuardBuf_.assign(numCells * 2u, 0.0f);
		scratchWarpDiagBuf_.assign(numCells * 2u, 0.0f);
		if (!Detail::DownloadTdMapsFloats(gpu, dstTdMaps, scratchMapsBuf_.data()) ||
		    !Detail::DownloadFloats(gpu, dstDiagFlags, scratchDiagBuf_.data()) ||
		    !Detail::DownloadFloats(gpu, dstGuardCell, scratchGuardBuf_.data()) ||
		    !Detail::DownloadFloats(gpu, dstWarpDiag, scratchWarpDiagBuf_.data()))
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine diagnostic download failed", StandInKind::GpuDispatchFailed);
		}
		const std::vector<float>& mapsBuf = scratchMapsBuf_;
		const std::vector<float>& diagBuf = scratchDiagBuf_;
		const std::vector<float>& guardBuf = scratchGuardBuf_;
		const std::vector<float>& warpDiagBuf = scratchWarpDiagBuf_;

		bool anyGuardEvaluated = false;
		bool anyBoundEngaged = false;
		size_t activeTdMapCells = 0;
		for (int cy = 0; cy < ch; ++cy)
		{
			for (int cx = 0; cx < cw; ++cx)
			{
				const size_t cIdx = static_cast<size_t>(cy) * cw + cx;
				float packed[TdMapsView::kPlanes][4] = {};
				for (int pl = 0; pl < TdMapsView::kPlanes; ++pl)
				{
					const size_t row = static_cast<size_t>(pl * ch + cy);
					const size_t texel = row * static_cast<size_t>(cw) + static_cast<size_t>(cx);
					for (int c = 0; c < 4; ++c)
						packed[pl][c] = mapsBuf[texel * 4u + static_cast<size_t>(c)];
				}
				oc.tdMaps[cIdx] = TdMapsView::Unpack(packed);
				if (oc.tdMaps[cIdx].f[TdMapsView::kValidity] > 0.5f)
					++activeTdMapCells;
				if (std::isfinite(oc.tdMaps[cIdx].f[TdMapsView::kResidual]) &&
				    oc.tdMaps[cIdx].f[TdMapsView::kResidual] >= kTdMapsHalfMax)
				{
					++oc.tdMapsResidualSaturatedCells;
				}

				if (diagBuf[cIdx * 4u + 0u] > 0.5f)
					++oc.focusVetoCells;
				const bool cellDiagNonFinite = (diagBuf[cIdx * 4u + 1u] > 0.5f);
				if (diagBuf[cIdx * 4u + 2u] > 0.5f)
					++oc.singularCells;
				const unsigned dfWBits = static_cast<unsigned>(Detail::NonNegRoundToSize(diagBuf[cIdx * 4u + 3u]));
				if ((dfWBits & 1u) != 0u)
					++oc.singleRefA2Cells;
				if ((dfWBits & 2u) != 0u)
					++oc.voterCarryVetoCells;

				const unsigned gFlags = static_cast<unsigned>(Detail::NonNegRoundToSize(guardBuf[cIdx * 2u + 1u]));
				if ((gFlags & 2u) != 0u)
					anyGuardEvaluated = true;
				if ((gFlags & 1u) != 0u && guardBuf[cIdx * 2u + 0u] > 0.0f)
					++oc.guardViolationCells;
				if ((gFlags & 16u) != 0u)
					++oc.guardUnreachableCells;
				const bool cellGuardNonFinite = ((gFlags & 4u) != 0u);
				if ((gFlags & 8u) != 0u)
					anyBoundEngaged = true;

				oc.borderBilinearPixels += Detail::NonNegRoundToSize(warpDiagBuf[cIdx * 2u + 0u]);
				const unsigned wMask = static_cast<unsigned>(Detail::NonNegRoundToSize(warpDiagBuf[cIdx * 2u + 1u]));
				const bool cellRefNonFinite = ((wMask & 48u) != 0u);
				if ((wMask & 8u) != 0u)
					++oc.faceMaskedCells;

				// Unique-cell nonFiniteCells counting matching CPU TdV2ReferenceEngine::nonFiniteCellFlag 1:1.
				if (cellDiagNonFinite || cellGuardNonFinite || cellRefNonFinite)
					++oc.nonFiniteCells;
			}
		}

		if (numCells > 0)
			lastActiveCellFraction_ = RampMath::Clamp01(static_cast<double>(activeTdMapCells) / static_cast<double>(numCells));

		// Mirror all visible StandInRegistry engagements identically to TdV2ReferenceEngine.
		if (standIns != nullptr)
		{
			if (oc.borderBilinearPixels > 0)
				standIns->Engage(StandInKind::BorderBilinearFallback);
			if (oc.nonFiniteCells > 0)
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine GPU non-finite closure");
			if (oc.singularCells > 0)
				standIns->Engage(StandInKind::SingularSolveClosure, "TdV2GpuEngine singular covariance solve");
			if (oc.singleRefA2Cells > 0)
				standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
			if (anyGuardEvaluated)
				standIns->Engage(StandInKind::GrainGuardW4c);
			if (anyBoundEngaged)
				standIns->Engage(StandInKind::TransformUnknownBound);
			if (oc.faceMaskedCells > 0)
				standIns->Engage(StandInKind::FaceNonRigidMask);
			if (oc.voterCarryVetoCells > 0)
				standIns->Engage(StandInKind::VoterCarryVetoed, "TdV2GpuEngine Pass 3C L-band 2-vs-1 voter vetoed carry");
			if (oc.guardUnreachableCells > 0)
				standIns->Engage(StandInKind::GuardTargetUnreachable, "TdV2GpuEngine GPU add-back target unreachable");
		}

		return true;
	}

} // namespace Gpu
} // namespace TdV2
