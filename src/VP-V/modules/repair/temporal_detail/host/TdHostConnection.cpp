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
#include <VP-V/core/SourceRingFeed.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/vprenderer/GrainPreserve.h>
#include <VP-V/modules/control/config/VpvTdV2Settings.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/capture/SourceRing.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternView.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/motion/estimation/FlowToField.h>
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
#include <type_traits>

namespace TdV2
{
	namespace
	{
		template <typename ReprT>
		auto ReprChromaLocationImpl(const ReprT& r, int) -> decltype((void)r.chroma_location, pl_chroma_location())
		{
			return static_cast<pl_chroma_location>(r.chroma_location);
		}

		template <typename ReprT>
		pl_chroma_location ReprChromaLocationImpl(const ReprT&, long)
		{
			return PL_CHROMA_UNKNOWN;
		}

		pl_chroma_location ReprChromaLocation(const pl_color_repr& r)
		{
			return ReprChromaLocationImpl(r, 0);
		}

		// PROD-19: SourcePlaneSet::shiftX/Y defaults to {0,0,0,0} whenever pl_frame_set_chroma_location
		// was not called, so shiftX[1]==0 && shiftY[1]==0 in SourcePlanes MUST NOT be treated as Center
		// unless an explicit chroma_location == PL_CHROMA_CENTER was recorded.
		pl_chroma_location QuerySourceRingChromaLocation(
			const void* host, uint64_t seq, const Vpv::Skeleton::FrameMemo& curMemo)
		{
			if (host == nullptr)
				return PL_CHROMA_UNKNOWN;
			if (const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> sp =
				Vpv::Capture::SourcePlanes::Find(host, seq))
			{
				const pl_chroma_location spLoc = ReprChromaLocation(sp->repr);
				if (spLoc != PL_CHROMA_UNKNOWN)
					return spLoc;
			}
			if (curMemo.Valid())
			{
				if (const std::shared_ptr<const VpSkeleton::ISourceRingFeed> feed =
					VpSkeleton::SourceRingFeeds::Find(host))
				{
					if (const auto* ring = dynamic_cast<const Vpv::Capture::SourceRing*>(feed.get()))
					{
						Vpv::Capture::SourceRing::Entry entry;
						if (ring->Find(seq, curMemo.memo->Epoch(), entry) &&
						    entry.chromaLocation > static_cast<int32_t>(PL_CHROMA_UNKNOWN) &&
						    entry.chromaLocation < static_cast<int32_t>(PL_CHROMA_COUNT))
						{
							return static_cast<pl_chroma_location>(entry.chromaLocation);
						}
					}
				}
			}
			return PL_CHROMA_UNKNOWN;
		}

