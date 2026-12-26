// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail Host Lifecycle — status formatting, demand/overload ladder, release/settings, ReadProducts, OnFrameLive.
#include <VP-V/modules/repair/temporal_detail/host/TdHostInternal.h>
#include <cctype>

namespace TdV2
{
	TdHostConnection::TdHostConnection() = default;

	uint64_t TdHostConnection::ResolveActiveRenderKey() noexcept
	{
		if (hasOnFrameRenderGen_ && renderFrameGen_ != 0u)
			return renderFrameGen_;
		const Vpv::Hub::CurrentFrame cf = Vpv::Hub::ThisThreadFrame();
		if (cf.Valid() && cf.serial != 0u)
			return cf.serial;
		return ++renderFrameGen_;
	}

	TdHostConnection::~TdHostConnection()
	{
		if (retiredGpu_)
		{
			retiredGpu_->ReleaseAll(nullptr, nullptr);
			retiredGpu_.reset();
		}
		if (gpu_)
		{
			// Never dereference ownerGpu in destructor (SCO-S-3: device may already be destroyed).
			gpu_->ReleaseAll(nullptr, this);
			gpu_.reset();
		}
		Release(nullptr);
	}


	bool TdHostConnection::HasTemporalDetailSlotOff(const VpvRenderer::Fields* settings)
	{
		if (settings == nullptr || settings->pipelineSlotsOff.empty())
			return false;
		const std::string& list = settings->pipelineSlotsOff;
		const char* const slotName = "repair.temporal_detail";
		const size_t wantLen = std::strlen(slotName);
		size_t i = 0;
		while (i < list.size())
		{
			while (i < list.size() && (list[i] == ',' || list[i] == ' ' || list[i] == ';' || list[i] == '\t'))
				++i;
			const size_t start = i;
			while (i < list.size() && list[i] != ',' && list[i] != ' ' && list[i] != ';' && list[i] != '\t')
				++i;
			if (i - start == wantLen)
			{
				bool match = true;
				for (size_t k = 0; k < wantLen; ++k)
				{
					if (std::tolower(static_cast<unsigned char>(list[start + k])) !=
					    std::tolower(static_cast<unsigned char>(slotName[k])))
					{
						match = false;
						break;
					}
				}
				if (match)
					return true;
			}
		}
		return false;
	}

	bool TdHostConnection::TryBindCachedMainOutput(uint64_t seq, pl_frame& ioFrame) const
	{
		if (!hasMainHistorySeq_ || lastMainHistorySeq_ != seq || !gpu_ || ioFrame.num_planes <= 0)
			return false;
		pl_tex yOut = gpu_->outPlanes[0][0];
		pl_tex yIn = ioFrame.planes[0].texture;
		if (yOut == nullptr || yIn == nullptr || yOut->params.w != yIn->params.w || yOut->params.h != yIn->params.h)
			return false;
		ioFrame.planes[0].texture = yOut;
		AnchorOutputFrameBitEncoding(yIn, ioFrame.repr.bits);
		if (lastMainOutPlanes_ >= ioFrame.num_planes)
		{
			for (int p = 1; p < ioFrame.num_planes && p < 3; ++p)
			{
				if (gpu_->outPlanes[0][p] != nullptr)
					ioFrame.planes[p].texture = gpu_->outPlanes[0][p];
			}
		}
		return true;
	}

	void TdHostConnection::PublishStatus()
	{
		std::lock_guard<std::mutex> lock(statusMutex_);
		if (statusShown_ != status_)
			statusShown_ = status_;
	}

	void TdHostConnection::RebuildStatusString()
	{
		if (!active_.load(std::memory_order_relaxed))
		{
			status_.clear();
			PublishStatus();
			return;
		}
		TdCtrlIStatusInput st;
		st.settings = lastRuntimeSettings_;
		st.originalPathway = false;
		st.wiredToLiveRenderer = true;
		st.picturePassConnected = picturePassConnected_;
		st.picturePassSummary = livePictureSummary_;
		st.transformIdentified8x8 = (input_.codingGrid.valid &&
			input_.codingGrid.detectedPeriodX == 8 &&
			input_.codingGrid.detectedPeriodY == 8);
		st.tier = effectiveTier_;
		st.usableLeadE = usableLeadE_;
		st.aheadBoundBy = aheadBoundBy_;
		st.lateCarried = (horizonDecision_.level == HorizonLevel::LateCarryH4 && horizonDecision_.allowLateCarry);
		st.lateExpired = (horizonDecision_.lateStreak > kMaxLateCarryFrames);
		st.lateStreak = horizonDecision_.lateStreak;
		st.standIns = &standIns_;
		status_ = FormatTdCtrlIStatus(st) + productStatusTail_;
		if (lastPassRanWithCamCheck_)
		{
			if (!lastPassPrevCamValid_)
				status_ += " | TD speed protection: inactive (camera homography absent/invalid)";
			else if (lastPassWantedNextCam_ && !lastPassNextCamValid_)
				status_ += " | TD speed protection: backward-only camera (next camera homography absent/invalid)";
			else if (!lastChromaPrevCamValid_)
				status_ += " | TD chroma camera: unavailable";
			else if (lastPassWantedNextCam_ && !lastChromaNextCamValid_)
				status_ += " | TD chroma camera: prev-only";
		}
		PublishStatus();
	}

	void TdHostConnection::UnregisterSpareWork()
	{
		if (gpu_)
			gpu_->UnbindSpare();
	}

	uint8_t TdHostConnection::DeclaredFullTierForMode() const noexcept
	{
		if (!active_.load(std::memory_order_relaxed) || mode_ == Mode::Off)
			return 0u;
		if (mode_ == Mode::On)
			return static_cast<uint8_t>(TdTier::Full);
		return (horizonLadder_.ActiveLeadE() > 0) ? static_cast<uint8_t>(TdTier::Full) : 0u;
	}

