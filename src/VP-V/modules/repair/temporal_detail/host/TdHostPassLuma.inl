// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Included once inside TdHostConnection::ApplyEntrancePicturePass (single TU).

		// ---- Branch A: HorizonLevel::LateCarryH4 (up to kMaxLateCarryFrames = 2 decayed late-carry warp) ----
		if (!perPictureOnly && horizonDecision_.level == HorizonLevel::LateCarryH4 && horizonDecision_.allowLateCarry)
		{
			if (slotIdx == 0 && !cadenceRepeat && TryBindCachedMainOutput(seq, result))
				return true;
			gpu_->lastLateCarryApplied = false;
			if (isCut || !gpu_->lateCarry.HasStoredDelta() || (!hasPrevMotion && !prevCamH.valid))
			{
				if (isCut)
				{
					gpu_->lateCarry.OnCutOrReset(gpu, passStandIns);
					gpu_->ClearLazyLcSeed();
				}
				return false;
			}
			if (!Gpu::Detail::EnsureTex(gpu, gpu_->outYCodeTex, w, h, fmtR32, true, true, false, false))
				return false;
			const Gpu::Detail::ResolvedA2StepPrior a2 = Gpu::Detail::ResolveA2StepPrior(
				activeIn.hasStepPrior, effEstimatedStepDelta, kDeadZonePhiInter, 0.0, passStandIns, cfg.sourceBits);
			Gpu::GpuLateCarryInput lci{};
			lci.seq = seq;
			lci.curCleanTex = curCleanOrCodeTex;
			lci.curCleanCodeScale = curInCodeScaleY;
			lci.sourceBits = cfg.sourceBits;
			lci.active = activeAr;
			lci.motionVecTex = gpu_->motionVecAtlasTex;
			lci.motionMetaTex = gpu_->motionMetaAtlasTex;
			lci.fastObjectMaskTex = sharedFoMaskTex;
			lci.fastObjectMask = (sharedFoMaskTex != nullptr) ? nullptr : targetMasks.fastObjPtr;
			lci.stepTotalVar = a2.stats.valid ? a2.stats.totalVar : 0.0;
			lci.pixelBoundKappa = cfg.pixelBoundKappa;
			lci.cellPx = cfg.cellPx;

			const Gpu::GpuLateCarryDecision lco =
				gpu_->lateCarry.OnLateFrameGpu(gpu, dispatch, lci, gpu_->outYCodeTex, passStandIns);
			gpu_->lateCarryFallback = lco.fallback;
			if (lco.fallback.engaged)
				SyncProductFallback(syncFallback);
			if (!lco.carried)
			{
				if (isMainFrameA)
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
			float uRecScaleLc = static_cast<float>(useNative16Y ? curRecCodeScaleY : 1.0);
			pl_shader_var lcVars[3] = {
				VpvGpu::Var("u_code_unit", &uCuF),
				VpvGpu::Var("u_fade_keep", &uFadeF),
				VpvGpu::Var("u_rec_code_scale", &uRecScaleLc)
			};
			if (!VpvGpu::PassWithParamSsboOverflow(
				gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_apply_late_carry", lcHdr, kShaderApplyLateCarryBody,
				lcDescs, 3, lcVars, 3, Gpu::Detail::GroupsFor(w, 16), Gpu::Detail::GroupsFor(h, 16), 0, 16, 16))
			{
				return false;
			}
			++totalDispatches;
			result.planes[0].texture = gpu_->outPlanes[slotIdx][0];
			AnchorOutputFrameBitEncoding(srcY, result.repr.bits);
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
			lcPub.mapsValid = false;
			lcPub.deltaValid = true;
			lcPub.blocksValid = true;
			lcPub.memoryValid = false;
			lcPub.anchorPassValid = false;
			lcPub.anchorRefsValid = false;
			lcPub.trailValid = false;
			// F175: publish actual refined-field availability instead of unconditionally true.
			lcPub.refinedFieldValid = false;
			lastProductInputs_ = lcPub;
			snapshot_ = BuildLiveTdProductSnapshot(lcPub);
			if (snapshot_.engineRequested && slotIdx == 0)
				PublishHostLiveSnapshot(snapshot_.snapshot);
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
				    s.isNorm16 == useNative16Y && s.active == effActiveAr &&
				    std::fabs(s.codeScale - curInCodeScaleY) <= 1e-4)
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
					VpSkeleton::VariantKey vk; // default plane 0 = luma, unified with SkeletonModule/EdgeMapFill/VectorEngine
					const VpSkeleton::AcquireResult p13Prev = prevFm.memo->Acquire(
						VpSkeleton::kP13SourceRing, seq - 1u, VpSkeleton::AcquireForm::Gpu, vk);
					pl_tex pTex = (p13Prev.Ok() && p13Prev.gpu.Valid())
						? static_cast<pl_tex>(p13Prev.gpu.resource != nullptr ? p13Prev.gpu.resource : p13Prev.gpu.view)
						: nullptr;
					const Vpv::Capture::SourcePlaneSet* prevFacts = Vpv::Capture::SourcePlanes::FactsOf(p13Prev);
					pl_frame prevCropFrame{};
					if (prevFacts != nullptr)
						prevCropFrame.crop = prevFacts->crop;
					const ActiveRect prevAr = (prevFacts != nullptr)
						? ActiveRectFromFrame(prevCropFrame, w, h)
						: ActiveRect::Full(w, h);
					double prevCu = 0.0;
					if (pTex != nullptr && pTex->params.w == w && pTex->params.h == h &&
						prevAr == effActiveAr &&
						ResolveP13CodeUnitForTargetBits(pTex, p13Prev, source.repr.bits, cfg.sourceBits, prevCu))
					{
						bool dummyClean = false;
						prevCleanTex = gpu_->EnsureCodeRingLuma(
							gpu, dispatch, seq - 1u, pTex, cfg.sourceBits, prevCu, nullptr, nullptr, dummyClean, totalDispatches,
							true, useNative16Y, nativeCuY, prevAr);
						if (prevCleanTex != nullptr)
							prevCleanSeq = seq - 1u;
					}
				}
			}
		}

		pl_tex nextCleanTex = nullptr;
		uint64_t nextCleanSeq = Gpu::kInvalidBandRingSeq;
		const char* nextDiag = "disabled";
		std::string nextDiagOwned;
		if (!horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0 && !perPictureOnly)
		{
			nextDiag = "code-ring";
			const uint64_t fSeq = seq + 1u;
			for (const LiveGpuRuntime::CodeRingSlot& s : gpu_->codeRing)
			{
				if (s.valid && s.seq == fSeq && s.w == w && s.h == h && s.sourceBits == cfg.sourceBits &&
				    s.isNorm16 == useNative16Y && s.active == effActiveAr &&
				    std::fabs(s.codeScale - curInCodeScaleY) <= 1e-4)
				{
					nextCleanTex = s.codeTex;
					nextCleanSeq = fSeq;
					break;
				}
			}
			if (nextCleanTex == nullptr)
			{
				if (rebased)
					nextDiag = "rebased";
				else if (demand == nullptr || declaredHost_ == nullptr)
					nextDiag = "no-demand";
				else
				{
					const Vpv::Skeleton::FrameMemo nextFm = demand->MemoFor(declaredHost_, fSeq);
					if (!nextFm.Valid())
					{
						nextDiag = "no-memo";
					}
					else
					{
						VpSkeleton::VariantKey vk; // default plane 0 = luma, unified with SkeletonModule/EdgeMapFill/VectorEngine
						const VpSkeleton::AcquireResult p13Next = nextFm.memo->Acquire(
							VpSkeleton::kP13SourceRing, fSeq, VpSkeleton::AcquireForm::Gpu, vk);
						pl_tex nTex = (p13Next.Ok() && p13Next.gpu.Valid())
							? static_cast<pl_tex>(p13Next.gpu.resource != nullptr ? p13Next.gpu.resource : p13Next.gpu.view)
							: nullptr;
						const Vpv::Capture::SourcePlaneSet* nextFacts = Vpv::Capture::SourcePlanes::FactsOf(p13Next);
						pl_frame nextCropFrame{};
						if (nextFacts != nullptr)
							nextCropFrame.crop = nextFacts->crop;
						const ActiveRect nextAr = (nextFacts != nullptr)
							? ActiveRectFromFrame(nextCropFrame, w, h)
							: ActiveRect::Full(w, h);
						double nextCu = 0.0;
						if (!p13Next.Ok())
						{
							nextDiagOwned = nextFm.memo->LastCause(VpSkeleton::kP13SourceRing);
							nextDiag = nextDiagOwned.empty() ? VpSkeleton::Token(p13Next.cause) : nextDiagOwned.c_str();
						}
						else if (nTex == nullptr)
							nextDiag = "null-p13-tex";
						else if (nTex->params.w != w || nTex->params.h != h)
							nextDiag = "dim-mismatch";
						else if (!(nextAr == effActiveAr))
							nextDiag = "crop-mismatch";
						else if (nextFacts != nullptr && nextFacts->fullRange != (source.repr.levels == PL_COLOR_LEVELS_FULL))
							nextDiag = "range-mismatch";
						else if (!ResolveP13CodeUnitForTargetBits(nTex, p13Next, source.repr.bits, cfg.sourceBits, nextCu))
							nextDiag = "cu-mismatch";
						else
						{
							bool dummyClean = false;
							nextCleanTex = gpu_->EnsureCodeRingLuma(
								gpu, dispatch, fSeq, nTex, cfg.sourceBits, nextCu, nullptr, nullptr, dummyClean, totalDispatches,
								true, useNative16Y, nativeCuY, nextAr);
							if (nextCleanTex != nullptr)
							{
								nextCleanSeq = fSeq;
								nextDiag = "p13-ok";
							}
							else
							{
								nextDiag = "code-ring-fail";
							}
						}
					}
				}
			}
			if (nextCleanTex != nullptr && BandRingActiveForDims(cfg, w, h) &&
				!gpu_->lumaEngine.HasWarmBandRingFrame(fSeq, nextCleanTex, cfg.sourceBits, effActiveAr, curInCodeScaleY, true))
			{
				if (gpu_->sparePrecomputeRuns > 0u && gpu_->WasScheduledColdSeq(fSeq))
					liveFarthestMissing_ = true;
				if (!horizonDecision_.allowRenderAssist && horizonDecision_.level != HorizonLevel::FullH0)
				{
					nextCleanTex = nullptr;
					nextCleanSeq = Gpu::kInvalidBandRingSeq;
					nextDiag = "band-ring-cold";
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
		gi.cleanYTex = perPictureOnly ? nullptr : ((curHasClean || useNative16Y) ? curCleanTex : nullptr);
		gi.hasCleanSplit = curHasClean;
		gi.inputCodeScale = (perPictureOnly && useNative16Y) ? curRecCodeScaleY : curInCodeScaleY;
		gi.inputCodeAffine = !(perPictureOnly && useNative16Y);
		gi.receivedInputCodeScale = curRecCodeScaleY;
		gi.outputCodeScale = cuY;
		gi.prevPeak.cleanTex = prevCleanTex;
		gi.prevPeak.cleanSeq = prevCleanSeq;
		gi.prevPeak.isExactCopyOfCurrent = (!perPictureOnly && activeIn.codingGrid.valid && activeIn.codingGrid.exactCopyFracPrev1 >= 0.999);
		gi.prevPeak.cameraHomography = prevCamH;
		gi.nextPeak.cleanTex = nextCleanTex;
		gi.nextPeak.cleanSeq = nextCleanSeq;
		gi.nextPeak.cameraHomography = nextCamH;
		gi.stepCameraHomography = prevCamH;
		if (isMainFrameA)
		{
			const bool wantNextCam = (!horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0);
			const bool camStateChanged = !lastPassRanWithCamCheck_ ||
				lastPassPrevCamValid_ != prevCamH.valid ||
				lastPassNextCamValid_ != nextCamH.valid ||
				lastPassWantedNextCam_ != wantNextCam;
			lastPassRanWithCamCheck_ = true;
			lastPassPrevCamValid_ = prevCamH.valid;
			lastPassNextCamValid_ = nextCamH.valid;
			lastPassWantedNextCam_ = wantNextCam;
			if (camStateChanged)
			{
				RebuildStatusString();
				SyncProductFallback(syncFallback);
			}
		}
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

		const bool lumaOk = gpu_->lumaEngine.ProcessFrameGpu(gpu, dispatch, gi, go, &gpu_->arena, passStandIns);
		if (syncFallback)
			syncFallback(gpu_->arena.FrameDecision());
		if (!lumaOk || !go.succeeded)
		{
			gpu_->lumaFallbackEngaged = true;
			gpu_->lumaFallbackReason = "Temporal detail GPU luma pass failed (" + go.lastError + ")";
			SyncProductFallback(syncFallback);
			return false;
		}
		if (gpu_->lumaFallbackEngaged)
		{
			gpu_->lumaFallbackEngaged = false;
			gpu_->lumaFallbackReason.clear();
			SyncProductFallback(syncFallback);
		}
		totalDispatches += go.dispatchCount;

		// F2 Lazy H4 LateCarry arming: zero persistent LateCarry/tdDeltaTex allocation & zero snapshot dispatches on normal on-time frames!
		if (allowLateCarryByVram && !perPictureOnly && !effectiveCadenceRepeat && slotIdx == 0)
		{
			if (isCut)
			{
				gpu_->lateCarry.OnCutOrReset(gpu, passStandIns);
				gpu_->ClearLazyLcSeed();
			}
			else if (horizonDecision_.lateStreak > kMaxLateCarryFrames)
			{
				// F25 / NeonAudit:2099: LateCarry expired into reduced-strength BackwardOnlyH3 — drop stale carry delta
				// without clearing passStandIns' visible LateCarryExpired notice, and wait for an on-time frame to re-arm.
				if (gpu_->lateCarry.HasStoredDelta() || gpu_->lateCarry.IsExpiredLatched())
					gpu_->lateCarry.OnCutOrReset(gpu, nullptr);
				gpu_->ClearLazyLcSeed();
			}
			else
			{
				if (gpu_->lateCarry.HasStoredDelta() || gpu_->lateCarry.IsExpiredLatched())
					gpu_->lateCarry.OnCutOrReset(gpu, passStandIns);
				gpu_->hasLazyLcSeed = true;
				gpu_->lazyLcSeq = seq;
				gpu_->lazyLcW = w;
				gpu_->lazyLcH = h;
				gpu_->lazyLcOutCuY = cuY;
				gpu_->lazyLcInCodeScale = curInCodeScaleY;
				gpu_->lazyLcRecCodeScale = useNative16Y ? curRecCodeScaleY : 1.0;
				gpu_->lazyLcSourceBits = cfg.sourceBits;
				gpu_->lazyLcActive = effActiveAr;
				gpu_->lazyLcOutYTex = gpu_->outPlanes[slotIdx][0];
				gpu_->lazyLcRecYTex = recYCodeTex;
				gpu_->lazyLcCleanYTex = curCleanTex;
			}
		}
		result.planes[0].texture = gpu_->outPlanes[slotIdx][0];
		AnchorOutputFrameBitEncoding(srcY, result.repr.bits);