		bool HasSourceRingCenterChroma(
			const void* host, uint64_t seq, const Vpv::Skeleton::FrameMemo& curMemo)
		{
			return QuerySourceRingChromaLocation(host, seq, curMemo) == PL_CHROMA_CENTER;
		}
	}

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
			if (retiredGpu_->ownerGpu == nullptr || retiredGpu_->ownerGpu == gpu)
			{
				const bool keepVram = (gpu_ && gpu_->vramDeclared);
				retiredGpu_->ReleaseAll(gpu, keepVram ? nullptr : this);
				retiredGpu_.reset();
			}
		}
		if (!active_.load(std::memory_order_relaxed) || mode_ == Mode::Off)
			return;
		if (discontinuity)
			lastSourceHz_ = kDefaultSourceHz;
		if (gpu == nullptr || dispatch == nullptr)
			return;
		if (renderImage.num_planes <= 0 || renderImage.planes[0].texture == nullptr)
			return;

		if (!gpu_)
			gpu_.reset(new LiveGpuRuntime());
		if (!gpu_->EnsureDeviceMatch(gpu, this))
		{
			ReleaseGpu(gpu);
			if (!gpu_)
				gpu_.reset(new LiveGpuRuntime());
			if (!gpu_->EnsureDeviceMatch(gpu, this))
				return;
		}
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
			lastSourceHz_ = kDefaultSourceHz;
			hasMainHistorySeq_ = false;
			lastMainHistorySeq_ = 0;
			lastMainOutPlanes_ = 0;
		}

		const pl_tex lumaTex = renderImage.planes[0].texture;
		const int w = lumaTex->params.w;
		const int h = lumaTex->params.h;
		if (w <= 0 || h <= 0)
		{
			lastSourceHz_ = kDefaultSourceHz;
			return;
		}
		int resolvedBits = 10;
		double stage0CuY = 0.0;
		ResolveTdPlaneCodeDomain(lumaTex, renderImage.repr.bits, resolvedBits, stage0CuY);

		Vpv::Skeleton::IExternalDemand* demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand();
		const uint8_t fullTier = DeclaredFullTierForMode();
		const TdTier effectiveTier = ResolveEffectiveOverloadTier(demand, fullTier);

		if (discontinuity)
			lastSourceHz_ = kDefaultSourceHz;
		if (std::isfinite(sourceRateHz) && sourceRateHz > 0.0)
			lastSourceHz_ = sourceRateHz;
		else
			lastSourceHz_ = kDefaultSourceHz;
		Config cfg = lastConfig_;
		cfg.sourceBits = resolvedBits;
		cfg.sourceHz = lastSourceHz_;
		(void)ApplyTierToConfig(cfg, effectiveTier, &standIns_);
		gpu_->lumaEngine.SetConfig(cfg);
		gpu_->chromaEngine.SetConfig(cfg);

		const uint64_t renderKey = ResolveActiveRenderKey();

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
		const bool stage0YFloat = (lumaTex->params.format != nullptr && lumaTex->params.format->type == PL_FMT_FLOAT);
		const bool stage0CFloat = (cw > 0 && ch > 0 && renderImage.planes[1].texture != nullptr &&
			renderImage.planes[1].texture->params.format != nullptr &&
			renderImage.planes[1].texture->params.format->type == PL_FMT_FLOAT);
		const bool effYIsFloat = gpu_->hasObservedEntranceFmt ? gpu_->lastYIsFloat : stage0YFloat;
		const bool effCIsFloat = gpu_->hasObservedEntranceFmt ? gpu_->lastCIsFloat : stage0CFloat;
		const uint64_t effYOutBpp = gpu_->hasObservedEntranceFmt ? gpu_->lastYOutBpp : 0u;
		const uint64_t effCOutBpp = gpu_->hasObservedEntranceFmt ? gpu_->lastCOutBpp : 0u;
		uint64_t lumaEst = 0, chromaEst = 0, lcEst = 0;
		const VpSkeleton::VramUser vUser = LiveGpuRuntime::MakeHostVramUser(
			effW, effH, effCW, effCH, delivFmt, codedSub, cfg, &lumaEst, &chromaEst, &lcEst,
			effYIsFloat, effCIsFloat, effYOutBpp, effCOutBpp);
		VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserTemporalDetail, true);
		VpSkeleton::VramUsers::Instance().Declare(this, vUser, gpu_->TotalAllocatedPersistentBytes());
		gpu_->vramDeclared = true;

		const bool tdUserShed = VpSkeleton::VramUsers::Instance().IsShed(VpSkeleton::kUserTemporalDetail);
		const bool arenaExtraShed = !tdUserShed && VpSkeleton::VramUsers::Instance().IsShed(VpSkeleton::kUserScratchArenaExtra);
		if (tdUserShed || arenaExtraShed)
		{
			vramShedFallbackEngaged_ = true;
			uint64_t keepArenaDemand = 0u;
			if (arenaExtraShed)
			{
				const uint64_t liveArenaDemand = LiveGpuRuntime::EstimateArenaDemandBytes(
					gpu, effW, effH, effCW, effCH, delivFmt, codedSub, cfg);
				keepArenaDemand = liveArenaDemand > 0u
					? liveArenaDemand
					: (gpu_->arena.ReservedBytes() > 0u ? gpu_->arena.ReservedBytes() : gpu_->lastArenaDemandBytes);
			}
			gpu_->ReleaseGpuTextures(gpu, this);
			if (arenaExtraShed && keepArenaDemand > 0u)
				gpu_->DeclareScratchArenaExtraHeld(this, keepArenaDemand, 0u);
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
			SyncProductFallback(syncFallback);
			return;
		}
		if (vramShedFallbackEngaged_)
		{
			vramShedFallbackEngaged_ = false;
			SyncProductFallback(syncFallback);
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
			gpu_->ReleaseLateCarryGpu(gpu);

		if (!boolRebaseOnly)
		{
			if (!gpu_->EnsureArenaReserved(gpu, w, h, allowChromaArm ? cw : 0, allowChromaArm ? ch : 0, delivFmt, codedSub, cfg, this, omitChromaArenaForTest_))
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
		// Only count a shortfall once a real post-present slot budget has been measured (snapMeasured && snapBudgetMs > 0),
		// sliceWork has been measured at least once (so an unmeasured Slice deferred behind earlier work on startup is not
		// misread as a budget overrun), AND either zero frames fit in the slot or the nearest scheduled future frame stayed cold.
		if (gpu_->sliceWork.HasWork())
		{
			if (snapMeasured && snapBudgetMs > 0.0 && gpu_->sliceWork.Cost().PredictMs() > 0.0)
			{
				bool nearestCold = (gpu_->sliceWork.RowsDone() == 0u);
				if (!nearestCold && gpu_->lastScheduledColdCount > 0u)
				{
					const uint64_t nearSeq = gpu_->lastScheduledColdSeqs[0];
					const bool bandRingActiveNow = BandRingActiveForDims(cfg, w, h);
					bool nearWarm = false;
					for (const LiveGpuRuntime::CodeRingSlot& s : gpu_->codeRing)
					{
						if (s.valid && s.seq == nearSeq && s.w == w && s.h == h &&
							s.sourceBits == cfg.sourceBits && s.codeTex != nullptr)
						{
							nearWarm = !bandRingActiveNow ||
								gpu_->lumaEngine.HasWarmBandRingFrame(nearSeq, s.codeTex, cfg.sourceBits, s.active, s.codeScale, true);
							break;
						}
					}
					nearestCold = !nearWarm;
				}
				if (nearestCold)
					liveSpareShortfall_ = true;
			}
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
				// leaving kBandRingSlots - 2 == 4 free slots for future precompute with zero self-eviction!
				const uint64_t prevProt = baseSeq >= 1u ? (baseSeq - 1u) : Gpu::kInvalidBandRingSeq;
				rt->SetProtectedCodeSeqs(baseSeq, prevProt);
				const uint64_t prot[2] = { baseSeq, prevProt };
				rt->lumaEngine.SetProtectedBandRingSeqs(prot, prevProt != Gpu::kInvalidBandRingSeq ? 2u : 1u);
				const pl_bit_encoding stage0BitsEnc = renderImage.repr.bits;
				const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16);
				const pl_fmt stage0YFmt = (renderImage.planes[0].texture != nullptr)
					? renderImage.planes[0].texture->params.format
					: nullptr;
				const bool stage0OutFloat = rt->hasObservedEntranceFmt
					? rt->lastYIsFloat
					: (stage0YFmt != nullptr && stage0YFmt->type == PL_FMT_FLOAT);
				const bool wantNorm16Slice = ShouldUseNorm16Bands(cfg) && (fmtR16 != nullptr) && !stage0OutFloat;
				const double wantSliceCodeScale = wantNorm16Slice ? TdV2::Native16BridgeCodeScale(cfg.sourceBits) : 1.0;

				// AfterPresent(baseSeq) runs AFTER baseSeq has rendered and presented. The next render frame is
				// baseSeq + 1, whose cur is unpacked at Entrance (with P10 clean when active) and whose nextPeak is
				// baseSeq + 2. Warm future nextPeak frames baseSeq + 2 .. baseSeq + maxFuture (never wasting a slot
				// on baseSeq + 1 which Entrance immediately overwrites as cur).
				const int maxFuture = (std::min)(activeLead, (std::max)(0, Gpu::TdV2GpuEngine::kBandRingSlots - 2));
				const bool bandRingActive = BandRingActiveForDims(cfg, w, h);
				std::array<uint64_t, LiveGpuRuntime::kCodeRingSlots> coldSeqs{};
				uint32_t coldCount = 0u;
				std::string admitSkipWhy;
				for (int fi = 1; fi < maxFuture; ++fi)
				{
					const uint64_t fSeq = baseSeq + 1u + static_cast<uint64_t>(fi);
					const Vpv::Skeleton::FrameMemo fmCheck = demand->MemoFor(hostKey, fSeq);
					if (!fmCheck.Valid())
					{
						if (fi == 1)
							admitSkipWhy = "no-memo";
						break;
					}
					VpSkeleton::AcquireCause admitCause = VpSkeleton::AcquireCause::None;
					if (!fmCheck.memo->CheckAheadAdmitted(VpSkeleton::kP13SourceRing, fSeq, admitCause))
					{
						if (fi == 1)
							admitSkipWhy = std::string("admit:") + VpSkeleton::Token(admitCause);
						break;
					}
					bool alreadyWarm = false;
					for (const LiveGpuRuntime::CodeRingSlot& s : rt->codeRing)
					{
						if (s.valid && s.seq == fSeq && s.w == w && s.h == h &&
							s.sourceBits == cfg.sourceBits && s.active == fullAr &&
							s.isNorm16 == wantNorm16Slice &&
							std::fabs(s.codeScale - wantSliceCodeScale) <= 1e-4 &&
							s.codeTex != nullptr)
						{
							alreadyWarm = !bandRingActive ||
								rt->lumaEngine.HasWarmBandRingFrame(fSeq, s.codeTex, cfg.sourceBits, fullAr, s.codeScale, true);
							break;
						}
					}
					if (!alreadyWarm && coldCount < static_cast<uint32_t>(coldSeqs.size()))
						coldSeqs[coldCount++] = fSeq;
				}
				rt->RotateScheduledColdSeqs();
				for (uint32_t ci = 0u; ci < coldCount; ++ci)
					rt->lastScheduledColdSeqs[ci] = coldSeqs[ci];
				rt->lastScheduledColdCount = coldCount;
				if (coldCount > 0u)
				{
					if (rt->lastSliceDiag.empty())
						rt->lastSliceDiag = "armed:" + std::to_string(coldCount);
					rt->sliceWork.BeginFrameWork(coldCount,
						[rt, gpu, dispatch, demand, hostKey, coldSeqs, w, h, fullAr, cfg, renderKey, stage0BitsEnc, wantNorm16Slice](uint32_t startRow, uint32_t rowCount) -> double
						{
							const auto t0 = std::chrono::steady_clock::now();
							rt->arena.BeginFrame();
							rt->bridgeSsboPool.BeginRenderFrame(renderKey);
							rt->lumaEngine.BeginRenderFrame(renderKey);
							uint32_t warmed = 0u;
							std::string firstSkip;
							for (uint32_t idx = 0; idx < rowCount; ++idx)
							{
								const uint64_t fSeq = coldSeqs[startRow + idx];
								const Vpv::Skeleton::FrameMemo fm = demand->MemoFor(hostKey, fSeq);
								if (!fm.Valid())
								{
									if (firstSkip.empty()) firstSkip = "no-memo";
									continue;
								}
								VpSkeleton::VariantKey vk; // default plane 0 = first plane (luma of YUV source), matching SkeletonModule/EdgeMapFill/VectorEngine
								const VpSkeleton::AcquireResult p13 = fm.memo->Acquire(
									VpSkeleton::kP13SourceRing, fSeq, VpSkeleton::AcquireForm::Gpu, vk);
								pl_tex p13Tex = (p13.Ok() && p13.gpu.Valid())
									? static_cast<pl_tex>(p13.gpu.resource != nullptr ? p13.gpu.resource : p13.gpu.view)
									: nullptr;
								if (p13Tex == nullptr || p13Tex->params.w != w || p13Tex->params.h != h)
								{
									if (firstSkip.empty())
									{
										if (!p13.Ok())
										{
											const std::string lc = fm.memo->LastCause(VpSkeleton::kP13SourceRing);
											firstSkip = "p13:" + (lc.empty() ? std::string(VpSkeleton::Token(p13.cause)) : lc);
										}
										else
											firstSkip = (p13Tex == nullptr) ? "p13:null" : "p13:dim";
									}
									continue;
								}
								const int fBits = cfg.sourceBits;
								double cu = 0.0;
								if (!ResolveP13CodeUnitForTargetBits(p13Tex, p13, stage0BitsEnc, fBits, cu))
								{
									if (firstSkip.empty()) firstSkip = "cu";
									continue;
								}

								bool hasClean = false;
								int unpackDisp = 0;
								const bool fNorm16 = wantNorm16Slice &&
									(p13Tex->params.format != nullptr && p13Tex->params.format->type != PL_FMT_FLOAT);
								const double fNativeCu = fNorm16 ? ResolveNativeBridgeCodeUnit(cu, fBits) : 1.0;
								const double fInCodeScale = fNorm16 ? TdV2::Native16BridgeCodeScale(fBits) : 1.0;
								pl_frame fCropFrame{};
								const Vpv::Capture::SourcePlaneSet* fFacts = Vpv::Capture::SourcePlanes::FactsOf(p13);
								if (fFacts != nullptr)
									fCropFrame.crop = fFacts->crop;
								const ActiveRect fAr = (fFacts != nullptr) ? ActiveRectFromFrame(fCropFrame, w, h) : fullAr;
								if (!(fAr == fullAr))
								{
									if (firstSkip.empty()) firstSkip = "crop";
									continue;
								}
								pl_tex codeTex = rt->EnsureCodeRingLuma(
									gpu, dispatch, fSeq, p13Tex, fBits, cu, nullptr, nullptr, hasClean, unpackDisp,
									true, fNorm16, fNativeCu, fAr);
								if (codeTex == nullptr)
								{
									if (firstSkip.empty()) firstSkip = "code-ring";
									continue;
								}
								if (BandRingActiveForDims(cfg, w, h))
								{
									if (rt->lumaEngine.HasWarmBandRingFrame(fSeq, codeTex, fBits, fullAr, fInCodeScale, true))
									{
										++warmed;
									}
									else if (rt->lumaEngine.PrecomputeBandRingFrame(
										gpu, dispatch, fSeq, codeTex, fullAr, fBits, &rt->arena, fInCodeScale))
									{
										++rt->sparePrecomputeRuns;
										++warmed;
									}
									else if (firstSkip.empty())
									{
										firstSkip = "precompute-fail";
									}
								}
								else
								{
									++warmed;
								}
							}
							if (warmed == 0u && rowCount > 0u)
							{
								rt->lastSliceDiag = firstSkip.empty() ? "skip" : firstSkip;
								return -1.0;
							}
							rt->lastSliceDiag = "warmed:" + std::to_string(warmed);
							const auto t1 = std::chrono::steady_clock::now();
							return std::chrono::duration<double, std::milli>(t1 - t0).count();
						});
				}
				else
				{
					rt->lastSliceDiag = !admitSkipWhy.empty() ? admitSkipWhy : (maxFuture <= 1 ? "lead<=1" : "already-warm");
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
				const ActiveRect shActiveAr = ActiveRectFromFrame(renderImage, w, h);
				pl_tex curCodeTex = gpu_->EnsureCodeRingLuma(
					gpu, dispatch, input_.seq, lumaTex, cfg.sourceBits, cu, nullptr, nullptr, hasClean, bridgeDisp,
					true, shNorm16, shNativeCu, shActiveAr);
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
					gi.inputCodeScale = shNorm16 ? TdV2::Native16BridgeCodeScale(cfg.sourceBits) : 1.0;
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
#include "TdHostPassSetup.inl"
#include "TdHostPassLuma.inl"
#include "TdHostPassChroma.inl"
	}
}