	TdTier TdHostConnection::ResolveEffectiveOverloadTier(
		Vpv::Skeleton::IExternalDemand* demand,
		uint8_t fullTier)
	{
		if (fullTier == 0u)
		{
			effectiveTier_ = TdTier::Full;
			standIns_.Clear(StandInKind::TierSteppedDown);
			return effectiveTier_;
		}
		const uint8_t cappedFull = (std::min<uint8_t>)(fullTier, static_cast<uint8_t>(TdTier::Full));
		TdTier effective = static_cast<TdTier>(cappedFull);
		const VpSkeleton::OverloadState* ov = (demand != nullptr && declaredHost_ != nullptr)
			? demand->OverloadStateOf(declaredHost_)
			: nullptr;
		if (ov != nullptr)
		{
			if (ov->step == VpSkeleton::OverloadStep::FeatureOff ||
				static_cast<uint8_t>(ov->step) >= static_cast<uint8_t>(VpSkeleton::OverloadStep::TdStepDown) ||
				(ov->tdTier > 0u && ov->tdTier < cappedFull))
			{
				// F25 (OD:1196): weaken Temporal Detail under overload, never drop to tier 0 / OffBudget while active.
				const uint8_t minActiveTier = (cappedFull > 0u) ? 1u : 0u;
				const uint8_t clamped = (std::max<uint8_t>)(minActiveTier, (std::min<uint8_t>)(ov->tdTier, cappedFull));
				effective = static_cast<TdTier>(clamped);
			}
		}
		// Audit C S5: if UnifiedHorizonLadder expired past kMaxLateCarryFrames (or cut during overload),
		// step down to LocalPeaksOnly immediately rather than waiting ~6 s for OverloadArbiter steps.
		effective = ResolveEffectiveHorizonTier(effective, horizonDecision_);
		effectiveTier_ = effective;
		if (effective != TdTier::Full)
			standIns_.Engage(StandInKind::TierSteppedDown, TdTierName(effective));
		else
			standIns_.Clear(StandInKind::TierSteppedDown);
		return effective;
	}

	void TdHostConnection::UpdateSnapshotHostKey(const void* nextHost)
	{
		snapshotHostKey_ = nextHost;
		const void* curKey = CurrentSnapshotHostKey();
		if (lastPublishedSnapshotKey_ != nullptr && lastPublishedSnapshotKey_ != curKey)
		{
			TdProducts::ClearLiveSnapshotForHost(lastPublishedSnapshotKey_);
			lastPublishedSnapshotKey_ = nullptr;
		}
	}

	void TdHostConnection::PublishHostLiveSnapshot(const TdProducts::Snapshot& snap)
	{
		const void* curKey = CurrentSnapshotHostKey();
		if (lastPublishedSnapshotKey_ != nullptr && lastPublishedSnapshotKey_ != curKey)
			TdProducts::ClearLiveSnapshotForHost(lastPublishedSnapshotKey_);
		TdProducts::PublishLiveSnapshotForHost(curKey, snap);
		lastPublishedSnapshotKey_ = curKey;
	}

	void TdHostConnection::ClearPublishedLiveSnapshots()
	{
		const void* selfKey = static_cast<const void*>(this);
		if (lastPublishedSnapshotKey_ != nullptr)
			TdProducts::ClearLiveSnapshotForHost(lastPublishedSnapshotKey_);
		if (snapshotHostKey_ != nullptr && snapshotHostKey_ != lastPublishedSnapshotKey_)
			TdProducts::ClearLiveSnapshotForHost(snapshotHostKey_);
		if (declaredHost_ != nullptr && declaredHost_ != lastPublishedSnapshotKey_ && declaredHost_ != snapshotHostKey_)
			TdProducts::ClearLiveSnapshotForHost(declaredHost_);
		if (selfKey != lastPublishedSnapshotKey_ && selfKey != snapshotHostKey_ && selfKey != declaredHost_)
			TdProducts::ClearLiveSnapshotForHost(selfKey);
		lastPublishedSnapshotKey_ = nullptr;
	}

	void TdHostConnection::SyncProductFallback(
		const std::function<void(const FallbackCatalog::Decision&)>& syncFallback) const
	{
		if (!syncFallback)
			return;
		if (mode_ == Mode::On && lastPassRanWithCamCheck_ && !lastPassPrevCamValid_)
			syncFallback(FallbackCatalog::Engaged(
				"product.camera",
				"TD speed protection inactive: camera homography absent/invalid"));
		else
			syncFallback(FallbackCatalog::Released("product.camera"));
		if (vramShedFallbackEngaged_)
		{
			syncFallback(FallbackCatalog::Engaged(
				"product.temporal_detail",
				"Temporal detail shed by VRAM governor (insufficient video memory)"));
			return;
		}
		if (mode_ == Mode::On && gpu_)
		{
			if (gpu_->lumaFallbackEngaged)
			{
				syncFallback(FallbackCatalog::Engaged("product.temporal_detail", gpu_->lumaFallbackReason));
				return;
			}
			if (gpu_->chromaFallbackEngaged)
			{
				syncFallback(FallbackCatalog::Engaged("product.temporal_detail", gpu_->chromaFallbackReason));
				return;
			}
			if (horizonDecision_.level == HorizonLevel::LateCarryH4 &&
				gpu_->lateCarryFallback.engaged &&
				!gpu_->lateCarryFallback.id.empty())
			{
				syncFallback(gpu_->lateCarryFallback);
				return;
			}
		}
		if (horizonDecision_.fallback.engaged && !horizonDecision_.fallback.id.empty())
		{
			syncFallback(horizonDecision_.fallback);
			return;
		}
		syncFallback(FallbackCatalog::Released("product.temporal_detail"));
	}

