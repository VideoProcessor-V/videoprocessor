// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Included once inside TdHostConnection::ApplyEntrancePicturePass (single TU).

		result = source;
		// Strict Original / Off / Shadow / Passthrough isolation: ZERO pixel modification!
		if (!active_.load(std::memory_order_relaxed) || mode_ != Mode::On ||
			horizonDecision_.passthroughZero || gpu == nullptr || dispatch == nullptr)
		{
			if (gpu_ && outSlot == 0 && !perPictureOnly)
			{
				gpu_->lastLateCarryApplied = false;
				gpu_->lastDispatches = 0;
				gpu_->lastActiveRefs = 0;
			}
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
			const int copyPlanes = isDolbyVision ? 1 : (std::min)(source.num_planes, 3);
			bool anyNeedsCopy = false;
			for (int p = 0; p < copyPlanes; ++p)
			{
				const pl_tex sp = source.planes[p].texture;
				if (sp != nullptr && !sp->params.blit_src)
				{
					anyNeedsCopy = true;
					break;
				}
			}
			if (!anyNeedsCopy)
				return true;
			if (gpu != nullptr && retiredGpu_)
			{
				if (retiredGpu_->ownerGpu == nullptr || retiredGpu_->ownerGpu == gpu)
				{
					const bool keepVram = (gpu_ && gpu_->vramDeclared);
					retiredGpu_->ReleaseAll(gpu, keepVram ? nullptr : this);
					retiredGpu_.reset();
				}
			}
			if (!gpu_)
				gpu_.reset(new LiveGpuRuntime());
			if (!gpu_->EnsureDeviceMatch(gpu, this))
			{
				ReleaseGpu(gpu);
				if (!gpu_)
					gpu_.reset(new LiveGpuRuntime());
				if (!gpu_->EnsureDeviceMatch(gpu, this))
					return false;
			}
			const int slotIdx = (std::max)(0, (std::min)(2, outSlot));
			gpu_->bridgeSsboPool.BeginRenderFrame(ResolveActiveRenderKey());
			pl_tex copiedPlanes[3] = { nullptr, nullptr, nullptr };
			bool anyPlaneCopied = false;
			for (int p = 0; p < copyPlanes; ++p)
			{
				const pl_tex sp = source.planes[p].texture;
				if (sp == nullptr || sp->params.blit_src)
					continue;
				const int pw = sp->params.w;
				const int ph = sp->params.h;
				if (!sp->params.sampleable || pw <= 0 || ph <= 0)
					return false;
				pl_fmt outFmtP = VpvGpu::StorableLike(gpu, sp->params.format);
				if (!outFmtP || !Gpu::Detail::EnsureTex(gpu, gpu_->outPlanes[slotIdx][p], pw, ph, outFmtP, true, true, false, false, false, true))
					return false;
				const std::string cHdr = VpvGpu::DefineInt("TD_BR_W", pw) + VpvGpu::DefineInt("TD_BR_H", ph);
				pl_shader_desc cDescs[2] = {
					VpvGpu::Sampled("in_plane", sp),
					VpvGpu::Storage("out_plane", gpu_->outPlanes[slotIdx][p])
				};
				if (!VpvGpu::PassWithParamSsboOverflow(
					gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_copy_plane", cHdr, kShaderCopyPlaneBody,
					cDescs, 2, nullptr, 0, Gpu::Detail::GroupsFor(pw, 16), Gpu::Detail::GroupsFor(ph, 16), 0, 16, 16))
				{
					return false;
				}
				copiedPlanes[p] = gpu_->outPlanes[slotIdx][p];
				anyPlaneCopied = true;
			}
			if (anyPlaneCopied)
			{
				for (int p = 0; p < copyPlanes; ++p)
				{
					if (copiedPlanes[p] != nullptr)
						result.planes[p].texture = copiedPlanes[p];
				}
				AnchorOutputFrameBitEncoding(source.planes[0].texture, result.repr.bits);
			}
			if (slotIdx == 0)
			{
				hasMainHistorySeq_ = false;
				lastMainHistorySeq_ = 0;
				lastMainOutPlanes_ = 0;
				gpu_->ClearLazyLcSeed();
			}
			return true;
		}

		if (gpu != nullptr && retiredGpu_)
		{
			if (retiredGpu_->ownerGpu == nullptr || retiredGpu_->ownerGpu == gpu)
			{
				const bool keepVram = (gpu_ && gpu_->vramDeclared);
				retiredGpu_->ReleaseAll(gpu, keepVram ? nullptr : this);
				retiredGpu_.reset();
			}
		}
		if (!gpu_)
			gpu_.reset(new LiveGpuRuntime());
		if (!gpu_->EnsureDeviceMatch(gpu, this))
		{
			ReleaseGpu(gpu);
			if (!gpu_)
				gpu_.reset(new LiveGpuRuntime());
			if (!gpu_->EnsureDeviceMatch(gpu, this))
				return false;
		}

		const pl_tex srcY = source.planes[0].texture;
		const int w = srcY->params.w;
		const int h = srcY->params.h;
		if (w <= 0 || h <= 0)
			return false;

		const int slotIdx = (std::max)(0, (std::min)(2, outSlot));
		const bool isMainFrameA = (outSlot == 0 && seq == input_.seq);
		StandInRegistry localBStandIns;
		StandInRegistry* passStandIns = isMainFrameA ? &standIns_ : &localBStandIns;

		Vpv::Skeleton::IExternalDemand* demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand();
		const uint8_t fullTier = DeclaredFullTierForMode();
		const TdTier effectiveTier = ResolveEffectiveOverloadTier(demand, fullTier);

		int resolvedBits = 10;
		double cuY = 0.0;
		ResolveTdPlaneCodeDomain(srcY, source.repr.bits, resolvedBits, cuY);
		Config cfg = lastConfig_;
		cfg.sourceBits = resolvedBits;
		cfg.sourceHz = lastSourceHz_;
		const TierSpec tierSpec = ApplyTierToConfig(cfg, effectiveTier, passStandIns);
		gpu_->lumaEngine.SetConfig(cfg);
		gpu_->chromaEngine.SetConfig(cfg);
		if (effectiveTier == TdTier::OffBudget || !tierSpec.tdActive)
		{
			if (isMainFrameA && standIns_.IsActive(StandInKind::GpuScratchShortage))
			{
				standIns_.Clear(StandInKind::GpuScratchShortage);
				if (syncFallback)
					syncFallback(FallbackCatalog::Released("scratch_arena"));
			}
			if (isMainFrameA)
			{
				gpu_->lastDispatches = 0;
				gpu_->lastActiveRefs = 0;
				gpu_->lastLateCarryApplied = false;
				char offBuf[96] = {};
				std::snprintf(offBuf, sizeof(offBuf), "%s, tier=%s (passthrough)",
					HorizonShortTag(horizonDecision_.level), TdTierName(effectiveTier));
				livePictureSummary_ = offBuf;
				RebuildStatusString();
			}
			return false;
		}
		if (!(cuY > 0.0))
			return false;

		bool hasChromaPlanes = !isDolbyVision &&
			((source.num_planes == 2 && source.planes[1].texture != nullptr &&
			  source.planes[1].texture->params.sampleable &&
			  source.planes[1].texture->params.w > 0 && source.planes[1].texture->params.h > 0 &&
			  source.planes[1].texture->params.format != nullptr && source.planes[1].texture->params.format->num_components >= 2) ||
			 (source.num_planes == 3 && source.planes[1].texture != nullptr && source.planes[2].texture != nullptr &&
			  source.planes[1].texture->params.sampleable && source.planes[2].texture->params.sampleable &&
			  source.planes[1].texture->params.w > 0 && source.planes[1].texture->params.h > 0 &&
			  source.planes[2].texture->params.w > 0 && source.planes[2].texture->params.h > 0 &&
			  source.planes[1].texture->params.format != nullptr && source.planes[1].texture->params.format->num_components == 1 &&
			  source.planes[2].texture->params.format != nullptr && source.planes[2].texture->params.format->num_components == 1));
		bool semiPlanarUv = (source.num_planes == 2 && hasChromaPlanes);
		int cw = hasChromaPlanes ? source.planes[1].texture->params.w : 0;
		int ch = hasChromaPlanes ? source.planes[1].texture->params.h : 0;
		bool planarYvu = false;
		int dummyChromaBits = cfg.sourceBits;
		double cuC = 0.0;
		if (hasChromaPlanes && semiPlanarUv)
			ResolveTdPlaneCodeDomain(source.planes[1].texture, source.repr.bits, dummyChromaBits, cuC);
		if (hasChromaPlanes && !semiPlanarUv)
		{
			const int comp1 = source.planes[1].components;
			const int comp2 = source.planes[2].components;
			const int m1 = source.planes[1].component_mapping[0];
			const int m2 = source.planes[2].component_mapping[0];
			const bool zeroInitPlanarMap = (comp1 == 0 && comp2 == 0 && m1 == 0 && m2 == 0);
			const bool planarYvuCand = (comp1 <= 1 && comp2 <= 1 && m1 == PL_CHANNEL_CR && m2 == PL_CHANNEL_CB);
			const bool validPlanarMap = planarYvuCand || zeroInitPlanarMap ||
				(comp1 <= 1 && comp2 <= 1 &&
				 ((m1 == PL_CHANNEL_CB && m2 == PL_CHANNEL_CR) ||
				  (m1 == PL_CHANNEL_NONE && m2 == PL_CHANNEL_NONE)));
			const int candCbIdx = planarYvuCand ? 2 : 1;
			const int candCrIdx = planarYvuCand ? 1 : 2;
			const pl_tex texCb = source.planes[candCbIdx].texture;
			const pl_tex texCr = source.planes[candCrIdx].texture;
			int bitsCb = cfg.sourceBits;
			int bitsCr = cfg.sourceBits;
			double cuCb = 0.0;
			double cuCr = 0.0;
			ResolveTdPlaneCodeDomain(texCb, source.repr.bits, bitsCb, cuCb);
			ResolveTdPlaneCodeDomain(texCr, source.repr.bits, bitsCr, cuCr);
			const float sx1 = source.planes[1].shift_x;
			const float sy1 = source.planes[1].shift_y;
			const float sx2 = source.planes[2].shift_x;
			const float sy2 = source.planes[2].shift_y;
			const bool shiftMatchX = (!std::isfinite(sx1) && !std::isfinite(sx2)) ||
				(std::isfinite(sx1) && std::isfinite(sx2) && std::fabs(sx1 - sx2) <= 1e-4f);
			const bool shiftMatchY = (!std::isfinite(sy1) && !std::isfinite(sy2)) ||
				(std::isfinite(sy1) && std::isfinite(sy2) && std::fabs(sy1 - sy2) <= 1e-4f);
			if (cw <= 0 || ch <= 0 || source.planes[2].texture->params.w != cw || source.planes[2].texture->params.h != ch ||
				bitsCr != bitsCb || !(cuCb > 0.0) || !(cuCr > 0.0) || std::fabs(cuCr - cuCb) > 1e-12 ||
				!shiftMatchX || !shiftMatchY || !validPlanarMap)
			{
				hasChromaPlanes = false;
				cw = 0;
				ch = 0;
				cuC = 0.0;
			}
			else
			{
				planarYvu = planarYvuCand;
				dummyChromaBits = bitsCb;
				cuC = cuCb;
			}
		}
		semiPlanarUv = (source.num_planes == 2 && hasChromaPlanes);
		const int cbPlaneIdx = planarYvu ? 2 : 1;
		const int crPlaneIdx = planarYvu ? 1 : 2;
		const bool swapUv = semiPlanarUv && (source.planes[1].component_mapping[0] == PL_CHANNEL_CR);

		const ChromaSubsampling codedSub = (cw > 0 && cw < w)
			? ((ch > 0 && ch < h) ? ChromaSubsampling::Yuv420 : ChromaSubsampling::Yuv422)
			: ChromaSubsampling::Yuv444;
		const DeliveredChromaFormat delivFmt = (codedSub == ChromaSubsampling::Yuv420)
			? DeliveredChromaFormat::Yuv420
			: ((codedSub == ChromaSubsampling::Yuv422) ? DeliveredChromaFormat::Yuv422 : DeliveredChromaFormat::Yuv444);

		const bool curYIsFloat = (srcY->params.format != nullptr && srcY->params.format->type == PL_FMT_FLOAT);
		const bool curCIsFloat = hasChromaPlanes && (
			(source.planes[1].texture->params.format != nullptr && source.planes[1].texture->params.format->type == PL_FMT_FLOAT) ||
			(!semiPlanarUv && source.planes[2].texture->params.format != nullptr && source.planes[2].texture->params.format->type == PL_FMT_FLOAT));
		gpu_->lastYIsFloat = curYIsFloat;
		gpu_->lastCIsFloat = curCIsFloat;
		gpu_->hasObservedEntranceFmt = true;

		uint64_t lumaEst = 0, chromaEst = 0, lcEst = 0;
		const VpSkeleton::VramUser vUserCheck = LiveGpuRuntime::MakeHostVramUser(
			w, h, cw, ch, delivFmt, codedSub, cfg, &lumaEst, &chromaEst, &lcEst,
			curYIsFloat, curCIsFloat, gpu_->lastYOutBpp, gpu_->lastCOutBpp);
		const bool tdUserShed = VpSkeleton::VramUsers::Instance().IsShed(VpSkeleton::kUserTemporalDetail);
		const bool arenaExtraShed = !tdUserShed && VpSkeleton::VramUsers::Instance().IsShed(VpSkeleton::kUserScratchArenaExtra);
		if (tdUserShed || arenaExtraShed)
		{
			vramShedFallbackEngaged_ = true;
			uint64_t keepArenaDemand = 0u;
			if (arenaExtraShed)
			{
				const uint64_t liveArenaDemand = LiveGpuRuntime::EstimateArenaDemandBytes(
					gpu, w, h, cw, ch, delivFmt, codedSub, cfg);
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
			if (gpu_->vramDeclared)
				VpSkeleton::VramUsers::Instance().Declare(this, vUserCheck, 0u);
			if (standIns_.IsActive(StandInKind::GpuScratchShortage))
			{
				standIns_.Clear(StandInKind::GpuScratchShortage);
				if (syncFallback)
					syncFallback(FallbackCatalog::Released("scratch_arena"));
			}
			SyncProductFallback(syncFallback);
			return false;
		}
		if (vramShedFallbackEngaged_)
		{
			vramShedFallbackEngaged_ = false;
			SyncProductFallback(syncFallback);
		}
		VpSkeleton::UserGrant vGrant{};
		const bool haveGrant = VpSkeleton::VramUsers::Instance().FindGrant(VpSkeleton::kUserTemporalDetail, vGrant);
		const bool allowChromaByVram = tierSpec.enableChroma && hasChromaPlanes && (cuC > 0.0) &&
			(!haveGrant || (!vGrant.shed && (!vGrant.reduced || vGrant.bytes >= lumaEst + chromaEst)));
		const bool allowLateCarryByVram = !haveGrant ||
			(!vGrant.shed && (!vGrant.reduced || vGrant.bytes >= lumaEst + chromaEst + lcEst));
		if (!allowChromaByVram)
		{
			gpu_->ReleaseChromaGpu(gpu);
			if (gpu_->chromaFallbackEngaged)
			{
				gpu_->chromaFallbackEngaged = false;
				gpu_->chromaFallbackReason.clear();
				passStandIns->Clear(StandInKind::GpuDispatchFailed);
				SyncProductFallback(syncFallback);
			}
		}
		if (!allowLateCarryByVram)
		{
			gpu_->ReleaseLateCarryGpu(gpu);
		}

		if (!gpu_->EnsureArenaReserved(gpu, w, h, allowChromaByVram ? cw : 0, allowChromaByVram ? ch : 0, delivFmt, codedSub, cfg, this, omitChromaArenaForTest_))
		{
			passStandIns->Engage(StandInKind::GpuScratchShortage, "ScratchArena reservation failed in Entrance");
			if (syncFallback)
				syncFallback(FallbackCatalog::Engaged("scratch_arena", "Temporal detail ScratchArena reservation failed"));
			if (isMainFrameA)
				RebuildStatusString();
			return false;
		}
		passStandIns->Clear(StandInKind::GpuScratchShortage);
		gpu_->arena.BeginFrame();
		if (syncFallback)
			syncFallback(gpu_->arena.FrameDecision());

		// Allocate persistent stage output textures matching source plane formats (StorableLike, preserving num_planes 1:1!).
		pl_fmt outFmtY = VpvGpu::StorableLike(gpu, srcY->params.format);
		const pl_tex prevOutYTex = gpu_->outPlanes[slotIdx][0];
		if (!outFmtY || !Gpu::Detail::EnsureTex(gpu, gpu_->outPlanes[slotIdx][0], w, h, outFmtY, true, true, false, false, false, true))
			return false;
		if (slotIdx == 0 && prevOutYTex != gpu_->outPlanes[slotIdx][0])
			gpu_->ClearLazyLcSeed();
		{
			const uint64_t pxY = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
			gpu_->lastYOutBpp = (pxY > 0u) ? (VpSkeleton::TexBytesOf(gpu_->outPlanes[slotIdx][0]) / pxY) : 0u;
		}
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
			const uint64_t cpx = static_cast<uint64_t>(cw) * static_cast<uint64_t>(ch);
			const uint64_t cOutBytes = VpSkeleton::TexBytesOf(gpu_->outPlanes[slotIdx][1]) +
				((!semiPlanarUv && source.num_planes == 3) ? VpSkeleton::TexBytesOf(gpu_->outPlanes[slotIdx][2]) : 0u);
			gpu_->lastCOutBpp = (cpx > 0u) ? (cOutBytes / cpx) : 0u;
		}

		const uint64_t renderKey = ResolveActiveRenderKey();
		gpu_->arena.BeginFrame();
		gpu_->bridgeSsboPool.BeginRenderFrame(renderKey);
		gpu_->lumaEngine.BeginRenderFrame(renderKey);
		gpu_->chromaEngine.BeginRenderFrame(renderKey);
		int totalDispatches = 0;

		const void* effHost = EffectiveHostKey();
		const ActiveRect activeAr = ActiveRectFromFrame(source, w, h);
		Vpv::Skeleton::FrameMemo curMemo = (demand != nullptr && effHost != nullptr)
			? demand->MemoFor(effHost, seq)
			: Vpv::Skeleton::FrameMemo();

		// PROD-18 + F25: Combine cached host input_.sceneCut (even when SceneOf is absent/unknown) with U7 SceneOf (cut, flash, fadeKeep).
		// Expired late carry (> kMaxLateCarryFrames) runs reduced-strength BackwardOnlyH3 (LocalPeaksOnly), NOT a scene cut.
		bool isCut = (!perPictureOnly && seq == input_.seq && input_.sceneCut);
		bool isFlash = false;
		double fadeKeep = 1.0;
		if (demand != nullptr && effHost != nullptr)
		{
			const Vpv::Skeleton::SceneAnswer sa = demand->SceneOf(effHost, seq);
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
		const double actualFx = (rebased && lastSourceW_ > 0)
			? (static_cast<double>(w) / static_cast<double>(lastSourceW_))
			: ((factorX > 0.0 && std::isfinite(factorX)) ? factorX : 1.0);
		const double actualFy = (rebased && lastSourceH_ > 0)
			? (static_cast<double>(h) / static_cast<double>(lastSourceH_))
			: ((factorY > 0.0 && std::isfinite(factorY)) ? factorY : 1.0);
		const uint8_t planeStage = (rebased && effHost != nullptr &&
			VpRebase::OwnerFills::HasPublishedRebasedPlane(seq, 0, srcY, w, h, effHost))
			? VpRebase::OwnerFills::RebasedStage()
			: uint8_t(0);
		// Use RegionEvidence::BlockSizeFor(h) / 16.0 (matching SkeletonModule / LaneGpuGrainKernel: {0.5, 1.0, 2.0, 4.0})
		// so splitScale is always GrainSplit::Gpu::ScaleRepresentable across 360p/480p/576p/720p/1080p/1440p/2160p.
		// A2 / F17: ONE shared luma split-scale law (>= 1.0 at <= 1080p, 2.0 at 4K, 4.0 at 8K).
		const double splitScale = GrainSplit::Gpu::LumaSplitScaleForHeight(h);
		const int expectedB = GrainSplit::Gpu::BlockFor(splitScale);
		GrainSplit::Gpu::ActiveRect gsRect;
		if (!activeAr.Empty() && (activeAr.x0 > 0 || activeAr.y0 > 0 || activeAr.x1 < w || activeAr.y1 < h))
		{
			gsRect.x0 = activeAr.x0;
			gsRect.y0 = activeAr.y0;
			gsRect.x1 = activeAr.x1;
			gsRect.y1 = activeAr.y1;
		}
		// SEAM-11 + PROD-21: Resolve per-sequence CPU products locally for Frame B (seq != input_.seq) without mutating Frame A's input_ or standIns_.
		TdHostFrameInput localSeqInput;
		if (!perPictureOnly && seq != input_.seq)
		{
			SkeletonTdProducts seqProducts(demand, effHost);
			Frame bFrame;
			bFrame.host = effHost;
			bFrame.seq = seq;
			const double invFx = (actualFx > 1e-4 && std::isfinite(actualFx)) ? (1.0 / actualFx) : 1.0;
			const double invFy = (actualFy > 1e-4 && std::isfinite(actualFy)) ? (1.0 / actualFy) : 1.0;
			if (!activeAr.Empty())
			{
				bFrame.width = (std::max)(1, static_cast<int>(std::lround(static_cast<double>(activeAr.x1 - activeAr.x0) * invFx)));
				bFrame.height = (std::max)(1, static_cast<int>(std::lround(static_cast<double>(activeAr.y1 - activeAr.y0) * invFy)));
				bFrame.cropOriginX = static_cast<float>(static_cast<double>(activeAr.x0) * invFx);
				bFrame.cropOriginY = static_cast<float>(static_cast<double>(activeAr.y0) * invFy);
			}
			else
			{
				bFrame.width = (lastDeliveredW_ > 0) ? lastDeliveredW_ : (std::max)(1, static_cast<int>(std::lround(static_cast<double>(w) * invFx)));
				bFrame.height = (lastDeliveredH_ > 0) ? lastDeliveredH_ : (std::max)(1, static_cast<int>(std::lround(static_cast<double>(h) * invFy)));
				bFrame.cropOriginX = lastCropOriginX_;
				bFrame.cropOriginY = lastCropOriginY_;
			}
			bFrame.sourceWidth = (lastSourceW_ > 0) ? lastSourceW_ : (rebased ? (std::max)(1, static_cast<int>(std::lround(static_cast<double>(w) * invFx))) : w);
			bFrame.sourceHeight = (lastSourceH_ > 0) ? lastSourceH_ : (rebased ? (std::max)(1, static_cast<int>(std::lround(static_cast<double>(h) * invFy))) : h);
			FastObjects::FastObjectTrackSet bFoTracks;
			if (lastFastObjectsForSeq_ && lastFastObjectsForSeq_(seq, bFoTracks) &&
				bFoTracks.hasFrame && bFoTracks.frameIndex == seq)
			{
				bFrame.fastObjects = &bFoTracks;
			}
			ITdSharedProducts* bProducts = (declaredProducts_ != nullptr)
				? declaredProducts_
				: ((demand != nullptr && effHost != nullptr) ? &seqProducts : nullptr);
			PopulateFrameInputForSeq(
				bFrame, seq, bProducts,
				lastFaceWanted_, &localBStandIns, localSeqInput,
				nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
		}
		const TdHostFrameInput& activeIn = (!perPictureOnly && seq != input_.seq) ? localSeqInput : input_;

		VpSkeleton::AcquireResult p10Res;
		const GrainSplit::Gpu::Frame* p10Frame = nullptr;
		double p10CodeScale = 1.0;
		const char* p10Diag = "ok";
		if (!perPictureOnly && curMemo.Valid() && seq != 0u)
		{
			// A1 / S7 / F34 Review Point 2: ONE shared range stamp and ONE FrameSplitFormOf helper so TD asks for
			// the EXACT same split form per frame as VpDebander and every other P10 reader.
			const uint8_t sourceRange = GrainSplit::Gpu::RangeStampOf(source.repr.levels);
			const VpSkeleton::FrameSplitForm latchedForm = GrainSplit::Gpu::FrameSplitFormOf(*curMemo.memo, seq);
			const VpSkeleton::VariantKey gKey = GrainSplit::Gpu::VariantFor(
				w, h, splitScale, cfg.sourceBits, gsRect, planeStage,
				sourceRange, VpSkeleton::kPlaneFormDefault, latchedForm.splitLaw);
			p10Res = curMemo.memo->Acquire(VpSkeleton::kP10GrainSplit, seq, VpSkeleton::AcquireForm::Gpu, gKey);
			if (p10Res.Ok() && p10Res.gpu.resource != nullptr)
			{
				const GrainSplit::Gpu::Frame* cand = GrainSplit::Gpu::FrameOf(p10Res);
				const bool floatCompact = (cand != nullptr && cand->storage == GrainSplit::Storage::Compact &&
					srcY->params.format != nullptr && srcY->params.format->type == PL_FMT_FLOAT);
				const bool exactFit = GrainSplit::Gpu::Fits(cand, w, h, expectedB, splitScale, cuY, 0, seq, gsRect);
				// F26: validate Q6 LaneSlot bit-layout (mirroring VpDebander.cpp:1846-1884) and resolve
				// the explicit code-domain multiplier passed to kShaderUnpackLumaCodesBody.
				const bool unorm1 = (srcY->params.format != nullptr &&
					srcY->params.format->type == PL_FMT_UNORM && srcY->params.format->num_components == 1);
				const int compDepth = unorm1 ? srcY->params.format->component_depth[0] : 0;
				const int sampleDepth = (source.repr.bits.sample_depth > 0) ? source.repr.bits.sample_depth : compDepth;
				const int bitShift = source.repr.bits.bit_shift;
				const bool hasActiveCrop = (gsRect.x0 > 0 || gsRect.y0 > 0 ||
					(gsRect.x1 > 0 && gsRect.x1 < w) || (gsRect.y1 > 0 && gsRect.y1 < h));
				constexpr double kLaneQ6CodeUnit = 64.0 / 65535.0;
				const bool q6FrameFits = !exactFit && cand != nullptr &&
					GrainSplit::Gpu::CheckFit(cand, w, h, expectedB, splitScale, kLaneQ6CodeUnit, 0, seq) ==
						GrainSplit::Gpu::FitResult::Fits;
				const P10LumaReuseDecision p10Reuse = ResolveP10CodeScale(
					exactFit,
					p10Res.source == VpSkeleton::AcquireSource::LaneSlot,
					floatCompact,
					cfg.sourceBits,
					cuY,
					cand != nullptr ? cand->codeUnit : 0.0,
					unorm1,
					compDepth,
					sampleDepth,
					bitShift,
					source.repr.levels == PL_COLOR_LEVELS_FULL,
					hasActiveCrop,
					q6FrameFits);
				if (p10Reuse.accepted)
				{
					p10Frame = cand;
					p10CodeScale = p10Reuse.p10CodeScale;
				}
				else
					p10Diag = floatCompact ? "float-compact" : "fit-mismatch";
			}
			else
			{
				p10Diag = p10Res.Ok() ? "null-gpu-res" : VpSkeleton::Token(p10Res.cause);
			}
		}
		else if (!perPictureOnly)
		{
			p10Diag = !curMemo.Valid() ? "no-memo" : "seq0";
		}

		// Ensure required stage formats; F2 native R16/RG16 bridge eliminates outYCodeTex, tdDeltaTex, and eager LateCarry on normal frames!
		const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16);
		const pl_fmt fmtRG16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
		const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (!fmtR32 || !fmtRG32 || !fmtRGBA32)
			return false;

		const ActiveRect effActiveAr = activeAr.Empty() ? ActiveRect::Full(w, h) : activeAr.ClampedTo(w, h);
		// F2 Lazy LateCarry seed materialization: runs BEFORE EnsureCodeRingLuma overwrites recYScratchTex, ONLY when H4 LateCarry actually fires!
		if (!perPictureOnly && horizonDecision_.level == HorizonLevel::LateCarryH4 && horizonDecision_.allowLateCarry &&
		    !isCut && allowLateCarryByVram && !gpu_->lateCarry.HasStoredDelta() && gpu_->hasLazyLcSeed &&
		    gpu_->lazyLcSeq + 1u == seq && gpu_->lazyLcW == w && gpu_->lazyLcH == h &&
		    gpu_->lazyLcActive == effActiveAr &&
		    gpu_->lazyLcOutYTex != nullptr && gpu_->lazyLcRecYTex != nullptr && gpu_->lazyLcCleanYTex != nullptr)
		{
			if (Gpu::Detail::EnsureTex(gpu, gpu_->tdDeltaTex, w, h, fmtR32, true, true, false, false) &&
			    Gpu::Detail::EnsureTex(gpu, gpu_->outYCodeTex, w, h, fmtR32, true, true, false, false))
			{
				const bool sameRecClean = (gpu_->lazyLcRecYTex == gpu_->lazyLcCleanYTex);
				std::string matHdr = VpvGpu::DefineInt("TD_BR_W", w) + VpvGpu::DefineInt("TD_BR_H", h);
				if (sameRecClean)
					matHdr += VpvGpu::DefineInt("TD_BR_LC_SAME_REC_CLEAN", 1);
				pl_shader_desc matDescs[5]{};
				int nMatDescs = 0;
				matDescs[nMatDescs++] = VpvGpu::Sampled("in_prev_out_y", gpu_->lazyLcOutYTex);
				matDescs[nMatDescs++] = VpvGpu::Sampled("in_prev_rec_y", gpu_->lazyLcRecYTex);
				if (!sameRecClean)
					matDescs[nMatDescs++] = VpvGpu::Sampled("in_prev_clean_y", gpu_->lazyLcCleanYTex);
				matDescs[nMatDescs++] = VpvGpu::Storage("out_prev_delta", gpu_->tdDeltaTex);
				matDescs[nMatDescs++] = VpvGpu::Storage("out_prev_clean", gpu_->outYCodeTex);
				float uPrevOutCu = static_cast<float>(gpu_->lazyLcOutCuY);
				float uPrevRecScale = static_cast<float>(gpu_->lazyLcRecCodeScale);
				float uPrevCleanScale = static_cast<float>(gpu_->lazyLcInCodeScale);
				pl_shader_var matVars[3] = {
					VpvGpu::Var("u_out_cu", &uPrevOutCu),
					VpvGpu::Var("u_rec_code_scale", &uPrevRecScale),
					VpvGpu::Var("u_clean_code_scale", &uPrevCleanScale)
				};
				const int nMatVars = sameRecClean ? 2 : 3;
				if (VpvGpu::PassWithParamSsboOverflow(
					gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_materialize_lazy_lc_delta", matHdr, kShaderMaterializeLazyLcDeltaBody,
					matDescs, nMatDescs, matVars, nMatVars, Gpu::Detail::GroupsFor(w, 16), Gpu::Detail::GroupsFor(h, 16), 0, 16, 16))
				{
					++totalDispatches;
					if (gpu_->lateCarry.OnOnTimeFrameGpu(gpu, dispatch, gpu_->lazyLcSeq, gpu_->tdDeltaTex, gpu_->outYCodeTex, passStandIns, 1.0, gpu_->lazyLcSourceBits, gpu_->lazyLcActive))
						++totalDispatches;
				}
			}
			gpu_->ClearLazyLcSeed();
		}

		const bool useNative16Y = ShouldUseNorm16Bands(cfg) && (fmtR16 != nullptr) &&
			(srcY->params.format != nullptr && srcY->params.format->type != PL_FMT_FLOAT) &&
			(outFmtY != nullptr && outFmtY->type != PL_FMT_FLOAT);
		const double nativeCuY = useNative16Y ? ResolveNativeBridgeCodeUnit(cuY, cfg.sourceBits) : 1.0;
		const double curInCodeScaleY = useNative16Y ? TdV2::Native16BridgeCodeScale(cfg.sourceBits) : 1.0;
		const double curRecCodeScaleY = useNative16Y ? (1.0 / cuY) : 0.0;
		const pl_fmt yCodeFmt = useNative16Y ? fmtR16 : fmtR32;

		const bool needRecYScratch = (p10Frame != nullptr) || perPictureOnly || useNative16Y;
		if (needRecYScratch && gpu_->hasLazyLcSeed && gpu_->lazyLcRecYTex != nullptr &&
			gpu_->lazyLcRecYTex == gpu_->recYScratchTex)
		{
			gpu_->ClearLazyLcSeed();
		}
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
			useNative16Y, nativeCuY, effActiveAr, p10CodeScale);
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
		bool hasPrevOppTex = false;
		bool hasNextOppTex = false;
		bool hasPrevWIsFb = false;
		bool hasNextWIsFb = false;
		const char* prevMotSrc = "none";
		const char* nextMotSrc = "none";
		const char* prevMotWhy = "";
		const char* nextMotWhy = "";
		std::string prevMotWhyOwned;
		std::string nextMotWhyOwned;
		pl_tex prevFieldTex = gpu_->dummyFieldTex;
		pl_tex prevOppTex = gpu_->dummyFieldTex;
		pl_tex nextFieldTex = gpu_->dummyFieldTexNext;
		pl_tex nextOppTex = gpu_->dummyFieldTexNext;
		float prevSign = 1.0f;
		float nextSign = 1.0f;
		const bool wantNextMotion = !perPictureOnly && !horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0;
		if (!perPictureOnly && seq >= 1u)
		{
			if (gpu_->vectorEngine == nullptr)
			{
				prevMotWhy = "no-vec-eng";
				if (wantNextMotion)
					nextMotWhy = "no-vec-eng";
			}
			else
			{
				const uint64_t motionEra = gpu_->vectorEngine->FieldEra();
				if (gpu_->vectorEngine->FieldOf(seq, vfPrev) && vfPrev.pairFrom + 1u == seq && vfPrev.pairTo == seq)
				{
					if (vfPrev.bwd != nullptr)
					{
						prevFieldTex = vfPrev.bwd; // B -> A = t -> t-1 directly on t's grid!
						prevSign = vfPrev.scaleToSourcePx;
						hasPrevMotion = true;
						prevMotSrc = "p3";
						if (vfPrev.fwd != nullptr)
						{
							prevOppTex = vfPrev.fwd;
							hasPrevOppTex = true;
						}
					}
					else if (vfPrev.fwd != nullptr)
					{
						prevFieldTex = vfPrev.fwd; // A -> B = t-1 -> t on (t-1)'s grid; invert via forward-landing search!
						prevSign = -vfPrev.scaleToSourcePx;
						prevIsFwd = true;
						hasPrevMotion = true;
						prevMotSrc = "p3f";
					}
				}
				if (wantNextMotion)
				{
					if (gpu_->vectorEngine->FieldOf(seq + 1u, vfNext) &&
						vfNext.pairFrom == seq && vfNext.pairTo == seq + 1u && vfNext.fwd != nullptr)
					{
						nextFieldTex = vfNext.fwd; // A -> B = t -> t+1 on t's grid!
						nextSign = vfNext.scaleToSourcePx;
						hasNextMotion = true;
						nextMotSrc = "p3";
						if (vfNext.bwd != nullptr)
						{
							nextOppTex = vfNext.bwd;
							hasNextOppTex = true;
						}
					}
				}
				// Wave D (Pack #1 + #1B): 2-slot identity-keyed P2 NVOF FlowBridge fallback when matcher FieldOf is absent.
				// Strict dual-miss lease ordering: prev scope resolves and drops its FlowOf lease BEFORE next calls FlowOf!
				constexpr int kTdMotionCellPx = 16;
				const int flowSrcW = (rebased && lastSourceW_ > 0) ? lastSourceW_ : w;
				const int flowSrcH = (rebased && lastSourceH_ > 0) ? lastSourceH_ : h;
				if (!hasPrevMotion)
				{
					VpMotion::FlowView flowPrev;
					if (!gpu_->vectorEngine->FlowOf(seq, flowPrev))
					{
						prevMotWhyOwned = gpu_->vectorEngine->LastFlowMissReason();
						prevMotWhy = prevMotWhyOwned.empty() ? "no-flow" : prevMotWhyOwned.c_str();
					}
					else if (flowPrev.from + 1u != seq || flowPrev.to != seq)
					{
						prevMotWhy = "pair-mismatch";
					}
					else
					{
						TdFlowBridge::ResolvedSlot res = gpu_->flowBridge.ResolveFlowSlot(
							gpu, fmtRGBA32, TdFlowBridge::kSlotPrev, flowPrev, motionEra,
							/*backward=*/true, /*isCameraStream=*/false,
							VpMotion::kDefaultFlowTrustToleranceEnginePx,
							flowSrcW, flowSrcH, kTdMotionCellPx, effHost);
						bool usedFwdInvert = false;
						if (!res.ok)
						{
							const char* bwdWhy = res.reason;
							if (bwdWhy != nullptr && std::strcmp(bwdWhy, "vram-shed") == 0)
							{
								prevMotWhy = bwdWhy;
							}
							else
							{
								res = gpu_->flowBridge.ResolveFlowSlot(
									gpu, fmtRGBA32, TdFlowBridge::kSlotPrev, flowPrev, motionEra,
									/*backward=*/false, /*isCameraStream=*/false,
									VpMotion::kDefaultFlowTrustToleranceEnginePx,
									flowSrcW, flowSrcH, kTdMotionCellPx, effHost);
								usedFwdInvert = res.ok;
								if (!res.ok)
									prevMotWhy = (bwdWhy != nullptr && bwdWhy[0] != '\0') ? bwdWhy : res.reason;
							}
						}
						if (res.ok && res.tex != nullptr)
						{
							prevFieldTex = res.tex;
							prevSign = usedFwdInvert ? -1.0f : 1.0f;
							prevIsFwd = usedFwdInvert;
							hasPrevWIsFb = !usedFwdInvert && res.hasFbError;
							hasPrevMotion = true;
							prevMotSrc = usedFwdInvert ? "p2f" : "p2b";
							prevMotWhy = "";
						}
					}
				}
				if (!hasNextMotion && wantNextMotion)
				{
					VpMotion::FlowView flowNext;
					if (!gpu_->vectorEngine->FlowOf(seq + 1u, flowNext))
					{
						nextMotWhyOwned = gpu_->vectorEngine->LastFlowMissReason();
						nextMotWhy = nextMotWhyOwned.empty() ? "no-flow" : nextMotWhyOwned.c_str();
					}
					else if (flowNext.from != seq || flowNext.to != seq + 1u)
					{
						nextMotWhy = "pair-mismatch";
					}
					else
					{
						const TdFlowBridge::ResolvedSlot res = gpu_->flowBridge.ResolveFlowSlot(
							gpu, fmtRGBA32, TdFlowBridge::kSlotNext, flowNext, motionEra,
							/*backward=*/false, /*isCameraStream=*/false,
							VpMotion::kDefaultFlowTrustToleranceEnginePx,
							flowSrcW, flowSrcH, kTdMotionCellPx, effHost);
						if (res.ok && res.tex != nullptr)
						{
							nextFieldTex = res.tex;
							nextSign = 1.0f;
							hasNextWIsFb = res.hasFbError;
							hasNextMotion = true;
							nextMotSrc = "p2f";
							nextMotWhy = "";
						}
						else
						{
							nextMotWhy = (res.reason != nullptr && res.reason[0] != '\0') ? res.reason : "flow-fail";
						}
					}
				}
			}
		}
		if (!perPictureOnly && seq == input_.seq)
		{
			if (!hasPrevMotion && lastPrevCpuMotion_ != nullptr)
			{
				pl_tex cpuPrev = gpu_->flowBridge.UploadCpuFallback(
					gpu, fmtRGBA32, TdFlowBridge::kSlotPrev, lastPrevCpuMotion_, effHost);
				if (cpuPrev != nullptr)
				{
					prevFieldTex = cpuPrev;
					prevSign = 1.0f;
					prevIsFwd = false;
					hasPrevOppTex = false;
					hasPrevWIsFb = false;
					hasPrevMotion = true;
					prevMotSrc = "cpu";
					prevMotWhy = "";
				}
			}
			if (!hasNextMotion && wantNextMotion && lastNextCpuMotion_ != nullptr)
			{
				pl_tex cpuNext = gpu_->flowBridge.UploadCpuFallback(
					gpu, fmtRGBA32, TdFlowBridge::kSlotNext, lastNextCpuMotion_, effHost);
				if (cpuNext != nullptr)
				{
					nextFieldTex = cpuNext;
					nextSign = 1.0f;
					hasNextOppTex = false;
					hasNextWIsFb = false;
					hasNextMotion = true;
					nextMotSrc = "cpu";
					nextMotWhy = "";
				}
			}
		}
		const bool hasPrevFb = hasPrevOppTex || hasPrevWIsFb;
		const bool hasNextFb = hasNextOppTex || hasNextWIsFb;

		const double effScaleX = actualFx;
		const double effScaleY = actualFy;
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
		const bool allowCarry = !perPictureOnly && !isCut && !isFlash && (fadeKeep > 0.0);
		const bool hasCarry1 = allowCarry &&
			(hasPrevMotion || prevCamH.valid) &&
			gpu_->lumaEngine.HasOneHopCarrySlot(seq, w, h);
		Homography3x3 carryCamH{};
		int carrySpan = 1;
		bool carryChainMissing = false;
		const bool hasMultiHopCarryH = (allowCarry && !hasCarry1)
			? gpu_->lumaEngine.PreviewCarrySlotHomography(seq, w, h, activeAr, prevCamH, carryCamH, carrySpan, carryChainMissing)
			: false;
		if (carryChainMissing)
			passStandIns->Engage(StandInKind::AnchorHomographyChainAbsent, "TdHostConnection multi-hop anchor homography chain absent on prepacked Slot 2");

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
				VpvGpu::DefineInt("TD_BR_PREV_HAS_OPP", hasPrevOppTex ? 1 : 0) +
				VpvGpu::DefineInt("TD_BR_NEXT_HAS_OPP", hasNextOppTex ? 1 : 0) +
				VpvGpu::DefineInt("TD_BR_PREV_W_IS_FB", hasPrevWIsFb ? 1 : 0) +
				VpvGpu::DefineInt("TD_BR_NEXT_W_IS_FB", hasNextWIsFb ? 1 : 0) +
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
			if (hasPrevOppTex)
				mDescs.push_back(VpvGpu::Sampled("prev_opp_tex", prevOppTex));
			mDescs.push_back(VpvGpu::Sampled("next_field_tex", nextFieldTex));
			if (hasNextOppTex)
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
				if (outSlot == 0 && !perPictureOnly)
				{
					gpu_->lastLateCarryApplied = false;
					gpu_->lastDispatches = 0;
					gpu_->lastActiveRefs = 0;
				}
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

