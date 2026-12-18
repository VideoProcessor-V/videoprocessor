// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 GPU Staging & Aux — CPU ProcessFrame wrapper, ApplyChromaDeltaGpu, PrecomputeBandRingFrame, ComputeQualityEvidenceGpu.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/gpu/TdV2GpuInternal.h>

namespace TdV2
{
namespace Gpu
{
	GpuProcessResult TdV2GpuEngine::ProcessFrame(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const FrameProcessInput& in,
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
		StandInRegistry* standIns,
		const std::vector<uint8_t>* faceMaskOverride)
	{
		GpuProcessResult res;
		lastDispatchCount_ = 0;
		scratchShort_ = false;
		lastError_.clear();
		lastLumaActiveRefCount_ = 0;
		lastLumaRefRoles_[0] = -1;
		lastLumaRefRoles_[1] = -1;
		lastLumaRefRoles_[2] = -1;
		lastLumaFocusMapValid_ = false;

		const int w = in.receivedY.w;
		const int h = in.receivedY.h;
		res.outputY = in.receivedY;

		if (gpu != nullptr && ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);

		// Mode::Off -> reset any stale carry so Off->On never blends stale history, ZERO GPU dispatches, byte-identical passthrough.
		if (!cfg_.IsEnabled())
		{
			if (hasCarry_)
			{
				ResetCarry(gpu);
				res.carryReset = true;
			}
			if (w > 0 && h > 0 && !in.receivedY.Empty())
			{
				const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
				res.cellsW = (w + cellPx - 1) / cellPx;
				res.cellsH = (h + cellPx - 1) / cellPx;
				res.tdMaps.resize(static_cast<size_t>(res.cellsW) * static_cast<size_t>(res.cellsH));
				res.tdDelta = TdV2Plane(w, h, 0.0);
				res.outputClean = in.receivedY;
			}
			res.succeeded = true;
			return res;
		}

		auto failVisible = [&](const std::string& msg, StandInKind kind) -> GpuProcessResult
		{
			lastError_ = msg;
			res.lastError = msg;
			res.succeeded = false;
			++failures_;
			if (standIns != nullptr)
				standIns->Engage(kind, msg.c_str());
			return res;
		};

		if (w <= 0 || h <= 0 || in.receivedY.Empty())
			return failVisible("TdV2GpuEngine empty receivedY input", StandInKind::GpuDispatchFailed);

		const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
		const int grainCellPx = cfg_.grainCellPx > 0 ? cfg_.grainCellPx : cellPx;
		res.cellsW = (w + cellPx - 1) / cellPx;
		res.cellsH = (h + cellPx - 1) / cellPx;
		const size_t numCells = static_cast<size_t>(res.cellsW) * static_cast<size_t>(res.cellsH);
		res.tdMaps.resize(numCells);
		res.tdDelta = TdV2Plane(w, h, 0.0);

		if (gpu == nullptr || dispatch == nullptr)
			return failVisible("TdV2GpuEngine null pl_gpu or pl_dispatch", StandInKind::GpuDispatchFailed);
		if (ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);
		ownerGpu_ = gpu;

		if (!(PeakCodeForBits(cfg_.sourceBits) > 0.0) || !in.psdShape.IsValid())
		{
			ResetCarry(gpu);
			res.carryReset = true;
			res.nonFiniteCells = numCells;
			return failVisible(
				!(PeakCodeForBits(cfg_.sourceBits) > 0.0)
					? "TdV2GpuEngine invalid sourceBits"
					: "TdV2GpuEngine invalid/non-finite psdShape",
				StandInKind::NonFiniteClosure);
		}

		if (cfg_.enableLongAnchor && standIns != nullptr)
			standIns->Engage(StandInKind::LongPairDrift, "enableLongAnchor requested; 1-session long pair pending");

		bool fadeNonFinite = false;
		const double effFadeKeep = ResolveFadeKeep(in.fadeKeep, fadeNonFinite);
		if (fadeNonFinite)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine non-finite fadeKeep; failing closed to 0.0");
			res.nonFiniteCells = numCells;
		}
		const bool isFadeActive = (effFadeKeep > 0.0 && effFadeKeep < 1.0);
		const bool effectiveCut = in.isCutOrSpanInvalid || (effFadeKeep <= 0.0);

		// s3.5 Resync / Discontinuity / Seek: full cold-start flush WITHOUT seeding frame 0!
		if (in.isResync)
		{
			ResetCarry(gpu);
			res.carryReset = true;
			res.resyncReset = true;
			hasLastSeq_ = true;
			lastSeq_ = in.seq;
			res.succeeded = true;
			return res;
		}

		// s3.5 Flash / Strobe (P4): preserve pre-flash bank & carry untouched; abstain cleanly (K = 0)!
		if (in.isFlash && !effectiveCut)
		{
			res.flashAbstained = true;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::FlashFrameAbstained, "TdV2GpuEngine P4 flash abstained (K=0, bank preserved)");
			if (hasAnchor_ && !in.isPulldownRepeat)
			{
				++anchorAgeFrames_;
				BreakAnchorHomographyOnFlash(anchorHomography_);
			}
			hasLastSeq_ = true;
			lastSeq_ = in.seq;
			res.succeeded = true;
			return res;
		}

		const ActiveRect effActive = in.activeRect.Empty()
			? ActiveRect::Full(w, h)
			: in.activeRect.ClampedTo(w, h);
		// H6: Cut / invalid span, fadeKeep <= 0, resolution/active-rect change, seek, or non-consecutive frame sequence resets carry AND anchor!
		const bool hasPersistentTemporalState = hasCarry_ || hasAnchor_;
		const bool seqDiscontinuous = hasPersistentTemporalState && hasLastSeq_ &&
			!(in.seq == 0 && lastSeq_ == 0) &&
			(in.seq != lastSeq_ + 1);
		const bool dimChanged = (hasCarry_ && (carryW_ != w || carryH_ != h)) ||
		                        (hasAnchor_ && (anchorW_ != w || anchorH_ != h));
		const bool activeChanged = (hasCarry_ && !(carryActive_ == effActive)) ||
		                           (hasAnchor_ && !(anchorActive_ == effActive)) ||
		                           (!lastProcessedActive_.Empty() && !(lastProcessedActive_ == effActive));
		if (effectiveCut || seqDiscontinuous || dimChanged || activeChanged)
		{
			ResetCarry(gpu);
			res.carryReset = true;
		}
		if (isFadeActive && cfg_.enableDpbDetailBankV2 && standIns != nullptr)
			standIns->Engage(StandInKind::CadenceSuspendedFade, "TdV2GpuEngine U7 fade active (bank frozen)");
		if (in.isPulldownRepeat)
			res.pulldownRepeatSkipped = true;