	void TdHostConnection::Withdraw()
	{
		UnregisterSpareWork();
		lastDeclaredSliceMs_ = 0.0;
		if (declaredHost_ == nullptr)
			return;
		if (Vpv::Skeleton::IExternalDemand* demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand())
		{
			demand->SetTdDeclaredSliceMs(declaredHost_, 0.0, 0u);
			demand->ClearExternalDemand(declaredHost_, this);
		}
		declaredHost_ = nullptr;
		const void* postKey = CurrentSnapshotHostKey();
		if (lastPublishedSnapshotKey_ != nullptr && lastPublishedSnapshotKey_ != postKey)
		{
			TdProducts::ClearLiveSnapshotForHost(lastPublishedSnapshotKey_);
			lastPublishedSnapshotKey_ = nullptr;
		}
		declaredDemand_ = nullptr;
		declaredProducts_ = nullptr;
		faceDeclared_ = false;
		aheadDeclared_ = 0;
		declaredErasures_ = 0;
	}

	void TdHostConnection::ReleaseGpu(pl_gpu gpu)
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
		if (gpu_)
		{
			if ((gpu == nullptr || gpu != gpu_->ownerGpu) && gpu_->ownerGpu != nullptr && gpu_->HoldsAnyGpu())
			{
				if (retiredGpu_ && retiredGpu_->ownerGpu != gpu_->ownerGpu)
				{
					// L1-2 (reconciled with Deep Sweep C-#2): Unmatched ownerGpu while retiredGpu_
					// holds a different pl_gpu. Unbind host-side spare work and scratch extra (no
					// pl_gpu call needed) so no dangling host callback survives, but DO NOT clear
					// live metadata (vramShedFallbackEngaged_, hasMainHistorySeq_, lastMainHistorySeq_,
					// lastMainOutPlanes_) or drop handles while gpu_ remains live; Release() (lines
					// 394-396) and ForgetHistory() (lines 337-339) clear history tracking once the
					// host actually releases or resets history.
					gpu_->UnbindSpare();
					gpu_->WithdrawScratchArenaExtra(this);
					return;
				}
				gpu_->UnbindSpare();
				gpu_->WithdrawScratchArenaExtra(this);
				if (retiredGpu_)
				{
					retiredGpu_->ReleaseAll(gpu_->ownerGpu, nullptr);
					retiredGpu_.reset();
				}
				// Keep kUserTemporalDetail VramUsers accounting active while retiredGpu_ holds VRAM.
				retiredGpu_ = std::move(gpu_);
			}
			else
			{
				gpu_->ReleaseAll(gpu, this);
				gpu_.reset();
			}
		}
		else if (!retiredGpu_)
		{
			VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserTemporalDetail);
			VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserScratchArenaExtra);
		}
		vramShedFallbackEngaged_ = false;
		hasMainHistorySeq_ = false;
		lastMainHistorySeq_ = 0;
		lastMainOutPlanes_ = 0;
	}

	void TdHostConnection::ForgetHistory()
	{
		if (gpu_)
			gpu_->ForgetHistory(gpu_->ownerGpu);
		lastSourceHz_ = kDefaultSourceHz;
		liveSpareShortfall_ = false;
		liveFarthestMissing_ = false;
		hasMainHistorySeq_ = false;
		lastMainHistorySeq_ = 0;
		lastMainOutPlanes_ = 0;
	}

	void TdHostConnection::Release(pl_gpu gpu)
	{
		omitChromaArenaForTest_ = false;
		lastSourceHz_ = kDefaultSourceHz;
		ReleaseGpu(gpu);
		ClearPublishedLiveSnapshots();
		snapshotHostKey_ = nullptr;
		if (!active_.load() && declaredHost_ == nullptr)
		{
			if (HasUnretiredGpu())
			{
				status_ = "temporal detail: GPU handles retained awaiting owner pl_gpu release";
				PublishStatus();
			}
			return;
		}
		Withdraw();
		const bool wasActive = active_.exchange(false);
		mode_ = Mode::Off;
		effectiveTier_ = TdTier::Full;
		lastDeclaredSliceMs_ = 0.0;
		usableLeadE_ = 0;
		horizonInitialized_ = false;
		horizonStepped_ = false;
		lastConfiguredTargetLeadE_ = -1;
		lastLatencyMode_ = VpSkeleton::Admission::LatencyMode::Standard;
		lastTdGamesMode_ = false;
		horizonDecision_ = HorizonDecision{};
		liveSpareShortfall_ = false;
		liveFarthestMissing_ = false;
		productStatusTail_.clear();
		livePictureSummary_.clear();
		aheadBoundBy_.clear();
		lastRebaseFactorX_ = 1.0;
		lastRebaseFactorY_ = 1.0;
		rebaseActive_ = false;
		lastRebaseScaled_ = false;
		lastDeliveredW_ = 0;
		lastDeliveredH_ = 0;
		lastSourceW_ = 0;
		lastSourceH_ = 0;
		lastCropOriginX_ = 0.0f;
		lastCropOriginY_ = 0.0f;
		lastFaceWanted_ = false;
		lastPrevCpuMotion_ = nullptr;
		lastNextCpuMotion_ = nullptr;
		declaredProducts_ = nullptr;
		lastProductInputs_ = LiveTdProductInputs{};
		input_ = TdHostFrameInput();
		lastFoMaskD3dTex_ = nullptr;
		lastFastObjectsForSeq_ = nullptr;
		hasOnFrameRenderGen_ = false;
		hasMainHistorySeq_ = false;
		lastMainHistorySeq_ = 0;
		lastMainOutPlanes_ = 0;
		lastPassRanWithCamCheck_ = false;
		lastPassPrevCamValid_ = false;
		lastPassNextCamValid_ = false;
		lastPassWantedNextCam_ = false;
		lastChromaPrevCamValid_ = false;
		lastChromaNextCamValid_ = false;
		snapshot_ = LiveTdProductSnapshot();
		standIns_.Reset();
		if (HasUnretiredGpu())
			status_ = "temporal detail: GPU handles retained awaiting owner pl_gpu release";
		else
			status_.clear();
		PublishStatus();
		if (wasActive)
			TdProducts::RemoveRequestingHost();
	}

	void TdHostConnection::OnSettingsApplied(const VpvRenderer::Fields* settings, bool originalPathway, pl_gpu gpu)
	{
		if (!active_.load(std::memory_order_acquire) && declaredHost_ == nullptr && !gpu_ && !retiredGpu_)
			return;
		const TdV2RuntimeSettings rs = settings != nullptr ? VpvTdV2Settings::ToTdV2RuntimeSettings(*settings) : TdV2RuntimeSettings();
		const Config config = BuildTdV2Config(rs, originalPathway);
		const TdDependencyActivation dep = ResolveTdDependencies(rs, originalPathway, true);
		if (settings == nullptr || HasTemporalDetailSlotOff(settings) || config.mode == Mode::Off || !dep.enableAnalysisLane ||
			!ShouldProduceTdProducts(true, settings->latencyMode, rs.gamesMode))
			Release(gpu);
	}

	bool TdHostConnection::HoldsGpuResources() const
	{
		return gpu_ && gpu_->HoldsAnyGpu();
	}

	bool TdHostConnection::HasUnretiredGpu() const noexcept
	{
		return (retiredGpu_ && retiredGpu_->HoldsAnyGpu()) || (gpu_ && gpu_->HoldsAnyGpu());
	}

	uint64_t TdHostConnection::AllocatedGpuBytes() const
	{
		return gpu_ ? (gpu_->TotalAllocatedPersistentBytes() + gpu_->arena.ReservedBytes()) : 0u;
	}

	uint64_t TdHostConnection::LastDispatches() const
	{
		return gpu_ ? gpu_->lastDispatches : 0u;
	}

	uint64_t TdHostConnection::SparePrecomputeRuns() const
	{
		return gpu_ ? gpu_->sparePrecomputeRuns : 0u;
	}

	uint64_t TdHostConnection::LastBandRingHits() const noexcept
	{
		return gpu_ ? gpu_->lastBandRingHits : 0u;
	}

	uint64_t TdHostConnection::LastBandRingMisses() const noexcept
	{
		return gpu_ ? gpu_->lastBandRingMisses : 0u;
	}

	uint64_t TdHostConnection::LastActiveRefs() const noexcept
	{
		return gpu_ ? static_cast<uint64_t>(gpu_->lastActiveRefs) : 0u;
	}

	bool TdHostConnection::LastLateCarryApplied() const noexcept
	{
		return gpu_ ? gpu_->lastLateCarryApplied : false;
	}

	uint64_t TdHostConnection::EpochSignature() const
	{
		uint64_t h = 1469598103934665603ull;
		auto mix = [&](uint64_t v)
		{
			h ^= v;
			h *= 1099511628211ull;
		};
		auto mixDouble = [&](double d)
		{
			uint64_t bits = 0;
			std::memcpy(&bits, &d, sizeof(bits));
			mix(bits);
		};
		mix(static_cast<uint64_t>(mode_));
		mix(static_cast<uint64_t>(picturePassConnected_ ? 1u : 0u));
		mix(static_cast<uint64_t>(horizonDecision_.level));
		mix(static_cast<uint64_t>(horizonDecision_.activeLeadE));
		mix(static_cast<uint64_t>(horizonDecision_.backwardOnly ? 1u : 0u));
		mix(static_cast<uint64_t>(lastConfig_.preset));
		mix(static_cast<uint64_t>(lastConfig_.residualMode));
		mix(static_cast<uint64_t>(lastConfig_.estimator));
		mix(static_cast<uint64_t>(lastConfig_.solverMode));
		mix(static_cast<uint64_t>(lastConfig_.qualitySignalMode));
		mix(static_cast<uint64_t>(lastConfig_.bokehMode));
		mix(static_cast<uint64_t>(lastConfig_.cellPx));
		mix(static_cast<uint64_t>(lastConfig_.sourceBits));
		mixDouble(lastConfig_.pixelBoundKappa);
		mixDouble(lastConfig_.bokehMatchDelta);
		mixDouble(lastConfig_.hBandTopSigma);
		mixDouble(lastRebaseFactorX_);
		mixDouble(lastRebaseFactorY_);
		uint64_t flags = 0;
		flags |= (rebaseActive_ ? 1ull : 0ull) << 61;
		flags |= (lastRebaseScaled_ ? 1ull : 0ull) << 62;
		flags |= (lastConfig_.enableA2eEmpiricalPrior ? 1ull : 0ull) << 0;
		flags |= (lastConfig_.enableTwoFrameSameRoleStatsPool ? 1ull : 0ull) << 1;
		flags |= (lastConfig_.enableAnchoredCarry ? 1ull : 0ull) << 2;
		flags |= (lastConfig_.enableSmoothWarpVectors ? 1ull : 0ull) << 3;
		flags |= (lastConfig_.enableHardFbOcclusionGate ? 1ull : 0ull) << 4;
		flags |= (lastConfig_.chromaReuseLumaWeights ? 1ull : 0ull) << 5;
		flags |= (lastConfig_.enableSmoothLayer4Guard ? 1ull : 0ull) << 6;
		flags |= (lastConfig_.enableSubpixelHAttenuationDebias ? 1ull : 0ull) << 7;
		flags |= (lastConfig_.enableEdgeAwareWeightUpsample ? 1ull : 0ull) << 8;
		flags |= (lastConfig_.enableNeighborhoodSoftClamp ? 1ull : 0ull) << 9;
		flags |= (lastConfig_.enableRegionTailoring ? 1ull : 0ull) << 10;
		flags |= (lastConfig_.enableJointCrossBandBound ? 1ull : 0ull) << 11;
		flags |= (lastConfig_.enableRegionDeband ? 1ull : 0ull) << 12;
		flags |= (lastConfig_.enableCarryForward ? 1ull : 0ull) << 13;
		flags |= (lastConfig_.enableBandRingCache ? 1ull : 0ull) << 14;
		flags |= (lastConfig_.enableNorm16RealTimeBands ? 1ull : 0ull) << 15;
		flags |= (lastConfig_.enableHalfResChromaL ? 1ull : 0ull) << 16;
		flags |= (lastConfig_.enableLeanChromaLumaReuse ? 1ull : 0ull) << 17;
		flags |= (faceDeclared_ ? 1ull : 0ull) << 18;
		flags |= (lastConfig_.enableBandDependentPool ? 1ull : 0ull) << 19;
		flags |= (lastConfig_.enableEmpiricalBayesShrinkage ? 1ull : 0ull) << 20;
		flags |= (lastConfig_.enableAqStepScaling ? 1ull : 0ull) << 21;
		flags |= (lastConfig_.enableLongAnchor ? 1ull : 0ull) << 22;
		flags |= (lastConfig_.enableGpuCounterSummary ? 1ull : 0ull) << 23;
		flags |= (lastConfig_.enablePerCornerHuber ? 1ull : 0ull) << 24;
		flags |= (lastConfig_.enablePhaseATileEarlyOut ? 1ull : 0ull) << 25;
		flags |= (lastConfig_.disableBandRingAt4k ? 1ull : 0ull) << 26;
		flags |= (lastConfig_.enableCheckerboardCellStats ? 1ull : 0ull) << 27;
		flags |= (lastConfig_.enableBilinearHardwareWarp ? 1ull : 0ull) << 28;
		flags |= (lastConfig_.enableAuto4k60SingleRef ? 1ull : 0ull) << 29;
		flags |= (lastConfig_.enableAuto4k60LmOnly ? 1ull : 0ull) << 30;
		flags |= (lastConfig_.enableBimodalWarpSelector ? 1ull : 0ull) << 31;
		flags |= (lastConfig_.enableMotionDecoupledDiagC ? 1ull : 0ull) << 32;
		flags |= (lastConfig_.enableAnalyticEnvelopeHuber ? 1ull : 0ull) << 33;
		flags |= (lastConfig_.enableBicubicRealTimeWarp ? 1ull : 0ull) << 34;
		flags |= (lastConfig_.enableEdgeAdaptiveKappa ? 1ull : 0ull) << 35;
		flags |= (lastConfig_.enableIsoContourNeighborhoodClamp ? 1ull : 0ull) << 36;
		flags |= (lastConfig_.enableSoftFaceGate ? 1ull : 0ull) << 37;
		flags |= (lastConfig_.enableCoarseAnchoredFocusGuard ? 1ull : 0ull) << 38;
		flags |= (lastConfig_.enableRoleAdaptiveK ? 1ull : 0ull) << 39;
		flags |= (lastConfig_.enableCoverageAdaptiveK ? 1ull : 0ull) << 40;
		flags |= (lastConfig_.enableForensicGopPeakV2 ? 1ull : 0ull) << 41;
		flags |= (lastConfig_.enablePeakV2SkipGrainFreeze ? 1ull : 0ull) << 42;
		flags |= (lastConfig_.enablePeakV2AcSparsity ? 1ull : 0ull) << 43;
		flags |= (lastConfig_.enablePeakV2InnovationBidir ? 1ull : 0ull) << 44;
		flags |= (lastConfig_.enablePeakV2CadenceLock ? 1ull : 0ull) << 45;
		flags |= (lastConfig_.enableDpbDetailBankV2 ? 1ull : 0ull) << 46;
		flags |= (lastConfig_.enableDpbHomographyTracking ? 1ull : 0ull) << 47;
		flags |= (lastConfig_.enableDpbKalmanAccum ? 1ull : 0ull) << 48;
		flags |= (lastConfig_.enableDpbAgreementVoter ? 1ull : 0ull) << 49;
		flags |= (lastConfig_.enableDpbNeighborhoodEnvelopeClamp ? 1ull : 0ull) << 50;
		flags |= (lastConfig_.enableHalfResLowBandSplit ? 1ull : 0ull) << 51;
		flags |= (lastConfig_.skipFineBandInBokeh ? 1ull : 0ull) << 52;
		flags |= (lastConfig_.enableFocusStandInFeed ? 1ull : 0ull) << 53;
		flags |= (lastConfig_.realTimeLmOnly ? 1ull : 0ull) << 54;
		flags |= (lastConfig_.enableTrajectoryMotionDilation ? 1ull : 0ull) << 55;
		flags |= (lastConfig_.enableActiveCornerHuberRenorm ? 1ull : 0ull) << 56;
		flags |= (lastConfig_.enableEvidenceMotionGate ? 1ull : 0ull) << 57;
		flags |= (lastConfig_.enableAsymmetricBlindC ? 1ull : 0ull) << 58;
		flags |= (lastConfig_.enableFocusMapBokehGate ? 1ull : 0ull) << 59;
		flags |= (lastRuntimeSettings_.gamesMode ? 1ull : 0ull) << 60;
		mix(flags);
		mix(static_cast<uint64_t>(lastConfig_.momentPoolRadiusCells));
		mix(static_cast<uint64_t>(lastConfig_.cellProjIterations));
		mix(static_cast<uint64_t>(lastConfig_.grainCellPx));
		mix(static_cast<uint64_t>(lastConfig_.maxBackRefs));
		mix(static_cast<uint64_t>(lastConfig_.maxAheadRefs));
		mix(static_cast<uint64_t>(lastConfig_.aheadCeiling));
		mix(static_cast<uint64_t>(lastConfig_.maxAnchorAgeFrames));
		mix(static_cast<uint64_t>(lastConfig_.maxDpbBankAgeFrames));
		mixDouble(lastConfig_.sourceHz);
		mix(static_cast<uint64_t>(effectiveTier_));
		return h;
	}

	void TdHostConnection::EnsureDemand(const Frame& f, Vpv::Skeleton::IExternalDemand* demand, bool faceWanted, uint16_t requestedAhead)
	{
		UpdateSnapshotHostKey(f.host);
		if (demand == nullptr || f.host == nullptr)
		{
			aheadDeclared_ = requestedAhead;
			return;
		}
		const uint64_t erasures = demand->ExternalErasures(f.host);
		if (declaredHost_ == f.host && declaredDemand_ == demand && faceDeclared_ == faceWanted &&
			aheadDeclared_ == requestedAhead && declaredErasures_ == erasures)
			return;
		if (declaredHost_ != nullptr)
			Withdraw();
		VpSkeleton::ConsumerDecl d;
		d.id = kConsumerId;
		d.name = "temporal detail";
		d.aheadDepth = static_cast<uint8_t>((std::min<uint16_t>)(requestedAhead, VpSkeleton::kAheadCeiling));
		VpSkeleton::AddConsume(d, VpSkeleton::kQualityPattern, 0);
		VpSkeleton::AddConsume(d, VpSkeleton::kCodingEvidence, 0);
		VpSkeleton::AddConsume(d, VpSkeleton::kFocusMap, 0);
		// P1: Declare lag=0 GPU consumes for P13/P10/P10c/P10g in Mode::On (lookahead is carried by d.aheadDepth).
		if (mode_ == Mode::On)
		{
			VpSkeleton::AddConsume(d, VpSkeleton::kP13SourceRing, 0);
			VpSkeleton::AddConsume(d, VpSkeleton::kP10GrainSplit, 0);
			VpSkeleton::AddConsume(d, VpSkeleton::kP10gGrainLevel, 0);
			if (!omitChromaArenaForTest_)
				VpSkeleton::AddConsume(d, VpSkeleton::kP10cGrainSplitChroma, 0);
		}
		if (faceWanted)
			VpSkeleton::AddConsume(d, VpSkeleton::kFaceMask, 0);
		std::vector<VpSkeleton::ConsumerDecl> consumers;
		consumers.push_back(d);
		consumers.push_back(CameraLink::DeclarationOf(CameraLink::CameraConsumer::TemporalDetail));
		const uint64_t before = demand->ExternalErasures(f.host);
		demand->SetRaisingExternalDemandWithAhead(
			f.host, this, consumers, std::vector<VpSkeleton::ProductId>(),
			std::string("temporal detail"), requestedAhead, "temporal detail");
		declaredHost_ = f.host;
		UpdateSnapshotHostKey(f.host);
		declaredDemand_ = demand;
		demandInjected_ = f.demand != nullptr;
		faceDeclared_ = faceWanted;
		aheadDeclared_ = requestedAhead;
		declaredErasures_ = before;
		++declarations_;
	}

	void TdHostConnection::ReadProducts(const Frame& f, Vpv::Skeleton::IExternalDemand* demand, bool faceWanted, const TdV2RuntimeSettings& rs)
	{
		declaredProducts_ = f.products;
		lastFoMaskD3dTex_ = (f.fastObjects != nullptr && f.fastObjects->hasFrame && f.fastObjects->frameIndex == f.seq)
			? f.fastObjectMaskD3dTex : nullptr;
		lastFastObjectsForSeq_ = f.fastObjectsForSeq;
		lastPrevCpuMotion_ = (f.prevMotion != nullptr) ? f.prevMotion : f.motion;
		lastNextCpuMotion_ = f.nextMotion;
		SkeletonTdProducts own(demand, f.host);
		ITdSharedProducts* products = f.products != nullptr ? f.products : (demand != nullptr ? &own : nullptr);
		size_t fastObjProtectedCells = 0;
		std::string focusNote;
		std::string faceNote;
		bool codingValid = false;
		QualityPattern::View view;
		bool causal = false;
		PopulateFrameInputForSeq(
			f, f.seq, products, faceWanted, &standIns_, input_,
			&fastObjProtectedCells, &focusNote, &faceNote, &codingValid, &view, &causal);
		input_.sceneCut = f.sceneCut;

		LiveTdProductInputs in;
		in.settings = rs;
		in.originalPathway = false;
		in.timeUs = f.timeUs;
		in.codingEvidenceValid = codingValid;
		in.qualityPatternValid = view.available && !causal;
		in.qualityPatternCausalValid = view.available && causal;
		in.lateCarried = (horizonDecision_.level == HorizonLevel::LateCarryH4 && horizonDecision_.allowLateCarry);
		in.lateExpired = (horizonDecision_.lateStreak > kMaxLateCarryFrames);
		in.wiredToLiveRenderer = true;
		in.picturePassConnected = picturePassConnected_;
		lastProductInputs_ = in;
		snapshot_ = BuildLiveTdProductSnapshot(in);
		if (snapshot_.engineRequested)
			PublishHostLiveSnapshot(snapshot_.snapshot);

		const VpSkeleton::Admission::LatencyMode effLatencyMode = f.hasLatencyModeOverride
			? f.latencyMode
			: ((f.latencyMode != VpSkeleton::Admission::LatencyMode::Standard)
				? f.latencyMode
				: (f.settings != nullptr ? f.settings->latencyMode : f.latencyMode));
		const bool effBackwardOnly = f.backwardOnly ||
			(effLatencyMode == VpSkeleton::Admission::LatencyMode::Games);
		const int activeAhead = static_cast<int>(aheadDeclared_);
		int usableLead = 0;
		std::string boundBy;
		if (effBackwardOnly || horizonDecision_.backwardOnly)
		{
			usableLead = 0;
			boundBy = effBackwardOnly ? "games mode (backward-only)" : "horizon step-down";
		}
		else
		{
			const VpSkeleton::QueueWindowBoard* const board = f.windowBoard != nullptr
				? f.windowBoard
				: (demand != nullptr ? demand->WindowBoardOf(f.host) : nullptr);
			VpSkeleton::QueueWindow window;
			if (board != nullptr && board->Read(&window))
			{
				usableLead = (std::min)(activeAhead, static_cast<int>(window.aheadCompute));
				if (usableLead < ClampLookaheadFrames(rs.lookaheadFrames))
				{
					if (activeAhead < ClampLookaheadFrames(rs.lookaheadFrames))
						boundBy = "horizon";
					else if (window.aheadBinding == VpSkeleton::AheadBinding::Budget)
						boundBy = "budget";
					else if (window.aheadBinding == VpSkeleton::AheadBinding::Ceiling)
						boundBy = "ceiling";
					else
						boundBy = "queue/budget";
				}
			}
			else
			{
				usableLead = 0;
				boundBy = "queue/budget";
			}
		}
		usableLeadE_ = usableLead;
		aheadBoundBy_ = boundBy;

		productStatusTail_ = std::string(" | products: ") + QualityPattern::StatusText(view) + ", coding evidence: " +
			(in.codingEvidenceValid ? "available" : "absent") + ", " + focusNote + ", " + faceNote;
		if (lastPassRanWithCamCheck_)
		{
			if (!lastPassPrevCamValid_)
				productStatusTail_ += ", camera: absent/invalid";
			else if (lastPassWantedNextCam_ && !lastPassNextCamValid_)
				productStatusTail_ += ", camera: prev-only (next absent/invalid)";
			else
				productStatusTail_ += ", camera: valid";
		}
		if (fastObjProtectedCells > 0u)
			productStatusTail_ += ", fast objects: " + std::to_string(fastObjProtectedCells) + " cells protected";
		if (demand == nullptr)
		{
			productStatusTail_ += " | no skeleton module: the shared products are unavailable";
		}
		else
		{
			const std::string producer = demand->QualityPatternStatusOf(f.host);
			if (!producer.empty())
				productStatusTail_ += " | " + producer;
		}
	}

	void TdHostConnection::OnFrameLive(const Frame& f)
	{
		TdV2RuntimeSettings rs = f.settings != nullptr ? VpvTdV2Settings::ToTdV2RuntimeSettings(*f.settings) : TdV2RuntimeSettings();
		if (f.lookaheadFrames != 0)
			rs.lookaheadFrames = ClampLookaheadFrames(f.lookaheadFrames);
		const Config config = BuildTdV2Config(rs, f.originalPathway);   // Original -> Mode::Off
		const TdDependencyActivation dep = ResolveTdDependencies(rs, f.originalPathway, true);
		const VpSkeleton::Admission::LatencyMode effLatencyMode = f.hasLatencyModeOverride
			? f.latencyMode
			: ((f.latencyMode != VpSkeleton::Admission::LatencyMode::Standard)
				? f.latencyMode
				: (f.settings != nullptr ? f.settings->latencyMode : f.latencyMode));
		const bool effTdGamesMode = f.tdGamesMode || rs.gamesMode;
		const bool effBackwardOnly = f.backwardOnly ||
			(effLatencyMode == VpSkeleton::Admission::LatencyMode::Games);
		const bool tdRequested = (f.settings != nullptr && !f.originalPathway &&
			!HasTemporalDetailSlotOff(f.settings) && config.mode != Mode::Off && dep.enableAnalysisLane);
		if (!tdRequested || !ShouldProduceTdProducts(true, effLatencyMode, effTdGamesMode))
		{
			Release(gpu_ ? gpu_->ownerGpu : nullptr);
			if (f.syncFallback)
			{
				if (tdRequested)
				{
					QueuePriorityInput qpi;
					qpi.tdEnabled = true;
					qpi.latencyMode = effLatencyMode;
					qpi.tdGamesMode = effTdGamesMode;
					f.syncFallback(EvaluateQueuePriority(qpi).tdLatencyFallback);
				}
				else
				{
					f.syncFallback(FallbackCatalog::Released("product.temporal_detail"));
				}
				f.syncFallback(FallbackCatalog::Released("product.camera"));
				f.syncFallback(FallbackCatalog::Released("scratch_arena"));
			}
			return;
		}

		const int targetLead = effBackwardOnly ? 0 : ClampLookaheadFrames(rs.lookaheadFrames);
		if (!horizonInitialized_ || targetLead != lastConfiguredTargetLeadE_)
		{
			horizonLadder_.Reset(targetLead);
			horizonInitialized_ = true;
			horizonStepped_ = false;
			lastConfiguredTargetLeadE_ = targetLead;
		}

		Vpv::Skeleton::IExternalDemand* demand = f.demand != nullptr ? f.demand : Vpv::Skeleton::Demand();
		const bool faceWanted = demand != nullptr && f.host != nullptr && demand->FaceMaskWantedOf(f.host);
		if (!active_.exchange(true))
			TdProducts::AddRequestingHost();
		UpdateSnapshotHostKey(f.host);
		input_.sceneCut = f.sceneCut;
		++renderFrameGen_;
		hasOnFrameRenderGen_ = true;
		const double rx = (std::isfinite(f.rebaseFactorX) && f.rebaseFactorX > 0.0) ? f.rebaseFactorX : 1.0;
		const double ry = (std::isfinite(f.rebaseFactorY) && f.rebaseFactorY > 0.0) ? f.rebaseFactorY : 1.0;
		if (gpu_ && (std::fabs(rx - lastRebaseFactorX_) > 1e-6 || std::fabs(ry - lastRebaseFactorY_) > 1e-6))
		{
			gpu_->ForgetHistory(gpu_->ownerGpu);
			hasMainHistorySeq_ = false;
			lastMainHistorySeq_ = 0;
			lastMainOutPlanes_ = 0;
		}
		lastRebaseFactorX_ = rx;
		lastRebaseFactorY_ = ry;
		rebaseActive_ = f.rebaseActive;
		lastRebaseScaled_ = f.rebaseScaled;
		lastDeliveredW_ = f.width;
		lastDeliveredH_ = f.height;
		lastSourceW_ = f.sourceWidth;
		lastSourceH_ = f.sourceHeight;
		lastCropOriginX_ = f.cropOriginX;
		lastCropOriginY_ = f.cropOriginY;
		lastFaceWanted_ = faceWanted;
		mode_ = rs.mode;
		picturePassConnected_ = f.picturePassConnected;
		lastRuntimeSettings_ = rs;
		lastConfig_ = config;
		HorizonInput hin;
		hin.latencyMode = effLatencyMode;
		hin.tdEnabled = true;
		hin.tdGamesMode = effTdGamesMode;
		hin.targetLeadE = targetLead;
		if (!f.repeatOfPrevious || !horizonStepped_ || f.sceneCut ||
			effLatencyMode != lastLatencyMode_ || effTdGamesMode != lastTdGamesMode_)
		{
			standIns_.Reset();
			hin.spareBudgetShort = f.spareBudgetShort || liveSpareShortfall_;
			hin.farthestDerivativeMissing = f.farthestDerivativeMissing || liveFarthestMissing_;
			hin.renderHeadroomAllowsAssist = f.renderHeadroomAllowsAssist;
			hin.renderBudgetExceeded = f.renderBudgetExceeded;
			hin.sceneCut = f.sceneCut;
			liveSpareShortfall_ = false;
			liveFarthestMissing_ = false;

			horizonDecision_ = horizonLadder_.Step(hin, &standIns_);
			horizonStepped_ = true;
			lastLatencyMode_ = effLatencyMode;
			lastTdGamesMode_ = effTdGamesMode;
		}
		if (horizonDecision_.passthroughZero &&
			(effLatencyMode == VpSkeleton::Admission::LatencyMode::Competitive ||
			 (effLatencyMode == VpSkeleton::Admission::LatencyMode::Games && !hin.tdGamesMode)))
		{
			if (f.syncFallback && !horizonDecision_.fallback.id.empty())
				f.syncFallback(horizonDecision_.fallback);
			Release(gpu_ ? gpu_->ownerGpu : nullptr);
			return;
		}
		if (gpu_)
		{
			if (mode_ != Mode::On)
			{
				gpu_->lumaFallbackEngaged = false;
				gpu_->lumaFallbackReason.clear();
				gpu_->chromaFallbackEngaged = false;
				gpu_->chromaFallbackReason.clear();
				gpu_->lateCarryFallback = FallbackCatalog::Decision{};
			}
			else if (horizonDecision_.level != HorizonLevel::LateCarryH4)
			{
				gpu_->lateCarryFallback = FallbackCatalog::Decision{};
			}
		}
		SyncProductFallback(f.syncFallback);

		// Drive AheadDeclared() directly from UnifiedHorizonLadder::ActiveLeadE().
		const uint16_t requestedAhead = effBackwardOnly
			? 0u
			: static_cast<uint16_t>((std::max)(0, horizonLadder_.ActiveLeadE()));
		EnsureDemand(f, demand, faceWanted, requestedAhead);

		const int activeLeadOnFrame = horizonLadder_.ActiveLeadE();
		const uint8_t fullTierOnFrame = DeclaredFullTierForMode();
		const TdTier effectiveOnFrame = ResolveEffectiveOverloadTier(demand, fullTierOnFrame);
		if (demand != nullptr && declaredHost_ != nullptr)
		{
			const double declSlice = (activeLeadOnFrame > 0 && effectiveOnFrame != TdTier::OffBudget)
				? lastDeclaredSliceMs_
				: 0.0;
			demand->SetTdDeclaredSliceMs(declaredHost_, declSlice, fullTierOnFrame);
		}

		char sumBuf[128] = {};
		if (gpu_ && gpu_->ownerGpu != nullptr)
		{
			std::snprintf(sumBuf, sizeof(sumBuf), "%s, refs=%zu, carry=%s, bandRing=%llu/%llu",
				HorizonShortTag(horizonDecision_.level),
				gpu_->lastActiveRefs,
				gpu_->lastLateCarryApplied ? "late-carry" : (gpu_->lumaEngine.HasCarry() ? "warm" : "cold"),
				static_cast<unsigned long long>(gpu_->lastBandRingHits),
				static_cast<unsigned long long>(gpu_->lastBandRingMisses));
		}
		else
		{
			std::snprintf(sumBuf, sizeof(sumBuf), "%s, E=%d",
				HorizonShortTag(horizonDecision_.level), horizonDecision_.activeLeadE);
		}
		livePictureSummary_ = sumBuf;

		ReadProducts(f, demand, faceWanted, rs);
		RebuildStatusString();
	}

} // namespace TdV2
