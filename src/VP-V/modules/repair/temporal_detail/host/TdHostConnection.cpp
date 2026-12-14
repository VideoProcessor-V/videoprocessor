// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>

#include <VP-V/modules/repair/temporal_detail/host/TdHostInternal.h>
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
	void TdHostConnection::ArmRenderContext(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const pl_frame& renderImage,
		VpMotion::IVectorEngine* vectorEngine,
		double sourceRateHz,
		bool discontinuity,
		const std::function<void(const FallbackCatalog::Decision&)>& syncFallback,
		bool rebaseActive)
	{
		if (gpu != nullptr && retiredGpu_)
		{
			retiredGpu_->ReleaseAll(gpu, nullptr);
			retiredGpu_.reset();
		}
		if (!active_.load(std::memory_order_relaxed) || mode_ == Mode::Off || gpu == nullptr || dispatch == nullptr)
			return;
		if (renderImage.num_planes <= 0 || renderImage.planes[0].texture == nullptr)
			return;

		if (!gpu_)
			gpu_.reset(new LiveGpuRuntime());
		gpu_->EnsureDeviceMatch(gpu, this);
		gpu_->vectorEngine = vectorEngine;
		if (vectorEngine != nullptr)
		{
			const uint64_t era = vectorEngine->FieldEra();
			if (gpu_->hasMotionEra && era != gpu_->lastMotionEra)
			{
				gpu_->ForgetHistory(gpu);
				hasMainHistorySeq_ = false;
				lastMainHistorySeq_ = 0;
				lastMainOutPlanes_ = 0;
			}
			gpu_->lastMotionEra = era;
			gpu_->hasMotionEra = true;
		}
		if (discontinuity)
		{
			gpu_->ForgetHistory(gpu);
			hasMainHistorySeq_ = false;
			lastMainHistorySeq_ = 0;
			lastMainOutPlanes_ = 0;
		}

		const pl_tex lumaTex = renderImage.planes[0].texture;
		const int w = lumaTex->params.w;
		const int h = lumaTex->params.h;
		if (w <= 0 || h <= 0)
			return;
		int resolvedBits = 10;
		double stage0CuY = 0.0;
		ResolveTdPlaneCodeDomain(lumaTex, renderImage.repr.bits, resolvedBits, stage0CuY);

		Vpv::Skeleton::IExternalDemand* demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand();
		const uint8_t fullTier = DeclaredFullTierForMode();
		const TdTier effectiveTier = ResolveEffectiveOverloadTier(demand, fullTier);

		if (std::isfinite(sourceRateHz) && sourceRateHz > 0.0)
			lastSourceHz_ = sourceRateHz;
		Config cfg = lastConfig_;
		cfg.sourceBits = resolvedBits;
		cfg.sourceHz = lastSourceHz_;
		(void)ApplyTierToConfig(cfg, effectiveTier, &standIns_);
		gpu_->lumaEngine.SetConfig(cfg);
		gpu_->chromaEngine.SetConfig(cfg);

		if (renderFrameGen_ == 0u)
			renderFrameGen_ = 1u;
		const uint64_t renderKey = renderFrameGen_;

		const bool ycbcr = pl_color_system_is_ycbcr_like(renderImage.repr.sys) &&
			(renderImage.repr.sys != PL_COLOR_SYSTEM_DOLBYVISION);
		const int cw = (ycbcr && renderImage.num_planes >= 2 && renderImage.planes[1].texture != nullptr)
			? renderImage.planes[1].texture->params.w : 0;
		const int ch = (ycbcr && renderImage.num_planes >= 2 && renderImage.planes[1].texture != nullptr)
			? renderImage.planes[1].texture->params.h : 0;
		const int effW = ScaledRebaseDim(w, lastRebaseFactorX_);
		const int effH = ScaledRebaseDim(h, lastRebaseFactorY_);
		const int effCW = (cw > 0) ? ScaledRebaseDim(cw, lastRebaseFactorX_) : 0;
		const int effCH = (ch > 0) ? ScaledRebaseDim(ch, lastRebaseFactorY_) : 0;
		const ChromaSubsampling codedSub = (effCW > 0 && effCW < effW)
			? ((effCH > 0 && effCH < effH) ? ChromaSubsampling::Yuv420 : ChromaSubsampling::Yuv422)
			: ChromaSubsampling::Yuv444;
		const DeliveredChromaFormat delivFmt = (codedSub == ChromaSubsampling::Yuv420)
			? DeliveredChromaFormat::Yuv420
			: ((codedSub == ChromaSubsampling::Yuv422) ? DeliveredChromaFormat::Yuv422 : DeliveredChromaFormat::Yuv444);

		// Declare stepped kUserTemporalDetail VRAM budget & honor VramGovernor grants.
		uint64_t lumaEst = 0, chromaEst = 0, lcEst = 0;
		const VpSkeleton::VramUser vUser = LiveGpuRuntime::MakeHostVramUser(
			effW, effH, effCW, effCH, delivFmt, codedSub, cfg, &lumaEst, &chromaEst, &lcEst);
		VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserTemporalDetail, true);
		VpSkeleton::VramUsers::Instance().Declare(this, vUser, gpu_->TotalAllocatedPersistentBytes());
		gpu_->vramDeclared = true;

		if (VpSkeleton::VramUsers::Instance().IsShed(VpSkeleton::kUserTemporalDetail))
		{
			gpu_->ReleaseGpuTextures(gpu, this);
			hasMainHistorySeq_ = false;
			lastMainHistorySeq_ = 0;
			lastMainOutPlanes_ = 0;
			VpSkeleton::VramUsers::Instance().Declare(this, vUser, 0u);
			gpu_->UnbindSpare();
			lastDeclaredSliceMs_ = 0.0;
			if (demand != nullptr && declaredHost_ != nullptr)
				demand->SetTdDeclaredSliceMs(declaredHost_, 0.0, 0u);
			if (standIns_.IsActive(StandInKind::GpuScratchShortage))
			{
				standIns_.Clear(StandInKind::GpuScratchShortage);
				if (syncFallback)
					syncFallback(FallbackCatalog::Released("scratch_arena"));
			}
			if (syncFallback)
				syncFallback(FallbackCatalog::Engaged("product.temporal_detail",
					"Temporal detail shed by VRAM governor (insufficient video memory)"));
			return;
		}

		rebaseActive_ = rebaseActive;
		const bool boolRebaseOnly = (rebaseActive || lastRebaseScaled_) &&
			(mode_ == Mode::On) && (effW == w) && (effH == h);
		const bool rebaseDownscale = boolRebaseOnly ||
			(lastRebaseFactorX_ < 1.0 - 1e-6) || (lastRebaseFactorY_ < 1.0 - 1e-6) ||
			(effW != w) || (effH != h);

		VpSkeleton::UserGrant vGrant{};
		const bool haveGrant = VpSkeleton::VramUsers::Instance().FindGrant(VpSkeleton::kUserTemporalDetail, vGrant);
		const bool allowChromaArm = (effCW > 0 && effCH > 0) &&
			(!haveGrant || (!vGrant.shed && (!vGrant.reduced || vGrant.bytes >= lumaEst + chromaEst)));
		if (!allowChromaArm)
			gpu_->ReleaseChromaGpu(gpu);
		if (haveGrant && (vGrant.shed || (vGrant.reduced && vGrant.bytes < lumaEst + chromaEst + lcEst)))
			gpu_->lateCarry.Reset(gpu);

		if (!boolRebaseOnly)
		{
			if (!gpu_->EnsureArenaReserved(gpu, effW, effH, allowChromaArm ? effCW : 0, allowChromaArm ? effCH : 0, delivFmt, codedSub, cfg, this, omitChromaArenaForTest_))
			{
				standIns_.Engage(StandInKind::GpuScratchShortage, "ScratchArena reservation refused");
				if (syncFallback)
					syncFallback(FallbackCatalog::Engaged("scratch_arena", "Temporal detail ScratchArena reservation failed"));
				RebuildStatusString();
				return;
			}
			VpSkeleton::VramUsers::Instance().Declare(this, vUser, gpu_->TotalAllocatedPersistentBytes());
		}
		standIns_.Clear(StandInKind::GpuScratchShortage);
		gpu_->arena.BeginFrame();
		if (syncFallback)
			syncFallback(gpu_->arena.FrameDecision());
		gpu_->bridgeSsboPool.BeginRenderFrame(renderKey);
		gpu_->lumaEngine.BeginRenderFrame(renderKey);
		gpu_->chromaEngine.BeginRenderFrame(renderKey);

		double snapPeriodMs = 0.0, snapRenderMs = 0.0, snapBudgetMs = 0.0;
		bool snapMeasured = false;
		if (demand != nullptr && declaredHost_ != nullptr)
			(void)demand->SlotBudgetSnapshotOf(declaredHost_, snapPeriodMs, snapRenderMs, snapBudgetMs, snapMeasured);

		// Check if incomplete TdV2SliceWork from previous post-present slot indicates spare budget shortfall.
		if (gpu_->sliceWork.HasWork())
		{
			if (!snapMeasured || snapBudgetMs > 0.0)
				liveSpareShortfall_ = true;
			gpu_->sliceWork.ClearPendingWork();
		}

		// Register / arm post-present P3 SpareHost job when UnifiedHorizonLadder::ActiveLeadE() > 0 in shadow | on
		// and SourceRebase is not downscaling stage-0 P13 frames.
		const int activeLead = horizonLadder_.ActiveLeadE();

		if (demand != nullptr && declaredHost_ != nullptr && activeLead > 0 && !rebaseDownscale && effectiveTier != TdTier::OffBudget)
		{
			VpSkeleton::SpareHost* spare = demand->SpareHostOf(declaredHost_);
			if (spare != nullptr)
			{
				if (gpu_->registeredSpare != spare)
				{
					if (gpu_->registeredSpare != nullptr)
						gpu_->registeredSpare->Slot().Unregister(&gpu_->sliceWork);
					spare->Slot().Register(&gpu_->sliceWork);
					gpu_->registeredSpare = spare;
				}
				gpu_->spareDemand = demand;
				gpu_->spareHostKey = declaredHost_;

				double periodMs = 0.0, renderMs = 0.0, budgetMs = 0.0;
				bool measured = false;
				(void)demand->SlotBudgetSnapshotOf(declaredHost_, periodMs, renderMs, budgetMs, measured);
				const double predMs = gpu_->sliceWork.Cost().PredictMs();
				const double effHz = (std::isfinite(sourceRateHz) && sourceRateHz > 0.0)
					? sourceRateHz
					: CaptureRateBounds::kMaximumHz;
				const double fallbackSliceMs = (measured && budgetMs > 0.0)
					? (0.5 * budgetMs)
					: (0.5 * (1000.0 / effHz));
				const double sliceMs = (predMs > 0.0) ? predMs : fallbackSliceMs;
				lastDeclaredSliceMs_ = sliceMs;
				demand->SetTdDeclaredSliceMs(declaredHost_, sliceMs, fullTier);

				const uint64_t baseSeq = input_.seq;
				const ActiveRect fullAr = ActiveRectFromFrame(renderImage, w, h);
				const void* hostKey = declaredHost_;
				LiveGpuRuntime* rt = gpu_.get();

				// PROD-13: Protect {baseSeq, baseSeq - 1} in both 6-slot codeRing and 6-slot bandRing_,
				// leaving kBandRingSlots - 2 == 4 free slots for {baseSeq + 1 .. baseSeq + 4} with zero self-eviction!
				const uint64_t prevProt = baseSeq >= 1u ? (baseSeq - 1u) : Gpu::kInvalidBandRingSeq;
				rt->SetProtectedCodeSeqs(baseSeq, prevProt);
				const uint64_t prot[2] = { baseSeq, prevProt };
				rt->lumaEngine.SetProtectedBandRingSeqs(prot, prevProt != Gpu::kInvalidBandRingSeq ? 2u : 1u);
				const pl_bit_encoding stage0BitsEnc = renderImage.repr.bits;

				const int maxFuture = (std::min)(activeLead, (std::max)(0, Gpu::TdV2GpuEngine::kBandRingSlots - 2));
				uint32_t futureCount = 0u;
				for (int fi = 0; fi < maxFuture; ++fi)
				{
					const Vpv::Skeleton::FrameMemo fmCheck = demand->MemoFor(hostKey, baseSeq + 1u + static_cast<uint64_t>(fi));
					if (!fmCheck.Valid())
						break;
					++futureCount;
				}
				if (futureCount > 0u)
				{
					rt->sliceWork.BeginFrameWork(futureCount,
						[rt, gpu, dispatch, demand, hostKey, baseSeq, w, h, fullAr, cfg, renderKey, stage0BitsEnc](uint32_t startRow, uint32_t rowCount) -> double
						{
							const auto t0 = std::chrono::steady_clock::now();
							rt->arena.BeginFrame();
							rt->bridgeSsboPool.BeginRenderFrame(renderKey);
							rt->lumaEngine.BeginRenderFrame(renderKey);
							for (uint32_t idx = 0; idx < rowCount; ++idx)
							{
								const uint64_t fSeq = baseSeq + 1u + static_cast<uint64_t>(startRow + idx);
								const Vpv::Skeleton::FrameMemo fm = demand->MemoFor(hostKey, fSeq);
								if (!fm.Valid())
									break;
								VpSkeleton::VariantKey vk;
								vk.plane = 1; // plane 1 = first plane (luma of YUV source)
								const VpSkeleton::AcquireResult p13 = fm.memo->Acquire(
									VpSkeleton::kP13SourceRing, fSeq, VpSkeleton::AcquireForm::Gpu, vk);
								pl_tex p13Tex = (p13.Ok() && p13.gpu.Valid())
									? static_cast<pl_tex>(p13.gpu.resource != nullptr ? p13.gpu.resource : p13.gpu.view)
									: nullptr;
								if (p13Tex == nullptr || p13Tex->params.w != w || p13Tex->params.h != h)
									break;
								const int fBits = cfg.sourceBits;
								double cu = 0.0;
								if (!ResolveP13CodeUnitForTargetBits(p13Tex, p13, stage0BitsEnc, fBits, cu))
									break;

								bool hasClean = false;
								int unpackDisp = 0;
								const bool fNorm16 = ShouldUseNorm16Bands(cfg) &&
									(p13Tex->params.format != nullptr && p13Tex->params.format->type != PL_FMT_FLOAT);
								const double fNativeCu = fNorm16 ? ResolveNativeBridgeCodeUnit(cu, fBits) : 1.0;
								const double fInCodeScale = fNorm16 ? (1.0 / fNativeCu) : 1.0;
								pl_tex codeTex = rt->EnsureCodeRingLuma(
									gpu, dispatch, fSeq, p13Tex, fBits, cu, nullptr, nullptr, hasClean, unpackDisp,
									true, fNorm16, fNativeCu);
								if (codeTex == nullptr)
									break;
								if (BandRingActiveForDims(cfg, w, h) &&
									!rt->lumaEngine.HasWarmBandRingFrame(fSeq, codeTex, fBits, fullAr))
								{
									if (rt->lumaEngine.PrecomputeBandRingFrame(
										gpu, dispatch, fSeq, codeTex, fullAr, fBits, &rt->arena, fInCodeScale))
									{
										++rt->sparePrecomputeRuns;
									}
								}
							}
							const auto t1 = std::chrono::steady_clock::now();
							return std::chrono::duration<double, std::milli>(t1 - t0).count();
						});
				}
				else
				{
					rt->sliceWork.ClearPendingWork();
				}
			}
			else
			{
				gpu_->UnbindSpare();
				lastDeclaredSliceMs_ = 0.0;
				demand->SetTdDeclaredSliceMs(declaredHost_, 0.0, fullTier);
			}
		}
		else
		{
			gpu_->UnbindSpare();
			lastDeclaredSliceMs_ = 0.0;
			if (demand != nullptr && declaredHost_ != nullptr)
				demand->SetTdDeclaredSliceMs(declaredHost_, 0.0, fullTier);
		}

		// In Mode::Shadow, run live non-mutating GPU shadow evaluation when stage-0 dims match reserved arena.
		if (mode_ == Mode::Shadow && !rebaseDownscale && effectiveTier != TdTier::OffBudget)
		{
			const double cu = stage0CuY;
			if (cu > 0.0)
			{
				gpu_->arena.BeginFrame();
				gpu_->bridgeSsboPool.BeginRenderFrame(renderKey);
				gpu_->lumaEngine.BeginRenderFrame(renderKey);
				gpu_->chromaEngine.BeginRenderFrame(renderKey);
				bool hasClean = false;
				int bridgeDisp = 0;
				const bool shNorm16 = ShouldUseNorm16Bands(cfg) &&
					(lumaTex->params.format != nullptr && lumaTex->params.format->type != PL_FMT_FLOAT);
				const double shNativeCu = shNorm16 ? ResolveNativeBridgeCodeUnit(cu, cfg.sourceBits) : 1.0;
				pl_tex curCodeTex = gpu_->EnsureCodeRingLuma(
					gpu, dispatch, input_.seq, lumaTex, cfg.sourceBits, cu, nullptr, nullptr, hasClean, bridgeDisp,
					true, shNorm16, shNativeCu);
				if (curCodeTex != nullptr)
				{
					ResampledCellMasks shadowMasks;
					BuildTargetCellMasks(input_, w, h, cfg.cellPx, shadowMasks);
					const int shPriorBits = (input_.p16SourceBits > 0) ? input_.p16SourceBits : 10;
					const double shStepDelta = (input_.hasStepPrior && shPriorBits != cfg.sourceBits)
						? (input_.estimatedStepDelta * (DepthScale(cfg.sourceBits) / DepthScale(shPriorBits)))
						: input_.estimatedStepDelta;
					const int foCw = (w + cfg.cellPx - 1) / cfg.cellPx;
					const int foCh = (h + cfg.cellPx - 1) / cfg.cellPx;
					Gpu::GpuFrameInput gi{};
					gi.seq = input_.seq;
					gi.w = w;
					gi.h = h;
					gi.activeRect = ActiveRectFromFrame(renderImage, w, h);
					gi.receivedYTex = curCodeTex;
					gi.inputCodeScale = shNorm16 ? (1.0 / shNativeCu) : 1.0;
					gi.cleanYTex = nullptr;
					gi.hasCleanSplit = false;
					gi.hasStepPrior = input_.hasStepPrior;
					gi.estimatedStepDelta = shStepDelta;
					gi.frameRole = input_.role.role;
					gi.isConfirmedPeak = input_.role.isConfirmedPeak;
					gi.explicitFocusChangeCells = shadowMasks.focusChangePtr;
					gi.p11FocusConfidence = shadowMasks.inFocusConfPtr;
					gi.faceMask = shadowMasks.facePtr;
					gi.fastObjectMaskTex = gpu_->ResolveSharedFastObjectMaskTex(gpu, lastFoMaskD3dTex_, foCw, foCh);
					gi.fastObjectMask = (gi.fastObjectMaskTex != nullptr) ? nullptr : shadowMasks.fastObjPtr;
					gi.isResync = discontinuity;
					Gpu::GpuFrameOutput go{};
					(void)gpu_->lumaEngine.ProcessFrameGpu(gpu, dispatch, gi, go, &gpu_->arena, &standIns_);
					gpu_->lastDispatches = static_cast<uint64_t>(bridgeDisp + go.dispatchCount);
					gpu_->lastBandRingHits = go.bandRingHits;
					gpu_->lastBandRingMisses = go.bandRingMisses;
					gpu_->lastActiveRefs = go.activeRefCount;
					gpu_->lastLateCarryApplied = false;
					char sumBuf[128] = {};
					std::snprintf(sumBuf, sizeof(sumBuf), "%s, refs=%zu, bandRing=%llu/%llu",
						HorizonShortTag(horizonDecision_.level),
						go.activeRefCount,
						static_cast<unsigned long long>(go.bandRingHits),
						static_cast<unsigned long long>(go.bandRingMisses));
					livePictureSummary_ = sumBuf;
					RebuildStatusString();
				}
				if (syncFallback)
					syncFallback(gpu_->arena.FrameDecision());
			}
		}
		else
		{
			if (mode_ == Mode::Shadow && effectiveTier == TdTier::OffBudget)
				gpu_->lastDispatches = 0;
			RebuildStatusString();
		}
	}

	bool TdHostConnection::ApplyEntrancePicturePass(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const pl_frame& source,
		pl_frame& result,
		uint64_t seq,
		double factorX,
		double factorY,
		int outSlot,
		bool cadenceRepeat,
		bool perPictureOnly,
		const std::function<void(const FallbackCatalog::Decision&)>& syncFallback)
	{
		result = source;
		// Strict Original / Off / Shadow / Passthrough isolation: ZERO pixel modification!
		if (!active_.load(std::memory_order_relaxed) || mode_ != Mode::On ||
			horizonDecision_.passthroughZero || gpu == nullptr || dispatch == nullptr)
		{
			if (standIns_.IsActive(StandInKind::GpuScratchShortage))
			{
				standIns_.Clear(StandInKind::GpuScratchShortage);
				if (syncFallback)
					syncFallback(FallbackCatalog::Released("scratch_arena"));
			}
			return false;
		}
		if (source.num_planes <= 0 || source.planes[0].texture == nullptr || !source.planes[0].texture->params.sampleable)
			return false;
		const bool isDolbyVision = (source.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION);
		const bool ycbcr = pl_color_system_is_ycbcr_like(source.repr.sys) || isDolbyVision;
		if (!ycbcr || source.num_planes > 3)
			return false;
		// Bug 2: Interpolated de-judder phase frames (perPictureOnly) have K=0 temporal refs; preserve source planes
		// without clobbering codeRing, PublishLiveSnapshot(refinedFieldValid), or livePictureSummary_!
		// When source plane 0 is already blittable (normal renderer frames), return immediately in 0 dispatches;
		// when source plane 0 lacks blit_src, copy into a blittable outPlanes slot so downstream blits stay valid.
		if (perPictureOnly)
		{
			const pl_tex srcY0 = source.planes[0].texture;
			if (srcY0->params.blit_src)
				return true;
			if (gpu != nullptr && retiredGpu_)
			{
				retiredGpu_->ReleaseAll(gpu, nullptr);
				retiredGpu_.reset();
			}
			if (!gpu_)
				gpu_.reset(new LiveGpuRuntime());
			gpu_->EnsureDeviceMatch(gpu, this);
			const int slotIdx = (std::max)(0, (std::min)(2, outSlot));
			const int pw = srcY0->params.w;
			const int ph = srcY0->params.h;
			pl_fmt outFmtY0 = (pw > 0 && ph > 0) ? VpvGpu::StorableLike(gpu, srcY0->params.format) : nullptr;
			if (!outFmtY0 || !Gpu::Detail::EnsureTex(gpu, gpu_->outPlanes[slotIdx][0], pw, ph, outFmtY0, true, true, false, false, false, true))
				return false;
			if (renderFrameGen_ == 0u)
				renderFrameGen_ = 1u;
			gpu_->bridgeSsboPool.BeginRenderFrame(renderFrameGen_);
			const std::string cHdr = VpvGpu::DefineInt("TD_BR_W", pw) + VpvGpu::DefineInt("TD_BR_H", ph);
			pl_shader_desc cDescs[2] = {
				VpvGpu::Sampled("in_y_codes", srcY0),
				VpvGpu::Storage("out_plane_y", gpu_->outPlanes[slotIdx][0])
			};
			float uOne = 1.0f;
			pl_shader_var cVars[1] = { VpvGpu::Var("u_code_unit", &uOne) };
			if (!VpvGpu::PassWithParamSsboOverflow(
				gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_repack_luma_plane", cHdr, kShaderRepackLumaPlaneBody,
				cDescs, 2, cVars, 1, Gpu::Detail::GroupsFor(pw, 16), Gpu::Detail::GroupsFor(ph, 16), 0, 16, 16))
			{
				return false;
			}
			result.planes[0].texture = gpu_->outPlanes[slotIdx][0];
			return true;
		}

		if (gpu != nullptr && retiredGpu_)
		{
			retiredGpu_->ReleaseAll(gpu, nullptr);
			retiredGpu_.reset();
		}
		if (!gpu_)
			gpu_.reset(new LiveGpuRuntime());
		gpu_->EnsureDeviceMatch(gpu, this);

		const pl_tex srcY = source.planes[0].texture;
		const int w = srcY->params.w;
		const int h = srcY->params.h;
		if (w <= 0 || h <= 0)
			return false;

		Vpv::Skeleton::IExternalDemand* demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand();
		const uint8_t fullTier = DeclaredFullTierForMode();
		const TdTier effectiveTier = ResolveEffectiveOverloadTier(demand, fullTier);

		int resolvedBits = 10;
		double cuY = 0.0;
		ResolveTdPlaneCodeDomain(srcY, source.repr.bits, resolvedBits, cuY);
		Config cfg = lastConfig_;
		cfg.sourceBits = resolvedBits;
		cfg.sourceHz = lastSourceHz_;
		const TierSpec tierSpec = ApplyTierToConfig(cfg, effectiveTier, &standIns_);
		gpu_->lumaEngine.SetConfig(cfg);
		gpu_->chromaEngine.SetConfig(cfg);
		if (effectiveTier == TdTier::OffBudget || !tierSpec.tdActive)
		{
			if (standIns_.IsActive(StandInKind::GpuScratchShortage))
			{
				standIns_.Clear(StandInKind::GpuScratchShortage);
				if (syncFallback)
					syncFallback(FallbackCatalog::Released("scratch_arena"));
			}
			gpu_->lastDispatches = 0;
			gpu_->lastActiveRefs = 0;
			gpu_->lastLateCarryApplied = false;
			char offBuf[96] = {};
			std::snprintf(offBuf, sizeof(offBuf), "%s, tier=%s (passthrough)",
				HorizonShortTag(horizonDecision_.level), TdTierName(effectiveTier));
			livePictureSummary_ = offBuf;
			RebuildStatusString();
			return false;
		}
		if (!(cuY > 0.0))
			return false;

		const bool hasChromaPlanes = !isDolbyVision &&
			((source.num_planes == 2 && source.planes[1].texture != nullptr &&
			  source.planes[1].texture->params.format != nullptr && source.planes[1].texture->params.format->num_components >= 2) ||
			 (source.num_planes == 3 && source.planes[1].texture != nullptr && source.planes[2].texture != nullptr));
		const bool semiPlanarUv = (source.num_planes == 2 && hasChromaPlanes);
		const int cw = hasChromaPlanes ? source.planes[1].texture->params.w : 0;
		const int ch = hasChromaPlanes ? source.planes[1].texture->params.h : 0;
		int dummyChromaBits = cfg.sourceBits;
		double cuC = 0.0;
		if (hasChromaPlanes)
			ResolveTdPlaneCodeDomain(source.planes[1].texture, source.repr.bits, dummyChromaBits, cuC);
		const bool swapUv = semiPlanarUv && (source.planes[1].component_mapping[0] == 2);

		const ChromaSubsampling codedSub = (cw > 0 && cw < w)
			? ((ch > 0 && ch < h) ? ChromaSubsampling::Yuv420 : ChromaSubsampling::Yuv422)
			: ChromaSubsampling::Yuv444;
		const DeliveredChromaFormat delivFmt = (codedSub == ChromaSubsampling::Yuv420)
			? DeliveredChromaFormat::Yuv420
			: ((codedSub == ChromaSubsampling::Yuv422) ? DeliveredChromaFormat::Yuv422 : DeliveredChromaFormat::Yuv444);

		uint64_t lumaEst = 0, chromaEst = 0, lcEst = 0;
		const VpSkeleton::VramUser vUserCheck = LiveGpuRuntime::MakeHostVramUser(
			w, h, cw, ch, delivFmt, codedSub, cfg, &lumaEst, &chromaEst, &lcEst);
		if (VpSkeleton::VramUsers::Instance().IsShed(VpSkeleton::kUserTemporalDetail))
		{
			gpu_->ReleaseGpuTextures(gpu, this);
			hasMainHistorySeq_ = false;
			lastMainHistorySeq_ = 0;
			lastMainOutPlanes_ = 0;
			if (gpu_->vramDeclared)
				VpSkeleton::VramUsers::Instance().Declare(this, vUserCheck, 0u);
			if (standIns_.IsActive(StandInKind::GpuScratchShortage))
			{
				standIns_.Clear(StandInKind::GpuScratchShortage);
				if (syncFallback)
					syncFallback(FallbackCatalog::Released("scratch_arena"));
			}
			if (syncFallback)
				syncFallback(FallbackCatalog::Engaged("product.temporal_detail",
					"Temporal detail shed by VRAM governor (insufficient video memory)"));
			return false;
		}
		VpSkeleton::UserGrant vGrant{};
		const bool haveGrant = VpSkeleton::VramUsers::Instance().FindGrant(VpSkeleton::kUserTemporalDetail, vGrant);
		const bool allowChromaByVram = tierSpec.enableChroma && hasChromaPlanes && (cuC > 0.0) &&
			(!haveGrant || (!vGrant.shed && (!vGrant.reduced || vGrant.bytes >= lumaEst + chromaEst)));
		const bool allowLateCarryByVram = !haveGrant ||
			(!vGrant.shed && (!vGrant.reduced || vGrant.bytes >= lumaEst + chromaEst + lcEst));
		if (!allowChromaByVram)
			gpu_->ReleaseChromaGpu(gpu);
		if (!allowLateCarryByVram)
		{
			gpu_->lateCarry.Reset(gpu);
			gpu_->ClearLazyLcSeed();
		}

		if (!gpu_->EnsureArenaReserved(gpu, w, h, allowChromaByVram ? cw : 0, allowChromaByVram ? ch : 0, delivFmt, codedSub, cfg, this, omitChromaArenaForTest_))
		{
			standIns_.Engage(StandInKind::GpuScratchShortage, "ScratchArena reservation failed in Entrance");
			if (syncFallback)
				syncFallback(FallbackCatalog::Engaged("scratch_arena", "Temporal detail ScratchArena reservation failed"));
			RebuildStatusString();
			return false;
		}
		standIns_.Clear(StandInKind::GpuScratchShortage);
		gpu_->arena.BeginFrame();
		if (syncFallback)
			syncFallback(gpu_->arena.FrameDecision());

		// Allocate persistent stage output textures matching source plane formats (StorableLike, preserving num_planes 1:1!).
		const int slotIdx = (std::max)(0, (std::min)(2, outSlot));
		pl_fmt outFmtY = VpvGpu::StorableLike(gpu, srcY->params.format);
		if (!outFmtY || !Gpu::Detail::EnsureTex(gpu, gpu_->outPlanes[slotIdx][0], w, h, outFmtY, true, true, false, false, false, true))
			return false;
		if (allowChromaByVram)
		{
			for (int p = 1; p < source.num_planes; ++p)
			{
				const pl_tex sp = source.planes[p].texture;
				pl_fmt outFmtC = sp ? VpvGpu::StorableLike(gpu, sp->params.format) : nullptr;
				if (!outFmtC || !Gpu::Detail::EnsureTex(
					gpu, gpu_->outPlanes[slotIdx][p], sp->params.w, sp->params.h, outFmtC, true, true, false, false, false, true))
				{
					return false;
				}
			}
		}

		if (renderFrameGen_ == 0u)
			renderFrameGen_ = 1u;
		const uint64_t renderKey = renderFrameGen_;
		gpu_->arena.BeginFrame();
		gpu_->bridgeSsboPool.BeginRenderFrame(renderKey);
		gpu_->lumaEngine.BeginRenderFrame(renderKey);
		gpu_->chromaEngine.BeginRenderFrame(renderKey);
		int totalDispatches = 0;

		const ActiveRect activeAr = ActiveRectFromFrame(source, w, h);
		Vpv::Skeleton::FrameMemo curMemo = (demand != nullptr && declaredHost_ != nullptr)
			? demand->MemoFor(declaredHost_, seq)
			: Vpv::Skeleton::FrameMemo();

		// Scene events from U7 SceneOf (cut, flash, fadeKeep).
		bool isCut = horizonDecision_.lateStreak > kMaxLateCarryFrames;
		bool isFlash = false;
		double fadeKeep = 1.0;
		if (demand != nullptr && declaredHost_ != nullptr)
		{
			const Vpv::Skeleton::SceneAnswer sa = demand->SceneOf(declaredHost_, seq);
			if (sa.known)
			{
				isCut = isCut || sa.cut;
				isFlash = sa.flash;
				if (sa.fade && sa.fadeKeep >= 0.0f && sa.fadeKeep <= 1.0f)
					fadeKeep = static_cast<double>(sa.fadeKeep);
			}
		}

		// Acquire optional shared P10 grain split for current frame (luma).
		const bool rebased = (factorX > 0.0 && std::fabs(factorX - 1.0) > 1e-4) ||
			(factorY > 0.0 && std::fabs(factorY - 1.0) > 1e-4);
		const uint8_t planeStage = (rebased && declaredHost_ != nullptr &&
			VpRebase::OwnerFills::HasPublishedRebasedPlane(seq, 0, srcY, w, h, declaredHost_))
			? VpRebase::OwnerFills::RebasedStage()
			: uint8_t(0);
		const double splitScale = static_cast<double>(GrainSplit::Gpu::BlockFor(static_cast<double>(h) / 1080.0)) / 16.0;
		const int expectedB = GrainSplit::Gpu::BlockFor(splitScale);
		GrainSplit::Gpu::ActiveRect gsRect;
		if (!activeAr.Empty() && (activeAr.x0 > 0 || activeAr.y0 > 0 || activeAr.x1 < w || activeAr.y1 < h))
		{
			gsRect.x0 = activeAr.x0;
			gsRect.y0 = activeAr.y0;
			gsRect.x1 = activeAr.x1;
			gsRect.y1 = activeAr.y1;
		}
		// SEAM-11: Resolve per-sequence CPU products locally for Frame B (seq != input_.seq) without mutating Frame A's input_.
		TdHostFrameInput localSeqInput;
		if (!perPictureOnly && seq != input_.seq)
		{
			SkeletonTdProducts seqProducts(demand, declaredHost_);
			Frame bFrame;
			bFrame.host = declaredHost_;
			bFrame.seq = seq;
			bFrame.width = (lastDeliveredW_ > 0) ? lastDeliveredW_ : w;
			bFrame.height = (lastDeliveredH_ > 0) ? lastDeliveredH_ : h;
			bFrame.sourceWidth = (lastSourceW_ > 0) ? lastSourceW_ : (rebased ? input_.width : w);
			bFrame.sourceHeight = (lastSourceH_ > 0) ? lastSourceH_ : (rebased ? input_.height : h);
			bFrame.cropOriginX = lastCropOriginX_;
			bFrame.cropOriginY = lastCropOriginY_;
			FastObjects::FastObjectTrackSet bFoTracks;
			if (lastFastObjectsForSeq_ && lastFastObjectsForSeq_(seq, bFoTracks) &&
				bFoTracks.hasFrame && bFoTracks.frameIndex == seq)
			{
				bFrame.fastObjects = &bFoTracks;
			}
			PopulateFrameInputForSeq(
				bFrame, seq, (demand != nullptr && declaredHost_ != nullptr) ? &seqProducts : nullptr,
				lastFaceWanted_, nullptr, localSeqInput,
				nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
		}
		const TdHostFrameInput& activeIn = (!perPictureOnly && seq != input_.seq) ? localSeqInput : input_;

		VpSkeleton::AcquireResult p10Res;
		const GrainSplit::Gpu::Frame* p10Frame = nullptr;
		if (!perPictureOnly && curMemo.Valid() && seq != 0u)
		{
			const VpSkeleton::VariantKey gKey = GrainSplit::Gpu::VariantFor(
				w, h, splitScale, cfg.sourceBits, gsRect, planeStage);
			p10Res = curMemo.memo->Acquire(VpSkeleton::kP10GrainSplit, seq, VpSkeleton::AcquireForm::Gpu, gKey);
			if (p10Res.Ok() && p10Res.gpu.resource != nullptr)
			{
				const GrainSplit::Gpu::Frame* cand = GrainSplit::Gpu::FrameOf(p10Res);
				const bool floatCompact = (cand != nullptr && cand->storage == GrainSplit::Storage::Compact &&
					srcY->params.format != nullptr && srcY->params.format->type == PL_FMT_FLOAT);
				if (!floatCompact && GrainSplit::Gpu::Fits(cand, w, h, expectedB, splitScale, cuY, 0, seq, gsRect))
					p10Frame = cand;
			}
		}

		// Ensure required stage formats; F2 native R16/RG16 bridge eliminates outYCodeTex, tdDeltaTex, and eager LateCarry on normal frames!
		const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16);
		const pl_fmt fmtRG16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
		const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (!fmtR32 || !fmtRG32 || !fmtRGBA32)
			return false;

		// F2 Lazy LateCarry seed materialization: runs BEFORE EnsureCodeRingLuma overwrites recYScratchTex, ONLY when H4 LateCarry actually fires!
		if (!perPictureOnly && horizonDecision_.level == HorizonLevel::LateCarryH4 && horizonDecision_.allowLateCarry &&
		    !isCut && allowLateCarryByVram && !gpu_->lateCarry.HasStoredDelta() && gpu_->hasLazyLcSeed &&
		    gpu_->lazyLcSeq + 1u == seq && gpu_->lazyLcW == w && gpu_->lazyLcH == h &&
		    gpu_->lazyLcOutYTex != nullptr && gpu_->lazyLcRecYTex != nullptr && gpu_->lazyLcCleanYTex != nullptr)
		{
			if (Gpu::Detail::EnsureTex(gpu, gpu_->tdDeltaTex, w, h, fmtR32, true, true, false, false))
			{
				const std::string matHdr = VpvGpu::DefineInt("TD_BR_W", w) + VpvGpu::DefineInt("TD_BR_H", h);
				pl_shader_desc matDescs[3] = {
					VpvGpu::Sampled("in_prev_out_y", gpu_->lazyLcOutYTex),
					VpvGpu::Sampled("in_prev_rec_y", gpu_->lazyLcRecYTex),
					VpvGpu::Storage("out_prev_delta", gpu_->tdDeltaTex)
				};
				float uPrevOutCu = static_cast<float>(gpu_->lazyLcOutCuY);
				float uPrevInScale = static_cast<float>(gpu_->lazyLcInCodeScale);
				pl_shader_var matVars[2] = {
					VpvGpu::Var("u_out_cu", &uPrevOutCu),
					VpvGpu::Var("u_in_code_scale", &uPrevInScale)
				};
				if (VpvGpu::PassWithParamSsboOverflow(
					gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_materialize_lazy_lc_delta", matHdr, kShaderMaterializeLazyLcDeltaBody,
					matDescs, 3, matVars, 2, Gpu::Detail::GroupsFor(w, 16), Gpu::Detail::GroupsFor(h, 16), 0, 16, 16))
				{
					++totalDispatches;
					if (gpu_->lateCarry.OnOnTimeFrameGpu(gpu, dispatch, gpu_->lazyLcSeq, gpu_->tdDeltaTex, gpu_->lazyLcCleanYTex, &standIns_, gpu_->lazyLcInCodeScale))
						++totalDispatches;
				}
			}
			gpu_->ClearLazyLcSeed();
		}

		const bool useNative16Y = ShouldUseNorm16Bands(cfg) && (fmtR16 != nullptr) &&
			(srcY->params.format != nullptr && srcY->params.format->type != PL_FMT_FLOAT) &&
			(outFmtY != nullptr && outFmtY->type != PL_FMT_FLOAT);
		const double nativeCuY = useNative16Y ? ResolveNativeBridgeCodeUnit(cuY, cfg.sourceBits) : 1.0;
		const double curInCodeScaleY = useNative16Y ? (1.0 / nativeCuY) : 1.0;
		const pl_fmt yCodeFmt = useNative16Y ? fmtR16 : fmtR32;

		const bool needRecYScratch = (p10Frame != nullptr) || perPictureOnly;
		if (needRecYScratch &&
			!Gpu::Detail::EnsureTex(gpu, gpu_->recYScratchTex, w, h, yCodeFmt, true, true, false, false))
		{
			return false;
		}

		if (!perPictureOnly)
			gpu_->SetProtectedCodeSeqs(seq, seq >= 1u ? (seq - 1u) : Gpu::kInvalidBandRingSeq, seq + 1u);
		bool hasCleanY = false;
		pl_tex curCleanOrCodeTex = gpu_->EnsureCodeRingLuma(
			gpu, dispatch, seq, srcY, cfg.sourceBits, cuY,
			p10Frame, needRecYScratch ? gpu_->recYScratchTex : nullptr, hasCleanY, totalDispatches, !perPictureOnly,
			useNative16Y, nativeCuY);
		if (curCleanOrCodeTex == nullptr)
			return false;
		pl_tex recYCodeTex = needRecYScratch ? gpu_->recYScratchTex : curCleanOrCodeTex;

		// Pack 16-px cell motion atlas (slots 0=prevPeak, 1=nextPeak, 2=carry) from IVectorEngine::FieldOf.
		const int cellsW = (w + cfg.cellPx - 1) / cfg.cellPx;
		const int cellsH = (h + cfg.cellPx - 1) / cfg.cellPx;
		if (!Gpu::Detail::EnsureTex(gpu, gpu_->motionVecAtlasTex, 3 * cellsW, cellsH, fmtRGBA32, true, true, false, false) ||
			!Gpu::Detail::EnsureTex(gpu, gpu_->motionMetaAtlasTex, 3 * cellsW, cellsH, fmtRGBA32, true, true, false, false) ||
			!Gpu::Detail::EnsureTex(gpu, gpu_->dummyFieldTex, 1, 1, fmtRGBA32, true, false, false, false) ||
			!Gpu::Detail::EnsureTex(gpu, gpu_->dummyFieldTexNext, 1, 1, fmtRGBA32, true, false, false, false))
		{
			return false;
		}

		VpMotion::VerifiedField vfPrev{}, vfNext{};
		bool hasPrevMotion = false;
		bool hasNextMotion = false;
		bool prevIsFwd = false;
		bool hasPrevFb = false;
		bool hasNextFb = false;
		pl_tex prevFieldTex = gpu_->dummyFieldTex;
		pl_tex prevOppTex = gpu_->dummyFieldTex;
		pl_tex nextFieldTex = gpu_->dummyFieldTexNext;
		pl_tex nextOppTex = gpu_->dummyFieldTexNext;
		float prevSign = 1.0f;
		float nextSign = 1.0f;
		if (!perPictureOnly && gpu_->vectorEngine != nullptr && seq >= 1u)
		{
			if (gpu_->vectorEngine->FieldOf(seq, vfPrev) && vfPrev.pairFrom + 1u == seq && vfPrev.pairTo == seq)
			{
				if (vfPrev.bwd != nullptr)
				{
					prevFieldTex = vfPrev.bwd; // B -> A = t -> t-1 directly on t's grid!
					prevSign = vfPrev.scaleToSourcePx;
					hasPrevMotion = true;
					if (vfPrev.fwd != nullptr)
					{
						prevOppTex = vfPrev.fwd;
						hasPrevFb = true;
					}
				}
				else if (vfPrev.fwd != nullptr)
				{
					prevFieldTex = vfPrev.fwd; // A -> B = t-1 -> t on (t-1)'s grid; invert via forward-landing search!
					prevSign = -vfPrev.scaleToSourcePx;
					prevIsFwd = true;
					hasPrevMotion = true;
				}
			}
			if (!horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0)
			{
				if (gpu_->vectorEngine->FieldOf(seq + 1u, vfNext) &&
					vfNext.pairFrom == seq && vfNext.pairTo == seq + 1u && vfNext.fwd != nullptr)
				{
					nextFieldTex = vfNext.fwd; // A -> B = t -> t+1 on t's grid!
					nextSign = vfNext.scaleToSourcePx;
					hasNextMotion = true;
					if (vfNext.bwd != nullptr)
					{
						nextOppTex = vfNext.bwd;
						hasNextFb = true;
					}
				}
			}
		}
		if (!perPictureOnly && seq == input_.seq)
		{
			if (!hasPrevMotion && lastPrevCpuMotion_ != nullptr)
			{
				pl_tex cpuPrev = gpu_->UploadCpuMotionField(gpu, fmtRGBA32, gpu_->prevCpuVecTex, lastPrevCpuMotion_);
				if (cpuPrev != nullptr)
				{
					prevFieldTex = cpuPrev;
					prevSign = 1.0f;
					prevIsFwd = false;
					hasPrevMotion = true;
				}
			}
			if (!hasNextMotion && !horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0 && lastNextCpuMotion_ != nullptr)
			{
				pl_tex cpuNext = gpu_->UploadCpuMotionField(gpu, fmtRGBA32, gpu_->nextCpuVecTex, lastNextCpuMotion_);
				if (cpuNext != nullptr)
				{
					nextFieldTex = cpuNext;
					nextSign = 1.0f;
					hasNextMotion = true;
				}
			}
		}

		const double effScaleX = (factorX > 0.0 && std::isfinite(factorX)) ? factorX : 1.0;
		const double effScaleY = (factorY > 0.0 && std::isfinite(factorY)) ? factorY : 1.0;
		const ActiveRect nativeAr{
			static_cast<int>(std::lround(static_cast<double>(activeAr.x0) / effScaleX)),
			static_cast<int>(std::lround(static_cast<double>(activeAr.y0) / effScaleY)),
			static_cast<int>(std::lround(static_cast<double>(activeAr.x1) / effScaleX)),
			static_cast<int>(std::lround(static_cast<double>(activeAr.y1) / effScaleY))
		};
		Homography3x3 prevCamH{};
		Homography3x3 nextCamH{};
		if (demand != nullptr && declaredHost_ != nullptr && seq >= 1u && !perPictureOnly)
		{
			(void)ResolveTdPairCamera(demand, declaredHost_, seq - 1u, seq, /*forward=*/false, nativeAr, effScaleX, effScaleY, prevCamH);
			if (!horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0)
				(void)ResolveTdPairCamera(demand, declaredHost_, seq, seq + 1u, /*forward=*/true, nativeAr, effScaleX, effScaleY, nextCamH);
		}

		const bool allowLateCarrySlot2 = !perPictureOnly &&
			(horizonDecision_.level == HorizonLevel::LateCarryH4 && horizonDecision_.allowLateCarry) &&
			(hasPrevMotion || prevCamH.valid);
		const bool hasCarry1 = !perPictureOnly &&
			(hasPrevMotion || prevCamH.valid) &&
			gpu_->lumaEngine.HasOneHopCarrySlot(seq, w, h);
		Homography3x3 carryCamH{};
		int carrySpan = 1;
		bool carryChainMissing = false;
		const bool hasMultiHopCarryH = (!perPictureOnly && !hasCarry1)
			? gpu_->lumaEngine.PreviewCarrySlotHomography(seq, w, h, activeAr, prevCamH, carryCamH, carrySpan, carryChainMissing)
			: false;
		if (carryChainMissing)
			standIns_.Engage(StandInKind::AnchorHomographyChainAbsent, "TdHostConnection multi-hop anchor homography chain absent on prepacked Slot 2");

		const float vecScaleX = static_cast<float>(effScaleX);
		const float vecScaleY = static_cast<float>(effScaleY);
		float uHasPrev = hasPrevMotion ? 1.0f : 0.0f;
		float uHasNext = hasNextMotion ? 1.0f : 0.0f;
		float uPrevIsFwd = prevIsFwd ? 1.0f : 0.0f;
		float uHasCarry1 = (hasCarry1 || allowLateCarrySlot2) ? 1.0f : 0.0f;
		float uPH0[4] = { static_cast<float>(prevCamH.h[0]), static_cast<float>(prevCamH.h[1]), static_cast<float>(prevCamH.h[2]), static_cast<float>(prevCamH.h[3]) };
		float uPH1[4] = { static_cast<float>(prevCamH.h[4]), static_cast<float>(prevCamH.h[5]), static_cast<float>(prevCamH.h[6]), static_cast<float>(prevCamH.h[7]) };
		float uPH2[4] = { static_cast<float>(prevCamH.h[8]), 0.0f, 0.0f, 0.0f };
		float uNH0[4] = { static_cast<float>(nextCamH.h[0]), static_cast<float>(nextCamH.h[1]), static_cast<float>(nextCamH.h[2]), static_cast<float>(nextCamH.h[3]) };
		float uNH1[4] = { static_cast<float>(nextCamH.h[4]), static_cast<float>(nextCamH.h[5]), static_cast<float>(nextCamH.h[6]), static_cast<float>(nextCamH.h[7]) };
		float uNH2[4] = { static_cast<float>(nextCamH.h[8]), 0.0f, 0.0f, 0.0f };
		{
			const int effCellPx = cfg.cellPx > 0 ? cfg.cellPx : kCanonicalBlockPx;
			std::string mvHdr = VpvGpu::DefineInt("TD_BR_MCW", cellsW) +
				VpvGpu::DefineInt("TD_BR_MCH", cellsH) +
				VpvGpu::DefineInt("TD_BR_CELL_PX", effCellPx) +
				VpvGpu::DefineInt("TD_BR_PREV_HAS_FB", hasPrevFb ? 1 : 0) +
				VpvGpu::DefineInt("TD_BR_NEXT_HAS_FB", hasNextFb ? 1 : 0) +
				VpvGpu::DefineInt("TD_BR_HAS_PREV_CAM", prevCamH.valid ? 1 : 0) +
				VpvGpu::DefineInt("TD_BR_HAS_NEXT_CAM", nextCamH.valid ? 1 : 0) +
				VpvGpu::DefineInt("TD_BR_HAS_CARRY_CAM", hasMultiHopCarryH ? 1 : 0) +
				VpvGpu::DefineInt("TD_BR_CLS_CAMERA", static_cast<int>(RegionMotionClass::Camera)) +
				VpvGpu::DefineInt("TD_BR_CLS_OBJECT", static_cast<int>(RegionMotionClass::Object)) +
				VpvGpu::Define("TD_BR_STILL_SPEED", kStillObjectSpeedPx) +
				VpvGpu::Define("TD_BR_HOMOG_W_FLOOR", kHomographyDenominatorFloor);
			mvHdr += "bool td_br_is_bad(float v) { return (floatBitsToUint(v) & 0x7F800000u) == 0x7F800000u; }\n";
			std::vector<pl_shader_desc> mDescs;
			mDescs.reserve(6);
			mDescs.push_back(VpvGpu::Sampled("prev_field_tex", prevFieldTex));
			if (hasPrevFb)
				mDescs.push_back(VpvGpu::Sampled("prev_opp_tex", prevOppTex));
			mDescs.push_back(VpvGpu::Sampled("next_field_tex", nextFieldTex));
			if (hasNextFb)
				mDescs.push_back(VpvGpu::Sampled("next_opp_tex", nextOppTex));
			mDescs.push_back(VpvGpu::Storage("out_mv", gpu_->motionVecAtlasTex));
			mDescs.push_back(VpvGpu::Storage("out_mm", gpu_->motionMetaAtlasTex));

			std::vector<pl_shader_var> mVars;
			mVars.reserve(14);
			mVars.push_back(VpvGpu::Var("u_has_prev", &uHasPrev));
			mVars.push_back(VpvGpu::Var("u_has_next", &uHasNext));
			mVars.push_back(VpvGpu::Var("u_prev_is_fwd", &uPrevIsFwd));
			mVars.push_back(VpvGpu::Var("u_has_carry1", &uHasCarry1));
			mVars.push_back(VpvGpu::Var("u_prev_sign", &prevSign));
			mVars.push_back(VpvGpu::Var("u_next_sign", &nextSign));
			mVars.push_back(VpvGpu::Var("u_vec_scale_x", &vecScaleX));
			mVars.push_back(VpvGpu::Var("u_vec_scale_y", &vecScaleY));
			if (prevCamH.valid)
			{
				mVars.push_back({ pl_var_vec4("u_ph0"), uPH0, true });
				mVars.push_back({ pl_var_vec4("u_ph1"), uPH1, true });
				mVars.push_back({ pl_var_vec4("u_ph2"), uPH2, true });
			}
			float uCH0[4] = { static_cast<float>(carryCamH.h[0]), static_cast<float>(carryCamH.h[1]), static_cast<float>(carryCamH.h[2]), static_cast<float>(carryCamH.h[3]) };
			float uCH1[4] = { static_cast<float>(carryCamH.h[4]), static_cast<float>(carryCamH.h[5]), static_cast<float>(carryCamH.h[6]), static_cast<float>(carryCamH.h[7]) };
			float uCH2[4] = { static_cast<float>(carryCamH.h[8]), 0.0f, 0.0f, 0.0f };
			if (nextCamH.valid)
			{
				mVars.push_back({ pl_var_vec4("u_nh0"), uNH0, true });
				mVars.push_back({ pl_var_vec4("u_nh1"), uNH1, true });
				mVars.push_back({ pl_var_vec4("u_nh2"), uNH2, true });
			}
			if (hasMultiHopCarryH)
			{
				mVars.push_back({ pl_var_vec4("u_ch0"), uCH0, true });
				mVars.push_back({ pl_var_vec4("u_ch1"), uCH1, true });
				mVars.push_back({ pl_var_vec4("u_ch2"), uCH2, true });
			}
			if (!VpvGpu::PassWithParamSsboOverflow(
				gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_pack_motion_atlas", mvHdr, kShaderPackMotionAtlasBody,
				mDescs.data(), static_cast<int>(mDescs.size()), mVars.data(), static_cast<int>(mVars.size()),
				Gpu::Detail::GroupsFor(cellsW, 16), Gpu::Detail::GroupsFor(cellsH, 16), 0, 16, 16))
			{
				return false;
			}
			++totalDispatches;
		}
		const uint32_t fbSlotMask = ((hasPrevFb && hasCarry1) ? 0x5u : (hasPrevFb ? 0x1u : 0u)) | (hasNextFb ? 0x2u : 0u);
		const bool effectiveCadenceRepeat = cadenceRepeat || (!perPictureOnly && hasMainHistorySeq_ && lastMainHistorySeq_ == seq);
		const int activePriorBits = (activeIn.p16SourceBits > 0) ? activeIn.p16SourceBits : 10;
		const double effEstimatedStepDelta = (!perPictureOnly && activeIn.hasStepPrior && activePriorBits != cfg.sourceBits)
			? (activeIn.estimatedStepDelta * (DepthScale(cfg.sourceBits) / DepthScale(activePriorBits)))
			: (!perPictureOnly ? activeIn.estimatedStepDelta : 0.0);
		ResampledCellMasks targetMasks;
		if (!perPictureOnly)
			BuildTargetCellMasks(activeIn, w, h, cfg.cellPx, targetMasks);
		if (rebased || lastFoMaskD3dTex_ == nullptr)
			(void)gpu_->ResolveSharedFastObjectMaskTex(gpu, nullptr, 0, 0);
		const pl_tex sharedFoMaskTex = (!perPictureOnly && seq == input_.seq && !rebased && lastFoMaskD3dTex_ != nullptr)
			? gpu_->ResolveSharedFastObjectMaskTex(gpu, lastFoMaskD3dTex_, cellsW, cellsH)
			: nullptr;

		// ---- Branch A: HorizonLevel::LateCarryH4 (up to kMaxLateCarryFrames = 2 decayed late-carry warp) ----
		if (!perPictureOnly && horizonDecision_.level == HorizonLevel::LateCarryH4 && horizonDecision_.allowLateCarry)
		{
			if (isCut || !gpu_->lateCarry.HasStoredDelta() || (!hasPrevMotion && !prevCamH.valid))
			{
				if (isCut)
				{
					gpu_->lateCarry.OnCutOrReset(gpu, &standIns_);
					gpu_->ClearLazyLcSeed();
				}
				return false;
			}
			if (!Gpu::Detail::EnsureTex(gpu, gpu_->outYCodeTex, w, h, fmtR32, true, true, false, false))
				return false;
			const Gpu::Detail::ResolvedA2StepPrior a2 = Gpu::Detail::ResolveA2StepPrior(
				activeIn.hasStepPrior, effEstimatedStepDelta, kDeadZonePhiInter, 0.0, &standIns_, cfg.sourceBits);
			Gpu::GpuLateCarryInput lci{};
			lci.seq = seq;
			lci.curCleanTex = curCleanOrCodeTex;
			lci.curCleanCodeScale = curInCodeScaleY;
			lci.active = activeAr;
			lci.motionVecTex = gpu_->motionVecAtlasTex;
			lci.motionMetaTex = gpu_->motionMetaAtlasTex;
			lci.fastObjectMaskTex = sharedFoMaskTex;
			lci.fastObjectMask = (sharedFoMaskTex != nullptr) ? nullptr : targetMasks.fastObjPtr;
			lci.stepTotalVar = a2.stats.valid ? a2.stats.totalVar : 0.0;
			lci.pixelBoundKappa = cfg.pixelBoundKappa;
			lci.cellPx = cfg.cellPx;

			const Gpu::GpuLateCarryDecision lco =
				gpu_->lateCarry.OnLateFrameGpu(gpu, dispatch, lci, gpu_->outYCodeTex, &standIns_);
			if (syncFallback && lco.fallback.engaged)
				syncFallback(lco.fallback);
			if (!lco.carried)
			{
				RebuildStatusString();
				return false;
			}
			++totalDispatches;

			const std::string lcHdr = VpvGpu::DefineInt("TD_BR_W", w) + VpvGpu::DefineInt("TD_BR_H", h);
			pl_shader_desc lcDescs[3] = {
				VpvGpu::Sampled("in_rec_y", recYCodeTex),
				VpvGpu::Sampled("in_lc_delta", gpu_->outYCodeTex),
				VpvGpu::Storage("out_plane_y", gpu_->outPlanes[slotIdx][0])
			};
			float uCuF = static_cast<float>(cuY);
			float uFadeF = static_cast<float>(fadeKeep);
			float uInScaleLc = static_cast<float>(curInCodeScaleY);
			pl_shader_var lcVars[3] = {
				VpvGpu::Var("u_code_unit", &uCuF),
				VpvGpu::Var("u_fade_keep", &uFadeF),
				VpvGpu::Var("u_in_code_scale", &uInScaleLc)
			};
			if (!VpvGpu::PassWithParamSsboOverflow(
				gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_apply_late_carry", lcHdr, kShaderApplyLateCarryBody,
				lcDescs, 3, lcVars, 3, Gpu::Detail::GroupsFor(w, 16), Gpu::Detail::GroupsFor(h, 16), 0, 16, 16))
			{
				return false;
			}
			++totalDispatches;
			result.planes[0].texture = gpu_->outPlanes[slotIdx][0];
			gpu_->lastDispatches = static_cast<uint64_t>(totalDispatches);
			gpu_->lastLateCarryApplied = true;
			char sumBuf[128] = {};
			std::snprintf(sumBuf, sizeof(sumBuf), "H4-late-carry %d/%d, dispatches=%d",
				lco.lateStreak, kMaxLateCarryFrames, totalDispatches);
			LiveTdProductInputs lcPub = lastProductInputs_;
			lcPub.settings = lastRuntimeSettings_;
			lcPub.originalPathway = false;
			lcPub.wiredToLiveRenderer = true;
			lcPub.picturePassConnected = true;
			lcPub.lateCarried = true;
			lcPub.deltaValid = true;
			lcPub.blocksValid = true;
			lcPub.refinedFieldValid = true;
			lastProductInputs_ = lcPub;
			snapshot_ = BuildLiveTdProductSnapshot(lcPub);
			if (snapshot_.engineRequested)
				TdProducts::PublishLiveSnapshot(snapshot_.snapshot);
			if (!perPictureOnly && !effectiveCadenceRepeat && slotIdx == 0)
			{
				lastMainHistorySeq_ = seq;
				hasMainHistorySeq_ = true;
				lastMainOutPlanes_ = 1;
			}
			livePictureSummary_ = sumBuf;
			RebuildStatusString();
			return true;
		}

		// ---- Branch B: Full / Trimmed / RenderAssist / BackwardOnly TD v2 Luma + Lean Chroma GPU Pass ----
		pl_tex curCleanTex = curCleanOrCodeTex;
		bool curHasClean = hasCleanY;
		if (curCleanTex == nullptr)
			return false;

		// Resolve backward reference (seq - 1) and forward reference (seq + 1 when !backwardOnly && activeLeadE > 0).
		pl_tex prevCleanTex = nullptr;
		uint64_t prevCleanSeq = Gpu::kInvalidBandRingSeq;
		if (seq >= 1u && !perPictureOnly)
		{
			for (const LiveGpuRuntime::CodeRingSlot& s : gpu_->codeRing)
			{
				if (s.valid && s.seq == seq - 1u && s.w == w && s.h == h && s.sourceBits == cfg.sourceBits &&
				    s.isNorm16 == useNative16Y && std::fabs(s.codeScale - curInCodeScaleY) <= 1e-4)
				{
					prevCleanTex = s.codeTex;
					prevCleanSeq = s.seq;
					break;
				}
			}
			if (prevCleanTex == nullptr && !rebased && demand != nullptr && declaredHost_ != nullptr)
			{
				const Vpv::Skeleton::FrameMemo prevFm = demand->MemoFor(declaredHost_, seq - 1u);
				if (prevFm.Valid())
				{
					VpSkeleton::VariantKey vk;
					vk.plane = 1;
					const VpSkeleton::AcquireResult p13Prev = prevFm.memo->Acquire(
						VpSkeleton::kP13SourceRing, seq - 1u, VpSkeleton::AcquireForm::Gpu, vk);
					pl_tex pTex = (p13Prev.Ok() && p13Prev.gpu.Valid())
						? static_cast<pl_tex>(p13Prev.gpu.resource != nullptr ? p13Prev.gpu.resource : p13Prev.gpu.view)
						: nullptr;
					double prevCu = 0.0;
					if (pTex != nullptr && pTex->params.w == w && pTex->params.h == h &&
						ResolveP13CodeUnitForTargetBits(pTex, p13Prev, source.repr.bits, cfg.sourceBits, prevCu))
					{
						bool dummyClean = false;
						prevCleanTex = gpu_->EnsureCodeRingLuma(
							gpu, dispatch, seq - 1u, pTex, cfg.sourceBits, prevCu, nullptr, nullptr, dummyClean, totalDispatches,
							true, useNative16Y, nativeCuY);
						if (prevCleanTex != nullptr)
							prevCleanSeq = seq - 1u;
					}
				}
			}
		}

		pl_tex nextCleanTex = nullptr;
		uint64_t nextCleanSeq = Gpu::kInvalidBandRingSeq;
		if (!horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0 && !perPictureOnly)
		{
			const uint64_t fSeq = seq + 1u;
			for (const LiveGpuRuntime::CodeRingSlot& s : gpu_->codeRing)
			{
				if (s.valid && s.seq == fSeq && s.w == w && s.h == h && s.sourceBits == cfg.sourceBits &&
				    s.isNorm16 == useNative16Y && std::fabs(s.codeScale - curInCodeScaleY) <= 1e-4)
				{
					nextCleanTex = s.codeTex;
					nextCleanSeq = fSeq;
					break;
				}
			}
			if (nextCleanTex == nullptr && !rebased && demand != nullptr && declaredHost_ != nullptr)
			{
				const Vpv::Skeleton::FrameMemo nextFm = demand->MemoFor(declaredHost_, fSeq);
				if (nextFm.Valid())
				{
					VpSkeleton::VariantKey vk;
					vk.plane = 1;
					const VpSkeleton::AcquireResult p13Next = nextFm.memo->Acquire(
						VpSkeleton::kP13SourceRing, fSeq, VpSkeleton::AcquireForm::Gpu, vk);
					pl_tex nTex = (p13Next.Ok() && p13Next.gpu.Valid())
						? static_cast<pl_tex>(p13Next.gpu.resource != nullptr ? p13Next.gpu.resource : p13Next.gpu.view)
						: nullptr;
					double nextCu = 0.0;
					if (nTex != nullptr && nTex->params.w == w && nTex->params.h == h &&
						ResolveP13CodeUnitForTargetBits(nTex, p13Next, source.repr.bits, cfg.sourceBits, nextCu))
					{
						bool dummyClean = false;
						nextCleanTex = gpu_->EnsureCodeRingLuma(
							gpu, dispatch, fSeq, nTex, cfg.sourceBits, nextCu, nullptr, nullptr, dummyClean, totalDispatches,
							true, useNative16Y, nativeCuY);
						if (nextCleanTex != nullptr)
							nextCleanSeq = fSeq;
					}
				}
			}
			if (nextCleanTex != nullptr && BandRingActiveForDims(cfg, w, h) &&
				!gpu_->lumaEngine.HasWarmBandRingFrame(fSeq, nextCleanTex, cfg.sourceBits, activeAr))
			{
				if (gpu_->sparePrecomputeRuns > 0u)
					liveFarthestMissing_ = true;
				if (!horizonDecision_.allowRenderAssist && horizonDecision_.level != HorizonLevel::FullH0)
				{
					nextCleanTex = nullptr;
					nextCleanSeq = Gpu::kInvalidBandRingSeq;
				}
			}
		}

		// Protect bound codeRing sequences during ExecuteGpuCore.
		const uint64_t renderProt[3] = {
			perPictureOnly ? Gpu::kInvalidBandRingSeq : seq,
			prevCleanSeq,
			nextCleanSeq
		};
		gpu_->lumaEngine.SetProtectedBandRingSeqs(renderProt, 3u);
		gpu_->SetProtectedCodeSeqs(renderProt[0], renderProt[1], renderProt[2]);

		Gpu::GpuFrameInput gi{};
		gi.seq = perPictureOnly ? Gpu::kInvalidBandRingSeq : seq;
		gi.w = w;
		gi.h = h;
		gi.activeRect = activeAr;
		gi.receivedYTex = recYCodeTex;
		gi.cleanYTex = curHasClean ? curCleanTex : nullptr;
		gi.hasCleanSplit = curHasClean;
		gi.inputCodeScale = curInCodeScaleY;
		gi.outputCodeScale = cuY;
		gi.prevPeak.cleanTex = prevCleanTex;
		gi.prevPeak.cleanSeq = prevCleanSeq;
		gi.prevPeak.isExactCopyOfCurrent = (!perPictureOnly && activeIn.codingGrid.valid && activeIn.codingGrid.exactCopyFracPrev1 >= 0.999);
		gi.prevPeak.cameraHomography = prevCamH;
		gi.nextPeak.cleanTex = nextCleanTex;
		gi.nextPeak.cleanSeq = nextCleanSeq;
		gi.nextPeak.cameraHomography = nextCamH;
		gi.stepCameraHomography = prevCamH;
		gi.anchorFrameSpan = (carrySpan > 1) ? carrySpan : 1;
		gi.motionVecTex = gpu_->motionVecAtlasTex;
		gi.motionMetaTex = gpu_->motionMetaAtlasTex;
		gi.motionMetaFbSlotMask = fbSlotMask;
		gi.explicitFocusChangeCells = targetMasks.focusChangePtr; // Owner 12-05: explicitDefocusedCells stays nullptr!
		gi.p11FocusConfidence = targetMasks.inFocusConfPtr;
		gi.faceMask = targetMasks.facePtr;
		gi.fastObjectMaskTex = sharedFoMaskTex;
		gi.fastObjectMask = (sharedFoMaskTex != nullptr) ? nullptr : targetMasks.fastObjPtr;
		gi.hasStepPrior = !perPictureOnly && activeIn.hasStepPrior;
		gi.estimatedStepDelta = effEstimatedStepDelta;
		gi.transformIdentified8x8 = (!perPictureOnly && activeIn.codingGrid.valid &&
			activeIn.codingGrid.detectedPeriodX == 8 && activeIn.codingGrid.detectedPeriodY == 8);
		gi.isCutOrSpanInvalid = isCut;
		gi.isFlash = isFlash;
		gi.fadeKeep = fadeKeep;
		gi.isPulldownRepeat = effectiveCadenceRepeat || perPictureOnly;
		gi.cacheCurBandsInRing = !perPictureOnly;
		gi.frameRole = !perPictureOnly ? activeIn.role.role : QualityPattern::FrameRole::Unknown;
		gi.isConfirmedPeak = !perPictureOnly && activeIn.role.isConfirmedPeak;

		// F2 Inline p4 repack: write directly to gpu_->outPlanes[slotIdx][0] (eliminates outYCodeTex, tdDeltaTex, and td_stage4_repack_luma_plane!).
		Gpu::GpuFrameOutput go{};
		go.outputYTex = gpu_->outPlanes[slotIdx][0];
		go.tdDeltaTex = nullptr;
		go.readbackCellDiagnostics = false;

		const bool lumaOk = gpu_->lumaEngine.ProcessFrameGpu(gpu, dispatch, gi, go, &gpu_->arena, &standIns_);
		if (syncFallback)
			syncFallback(gpu_->arena.FrameDecision());
		if (!lumaOk || !go.succeeded)
		{
			if (syncFallback)
				syncFallback(FallbackCatalog::Engaged("product.temporal_detail",
					"Temporal detail GPU luma pass failed (" + go.lastError + ")"));
			return false;
		}
		totalDispatches += go.dispatchCount;

		// F2 Lazy H4 LateCarry arming: zero persistent LateCarry/tdDeltaTex allocation & zero snapshot dispatches on normal on-time frames!
		if (allowLateCarryByVram && !perPictureOnly && !effectiveCadenceRepeat)
		{
			if (isCut)
			{
				gpu_->lateCarry.OnCutOrReset(gpu, &standIns_);
				gpu_->ClearLazyLcSeed();
			}
			else
			{
				if (gpu_->lateCarry.HasStoredDelta() || gpu_->lateCarry.IsExpiredLatched())
					gpu_->lateCarry.OnCutOrReset(gpu, &standIns_);
				gpu_->hasLazyLcSeed = true;
				gpu_->lazyLcSeq = seq;
				gpu_->lazyLcW = w;
				gpu_->lazyLcH = h;
				gpu_->lazyLcOutCuY = cuY;
				gpu_->lazyLcInCodeScale = curInCodeScaleY;
				gpu_->lazyLcOutYTex = gpu_->outPlanes[slotIdx][0];
				gpu_->lazyLcRecYTex = recYCodeTex;
				gpu_->lazyLcCleanYTex = curCleanTex;
			}
		}
		result.planes[0].texture = gpu_->outPlanes[slotIdx][0];

		// ---- Lean GPU Chroma Picture Pass (TdV2ChromaGpuEngine reusing post-gate Luma weights/motionGate/focusMap) ----
		bool chromaApplied = false;
		if (allowChromaByVram)
		{
			// Acquire optional shared kP10cGrainSplitChroma for current chroma plane(s) at chromaStage.
			VpSkeleton::AcquireResult p10cRes0;
			VpSkeleton::AcquireResult p10cRes1;
			const GrainSplit::Gpu::Frame* p10cFrame0 = nullptr;
			const GrainSplit::Gpu::Frame* p10cFrame1 = nullptr;
			if (!perPictureOnly && curMemo.Valid() && seq != 0u && cw > 0 && ch > 0)
			{
				const uint8_t chromaStage = (rebased && declaredHost_ != nullptr &&
					VpRebase::OwnerFills::HasPublishedRebasedPlane(seq, 1, source.planes[1].texture, cw, ch, declaredHost_))
					? VpRebase::OwnerFills::RebasedStage()
					: uint8_t(0);
				const double rawChromaScale = GrainPreserve::GrainScale(1080.0 * static_cast<double>(ch) / static_cast<double>((std::max)(1, h)));
				const double chromaScale = GrainSplit::Gpu::ScaleRepresentable(rawChromaScale)
					? rawChromaScale
					: (std::max)(0.5, std::floor(rawChromaScale * 8.0 + 0.5) / 8.0);
				const int expectedChromaB = GrainSplit::Gpu::BlockFor(chromaScale);
				GrainSplit::Gpu::ActiveRect chromaGsRect;
				if (!activeAr.Empty() && (activeAr.x0 > 0 || activeAr.y0 > 0 || activeAr.x1 < w || activeAr.y1 < h))
				{
					chromaGsRect.x0 = (activeAr.x0 * cw) / w;
					chromaGsRect.y0 = (activeAr.y0 * ch) / h;
					chromaGsRect.x1 = (std::min)(cw, (activeAr.x1 * cw + w - 1) / w);
					chromaGsRect.y1 = (std::min)(ch, (activeAr.y1 * ch + h - 1) / h);
				}
				const bool floatChroma = (source.planes[1].texture->params.format != nullptr &&
					source.planes[1].texture->params.format->type == PL_FMT_FLOAT);
				if (semiPlanarUv)
				{
					const VpSkeleton::VariantKey pairKey = GrainSplit::Gpu::ChromaPairVariantFor(
						cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
					VpSkeleton::AcquireResult pairRes = curMemo.memo->Acquire(
						VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, pairKey);
					if (pairRes.Ok() && pairRes.gpu.resource != nullptr)
					{
						const GrainSplit::Gpu::ChromaPairFrame* pair = GrainSplit::Gpu::ChromaPairFrameOf(pairRes);
						const bool floatCompact = (pair != nullptr && floatChroma &&
							(pair->cb.storage == GrainSplit::Storage::Compact || pair->cr.storage == GrainSplit::Storage::Compact));
						if (!floatCompact && pair != nullptr &&
							GrainSplit::Gpu::Fits(&pair->cb, cw, ch, expectedChromaB, chromaScale, cuC, 0, seq, chromaGsRect) &&
							GrainSplit::Gpu::Fits(&pair->cr, cw, ch, expectedChromaB, chromaScale, cuC, 1, seq, chromaGsRect))
						{
							p10cRes0 = std::move(pairRes);
							p10cFrame0 = &pair->cb;
							p10cFrame1 = &pair->cr;
						}
					}
					if (p10cFrame0 == nullptr || p10cFrame1 == nullptr)
					{
						const VpSkeleton::VariantKey k0 = GrainSplit::Gpu::ChromaVariantFor(
							1, cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
						const VpSkeleton::VariantKey k1 = GrainSplit::Gpu::ChromaVariantFor(
							2, cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
						p10cRes0 = curMemo.memo->Acquire(VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, k0);
						p10cRes1 = curMemo.memo->Acquire(VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, k1);
						const GrainSplit::Gpu::Frame* c0 = GrainSplit::Gpu::FrameOf(p10cRes0);
						const GrainSplit::Gpu::Frame* c1 = GrainSplit::Gpu::FrameOf(p10cRes1);
						const bool fc = floatChroma && ((c0 && c0->storage == GrainSplit::Storage::Compact) ||
						                                (c1 && c1->storage == GrainSplit::Storage::Compact));
						if (!fc &&
							GrainSplit::Gpu::Fits(c0, cw, ch, expectedChromaB, chromaScale, cuC, 0, seq, chromaGsRect) &&
							GrainSplit::Gpu::Fits(c1, cw, ch, expectedChromaB, chromaScale, cuC, 1, seq, chromaGsRect))
						{
							p10cFrame0 = c0;
							p10cFrame1 = c1;
						}
					}
				}
				else if (source.num_planes == 3 && source.planes[2].texture != nullptr)
				{
					int dummyCrBits = cfg.sourceBits;
					double cuCr = 0.0;
					ResolveTdPlaneCodeDomain(source.planes[2].texture, source.repr.bits, dummyCrBits, cuCr);
					const bool floatCr = (source.planes[2].texture->params.format != nullptr &&
						source.planes[2].texture->params.format->type == PL_FMT_FLOAT);
					const VpSkeleton::VariantKey k0 = GrainSplit::Gpu::ChromaVariantFor(
						1, cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
					const VpSkeleton::VariantKey k1 = GrainSplit::Gpu::ChromaVariantFor(
						2, cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
					p10cRes0 = curMemo.memo->Acquire(VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, k0);
					p10cRes1 = curMemo.memo->Acquire(VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, k1);
					const GrainSplit::Gpu::Frame* c0 = GrainSplit::Gpu::FrameOf(p10cRes0);
					const GrainSplit::Gpu::Frame* c1 = GrainSplit::Gpu::FrameOf(p10cRes1);
					const bool fc = (floatChroma && c0 && c0->storage == GrainSplit::Storage::Compact) ||
					                (floatCr && c1 && c1->storage == GrainSplit::Storage::Compact);
					if (!fc && cuCr > 0.0 &&
						GrainSplit::Gpu::Fits(c0, cw, ch, expectedChromaB, chromaScale, cuC, 0, seq, chromaGsRect) &&
						GrainSplit::Gpu::Fits(c1, cw, ch, expectedChromaB, chromaScale, cuCr, 0, seq, chromaGsRect))
					{
						p10cFrame0 = c0;
						p10cFrame1 = c1;
					}
				}
			}
			const bool haveP10c = (p10cFrame0 != nullptr && p10cFrame1 != nullptr);

			const bool srcCFloat =
				(source.planes[1].texture->params.format != nullptr && source.planes[1].texture->params.format->type == PL_FMT_FLOAT) ||
				(!semiPlanarUv && source.planes[2].texture->params.format != nullptr && source.planes[2].texture->params.format->type == PL_FMT_FLOAT);
			const bool useNative16C = ShouldUseNorm16Bands(cfg) && (fmtRG16 != nullptr) && !srcCFloat;
			const pl_fmt uvCodeFmt = useNative16C ? fmtRG16 : fmtRG32;
			const double nativeCuC = useNative16C ? ResolveNativeBridgeCodeUnit(cuC, cfg.sourceBits) : 1.0;
			const double chInCodeScale = useNative16C ? (1.0 / nativeCuC) : 1.0;

			pl_tex curUvCodeTex = nullptr;
			pl_tex cleanUvCodeTex = nullptr;
			pl_tex codedDeltaTex = nullptr;
			if (Gpu::Detail::EnsureTex(gpu, gpu_->curUvCodeTex, cw, ch, uvCodeFmt, true, true, false, false) &&
				(!haveP10c || Gpu::Detail::EnsureTex(gpu, gpu_->cleanUvCodeTex, cw, ch, uvCodeFmt, true, true, false, false)) &&
				Gpu::Detail::EnsureTex(gpu, gpu_->codedDeltaTex, cw, ch, fmtRG32, true, true, false, false))
			{
				curUvCodeTex = gpu_->curUvCodeTex;
				cleanUvCodeTex = haveP10c ? gpu_->cleanUvCodeTex : nullptr;
				codedDeltaTex = gpu_->codedDeltaTex;
			}

			if (curUvCodeTex != nullptr && codedDeltaTex != nullptr)
			{
				const std::string baseChHdr = VpvGpu::DefineInt("TD_BR_CW", cw) + VpvGpu::DefineInt("TD_BR_CH", ch) +
					VpvGpu::DefineInt("TD_BR_SEMIPLANAR", semiPlanarUv ? 1 : 0);
				std::string upChHdr = baseChHdr;
				float uCuCF = static_cast<float>(cuC);
				float uStoreScaleCF = static_cast<float>(nativeCuC);
				float uInCodeScaleCF = static_cast<float>(chInCodeScale);
				float uSwapF = swapUv ? 1.0f : 0.0f;
				float uSwapP10cF = (semiPlanarUv && swapUv) ? 1.0f : 0.0f;
				pl_shader_var repVars[3] = {
					VpvGpu::Var("u_code_unit_c", &uCuCF),
					VpvGpu::Var("u_swap_uv", &uSwapF),
					VpvGpu::Var("u_in_code_scale_c", &uInCodeScaleCF)
				};
				pl_shader_var upVars[4] = {
					VpvGpu::Var("u_code_unit_c", &uCuCF),
					VpvGpu::Var("u_swap_uv", &uSwapF),
					VpvGpu::Var("u_store_scale_c", &uStoreScaleCF),
					VpvGpu::Var("u_swap_uv_p10c", &uSwapP10cF)
				};
				std::vector<pl_shader_desc> upDescs;
				if (semiPlanarUv)
				{
					upDescs.push_back(VpvGpu::Sampled("src_uv", source.planes[1].texture));
				}
				else
				{
					upDescs.push_back(VpvGpu::Sampled("src_cb", source.planes[1].texture));
					upDescs.push_back(VpvGpu::Sampled("src_cr", source.planes[2].texture));
				}
				upDescs.push_back(VpvGpu::Storage("out_uv_codes", curUvCodeTex));
				if (cleanUvCodeTex != nullptr)
				{
					upChHdr += VpvGpu::DefineInt("TD_BR_HAS_P10C", 1);
					upChHdr += GrainSplit::Gpu::ViewGlsl(p10cFrame0->storage, p10cFrame0->codeUnit);
					upChHdr += GrainSplit::Gpu::ViewGlslCr(p10cFrame1->storage, p10cFrame1->codeUnit);
					GrainSplit::Gpu::BindView(*p10cFrame0, upDescs);
					GrainSplit::Gpu::BindViewCr(*p10cFrame1, upDescs);
					upDescs.push_back(VpvGpu::Storage("out_clean_uv_codes", cleanUvCodeTex));
				}
				const bool unpackedUv = VpvGpu::PassWithParamSsboOverflow(
					gpu, dispatch, gpu_->bridgeSsboPool,
					semiPlanarUv ? "td_stage4_unpack_uv_semi" : "td_stage4_unpack_uv_planar",
					upChHdr, kShaderUnpackChromaCodesBody,
					upDescs.data(), static_cast<int>(upDescs.size()), upVars, cleanUvCodeTex != nullptr ? 4 : 3,
					Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16);

				if (unpackedUv)
				{
					++totalDispatches;
					pl_tex prevUvTex = nullptr;
					uint64_t prevUvSeq = 0;
					if (!perPictureOnly)
					{
						for (const LiveGpuRuntime::ChromaHistSlot& chs : gpu_->chromaHist)
						{
							if (chs.valid && chs.seq + 1u == seq && chs.cw == cw && chs.ch == ch &&
								chs.sourceBits == cfg.sourceBits && chs.isNorm16 == useNative16C &&
								std::fabs(chs.codeScale - chInCodeScale) <= 1e-4 && chs.uvTex != nullptr)
							{
								prevUvTex = chs.uvTex;
								prevUvSeq = chs.seq;
								break;
							}
						}
					}

					const int freshLumaK = (go.lumaActiveRefCount > 0)
						? go.lumaActiveRefCount
						: ((go.activeRefCount > 0u) ? gpu_->lumaEngine.LastLumaActiveRefCount() : 0);
					const bool hasFreshLumaExports = (freshLumaK > 0);
					RefRole lumaRoles[3] = { RefRole::PrevPeak, RefRole::NextPeak, RefRole::Carry };
					if (hasFreshLumaExports)
					{
						for (int ri = 0; ri < 3; ++ri)
						{
							const int lr = (go.lumaActiveRefCount > 0)
								? go.lumaRefRoles[ri]
								: gpu_->lumaEngine.LastLumaRefRole(ri);
							if (lr >= 0 && lr <= static_cast<int>(RefRole::Carry))
								lumaRoles[ri] = static_cast<RefRole>(lr);
						}
					}

					Gpu::ChromaGpuInput ci{};
					ci.seq = gi.seq;
					ci.lumaW = w;
					ci.lumaH = h;
					ci.deliveredFormat = delivFmt;
					ci.codedSubsampling = codedSub;
					ci.gridStatus = ChromaGridStatus::Identified;
					// Bug 4: Honor signaled non-zero / SourceRebase-shifted pl_plane::shift_x/y; preserve repr.sys siting on zero-init pl_frame!
					{
						const float sx = source.planes[1].shift_x;
						const float sy = source.planes[1].shift_y;
						if (std::isfinite(sx) && std::isfinite(sy) && (std::fabs(sx) > 1e-4f || std::fabs(sy) > 1e-4f))
						{
							SitingSpec s{};
							s.shiftX = (codedSub == ChromaSubsampling::Yuv444) ? 0.0 : static_cast<double>((std::max)(-4.0f, (std::min)(4.0f, sx)));
							s.shiftY = (codedSub == ChromaSubsampling::Yuv420) ? static_cast<double>((std::max)(-4.0f, (std::min)(4.0f, sy))) : 0.0;
							ci.siting = s;
						}
						else
						{
							ci.siting = (source.repr.sys == PL_COLOR_SYSTEM_BT_2020_NC || source.repr.sys == PL_COLOR_SYSTEM_BT_2020_C)
								? SitingSpec::TopLeftType2()
								: SitingSpec::Left();
						}
					}
					ci.matrix = MatrixSpecForColorSpace(source.repr, source.color);
					ci.activeRect = activeAr;
					ci.receivedTex = curUvCodeTex;
					ci.cleanUvTex = cleanUvCodeTex;
					ci.hasCleanSplit = (cleanUvCodeTex != nullptr);
					ci.inputCodeScale = chInCodeScale;
					ci.prevPeak.cleanUvTex = prevUvTex;
					if (prevUvTex != nullptr)
						ci.prevPeak.SetCleanSeq(prevUvSeq);
					ci.prevPeak.isExactCopyOfCurrent = gi.prevPeak.isExactCopyOfCurrent;
					if (prevCamH.valid)
					{
						ci.prevPeak.cameraHomography = prevCamH;
						ci.prevPeak.hasCameraHomography = true;
					}
					if (nextCamH.valid)
					{
						ci.nextPeak.cameraHomography = nextCamH;
						ci.nextPeak.hasCameraHomography = true;
					}
					ci.motionVecTex = gpu_->motionVecAtlasTex;
					ci.motionMetaTex = gpu_->motionMetaAtlasTex;
					ci.motionMetaFbSlotMask = fbSlotMask;
					ci.explicitFocusChangeCells = targetMasks.focusChangePtr;
					ci.p11FocusConfidence = targetMasks.inFocusConfPtr;
					ci.faceMask = targetMasks.facePtr;
					ci.fastObjectMaskTex = sharedFoMaskTex;
					ci.fastObjectMask = (sharedFoMaskTex != nullptr) ? nullptr : targetMasks.fastObjPtr;
					ci.hasStepPrior = gi.hasStepPrior;
					ci.estimatedStepDelta = gi.estimatedStepDelta;
					ci.transformIdentified8x8 = gi.transformIdentified8x8;
					ci.isCutOrSpanInvalid = isCut;
					ci.isFlash = isFlash;
					ci.fadeKeep = fadeKeep;
					ci.isPulldownRepeat = gi.isPulldownRepeat;
					ci.isAnchorFrame = gi.isConfirmedPeak;
					if (hasMultiHopCarryH)
					{
						ci.anchorCameraHomography = carryCamH;
						ci.hasAnchorMotion = true;
						ci.anchorFrameSpan = carrySpan;
					}
					ci.lumaCellWeightsTex = hasFreshLumaExports
						? ((go.lumaCellWeightsTex != nullptr) ? go.lumaCellWeightsTex : gpu_->lumaEngine.LastLumaCellWeightsTex())
						: nullptr;
					ci.lumaCellDiagCTex = hasFreshLumaExports
						? ((go.lumaCellDiagCTex != nullptr) ? go.lumaCellDiagCTex : gpu_->lumaEngine.LastLumaCellDiagCTex())
						: nullptr;
					ci.lumaMotionGateTex = hasFreshLumaExports
						? ((go.lumaMotionGateTex != nullptr) ? go.lumaMotionGateTex : gpu_->lumaEngine.LastLumaMotionGateTex())
						: nullptr;
					ci.lumaFocusMapTex = hasFreshLumaExports
						? ((go.lumaFocusMapTex != nullptr) ? go.lumaFocusMapTex : gpu_->lumaEngine.LastLumaFocusMapTex())
						: nullptr;
					ci.lumaRefRoles = hasFreshLumaExports ? lumaRoles : nullptr;
					ci.lumaActiveRefCount = freshLumaK;
					ci.frameRole = gi.frameRole;

					// F2: Skip outDelivUvTex & td_v2_chroma_apply_yuv on identity grid; repack applies codedDeltaTex inline!
					Gpu::ChromaGpuOutput co{};
					co.outCodedDeltaTex = codedDeltaTex;
					co.outDeliveredUvTex = nullptr;

					const bool chromaOk = gpu_->chromaEngine.ProcessChromaGpu(gpu, dispatch, ci, co, &gpu_->arena, &standIns_);
					if (syncFallback)
						syncFallback(gpu_->arena.FrameDecision());
					if (chromaOk && co.succeeded)
					{
						totalDispatches += co.dispatchCount;
						bool repackedUv = false;
						if (semiPlanarUv)
						{
							pl_shader_desc rpDescs[3] = {
								VpvGpu::Sampled("in_uv_codes", curUvCodeTex),
								VpvGpu::Sampled("in_coded_delta", codedDeltaTex),
								VpvGpu::Storage("out_plane_uv", gpu_->outPlanes[slotIdx][1])
							};
							repackedUv = VpvGpu::PassWithParamSsboOverflow(
								gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_repack_uv_semi", baseChHdr, kShaderRepackChromaPlanesBody,
								rpDescs, 3, repVars, 3, Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16);
						}
						else
						{
							pl_shader_desc rpDescs[4] = {
								VpvGpu::Sampled("in_uv_codes", curUvCodeTex),
								VpvGpu::Sampled("in_coded_delta", codedDeltaTex),
								VpvGpu::Storage("out_plane_cb", gpu_->outPlanes[slotIdx][1]),
								VpvGpu::Storage("out_plane_cr", gpu_->outPlanes[slotIdx][2])
							};
							repackedUv = VpvGpu::PassWithParamSsboOverflow(
								gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_repack_uv_planar", baseChHdr, kShaderRepackChromaPlanesBody,
								rpDescs, 4, repVars, 3, Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16);
						}
						if (repackedUv)
						{
							++totalDispatches;
							for (int p = 1; p < source.num_planes; ++p)
								result.planes[p].texture = gpu_->outPlanes[slotIdx][p];
							chromaApplied = true;
							if (gpu_->chromaFallbackEngaged)
							{
								gpu_->chromaFallbackEngaged = false;
								standIns_.Clear(StandInKind::GpuDispatchFailed);
								if (syncFallback)
									syncFallback(FallbackCatalog::Released("product.temporal_detail"));
							}
						}
						else
						{
							gpu_->chromaFallbackEngaged = true;
							standIns_.Engage(StandInKind::GpuDispatchFailed, "TdHostConnection chroma UV repack dispatch failed (Rule 4 visible)");
							if (syncFallback)
								syncFallback(FallbackCatalog::Engaged("product.temporal_detail", "Temporal detail GPU chroma repack failed"));
						}
					}
					else
					{
						gpu_->chromaFallbackEngaged = true;
						standIns_.Engage(StandInKind::GpuDispatchFailed, "TdHostConnection ProcessChromaGpu failed (Rule 4 visible)");
						if (syncFallback)
							syncFallback(FallbackCatalog::Engaged("product.temporal_detail", "Temporal detail GPU chroma pass failed (" + co.lastError + ")"));
					}

					// F2 O(1) UV Ring Pointer Swap (eliminates td_stage4_copy_hist_uv dispatch & DRAM copy!).
					if (!perPictureOnly && !effectiveCadenceRepeat)
					{
						LiveGpuRuntime::ChromaHistSlot& dstHist = gpu_->chromaHist[static_cast<size_t>(gpu_->chromaHistWrite)];
						pl_tex& srcHistRef = (cleanUvCodeTex != nullptr) ? gpu_->cleanUvCodeTex : gpu_->curUvCodeTex;
						std::swap(dstHist.uvTex, srcHistRef);
						dstHist.valid = (dstHist.uvTex != nullptr);
						dstHist.seq = seq;
						dstHist.cw = cw;
						dstHist.ch = ch;
						dstHist.sourceBits = cfg.sourceBits;
						dstHist.isNorm16 = useNative16C;
						dstHist.codeScale = chInCodeScale;
						gpu_->chromaHistWrite = 1 - gpu_->chromaHistWrite;
					}
				}
			}
		}

		// Update VramUsers heldBytes after persistent allocations settle.
		const VpSkeleton::VramUser vUser = LiveGpuRuntime::MakeHostVramUser(
			w, h, cw, ch, delivFmt, codedSub, cfg);
		VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserTemporalDetail, true);
		VpSkeleton::VramUsers::Instance().Declare(this, vUser, gpu_->TotalAllocatedPersistentBytes());
		gpu_->vramDeclared = true;

		if (!perPictureOnly && !effectiveCadenceRepeat && slotIdx == 0)
		{
			lastMainHistorySeq_ = seq;
			hasMainHistorySeq_ = true;
			lastMainOutPlanes_ = chromaApplied ? source.num_planes : 1;
		}

		// SEAM-25: Publish updated live engine product snapshot for downstream consumers (ReadToday).
		LiveTdProductInputs pubIn = lastProductInputs_;
		pubIn.settings = lastRuntimeSettings_;
		pubIn.originalPathway = false;
		pubIn.wiredToLiveRenderer = true;
		pubIn.picturePassConnected = true;
		pubIn.mapsValid = true;
		pubIn.deltaValid = true;
		pubIn.blocksValid = true;
		pubIn.memoryValid = gpu_->lumaEngine.HasCarry();
		pubIn.refinedFieldValid = hasPrevMotion || hasNextMotion || prevCamH.valid || nextCamH.valid;
		lastProductInputs_ = pubIn;
		snapshot_ = BuildLiveTdProductSnapshot(pubIn);
		if (snapshot_.engineRequested)
			TdProducts::PublishLiveSnapshot(snapshot_.snapshot);

		gpu_->lastDispatches = static_cast<uint64_t>(totalDispatches);
		gpu_->lastBandRingHits = go.bandRingHits;
		gpu_->lastBandRingMisses = go.bandRingMisses;
		gpu_->lastActiveRefs = go.activeRefCount;
		gpu_->lastLateCarryApplied = false;

		char sumBuf[192] = {};
		std::snprintf(sumBuf, sizeof(sumBuf), "%s, refs=%zu, chroma=%s, carry=%s, bandRing=%llu/%llu",
			HorizonShortTag(horizonDecision_.level),
			go.activeRefCount,
			chromaApplied ? "active" : (hasChromaPlanes ? (gpu_->chromaFallbackEngaged ? "failed" : "shed") : "luma-only"),
			gpu_->lumaEngine.HasCarry() ? "warm" : "cold",
			static_cast<unsigned long long>(go.bandRingHits),
			static_cast<unsigned long long>(go.bandRingMisses));
		livePictureSummary_ = sumBuf;
		RebuildStatusString();
		return true;
	}
}