		// Validate receivedY finite upfront (matches TdV2ReferenceEngine fail-closed behavior).
		for (double val : in.receivedY.v)
		{
			if (!std::isfinite(val))
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine non-finite receivedY");
				ResetCarry(gpu);
				res.carryReset = true;
				res.nonFiniteCells = numCells;
				res.succeeded = true;
				return res;
			}
		}

		const ActiveRect active = in.activeRect.Empty()
			? ActiveRect::Full(w, h)
			: in.activeRect.ClampedTo(w, h);

		// Layer 1: Grain-free clean validation (ownGrain = recY - curClean is computed on GPU in fused Pass 4!).
		const bool hasCleanSplit = (in.hasCleanSplit && !in.cleanY.Empty() && in.cleanY.w == w && in.cleanY.h == h);
		if (hasCleanSplit)
		{
			for (double cv : in.cleanY.v)
			{
				if (!std::isfinite(cv))
				{
					if (standIns != nullptr)
						standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine non-finite cleanY");
					ResetCarry(gpu);
					res.carryReset = true;
					res.nonFiniteCells = numCells;
					res.succeeded = true;
					return res;
				}
			}
			res.outputClean = in.cleanY;
		}
		else
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::P10gGrainSeparator, "no upstream P10g split supplied");
			res.outputClean = in.receivedY;
		}

		// P-TD C8/C8b (owner 12-05 O2): no upstream split -> receivedY (grain included) is NOT written to carry/anchor/bank,
		// the existing carry is invalidated and the fine band stays untouched (per-frame L+M-only).
		const bool carryWritesAllowed = hasCleanSplit;
		if (!hasCleanSplit)
		{
			res.noSplitFineBandUntouched = true;
			hasCarry_ = false;
			if (standIns != nullptr)
			{
				standIns->Engage(StandInKind::NoSplitFineBandUntouched, "TdV2GpuEngine::ProcessFrame no split: fine band untouched");
				standIns->Engage(StandInKind::NoSplitCarryAndBankSkipped, "TdV2GpuEngine::ProcessFrame no split: carry/bank skipped");
			}
		}

		const TdV2Plane& curCleanPlane = hasCleanSplit ? in.cleanY : in.receivedY;

		const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		const pl_fmt fmtTdMaps = VpSkeleton::PlTexBackend::FindFormat(gpu, kTdMapsTexFormat);
		if (!fmtR32 || !fmtRG32 || !fmtRGBA32 || !fmtTdMaps)
		{
			const bool hadCarry = hasCarry_;
			ResetCarry(gpu);
			res.carryReset = res.carryReset || hadCarry;
			return failVisible("TdV2GpuEngine required texture formats unsupported on pl_gpu", StandInKind::GpuDispatchFailed);
		}

		// Assemble active references BEFORE acquiring ScratchArena or full IO textures so seed/cut frames
		// (refCount == 0, 0 dispatches) never needlessly allocate scratch or trip GpuScratchShortage (M3).
		std::array<ActiveRefSpec, kMaxGpuRefs> refSpecs{};
		int refCount = 0;

		auto tryAddRefSpec = [&](const TdV2Plane* refClean, bool useCarry, int motionSlot, int refRole, const CellMotionField* mf, bool exactCopy,
		                         const Homography3x3& camH = Homography3x3{}, pl_tex explicitGpuTex = nullptr,
		                         const std::vector<double>* focusConf = nullptr,
		                         int frameSpan = 1) -> bool
		{
			if (!useCarry && explicitGpuTex == nullptr)
			{
				if (refClean == nullptr || refClean->Empty() || refClean->w != w || refClean->h != h)
					return false;
			}
			else if (useCarry && (!hasCarry_ || carryW_ != w || carryH_ != h || carryCleanTex_ == nullptr))
			{
				return false;
			}
			if (refCount >= kMaxGpuRefs)
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::TierSteppedDown, "TdV2GpuEngine 3-ref slot cap: 4th ref omitted");
				return false;
			}

			ActiveRefSpec spec;
			spec.cpuClean = refClean;
			spec.gpuCleanTex = useCarry ? carryCleanTex_ : explicitGpuTex;
			spec.useGpuCarry = useCarry || (explicitGpuTex != nullptr);
			spec.motionSlot = motionSlot;
			spec.refRole = refRole;
			spec.frameSpan = NormalizeFrameSpan(frameSpan);
			spec.isExactCopy = exactCopy;
			spec.cameraHomography = camH;
			spec.focusConfidence = focusConf;

			if (mf == nullptr)
			{
				// H9 (plan s1.2 L108 L4): NEVER synthesize whole-frame Still blend when motion field is missing!
				++res.motionStandInRefs;
				if (standIns != nullptr)
				{
					standIns->Engage(StandInKind::MissingMotionNoWholeBlend, "null motion field; ref skipped (no whole-frame Still blend)");
					standIns->Engage(StandInKind::MotionFieldStandIn, "null motion field; ref skipped");
				}
				return false;
			}
			else if (!mf->IsWellFormed(res.cellsW, res.cellsH))
			{
				++res.motionStandInRefs;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::MotionFieldStandIn, "dimension-mismatched motion field; ref rejected");
				return false;
			}
			else
			{
				spec.motion = mf;
			}
			refSpecs[static_cast<size_t>(refCount++)] = spec;
			return true;
		};

		auto pickUnusedSlot = [&](int preferred0, int preferred1, int preferred2) -> int
		{
			const int prefs[3] = { preferred0, preferred1, preferred2 };
			for (int s : prefs)
			{
				bool used = false;
				for (int ri = 0; ri < refCount; ++ri)
					if (refSpecs[static_cast<size_t>(ri)].motionSlot == s) { used = true; break; }
				if (!used) return s;
			}
			return preferred0;
		};

		int anchoredCarryRefIdx = -1;
		const int maxAnchorAge = cfg_.enableDpbDetailBankV2
			? (cfg_.maxDpbBankAgeFrames > 0 ? cfg_.maxDpbBankAgeFrames : 4 * kContractBackRefs)
			: (cfg_.maxAnchorAgeFrames > 0 ? cfg_.maxAnchorAgeFrames : kContractBackRefs);
		if (hasAnchor_ && (anchorAgeFrames_ > maxAnchorAge || anchorW_ != w || anchorH_ != h || !(anchorActive_ == effActive)))
		{
			hasAnchor_ = false;
			anchorW_ = 0;
			anchorH_ = 0;
			anchorActive_ = ActiveRect{};
			anchorAgeFrames_ = 0;
			anchorHomography_ = Homography3x3{};
		}

		// Pass 3C / PROD-9.5: Compose single-resample camera homography H_{cur->key} on unique non-repeat frames;
		// any missing/invalid/singular step invalidates the chain cleanly until re-anchor.
		if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking &&
		    hasAnchor_ && !in.isPulldownRepeat)
		{
			if (!AdvanceAnchorHomography(anchorHomography_, in.stepCameraHomography, anchorAgeFrames_,
			                             active.x0, active.y0, active.x1, active.y1) &&
			    standIns != nullptr)
			{
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine composed anchorHomography degenerate/non-finite");
			}
		}

		// Pass 3A adaptive-K & budget-protection controller (HIGH-3: 1:1 CPU parity on covMf, camera-relative speed & enableHardFbOcclusionGate!).
		double activeTileFracCpu = 1.0;
		if (in.activeTileFractionOverride >= 0.0 && std::isfinite(in.activeTileFractionOverride))
		{
			activeTileFracCpu = RampMath::Clamp01(in.activeTileFractionOverride);
		}
		else if (numCells > 0)
		{
			const CellMotionField* covMf = (in.prevPeak.motion != nullptr && in.prevPeak.motion->IsWellFormed(res.cellsW, res.cellsH))
				? in.prevPeak.motion
				: ((in.nextPeak.motion != nullptr && in.nextPeak.motion->IsWellFormed(res.cellsW, res.cellsH))
					? in.nextPeak.motion
					: nullptr);
			size_t actC = 0;
			for (int cy = 0; cy < res.cellsH; ++cy)
			{
				const int py0 = cy * cellPx;
				const int py1 = (std::min)(h, py0 + cellPx);
				if (py1 <= active.y0 || py0 >= active.y1) continue;
				for (int cx = 0; cx < res.cellsW; ++cx)
				{
					const int px0 = cx * cellPx;
					const int px1 = (std::min)(w, px0 + cellPx);
					if (px1 <= active.x0 || px0 >= active.x1) continue;
					const size_t ci = static_cast<size_t>(cy) * res.cellsW + cx;
					if (in.faceMask != nullptr && ci < in.faceMask->size() && (*in.faceMask)[ci] != 0u) continue;
					if (covMf != nullptr)
					{
						if (covMf->valid[ci] == 0u || covMf->cls[ci] == RegionMotionClass::Overlay) continue;
						if (cfg_.enableHardFbOcclusionGate && ci < covMf->fbErrorPx.size() &&
						    std::isfinite(covMf->fbErrorPx[ci]) && covMf->fbErrorPx[ci] > kHardFbOcclusionPx)
							continue;
						if (covMf->cls[ci] == RegionMotionClass::Object)
						{
							const double relSpd = std::hypot(covMf->vx[ci] - covMf->camVx[ci], covMf->vy[ci] - covMf->camVy[ci]);
							if (!std::isfinite(relSpd) || (!cfg_.enableEvidenceMotionGate && relSpd >= kFastObjectCutoffPx)) continue;
						}
					}
					++actC;
				}
			}
			activeTileFracCpu = static_cast<double>(actC) / static_cast<double>(numCells);
		}
		bool anyPerRefWarmCpu = false;
		if (cfg_.enableAsymmetricBlindC)
		{
			for (const auto& h : a2eHistoryPerRef_)
				if (h.HasValidHistory()) { anyPerRefWarmCpu = true; break; }
		}
		const bool a2eWarmCpu = a2eHistory_.HasValidHistory() || anyPerRefWarmCpu || in.hasStepPrior;
		const AdaptiveKDecision adaptiveKCpu = ResolveAdaptiveKCap(
			cfg_, w, h, static_cast<int>(in.frameRole), in.isConfirmedPeak, activeTileFracCpu, coverageAdaptiveState_, a2eWarmCpu);
		res.activeTileFraction = adaptiveKCpu.activeTileFraction;
		res.effectiveKCap = adaptiveKCpu.maxExternalRefs;
		res.auto4k60SingleRefActive = adaptiveKCpu.auto4k60Active;
		res.roleAdaptiveKReduced = adaptiveKCpu.roleAdaptiveReduced;
		res.coverageAdaptiveKCapped = adaptiveKCpu.coverageAdaptiveCapped;
		if (standIns != nullptr)
		{
			if (adaptiveKCpu.auto4k60Active)
				standIns->Engage(StandInKind::Auto4k60SingleRefCap, "4K50/60p auto K=1 cap active");
			if (adaptiveKCpu.roleAdaptiveReduced)
				standIns->Engage(StandInKind::RoleAdaptiveKReduced,
					adaptiveKCpu.maxExternalRefs == 0 ? "clean peak K=0 passthrough" : "shallow-dip K=1 cap");
			if (adaptiveKCpu.coverageAdaptiveCapped)
				standIns->Engage(StandInKind::CoverageAdaptiveKCapped, "active-tile coverage hysteresis K=2->1 cap");
		}

		if (!effectiveCut && adaptiveKCpu.maxExternalRefs > 0)
		{
			if (in.prevPeak.cleanPlane != nullptr && refCount < adaptiveKCpu.maxExternalRefs)
				tryAddRefSpec(in.prevPeak.cleanPlane, false, 0, 0, in.prevPeak.motion, in.prevPeak.isExactCopyOfCurrent, in.prevPeak.ResolvedCameraHomography(), nullptr, in.prevPeak.focusConfidence, in.prevPeak.frameSpan);
			if (in.nextPeak.cleanPlane != nullptr && refCount < adaptiveKCpu.maxExternalRefs)
				tryAddRefSpec(in.nextPeak.cleanPlane, false, 1, 1, in.nextPeak.motion, in.nextPeak.isExactCopyOfCurrent, in.nextPeak.ResolvedCameraHomography(), nullptr, in.nextPeak.focusConfidence, in.nextPeak.frameSpan);
			if (in.prevPeak2.cleanPlane != nullptr && refCount < adaptiveKCpu.maxExternalRefs)
			{
				const int p2Slot = pickUnusedSlot(1, 2, 0);
				tryAddRefSpec(in.prevPeak2.cleanPlane, false, p2Slot, static_cast<int>(RefRole::PrevPeak2), in.prevPeak2.motion, in.prevPeak2.isExactCopyOfCurrent, in.prevPeak2.ResolvedCameraHomography(), nullptr, in.prevPeak2.focusConfidence, in.prevPeak2.frameSpan);
			}
			const bool anchorDuplicatesPrevPeak =
				(in.prevPeak.cleanPlane != nullptr) &&
				(anchorAgeFrames_ <= 1 || MatchesAnchorSampleSig(*in.prevPeak.cleanPlane));
			const bool anchorDuplicatesPrevPeak2 =
				(in.prevPeak2.cleanPlane != nullptr) &&
				MatchesAnchorSampleSig(*in.prevPeak2.cleanPlane);
			if (cfg_.enableAnchoredCarry && hasAnchor_ && !anchorDuplicatesPrevPeak && !anchorDuplicatesPrevPeak2 &&
			    anchorCleanTex_ != nullptr && anchorW_ == w && anchorH_ == h &&
			    anchorAgeFrames_ >= 1 && anchorAgeFrames_ <= maxAnchorAge)
			{
				const int aSlot = pickUnusedSlot(2, 1, 0);
				const Homography3x3 ancCamH = (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && anchorHomography_.valid)
					? anchorHomography_
					: Homography3x3{};
				const int reqAncSpan = NormalizeFrameSpan(in.anchorFrameSpan);
				const int effAncSpan = reqAncSpan > 1 ? reqAncSpan : (anchorAgeFrames_ > 0 ? anchorAgeFrames_ : 1);
				if (tryAddRefSpec(nullptr, false, aSlot, static_cast<int>(RefRole::PrevPeak2), in.hasAnchorComposedMotion ? &in.anchorComposedMotion : nullptr, false, ancCamH, anchorCleanTex_, nullptr, effAncSpan))
				{
					anchoredCarryRefIdx = refCount - 1;
					res.anchoredCarryUsed = true;
					res.carryUsed = true;
					if (ancCamH.valid)
						res.dpbHomographyUsed = true;
					else if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && standIns != nullptr)
						standIns->Engage(StandInKind::AnchorHomographyChainAbsent, "TdV2GpuEngine anchored carry active without valid composed anchorHomography");
				}
			}
			else if (cfg_.enableCarryForward && hasCarry_ && carryW_ == w && carryH_ == h)
			{
				const int cSlot = pickUnusedSlot(2, 1, 0);
				if (tryAddRefSpec(nullptr, true, cSlot, static_cast<int>(RefRole::Carry), in.hasCarryMotion ? &in.carryMotion : nullptr, false, Homography3x3{}, nullptr, in.carryFocusConfidence, in.carryFrameSpan))
					res.carryUsed = true;
			}
		}

		const std::vector<uint8_t>* effFaceMask = (faceMaskOverride != nullptr) ? faceMaskOverride : Detail::TryGetFaceMask(in);

		res.activeRefCount = static_cast<size_t>(refCount);

		// First frame / cut frame with no references: seed ONLY carryCleanTex_ directly (0 dispatches, 0 scratch).
		// MEDIUM-1: Never overwrite carryCleanTex_ on a 3:2 pulldown repeat!
		if (refCount == 0)
		{
			if (!in.isPulldownRepeat && carryWritesAllowed)
			{
				if (!Detail::EnsureTex(gpu, carryCleanTex_, w, h, fmtR32, true, true, true, false) ||
				    !Detail::UploadPlaneR32F(gpu, carryCleanTex_, curCleanPlane))
				{
					const bool hadCarry = hasCarry_;
					ResetCarry(gpu);
					res.carryReset = res.carryReset || hadCarry;
					return failVisible("TdV2GpuEngine carry seed upload failed", StandInKind::GpuDispatchFailed);
				}
				hasCarry_ = true;
				carryW_ = w;
				carryH_ = h;
				carryActive_ = effActive;
			}
			if (effFaceMask != nullptr && !effFaceMask->empty())
			{
				if (effFaceMask->size() != numCells && standIns != nullptr)
				{
					standIns->Engage(
						StandInKind::FaceMaskSizeMismatch,
						effFaceMask->size() < numCells
							? "TdV2GpuEngine faceMask undersized vs cell grid; masking trailing cells fail-closed"
							: "TdV2GpuEngine faceMask oversized vs cell grid");
				}
				for (size_t i = 0; i < numCells; ++i)
					if (i >= effFaceMask->size() || (*effFaceMask)[i] != 0u) ++res.faceMaskedCells;
				if (res.faceMaskedCells > 0 && standIns != nullptr)
					standIns->Engage(StandInKind::FaceNonRigidMask);
			}
						if (!carryWritesAllowed && in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive)
				++res.noSplitCarrySkips; // P-TD C8: anchor/bank not re-seeded without a split
			if (in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive && !in.isPulldownRepeat && carryWritesAllowed)
			{
				if (Detail::EnsureTex(gpu, anchorCleanTex_, w, h, fmtR32, true, true, true, false) &&
				    Detail::UploadPlaneR32F(gpu, anchorCleanTex_, curCleanPlane))
				{
					hasAnchor_ = true;
					anchorW_ = w;
					anchorH_ = h;
					anchorActive_ = effActive;
					anchorAgeFrames_ = 1;
					anchorHomography_ = AnchorHomographyAtReanchor(in.stepCameraHomography);
					anchorSourceTex_ = nullptr;
					ancBarSlot_ = 0;
					anchorPrecSlot_ = 0;
					RecordAnchorSampleSig(curCleanPlane);
					const bool r32Blittable = ((fmtR32->caps & PL_FMT_CAP_BLITTABLE) != 0);
					if (Detail::EnsureTex(gpu, anchorBarredTex_[0], res.cellsW, res.cellsH, fmtR32, true, true, true, false, r32Blittable))
						Detail::ClearTexZeroR32WithScratch(gpu, anchorBarredTex_[0], res.cellsW, res.cellsH, scratchZeroBuf_);
					if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
					    Detail::EnsureTex(gpu, anchorPrecTex_[0], res.cellsW, res.cellsH, fmtRG32, true, true, true, true))
					{
						const double dS = DepthScale(cfg_.sourceBits);
						const double bqVar = (dS * dS) / 12.0;
						const float pInit = (bqVar > 1e-12) ? static_cast<float>(1.0 / bqVar) : 1.0f;
						scratchFloatBuf_.assign(numCells * 2u, 0.0f);
						for (size_t i = 0; i < numCells; ++i) scratchFloatBuf_[i * 2u] = pInit;
						Detail::UploadFloats(gpu, anchorPrecTex_[0], scratchFloatBuf_.data());
					}
				}
			}
			else if (in.isConfirmedPeak && isFadeActive)
			{
				res.fadeFrozenBank = true;
			}
			else if (hasAnchor_ && !in.isPulldownRepeat)
			{
				++anchorAgeFrames_;
			}
			hasLastSeq_ = true;
			lastSeq_ = in.seq;
			res.succeeded = true;
			return res;
		}

		// Validate coding step prior upfront (mirrors TdV2ReferenceEngine.h !a2Stats.valid early closure 1:1).
		const Detail::ResolvedA2StepPrior a2 = Detail::ResolveA2StepPrior(
			in.hasStepPrior, in.estimatedStepDelta, in.deadZonePhi, in.zeroCoeffFraction, standIns, cfg_.sourceBits);
		if (!a2.stats.valid)
		{
			if (standIns != nullptr)
			{
				if (a2.inputNonFinite)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine non-finite A2 step/phi stats");
				standIns->Engage(StandInKind::A2StatsInvalid, "invalid stepDelta/deadZonePhi/zeroFrac; delta closed to 0");
			}
			res.a2InvalidCells = numCells;
			if (a2.inputNonFinite)
				res.nonFiniteCells = numCells;
			for (size_t ci = 0; ci < numCells; ++ci)
			{
				res.tdMaps[ci] = TdMapsView::Block{};
				res.tdMaps[ci].f[TdMapsView::kLightGain] = 1.0f;
			}
			if (carryWritesAllowed)
			{
				if (!Detail::EnsureTex(gpu, carryCleanTex_, w, h, fmtR32, true, true, true, false) ||
				    !Detail::UploadPlaneR32F(gpu, carryCleanTex_, curCleanPlane))
				{
					const bool hadCarry = hasCarry_;
					ResetCarry(gpu);
					res.carryReset = res.carryReset || hadCarry;
					return failVisible("TdV2GpuEngine carry seed upload failed on invalid A2 stats", StandInKind::GpuDispatchFailed);
				}
				hasCarry_ = true;
				carryW_ = w;
				carryH_ = h;
				carryActive_ = effActive;
			}
			else
			{
				++res.noSplitCarrySkips; // P-TD C8: no upstream split -> carry not seeded with grain-bearing receivedY
			}
						if (!carryWritesAllowed && in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive)
				++res.noSplitCarrySkips; // P-TD C8: anchor/bank not re-seeded without a split
			if (in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive && !in.isPulldownRepeat && carryWritesAllowed)
			{
				if (Detail::EnsureTex(gpu, anchorCleanTex_, w, h, fmtR32, true, true, true, false) &&
				    Detail::UploadPlaneR32F(gpu, anchorCleanTex_, curCleanPlane))
				{
					hasAnchor_ = true;
					anchorW_ = w;
					anchorH_ = h;
					anchorActive_ = effActive;
					anchorAgeFrames_ = 1;
					anchorHomography_ = AnchorHomographyAtReanchor(in.stepCameraHomography);
					anchorSourceTex_ = nullptr;
					ancBarSlot_ = 0;
					anchorPrecSlot_ = 0;
					RecordAnchorSampleSig(curCleanPlane);
					const bool r32Blittable = ((fmtR32->caps & PL_FMT_CAP_BLITTABLE) != 0);
					if (Detail::EnsureTex(gpu, anchorBarredTex_[0], res.cellsW, res.cellsH, fmtR32, true, true, true, false, r32Blittable))
						Detail::ClearTexZeroR32WithScratch(gpu, anchorBarredTex_[0], res.cellsW, res.cellsH, scratchZeroBuf_);
					if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
					    Detail::EnsureTex(gpu, anchorPrecTex_[0], res.cellsW, res.cellsH, fmtRG32, true, true, true, true))
					{
						const double dS = DepthScale(cfg_.sourceBits);
						const double bqVar = (dS * dS) / 12.0;
						const float pInit = (bqVar > 1e-12) ? static_cast<float>(1.0 / bqVar) : 1.0f;
						scratchFloatBuf_.assign(numCells * 2u, 0.0f);
						for (size_t i = 0; i < numCells; ++i) scratchFloatBuf_[i * 2u] = pInit;
						Detail::UploadFloats(gpu, anchorPrecTex_[0], scratchFloatBuf_.data());
					}
				}
			}
			else if (in.isConfirmedPeak && isFadeActive)
			{
				res.fadeFrozenBank = true;
			}
			else if (hasAnchor_ && !in.isPulldownRepeat)
			{
				++anchorAgeFrames_;
			}
			hasLastSeq_ = true;
			lastSeq_ = in.seq;
			res.succeeded = true;
			return res;
		}

		// Upload current frame inputs (inOwnGrainTex_ eliminated: computed on GPU as recY - curClean!).
		if (!Detail::EnsureTex(gpu, inRecYTex_, w, h, fmtR32, true, false, true, false) ||
		    !Detail::UploadPlaneR32F(gpu, inRecYTex_, in.receivedY))
		{
			const bool hadCarry = hasCarry_;
			ResetCarry(gpu);
			res.carryReset = res.carryReset || hadCarry;
			return failVisible("TdV2GpuEngine receivedY upload failed", StandInKind::GpuDispatchFailed);
		}
		pl_tex curCleanTex = inRecYTex_;
		if (hasCleanSplit)
		{
			if (!Detail::EnsureTex(gpu, inCleanYTex_, w, h, fmtR32, true, false, true, false) ||
			    !Detail::UploadPlaneR32F(gpu, inCleanYTex_, curCleanPlane))
			{
				const bool hadCarry = hasCarry_;
				ResetCarry(gpu);
				res.carryReset = res.carryReset || hadCarry;
				return failVisible("TdV2GpuEngine cleanY upload failed", StandInKind::GpuDispatchFailed);
			}
			curCleanTex = inCleanYTex_;
		}

		// Optional explicit Field B CodecModel prediction P_B (M1: validate dimensions & upload to GPU).
		pl_tex codecModelPbTex = nullptr;
		if (in.codecModelPb != nullptr)
		{
			if (in.codecModelPb->Empty() || in.codecModelPb->w != w || in.codecModelPb->h != h)
			{
				const bool hadCarry = hasCarry_;
				ResetCarry(gpu);
				res.carryReset = res.carryReset || hadCarry;
				return failVisible("TdV2GpuEngine codecModelPb dimension mismatch", StandInKind::GpuDispatchFailed);
			}
			if (!Detail::EnsureTex(gpu, inCodecModelPbTex_, w, h, fmtR32, true, false, true, false) ||
			    !Detail::UploadPlaneR32F(gpu, inCodecModelPbTex_, *in.codecModelPb))
			{
				const bool hadCarry = hasCarry_;
				ResetCarry(gpu);
				res.carryReset = res.carryReset || hadCarry;
				return failVisible("TdV2GpuEngine codecModelPb upload failed", StandInKind::GpuDispatchFailed);
			}
			codecModelPbTex = inCodecModelPbTex_;
		}

		// Ensure host-readable output staging textures for ProcessFrame readback.
		if (!Detail::EnsureTex(gpu, outYTex_, w, h, fmtR32, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outCleanTex_, w, h, fmtR32, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outDeltaTex_, w, h, fmtRG32, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outTdMapsTex_, res.cellsW, 3 * res.cellsH, fmtTdMaps, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outDiagFlagsTex_, res.cellsW, res.cellsH, fmtRGBA32, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outGuardCellTex_, res.cellsW, res.cellsH, fmtRG32, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outWarpDiagTex_, res.cellsW, res.cellsH, fmtRG32, true, true, false, true))
		{
			const bool hadCarry = hasCarry_;
			ResetCarry(gpu);
			res.carryReset = res.carryReset || hadCarry;
			return failVisible("TdV2GpuEngine output texture allocation failed", StandInKind::GpuDispatchFailed);
		}

		CoreDispatchParams p{};
		p.seq = in.seq;
		p.w = w;
		p.h = h;
		p.cellsW = res.cellsW;
		p.cellsH = res.cellsH;
		p.cellPx = cellPx;
		p.grainCellPx = grainCellPx;
		p.active = active;
		p.recYTex = inRecYTex_;
		p.curCleanTex = curCleanTex;
		p.hasCleanSplit = hasCleanSplit;
		p.auto4k60LmOnlyActive = adaptiveKCpu.auto4k60LmOnlyActive;
		p.retainedGrainVar = &in.retainedGrainVar;
		p.cellStepScale = &in.cellStepScale;
		p.explicitFocusChangeCells = in.explicitFocusChangeCells;
		p.explicitDefocusedCells = Detail::TryGetExplicitDefocusedCells(in);
		p.faceMask = effFaceMask;
		p.fastObjectMask = in.fastObjectMask;
		p.codecModelPbTex = codecModelPbTex;
		p.p11FocusConfidence = in.p11FocusConfidence;
		p.p12TextureDensity = in.p12TextureDensity;
		p.edgeMapCells = in.edgeMapCells;
		p.edgeMapPlane = in.edgeMapPlane;
		p.a2 = a2;
		p.hasStepPrior = in.hasStepPrior;
		p.psdShape = in.psdShape;
		p.fadeKeep = effFadeKeep;
		p.transformIdentified8x8 = in.transformIdentified8x8;
		p.frameRole = in.frameRole;
		p.isConfirmedPeak = in.isConfirmedPeak;
		p.isPulldownRepeat = in.isPulldownRepeat;
		p.stepCameraHomography = in.stepCameraHomography;
		p.anchoredCarryRefIdx = anchoredCarryRefIdx;
		p.hasAnchorComposedMotion = in.hasAnchorComposedMotion;
		p.anchorComposedMotion = in.hasAnchorComposedMotion ? &in.anchorComposedMotion : nullptr;
		p.hasDirectPeakToPeakMotion = in.hasDirectPeakToPeakMotion;
		p.directPeakToPeakMotion = in.hasDirectPeakToPeakMotion ? &in.directPeakToPeakMotion : nullptr;
		p.outYTex = outYTex_;
		p.outCleanTex = outCleanTex_;
		p.outDeltaTex = outDeltaTex_;
		p.outTdMapsTex = outTdMapsTex_;
		p.outDiagFlagsTex = outDiagFlagsTex_;
		p.outGuardCellTex = outGuardCellTex_;
		p.outWarpDiagTex = outWarpDiagTex_;
		p.readbackCellDiag = true;

		CoreDispatchOutcome oc{};
		if (!ExecuteGpuCore(gpu, dispatch, p, refSpecs.data(), refCount, arena, oc, standIns))
		{
			res.carryReset = res.carryReset || oc.carryReset;
			res.scratchShort = oc.scratchShort;
			res.lastError = lastError_;
			res.succeeded = false;
			return res;
		}

		res.dispatchCount = oc.dispatches;
		res.guardViolationCells = oc.guardViolationCells;
		res.guardUnreachableCells = oc.guardUnreachableCells;
		res.focusVetoCells = oc.focusVetoCells;
		res.faceMaskedCells = oc.faceMaskedCells;
		res.nonFiniteCells = oc.nonFiniteCells;
		res.singularCells = oc.singularCells;
		res.singleRefA2Cells = oc.singleRefA2Cells;
		res.borderBilinearPixels = oc.borderBilinearPixels;
		res.usedNorm16Bands = oc.usedNorm16Bands;
		res.bandRingHits = oc.bandRingHits;
		res.bandRingMisses = oc.bandRingMisses;
		res.bandRingServedRefs = oc.bandRingServedRefs;
		res.bandRingWarpFallbackRefs = oc.bandRingWarpFallbackRefs;
		res.tdMapsResidualSaturatedCells = oc.tdMapsResidualSaturatedCells;
		res.voterCarryVetoCells = oc.voterCarryVetoCells;
		res.dpbKalmanUpdatedCells = oc.dpbKalmanUpdatedCells;
		res.fadeFrozenBank = res.fadeFrozenBank || oc.fadeFrozenBank;
		res.realTimeLmOnlyActive = oc.realTimeLmOnlyActive;
		res.noSplitCarrySkips += oc.noSplitCarrySkips;
		res.noSplitFineBandUntouched = res.noSplitFineBandUntouched || oc.noSplitFineBandUntouched;
		res.fastObjectMaskedCells = oc.fastObjectMaskedCells;
		res.tdMaps = std::move(oc.tdMaps);

		// Download full-res planes (Mode::Shadow skips outYTex_ download since outputY == receivedY bit-exact!).
		bool anyBoundEngaged = false;
		if (cfg_.ModifiesPixels())
		{
			TdV2Plane gpuOutY;
			if (!Detail::DownloadPlaneR32F(gpu, outYTex_, w, h, gpuOutY))
			{
				const bool hadCarry = hasCarry_;
				ResetCarry(gpu);
				res.carryReset = res.carryReset || hadCarry;
				return failVisible("TdV2GpuEngine outputY download failed", StandInKind::GpuDispatchFailed);
			}
			res.outputY = std::move(gpuOutY);
		}
		if (!Detail::DownloadPlaneR32F(gpu, outCleanTex_, w, h, res.outputClean) ||
		    !Detail::DownloadDeltaRG32F(gpu, outDeltaTex_, w, h, res.tdDelta, anyBoundEngaged))
		{
			const bool hadCarry = hasCarry_;
			ResetCarry(gpu);
			res.carryReset = res.carryReset || hadCarry;
			return failVisible("TdV2GpuEngine outputClean/tdDelta download failed", StandInKind::GpuDispatchFailed);
		}

		if (in.isConfirmedPeak && cfg_.enableAnchoredCarry && hasAnchor_)
			RecordAnchorSampleSig(res.outputClean);

		if (anyBoundEngaged && standIns != nullptr)
			standIns->Engage(StandInKind::TransformUnknownBound);

		res.succeeded = true;
		return res;
	}

	ChromaGpuApplyResult TdV2GpuEngine::ApplyChromaDeltaGpu(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const ChromaGpuApplyInput& in,
		StandInRegistry* standIns)
	{
		ChromaGpuApplyResult res;
		auto failChroma = [&](const std::string& msg, StandInKind kind) -> ChromaGpuApplyResult
		{
			lastError_ = msg;
			res.lastError = msg;
			res.succeeded = false;
			++failures_;
			if (standIns != nullptr)
				standIns->Engage(kind, msg.c_str());
			return res;
		};

		if (!gpu || !dispatch)
			return failChroma("ApplyChromaDeltaGpu null pl_gpu or pl_dispatch", StandInKind::GpuDispatchFailed);
		if (ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);
		ownerGpu_ = gpu;
		if (in.lumaW <= 0 || in.lumaH <= 0)
			return failChroma("ApplyChromaDeltaGpu invalid luma dimensions", StandInKind::GpuDispatchFailed);
		if (!std::isfinite(in.siting.shiftX) || !std::isfinite(in.siting.shiftY))
			return failChroma("ApplyChromaDeltaGpu non-finite siting shift", StandInKind::NonFiniteClosure);

		const bool isRgb = (in.deliveredFormat == DeliveredChromaFormat::Rgb444);
		const ChromaSubsampling delivSub = DeliveredSubsampling(in.deliveredFormat);
		const int dSubX = SubsampleX(delivSub);
		const int dSubY = SubsampleY(delivSub);
		const int cSubX = SubsampleX(in.codedSubsampling);
		const int cSubY = SubsampleY(in.codedSubsampling);
		const int dW = ChromaDetail::SubsampledDim(in.lumaW, dSubX);
		const int dH = ChromaDetail::SubsampledDim(in.lumaH, dSubY);
		const int cW = ChromaDetail::SubsampledDim(in.lumaW, cSubX);
		const int cH = ChromaDetail::SubsampledDim(in.lumaH, cSubY);

		if (in.codedDeltaCb.w != cW || in.codedDeltaCb.h != cH ||
		    in.codedDeltaCr.w != cW || in.codedDeltaCr.h != cH)
		{
			return failChroma("ApplyChromaDeltaGpu codedDelta dimension mismatch", StandInKind::GpuDispatchFailed);
		}

		if (isRgb)
		{
			if (in.deliveredR.w != dW || in.deliveredR.h != dH ||
			    in.deliveredG.w != dW || in.deliveredG.h != dH ||
			    in.deliveredB.w != dW || in.deliveredB.h != dH)
			{
				return failChroma("ApplyChromaDeltaGpu RGB dimension mismatch", StandInKind::GpuDispatchFailed);
			}
			if (!std::isfinite(in.matrix.kr) || !std::isfinite(in.matrix.kg) || !std::isfinite(in.matrix.kb) ||
			    !(in.matrix.kg > kEngineNumFloor))
			{
				return failChroma("ApplyChromaDeltaGpu invalid YCbCr matrix", StandInKind::NonFiniteClosure);
			}
		}
		else
		{
			if (in.deliveredCb.w != dW || in.deliveredCb.h != dH ||
			    in.deliveredCr.w != dW || in.deliveredCr.h != dH)
			{
				return failChroma("ApplyChromaDeltaGpu YUV dimension mismatch", StandInKind::GpuDispatchFailed);
			}
		}

		const ActiveRect lumaActive = in.activeRect.Empty()
			? ActiveRect::Full(in.lumaW, in.lumaH)
			: in.activeRect.ClampedTo(in.lumaW, in.lumaH);
		const ActiveRect cActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, in.lumaW, in.lumaH, cSubX, cSubY, cW, cH);
		const ActiveRect dActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, in.lumaW, in.lumaH, dSubX, dSubY, dW, dH);
		const bool identityGrid = (in.codedSubsampling == delivSub && cW == dW && cH == dH);

		// Scan active coded delta; note !(NaN == 0.0) is true, so non-finite coded delta forces allZeroDelta = false.
		bool allZeroDelta = true;
		for (int cy = cActive.y0; cy < cActive.y1 && allZeroDelta; ++cy)
		{
			for (int cx = cActive.x0; cx < cActive.x1; ++cx)
			{
				const size_t i = static_cast<size_t>(cy) * static_cast<size_t>(cW) + static_cast<size_t>(cx);
				if (!(in.codedDeltaCb.v[i] == 0.0) || !(in.codedDeltaCr.v[i] == 0.0))
				{
					allZeroDelta = false;
					break;
				}
			}
		}

		// Speedup (7): when allZeroDelta is true, verify delivered pixels are all finite so M-NEW-1 NaN closure
		// is NEVER skipped; when finite too, return bit-exact passthrough with 0 GPU dispatches!
		if (allZeroDelta)
		{
			bool allDeliveredFinite = true;
			if (isRgb)
			{
				for (size_t i = 0; i < in.deliveredR.v.size(); ++i)
				{
					if (!std::isfinite(in.deliveredR.v[i]) ||
					    !std::isfinite(in.deliveredG.v[i]) ||
					    !std::isfinite(in.deliveredB.v[i]))
					{
						allDeliveredFinite = false;
						break;
					}
				}
			}
			else
			{
				for (size_t i = 0; i < in.deliveredCb.v.size(); ++i)
				{
					if (!std::isfinite(in.deliveredCb.v[i]) || !std::isfinite(in.deliveredCr.v[i]))
					{
						allDeliveredFinite = false;
						break;
					}
				}
			}

			if (allDeliveredFinite)
			{
				if (isRgb)
				{
					res.outR = in.deliveredR;
					res.outG = in.deliveredG;
					res.outB = in.deliveredB;
				}
				else
				{
					res.outCb = in.deliveredCb;
					res.outCr = in.deliveredCr;
				}
				res.deliveredDeltaCb = TdV2Plane(dW, dH, 0.0);
				res.deliveredDeltaCr = TdV2Plane(dW, dH, 0.0);
				res.dispatchCount = 0;
				res.succeeded = true;
				return res;
			}
		}

		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (!fmtRG32 || !fmtRGBA32)
			return failChroma("ApplyChromaDeltaGpu required FP32 formats unsupported", StandInKind::GpuDispatchFailed);

		// Reuse cached member textures (EnsureTex is a no-op when size & format match; freed in Release(gpu)).
		if (!Detail::EnsureTex(gpu, chromaCodedDeltaTex_, cW, cH, fmtRG32, true, false, true, false))
			return failChroma("ApplyChromaDeltaGpu codedDelta texture alloc failed", StandInKind::GpuDispatchFailed);

		std::vector<float> codedBuf(static_cast<size_t>(cW) * static_cast<size_t>(cH) * 2u, 0.0f);
		for (size_t i = 0; i < static_cast<size_t>(cW) * static_cast<size_t>(cH); ++i)
		{
			codedBuf[i * 2u + 0u] = static_cast<float>(in.codedDeltaCb.v[i]);
			codedBuf[i * 2u + 1u] = static_cast<float>(in.codedDeltaCr.v[i]);
		}
		if (!Detail::UploadFloats(gpu, chromaCodedDeltaTex_, codedBuf.data()))
			return failChroma("ApplyChromaDeltaGpu codedDelta upload failed", StandInKind::GpuDispatchFailed);

		// Per-frame chroma rects, siting, identity flag, and matrix passed via VpvGpu::Var float UBOs (zero recompiles!).
		const float uDShiftX = dSubX > 1 ? in.siting.shiftX : 0.0f;
		const float uDShiftY = dSubY > 1 ? in.siting.shiftY : 0.0f;
		const float uCShiftX = cSubX > 1 ? in.siting.shiftX : 0.0f;
		const float uCShiftY = cSubY > 1 ? in.siting.shiftY : 0.0f;
		const float uAllZeroDelta = allZeroDelta ? 1.0f : 0.0f;
		const float uIdentityGrid = identityGrid ? 1.0f : 0.0f;
		const float uCAx0 = static_cast<float>(cActive.x0);
		const float uCAy0 = static_cast<float>(cActive.y0);
		const float uCAx1 = static_cast<float>(cActive.x1);
		const float uCAy1 = static_cast<float>(cActive.y1);
		const float uDAx0 = static_cast<float>(dActive.x0);
		const float uDAy0 = static_cast<float>(dActive.y0);
		const float uDAx1 = static_cast<float>(dActive.x1);
		const float uDAy1 = static_cast<float>(dActive.y1);
		const float uKr = static_cast<float>(in.matrix.kr);
		const float uKg = static_cast<float>(in.matrix.kg);
		const float uKb = static_cast<float>(in.matrix.kb);

		const ChromaApplyHeaderKey caKey{ dW, dH, dSubX, dSubY, cSubX, cSubY };
		if (!chromaApplyHeaderCache_.valid || !(chromaApplyHeaderCache_.key == caKey))
		{
			chromaApplyHeaderCache_.Clear();
			chromaApplyHeaderCache_.valid = true;
			chromaApplyHeaderCache_.key = caKey;
			std::string& hStr = chromaApplyHeaderCache_.hdr;
			hStr += VpvGpu::DefineInt("TD_DW", dW);
			hStr += VpvGpu::DefineInt("TD_DH", dH);
			hStr += VpvGpu::DefineInt("TD_DSUB_X", dSubX);
			hStr += VpvGpu::DefineInt("TD_DSUB_Y", dSubY);
			hStr += VpvGpu::DefineInt("TD_CSUB_X", cSubX);
			hStr += VpvGpu::DefineInt("TD_CSUB_Y", cSubY);
			hStr += VpvGpu::Define("TD_NUM_FLOOR", kEngineNumFloor);
			hStr += Shaders::kCoreHelpers;
			hStr += Shaders::kPassChromaDeltaHeader;
		}
		const std::string& hdr = chromaApplyHeaderCache_.hdr;

		const int gx = Detail::GroupsFor(dW, 16);
		const int gy = Detail::GroupsFor(dH, 16);

		auto recordChromaStandIns = [&]()
		{
			if (standIns == nullptr)
				return;
			if (res.nonFinitePixels > 0)
				standIns->Engage(StandInKind::NonFiniteClosure, "ApplyChromaDeltaGpu GPU non-finite closure");
			if (res.borderBilinearPixels > 0)
				standIns->Engage(StandInKind::BorderBilinearFallback, "ApplyChromaDeltaGpu active border");
		};

		if (!isRgb)
		{
			bool ok = Detail::EnsureTex(gpu, chromaDelivUvTex_, dW, dH, fmtRG32, true, false, true, false) &&
			          Detail::EnsureTex(gpu, chromaOutUvTex_, dW, dH, fmtRGBA32, true, true, false, true) &&
			          Detail::EnsureTex(gpu, chromaOutDeltaTex_, dW, dH, fmtRG32, true, true, false, true);
			if (ok)
			{
				std::vector<float> uvBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 2u, 0.0f);
				for (size_t i = 0; i < in.deliveredCb.v.size(); ++i)
				{
					uvBuf[i * 2u + 0u] = static_cast<float>(in.deliveredCb.v[i]);
					uvBuf[i * 2u + 1u] = static_cast<float>(in.deliveredCr.v[i]);
				}
				ok = Detail::UploadFloats(gpu, chromaDelivUvTex_, uvBuf.data());
			}
			if (ok)
			{
				pl_shader_desc d[4] = {
					VpvGpu::Sampled("deliv_uv", chromaDelivUvTex_),
					VpvGpu::Sampled("coded_delta", chromaCodedDeltaTex_),
					VpvGpu::Storage("out_uv", chromaOutUvTex_),
					VpvGpu::Storage("out_delta", chromaOutDeltaTex_)
				};
				pl_shader_var cv[14] = {
					VpvGpu::Var("u_dshift_x", &uDShiftX),
					VpvGpu::Var("u_dshift_y", &uDShiftY),
					VpvGpu::Var("u_cshift_x", &uCShiftX),
					VpvGpu::Var("u_cshift_y", &uCShiftY),
					VpvGpu::Var("u_all_zero_delta", &uAllZeroDelta),
					VpvGpu::Var("u_identity_grid", &uIdentityGrid),
					VpvGpu::Var("u_cax0", &uCAx0),
					VpvGpu::Var("u_cay0", &uCAy0),
					VpvGpu::Var("u_cax1", &uCAx1),
					VpvGpu::Var("u_cay1", &uCAy1),
					VpvGpu::Var("u_dax0", &uDAx0),
					VpvGpu::Var("u_day0", &uDAy0),
					VpvGpu::Var("u_dax1", &uDAx1),
					VpvGpu::Var("u_day1", &uDAy1)
				};
				ok = VpvGpu::Pass(dispatch, "td_v2_chroma_apply_yuv", hdr, Shaders::kPassChromaApplyYuv,
				                  d, 4, cv, 14, gx, gy, 0, 16, 16);
				if (ok)
					res.dispatchCount = 1;
			}
			if (ok)
			{
				std::vector<float> outBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 4u, 0.0f);
				std::vector<float> delOutBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 2u, 0.0f);
				ok = Detail::DownloadFloats(gpu, chromaOutUvTex_, outBuf.data()) &&
				     Detail::DownloadFloats(gpu, chromaOutDeltaTex_, delOutBuf.data());
				if (ok)
				{
					res.outCb = TdV2Plane(dW, dH, 0.0);
					res.outCr = TdV2Plane(dW, dH, 0.0);
					res.deliveredDeltaCb = TdV2Plane(dW, dH, 0.0);
					res.deliveredDeltaCr = TdV2Plane(dW, dH, 0.0);
					for (size_t i = 0; i < res.outCb.v.size(); ++i)
					{
						res.outCb.v[i] = static_cast<double>(outBuf[i * 4u + 0u]);
						res.outCr.v[i] = static_cast<double>(outBuf[i * 4u + 1u]);
						const unsigned fl = static_cast<unsigned>(Detail::NonNegRoundToSize(outBuf[i * 4u + 2u]));
						if ((fl & 1u) != 0u) ++res.nonFinitePixels;
						if ((fl & 2u) != 0u) ++res.borderBilinearPixels;
						res.deliveredDeltaCb.v[i] = static_cast<double>(delOutBuf[i * 2u + 0u]);
						res.deliveredDeltaCr.v[i] = static_cast<double>(delOutBuf[i * 2u + 1u]);
					}
				}
			}
			if (!ok)
				return failChroma("td_v2_chroma_apply_yuv dispatch or transfer failed", StandInKind::GpuDispatchFailed);
			recordChromaStandIns();
			res.succeeded = true;
			return res;
		}

		// Unclipped RGB delivery path (cached member textures).
		bool ok = Detail::EnsureTex(gpu, chromaDelivRgbTex_, dW, dH, fmtRGBA32, true, false, true, false) &&
		          Detail::EnsureTex(gpu, chromaOutRgbTex_, dW, dH, fmtRGBA32, true, true, false, true) &&
		          Detail::EnsureTex(gpu, chromaOutDeltaTex_, dW, dH, fmtRG32, true, true, false, true);
		if (ok)
		{
			std::vector<float> rgbBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 4u, 0.0f);
			for (size_t i = 0; i < in.deliveredR.v.size(); ++i)
			{
				rgbBuf[i * 4u + 0u] = static_cast<float>(in.deliveredR.v[i]);
				rgbBuf[i * 4u + 1u] = static_cast<float>(in.deliveredG.v[i]);
				rgbBuf[i * 4u + 2u] = static_cast<float>(in.deliveredB.v[i]);
				rgbBuf[i * 4u + 3u] = 0.0f;
			}
			ok = Detail::UploadFloats(gpu, chromaDelivRgbTex_, rgbBuf.data());
		}
		if (ok)
		{
			pl_shader_desc d[4] = {
				VpvGpu::Sampled("deliv_rgb", chromaDelivRgbTex_),
				VpvGpu::Sampled("coded_delta", chromaCodedDeltaTex_),
				VpvGpu::Storage("out_rgb", chromaOutRgbTex_),
				VpvGpu::Storage("out_delta", chromaOutDeltaTex_)
			};
			pl_shader_var rv[17] = {
				VpvGpu::Var("u_dshift_x", &uDShiftX),
				VpvGpu::Var("u_dshift_y", &uDShiftY),
				VpvGpu::Var("u_cshift_x", &uCShiftX),
				VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_all_zero_delta", &uAllZeroDelta),
				VpvGpu::Var("u_identity_grid", &uIdentityGrid),
				VpvGpu::Var("u_cax0", &uCAx0),
				VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1),
				VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_dax0", &uDAx0),
				VpvGpu::Var("u_day0", &uDAy0),
				VpvGpu::Var("u_dax1", &uDAx1),
				VpvGpu::Var("u_day1", &uDAy1),
				VpvGpu::Var("u_kr", &uKr),
				VpvGpu::Var("u_kg", &uKg),
				VpvGpu::Var("u_kb", &uKb)
			};
			ok = VpvGpu::Pass(dispatch, "td_v2_chroma_apply_rgb", hdr, Shaders::kPassChromaApplyRgb,
			                  d, 4, rv, 17, gx, gy, 0, 16, 16);
			if (ok)
				res.dispatchCount = 1;
		}
		if (ok)
		{
			std::vector<float> rgbOutBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 4u, 0.0f);
			std::vector<float> delOutBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 2u, 0.0f);
			ok = Detail::DownloadFloats(gpu, chromaOutRgbTex_, rgbOutBuf.data()) &&
			     Detail::DownloadFloats(gpu, chromaOutDeltaTex_, delOutBuf.data());
			if (ok)
			{
				res.outR = TdV2Plane(dW, dH, 0.0);
				res.outG = TdV2Plane(dW, dH, 0.0);
				res.outB = TdV2Plane(dW, dH, 0.0);
				res.deliveredDeltaCb = TdV2Plane(dW, dH, 0.0);
				res.deliveredDeltaCr = TdV2Plane(dW, dH, 0.0);
				for (size_t i = 0; i < res.outR.v.size(); ++i)
				{
					res.outR.v[i] = static_cast<double>(rgbOutBuf[i * 4u + 0u]);
					res.outG.v[i] = static_cast<double>(rgbOutBuf[i * 4u + 1u]);
					res.outB.v[i] = static_cast<double>(rgbOutBuf[i * 4u + 2u]);
					const unsigned fl = static_cast<unsigned>(Detail::NonNegRoundToSize(rgbOutBuf[i * 4u + 3u]));
					if ((fl & 1u) != 0u) ++res.nonFinitePixels;
					if ((fl & 2u) != 0u) ++res.borderBilinearPixels;
					res.deliveredDeltaCb.v[i] = static_cast<double>(delOutBuf[i * 2u + 0u]);
					res.deliveredDeltaCr.v[i] = static_cast<double>(delOutBuf[i * 2u + 1u]);
				}
			}
		}
		if (!ok)
			return failChroma("td_v2_chroma_apply_rgb dispatch or transfer failed", StandInKind::GpuDispatchFailed);
		recordChromaStandIns();
		res.succeeded = true;
		return res;
	}

	bool TdV2GpuEngine::PrecomputeBandRingFrame(
		pl_gpu gpu,
		pl_dispatch dispatch,
		uint64_t seq,
		pl_tex srcTex,
		const ActiveRect& active,
		int sourceBits,
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
		double inputCodeScale,
		bool inputCodeAffine)
	{
		if (gpu != nullptr && ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);

		const int effBits = (sourceBits == 0) ? cfg_.sourceBits : sourceBits;
		if (!cfg_.IsEnabled() || !cfg_.enableBandRingCache || gpu == nullptr || dispatch == nullptr ||
		    srcTex == nullptr || seq == kInvalidBandRingSeq || effBits < 8 || effBits > 16 || !(PeakCodeForBits(effBits) > 0.0))
			return false;

		const int w = srcTex->params.w;
		const int h = srcTex->params.h;
		if (w <= 0 || h <= 0)
			return false;
		if (!BandRingActiveForDims(cfg_, w, h))
		{
			FlushBandRingCache(gpu);
			return false;
		}
		ActiveRect ar = active.Empty() ? ActiveRect{ 0, 0, w, h } : active;
		ar.x0 = (std::max)(0, (std::min)(ar.x0, w));
		ar.y0 = (std::max)(0, (std::min)(ar.y0, h));
		ar.x1 = (std::max)(ar.x0, (std::min)(ar.x1, w));
		ar.y1 = (std::max)(ar.y0, (std::min)(ar.y1, h));
		if (ar.Empty())
			return false;

		ownerGpu_ = gpu;
		if ((lastProcessedW_ > 0 && (lastProcessedW_ != w || lastProcessedH_ != h)) ||
		    (!lastProcessedActive_.Empty() && !(lastProcessedActive_ == ar)))
			FlushBandRingCache(gpu);
		lastProcessedW_ = w;
		lastProcessedH_ = h;
		lastProcessedActive_ = ar;
		scratchShort_ = false;
		const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		const pl_fmt fmtRG16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (fmtR32 == nullptr || fmtRG32 == nullptr || fmtRGBA32 == nullptr)
			return false;

		const bool compactBands = Detail::UseCompactHalfLow(cfg_);
		const bool useNorm16Bands = compactBands && ShouldUseNorm16BandsForBits(cfg_, effBits) && (fmtRG16 != nullptr);
		const pl_fmt fmtBandRG = useNorm16Bands ? fmtRG16 : fmtRG32;
		const VpSkeleton::TexFormat texFmtBandRG = useNorm16Bands ? VpSkeleton::TexFormat::RG16 : VpSkeleton::TexFormat::RG32F;
		const int wHalf = (w + 1) / 2;
		const int hHalf = (h + 1) / 2;
		const double effTop = ClampHBandTopSigma(cfg_.hBandTopSigma);
		const bool useRingInScale = std::isfinite(inputCodeScale) && inputCodeScale > 0.0 && (std::fabs(inputCodeScale - 1.0) > 1e-9);
		const float uRingInScale = useRingInScale ? static_cast<float>(inputCodeScale) : 1.0f;
		const double effRingInScale = static_cast<double>(uRingInScale);
		const bool effRingInAffine = useRingInScale ? inputCodeAffine : true;

		// Fast path: already warm with matching geometry, sourceBits, active rect, topSigma, bridge scale/affine, and band representation.
		for (int i = 0; i < kBandRingSlots; ++i)
		{
			if (bandRing_[i].valid && bandRing_[i].srcTex == srcTex && bandRing_[i].seq == seq &&
			    bandRing_[i].w == w && bandRing_[i].h == h && bandRing_[i].sourceBits == effBits &&
			    bandRing_[i].active.x0 == ar.x0 && bandRing_[i].active.y0 == ar.y0 &&
			    bandRing_[i].active.x1 == ar.x1 && bandRing_[i].active.y1 == ar.y1 &&
			    bandRing_[i].compact == compactBands && bandRing_[i].norm16 == useNorm16Bands &&
			    std::fabs(bandRing_[i].topSigma - effTop) <= 1e-6 &&
			    std::fabs(bandRing_[i].inCodeScale - effRingInScale) <= 1e-6 &&
			    bandRing_[i].inCodeAffine == effRingInAffine)
			{
				bandRing_[i].lruTick = ++bandRingTick_;
				return true;
			}
		}

		auto isProtectedSlot = [&](const BandRingSlot& s) -> bool
		{
			if (s.boundInRender)
				return true;
			if (s.valid)
			{
				for (size_t pi = 0; pi < protectedBandRingCount_; ++pi)
				{
					if (protectedBandRingSeqs_[pi] != kInvalidBandRingSeq && s.seq == protectedBandRingSeqs_[pi])
						return true;
				}
			}
			return false;
		};

		// Surgically invalidate only unprotected stale entries (different geometry/sourceBits/mode or recycled srcTex pointer).
		for (BandRingSlot& s : bandRing_)
		{
			if (!s.valid || isProtectedSlot(s))
				continue;
			const bool shapeMismatch = (s.w != w || s.h != h || s.sourceBits != effBits ||
			    s.active.x0 != ar.x0 || s.active.y0 != ar.y0 || s.active.x1 != ar.x1 || s.active.y1 != ar.y1 ||
			    s.compact != compactBands || s.norm16 != useNorm16Bands ||
			    std::fabs(s.topSigma - effTop) > 1e-6 ||
			    std::fabs(s.inCodeScale - effRingInScale) > 1e-6 ||
			    s.inCodeAffine != effRingInAffine);
			const bool recycledTex = (s.srcTex == srcTex && s.seq != seq);
			if (shapeMismatch || recycledTex)
			{
				if (shapeMismatch)
				{
					if (s.fullTex != nullptr) pl_tex_destroy(gpu, &s.fullTex);
					if (s.mhTex != nullptr) pl_tex_destroy(gpu, &s.mhTex);
					if (s.ld3Tex != nullptr) pl_tex_destroy(gpu, &s.ld3Tex);
				}
				s.valid = false;
				s.srcTex = nullptr;
				s.seq = 0;
				s.sourceBits = 0;
			}
		}

		// Pick first empty unprotected slot, else oldest LRU unprotected slot. Decline cleanly if all 4 slots are protected.
		int pick = -1;
		uint64_t bestTick = UINT64_MAX;
		for (int i = 0; i < kBandRingSlots; ++i)
		{
			if (isProtectedSlot(bandRing_[i]))
				continue;
			if (!bandRing_[i].valid) { pick = i; break; }
			if (bandRing_[i].lruTick < bestTick) { bestTick = bandRing_[i].lruTick; pick = i; }
		}
		if (pick < 0)
			return false;

		// Fail-closed ScratchArena acquisition BEFORE allocating persistent bandRing_ / dummy / finite textures:
		// when arena != nullptr refuses BeginScope or Acquire, return false with ZERO unbudgeted private pl_tex!
		Detail::ArenaScopeGuard scopeGuard(arena, kArenaScope);
		pl_tex tmpTex = nullptr;
		if (arena != nullptr)
		{
			DestroyPrivateScratch(gpu);
			if (!scopeGuard.opened)
			{
				scratchShort_ = true;
				lastError_ = "TdV2GpuEngine::PrecomputeBandRingFrame ScratchArena BeginScope failed";
				return false;
			}
			const VpSkeleton::TexShape shape = compactBands
				? VpSkeleton::TexShape{ static_cast<uint32_t>(wHalf), static_cast<uint32_t>(hHalf), texFmtBandRG }
				: VpSkeleton::TexShape{ static_cast<uint32_t>(w), static_cast<uint32_t>(h), VpSkeleton::TexFormat::RGBA32F };
			tmpTex = arena->Acquire(kArenaOwner, shape);
			if (tmpTex == nullptr)
			{
				scratchShort_ = true;
				lastError_ = "TdV2GpuEngine::PrecomputeBandRingFrame ScratchArena shortage";
				return false;
			}
		}
		else
		{
			if (compactBands)
			{
				if (!Detail::EnsureTex(gpu, privBandHalfTmp_, wHalf, hHalf, fmtBandRG, true, true, false, false))
					return false;
				tmpTex = privBandHalfTmp_;
			}
			else
			{
				if (!Detail::EnsureTex(gpu, privBandTmpH_, w, h, fmtRGBA32, true, true, false, false))
					return false;
				tmpTex = privBandTmpH_;
			}
		}

		if (!EnsureDummySampledTex(gpu, fmtRGBA32))
			return false;
		if (!Detail::EnsureTex(gpu, bandRingFiniteTex_, kBandRingSlots, 1, fmtR32, true, true, true, false))
			return false;

		BandRingSlot& slot = bandRing_[pick];
		bool okAlloc = false;
		if (compactBands)
		{
			if (slot.fullTex != nullptr) pl_tex_destroy(gpu, &slot.fullTex);
			okAlloc = Detail::EnsureTex(gpu, slot.mhTex, w, h, fmtBandRG, true, true, false, false) &&
			          Detail::EnsureTex(gpu, slot.ld3Tex, wHalf, hHalf, fmtBandRG, true, true, false, false);
		}
		else
		{
			if (slot.mhTex != nullptr) pl_tex_destroy(gpu, &slot.mhTex);
			if (slot.ld3Tex != nullptr) pl_tex_destroy(gpu, &slot.ld3Tex);
			okAlloc = Detail::EnsureTex(gpu, slot.fullTex, w, h, fmtRGBA32, true, true, false, false);
		}
		if (!okAlloc)
		{
			slot.valid = false;
			slot.srcTex = nullptr;
			slot.seq = 0;
			slot.sourceBits = 0;
			return false;
		}
		slot.valid = false;
		slot.srcTex = srcTex;
		slot.seq = seq;
		slot.w = w;
		slot.h = h;
		slot.sourceBits = effBits;
		slot.active = ar;
		slot.compact = compactBands;
		slot.norm16 = useNorm16Bands;
		slot.topSigma = ClampHBandTopSigma(cfg_.hBandTopSigma);
		slot.inCodeScale = effRingInScale;
		slot.inCodeAffine = effRingInAffine;
		slot.lruTick = ++bandRingTick_;

		// Reset non-finite flag for `pick` slot.
		float zeroSlot = 0.0f;
		pl_tex_transfer_params tp{};
		tp.tex = bandRingFiniteTex_;
		tp.rc.x0 = pick;
		tp.rc.x1 = pick + 1;
		tp.rc.y0 = 0;
		tp.rc.y1 = 1;
		tp.rc.z0 = 0;
		tp.rc.z1 = 1;
		tp.ptr = &zeroSlot;
		pl_tex_upload(gpu, &tp);

		const LumaStaticPhysics& phys = GetLumaStaticPhysics();
		const int rFine = phys.rFine;
		const int rLow = phys.rLow;
		const int rHLow = phys.rHLow;
		const int effCellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
		const int cw = (w + effCellPx - 1) / effCellPx;
		const int ch = (h + effCellPx - 1) / effCellPx;
		const int fullGx = Detail::GroupsFor(w, 16);
		const int fullGy = Detail::GroupsFor(h, 16);
		const int halfGx = Detail::GroupsFor(wHalf, 16);
		const int halfGy = Detail::GroupsFor(hHalf, 16);
		// effBits already resolved and validated against PeakCodeForBits(effBits) > 0.0 above.

		const std::string staticGeom = Detail::StaticGeomDefines(w, h, cw, ch, effCellPx);
		std::string norm16Defines;
		if (useNorm16Bands)
		{
			norm16Defines += VpvGpu::DefineInt("TD_BAND_NORM16", 1);
			norm16Defines += VpvGpu::Define("TD_NORM16_PEAK", PeakCodeForBits(effBits));
		}
		const std::string phaseADefine = cfg_.enablePhaseATileEarlyOut ? VpvGpu::DefineInt("TD_PHASE_A_EARLY_OUT", 1) : std::string();

		float uAx0 = static_cast<float>(ar.x0);
		float uAy0 = static_cast<float>(ar.y0);
		float uAx1 = static_cast<float>(ar.x1);
		float uAy1 = static_cast<float>(ar.y1);
		float uHAx0 = static_cast<float>(ar.x0 / 2);
		float uHAy0 = static_cast<float>(ar.y0 / 2);
		float uHAx1 = static_cast<float>((ar.x1 + 1) / 2);
		float uHAy1 = static_cast<float>((ar.y1 + 1) / 2);
		float uSameSrcCur = 1.0f;
		float uRingSlotF = static_cast<float>(pick);

		if (renderKeyArmed_)
			paramSsboPool_.BeginRenderFrame(armedRenderKey_);
		else
			paramSsboPool_.BeginFrame();
		auto runPass = [&](const char* name, const std::string& hdr, const char* body,
		                   const pl_shader_desc* descs, int nDescs,
		                   const pl_shader_var* vars, int nVars,
		                   int gx, int gy, int bx, int by, size_t shmem) -> bool
		{
			return VpvGpu::PassWithParamSsboOverflow(
				gpu, dispatch, paramSsboPool_, name, hdr, body, descs, nDescs, vars, nVars, gx, gy, shmem, bx, by);
		};

		const std::string ringInScaleDef = useRingInScale
			? (VpvGpu::DefineInt("TD_IN_CODE_SCALE", 1) + (!effRingInAffine ? VpvGpu::DefineInt("TD_IN_CODE_NO_ZERO", 1) : std::string()))
			: std::string();

		bool ok = false;
		const double effRingTopSigma = ClampHBandTopSigma(cfg_.hBandTopSigma);
		if (!compactBands)
		{
			const size_t shmemBandH = static_cast<size_t>(16 * (16 + 2 * rLow)) * sizeof(float);
			const size_t shmemBandV = static_cast<size_t>((16 + 2 * rLow) * 16) * 4u * sizeof(float);
			const std::string bandTapsHdr = Shaders::BuildBandTapsHeader(effRingTopSigma);
			const std::string hdrH = VpvGpu::DefineInt("TD_RING_TRACK_NONFINITE", 1) + ringInScaleDef +
				staticGeom + bandTapsHdr + Shaders::kCoreHelpers + Shaders::kPass1BandHHeader;
			const std::string hdrV = staticGeom + bandTapsHdr + Shaders::kPass1BandVHeader;
			pl_shader_var rectV[7] = {
				VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_same_src_cur", &uSameSrcCur), VpvGpu::Var("u_ring_slot", &uRingSlotF),
				VpvGpu::Var("u_in_code_scale", &uRingInScale)
			};
			pl_shader_desc dh[4] = {
				VpvGpu::Sampled("src_tex", srcTex),
				VpvGpu::Sampled("cur_fallback", dummySampledTex_[0]),
				VpvGpu::Storage("band_tmp_h", tmpTex),
				VpvGpu::Storage("ring_nonfinite_out", bandRingFiniteTex_)
			};
			pl_shader_desc dv[2] = {
				VpvGpu::Sampled("band_tmp_h", tmpTex),
				VpvGpu::Storage("bands_out", slot.fullTex)
			};
			ok = runPass("td_v2_p1_band_h_track", hdrH, Shaders::kPass1BandH, dh, 4, rectV, useRingInScale ? 7 : 6, fullGx, fullGy, 16, 16, shmemBandH) &&
			     runPass("td_v2_p1_band_v", hdrV, Shaders::kPass1BandV, dv, 2, rectV, 4, fullGx, fullGy, 16, 16, shmemBandV);
		}
		else
		{
			const size_t fineTileDim = static_cast<size_t>(16 + 2 * rFine);
			const size_t shmemCurFineDown = (fineTileDim * (fineTileDim + 1u) + fineTileDim * 17u) * sizeof(float);
			const size_t halfTileDim = static_cast<size_t>(16 + 2 * rHLow);
			const size_t shmemHalf2D = (halfTileDim * (halfTileDim + 1u) + halfTileDim * 17u * 2u) * sizeof(float);
			const std::string hdrFine = VpvGpu::DefineInt("TD_RING_TRACK_NONFINITE", 1) + ringInScaleDef +
				staticGeom + norm16Defines + phaseADefine + Shaders::BuildFineTapHeader(effRingTopSigma) + Shaders::kCoreHelpers + Shaders::kPass1FullMHHeader;
			const std::string hdrHalf =
				staticGeom + norm16Defines + phaseADefine + Shaders::CachedHalfBandTapsHeader() + Shaders::kCoreHelpers + Shaders::kPass1Half2DHeader;
			pl_shader_var rectAllV[11] = {
				VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_hax0", &uHAx0), VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1), VpvGpu::Var("u_hay1", &uHAy1),
				VpvGpu::Var("u_same_src_cur", &uSameSrcCur), VpvGpu::Var("u_ring_slot", &uRingSlotF),
				VpvGpu::Var("u_in_code_scale", &uRingInScale)
			};
			pl_shader_desc dcf[5] = {
				VpvGpu::Sampled("src_tex", srcTex),
				VpvGpu::Sampled("cur_fallback", dummySampledTex_[0]),
				VpvGpu::Storage("bands_mh_out", slot.mhTex),
				VpvGpu::Storage("half_area_out", tmpTex),
				VpvGpu::Storage("ring_nonfinite_out", bandRingFiniteTex_)
			};
			pl_shader_var halfRectV[4] = {
				VpvGpu::Var("u_hax0", &uHAx0), VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1), VpvGpu::Var("u_hay1", &uHAy1)
			};
			pl_shader_desc dh2d[2] = {
				VpvGpu::Sampled("half_area_in", tmpTex),
				VpvGpu::Storage("bands_ld3_out", slot.ld3Tex)
			};
			ok = runPass("td_v2_p1_cur_fine_down_track", hdrFine, Shaders::kPass1CurFineDown, dcf, 5, rectAllV, useRingInScale ? 11 : 10, fullGx, fullGy, 16, 16, shmemCurFineDown) &&
			     runPass("td_v2_p1_half_2d", hdrHalf, Shaders::kPass1Half2D, dh2d, 2, halfRectV, 4, halfGx, halfGy, 16, 16, shmemHalf2D);
		}

		if (ok)
		{
			slot.valid = true;
			return true;
		}
		slot.valid = false;
		slot.srcTex = nullptr;
		slot.seq = 0;
		return false;
	}

	bool TdV2GpuEngine::ComputeQualityEvidenceGpu(
		pl_gpu gpu,
		pl_dispatch dp,
		pl_tex curBandsTex,
		pl_tex prevWarpedBandsTex,
		pl_tex curCleanTex,
		pl_tex cellPriorTex,
		pl_tex motionVecTex,
		pl_tex motionMetaTex,
		pl_tex outQualityCellsTex,
		int w,
		int h,
		const ActiveRect& active,
		int sourceBits,
		AlignedSharpnessSummary* outSharpness,
		double* outMeanGridFreeStep,
		StandInRegistry* standIns,
		float inputCodeScale,
		pl_tex prevCellPriorTex)
	{
		if (!gpu || !dp || !curBandsTex || !curCleanTex || !cellPriorTex || !outQualityCellsTex ||
		    w <= 0 || h <= 0 || !(PeakCodeForBits(sourceBits) > 0.0))
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::GpuDispatchFailed, "ComputeQualityEvidenceGpu invalid inputs");
			return false;
		}
		if (ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);
		ownerGpu_ = gpu;
		const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
		const int cw = (w + cellPx - 1) / cellPx;
		const int ch = (h + cellPx - 1) / cellPx;
		const ActiveRect ar = active.Empty() ? ActiveRect::Full(w, h) : active.ClampedTo(w, h);
		const bool curBands4 = (curBandsTex->params.format != nullptr && curBandsTex->params.format->num_components >= 4);
		const bool prevBands4 = (prevWarpedBandsTex == nullptr) ||
		                        (prevWarpedBandsTex->params.format != nullptr && prevWarpedBandsTex->params.format->num_components >= 4);
		if (ar.Empty() || !curBands4 || !prevBands4 ||
		    outQualityCellsTex->params.w != cw || outQualityCellsTex->params.h != ch)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::GpuDispatchFailed, "ComputeQualityEvidenceGpu dimension mismatch");
			return false;
		}

		const LumaStaticPhysics& phys = GetLumaStaticPhysics();
		const double effTopSigma = ClampHBandTopSigma(cfg_.hBandTopSigma);
		const BandWhiteNoiseGains gains = (effTopSigma > 0.0) ? ComputeBandWhiteNoiseGains(effTopSigma) : phys.gains;
		const double depthScale = DepthScale(sourceBits);
		const double baseQuantVar = (depthScale * depthScale) / 12.0;

		const bool qeBilinearWarp = (cfg_.preset == Preset::RealTime && cfg_.enableBilinearHardwareWarp && !cfg_.enableBicubicRealTimeWarp);
		const float effQeInScale = (std::isfinite(inputCodeScale) && inputCodeScale > 0.0f) ? inputCodeScale : 1.0f;
		const bool useQeInCodeScale = (std::fabs(static_cast<double>(effQeInScale) - 1.0) > 1e-9);
		const bool hasDistinctPrevPrior = (prevCellPriorTex != nullptr && prevCellPriorTex != cellPriorTex &&
		                                   prevCellPriorTex->params.w == cw && prevCellPriorTex->params.h == ch);
		const QualityEvHeaderKey qeKey{ w, h, cw, ch, cellPx, sourceBits, effTopSigma, qeBilinearWarp, useQeInCodeScale, hasDistinctPrevPrior };
		if (!qualityEvHeaderCache_.valid || !(qualityEvHeaderCache_.key == qeKey))
		{
			qualityEvHeaderCache_.Clear();
			qualityEvHeaderCache_.valid = true;
			qualityEvHeaderCache_.key = qeKey;
			std::string& hdr = qualityEvHeaderCache_.hdr;
			hdr += VpvGpu::DefineInt("TD_W", w);
			hdr += VpvGpu::DefineInt("TD_H", h);
			hdr += VpvGpu::DefineInt("TD_CW", cw);
			hdr += VpvGpu::DefineInt("TD_CH", ch);
			hdr += VpvGpu::DefineInt("TD_CELL_PX", cellPx);
			hdr += VpvGpu::Define("TD_NUM_FLOOR", kEngineNumFloor);
			hdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
			hdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
			const double sigmaHCorr = (effTopSigma > 0.5) ? effTopSigma : 0.5;
			hdr += VpvGpu::Define("TD_QE_CORR_AREA_M", 2.0 * kDctPi * VpUnit::BandFromBase::kSigmaFine * VpUnit::BandFromBase::kSigmaFine);
			hdr += VpvGpu::Define("TD_QE_CORR_AREA_H", 2.0 * kDctPi * sigmaHCorr * sigmaHCorr);
			hdr += VpvGpu::Define("TD_MID_TEX_FLOOR", 2.0 * gains.mid * baseQuantVar);
			hdr += VpvGpu::Define("TD_FINE_TEX_FLOOR", 2.0 * gains.fine * baseQuantVar);
			hdr += VpvGpu::Define("TD_ACT_TEX_FLOOR", 2.0 * (gains.mid + gains.fine) * baseQuantVar);
			hdr += VpvGpu::Define("TD_NATURAL_HM_RATIO", phys.naturalHM);
			hdr += VpvGpu::Define("TD_DEADZONE_STEP_SCALE", phys.deadZoneStepScale);
			if (qeBilinearWarp)
				hdr += VpvGpu::DefineInt("TD_BILINEAR_WARP", 1);
			if (useQeInCodeScale)
				hdr += VpvGpu::DefineInt("TD_IN_CODE_SCALE", 1);
			if (hasDistinctPrevPrior)
				hdr += VpvGpu::DefineInt("TD_HAS_PREV_CELL_PRIOR", 1);
			hdr += VpvGpu::Define("TD_SOLVE_FLOOR", kSolveNumericalFloor);
			hdr += Shaders::BuildBandTapsHeader(effTopSigma);
			hdr += Shaders::kCoreHelpers;
			hdr += Shaders::kFineHpWarpGainHelpers;
			hdr += Shaders::kPassQualityEvidenceHeader;
		}
		const std::string& hdr = qualityEvHeaderCache_.hdr;

		const bool hasPrev = (prevWarpedBandsTex != nullptr && motionVecTex != nullptr && motionMetaTex != nullptr);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (!fmtRGBA32 || !EnsureDummySampledTex(gpu, fmtRGBA32))
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::GpuDispatchFailed, "ComputeQualityEvidenceGpu dummySampledTex alloc failed");
			return false;
		}
		float uAx0 = static_cast<float>(ar.x0), uAy0 = static_cast<float>(ar.y0);
		float uAx1 = static_cast<float>(ar.x1), uAy1 = static_cast<float>(ar.y1);
		float uHasPrev = hasPrev ? 1.0f : 0.0f;
		float uHalfLsb = static_cast<float>(kExactCopyHalfStep10Bit * depthScale);
		float uMinBandJump = static_cast<float>(1.5 * depthScale);
		float uMaxBandJump = static_cast<float>(PeakCodeForBits(sourceBits) / 16.0);

		// RED-BUG-3: Bind distinct 1x1 dummy textures when hasPrev == false (libplacebo forbids duplicate descriptor objects!).
		pl_shader_desc descs[8] = {};
		int nQeDescs = 0;
		descs[nQeDescs++] = VpvGpu::Sampled("cur_bands", curBandsTex);
		descs[nQeDescs++] = VpvGpu::Sampled("prev_bands", hasPrev ? prevWarpedBandsTex : dummySampledTex_[0]);
		descs[nQeDescs++] = VpvGpu::Sampled("cur_clean", curCleanTex);
		descs[nQeDescs++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
		if (hasDistinctPrevPrior)
			descs[nQeDescs++] = VpvGpu::Sampled("prev_cell_prior", prevCellPriorTex);
		descs[nQeDescs++] = VpvGpu::Sampled("motion_vec", hasPrev ? motionVecTex : dummySampledTex_[1]);
		descs[nQeDescs++] = VpvGpu::Sampled("motion_meta", hasPrev ? motionMetaTex : dummySampledTex_[2]);
		descs[nQeDescs++] = VpvGpu::Storage("quality_cells", outQualityCellsTex);
		float uQeInScale = effQeInScale;
		pl_shader_var vars[9] = {
			VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
			VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
			VpvGpu::Var("u_has_prev_bands", &uHasPrev),
			VpvGpu::Var("u_half_lsb", &uHalfLsb),
			VpvGpu::Var("u_min_band_jump", &uMinBandJump),
			VpvGpu::Var("u_max_band_jump", &uMaxBandJump),
			VpvGpu::Var("u_in_code_scale", &uQeInScale)
		};

		if (!VpvGpu::Pass(dp, "td_v2_quality_evidence", hdr, Shaders::kPassQualityEvidenceReduce,
		                  descs, nQeDescs, vars, useQeInCodeScale ? 9 : 8, cw, ch, 10u * 256u * sizeof(float), 16, 16))
			return false;

		if (outSharpness != nullptr || outMeanGridFreeStep != nullptr)
		{
			scratchFloatBuf_.assign(static_cast<size_t>(cw) * static_cast<size_t>(ch) * 4u, 0.0f);
			if (!Detail::DownloadFloats(gpu, outQualityCellsTex, scratchFloatBuf_.data()))
				return false;
			const std::vector<float>& buf = scratchFloatBuf_;
			std::vector<double> logRatios;
			std::vector<double> cellSteps;
			cellSteps.reserve(static_cast<size_t>(cw) * static_cast<size_t>(ch));
			for (size_t i = 0; i < static_cast<size_t>(cw) * static_cast<size_t>(ch); ++i)
			{
				const double eCur = buf[i * 4u + 0u];
				const double ePrv = buf[i * 4u + 1u];
				const double stp = buf[i * 4u + 2u];
				const int fl = static_cast<int>(std::lround(buf[i * 4u + 3u]));
				if ((fl & 4) != 0)
				{
					if (standIns != nullptr)
						standIns->Engage(StandInKind::NonFiniteClosure, "ComputeQualityEvidenceGpu non-finite cell");
					continue;
				}
				if (std::isfinite(stp) && stp >= 0.0)
					cellSteps.push_back(stp);
				if ((fl & 1) != 0 && eCur > kEngineNumFloor && ePrv > kEngineNumFloor)
				{
					const double lr = std::log(eCur / ePrv);
					if (std::isfinite(lr))
						logRatios.push_back(lr);
				}
			}
			// UPG-HIGH-4: Use exact RobustStats::Median matching CPU TdV2NonBlockStepEstimator::Measure!
			if (outMeanGridFreeStep != nullptr)
				*outMeanGridFreeStep = !cellSteps.empty()
					? RobustStats::Median(cellSteps, RobustStats::MedianRule::MeanOfMiddle)
					: 0.0;
			if (outSharpness != nullptr)
			{
				AlignedSharpnessSummary sum;
				sum.trustedCellCount = logRatios.size();
				if (!logRatios.empty())
				{
					sum.relativeSharpnessR = RobustStats::Median(logRatios, RobustStats::MedianRule::MeanOfMiddle);
					sum.valid = std::isfinite(sum.relativeSharpnessR);
				}
				*outSharpness = sum;
			}
		}
		return true;
	}

} // namespace Gpu
} // namespace TdV2
