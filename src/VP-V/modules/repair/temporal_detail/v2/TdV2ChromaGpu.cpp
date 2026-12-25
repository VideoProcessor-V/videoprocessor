// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Out-of-line chroma GLSL shaders and GPU chroma fusion implementations for TdV2ChromaGpu.h.
//
// TABLE OF CONTENTS (see temporal_detail/v2/README.md for preset matrix & calling guide):
//   - ChromaShaders namespace:
//       Tap caches, norm16 RG16/RGBA16 pack/unpack & sited coordinate helpers
//       PASS C0          : Sited reduction of delivered YUV/RGB -> coded chroma grid (0 dispatches when native)
//       PASS C1A         : Packed RG32F tight-LDS bicubic / SC-09 LDS bilinear warp
//       PASS C1B/C1C     : Separable L/M/H split, SC-07 half-res L + full-res M/H, Branch-A coarse-only
//       PASS C2A/C2EB/C2B: Parallel Cb+Cr Chan-Pebay stats, radix median EB prior, solve (skipped when SC-12 lean)
//       PASS C3          : Coded-grid chroma blend + per-corner Huber + Parseval bound
//       PASS C4/C4B/C5   : Fused Layer-4 TdGuardPort + smooth guard + LM-only + counter summary
//   - ChromaGpuDetail namespace: BuildChromaArenaRequests, BuildChromaArenaRequestsForConfig (RG16 L + RGBA16 MH)
//   - TdV2ChromaGpuEngine: lifecycle, ArenaRequestsForConfig, VRAM estimators, ProcessChromaGpu() orchestration
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>

#include <VP-V/modules/repair/temporal_detail/v2/chroma/TdV2ChromaGpuInternal.h>
namespace TdV2
{
namespace Gpu
{
	namespace
	{
		struct ChromaStaticPhysics
		{
			BandWhiteNoiseGains gains;
			double midPeak = 0.0;
			double a2PeakMidSq = 0.0;
			double gainMD3 = 0.0;
			double fSharp = 0.0;
			double fDefocus = 0.0;
			double fShiftDelta = 0.0;
			double pixelBoundSigma = 0.0;
			int rBase = 0;
			int rFine = 0;
			int rChHBase = 0;
		};

		const ChromaStaticPhysics& GetChromaStaticPhysics()
		{
			static const ChromaStaticPhysics phys = []() -> ChromaStaticPhysics {
				ChromaStaticPhysics p{};
				p.gains = ComputeBandWhiteNoiseGains();
				const double s1Sq = VpUnit::BandFromBase::kSigmaFine * VpUnit::BandFromBase::kSigmaFine;
				const double s2Sq = VpUnit::BandFromBase::kSigmaBase * VpUnit::BandFromBase::kSigmaBase;
				const double wStarSq = (2.0 * std::log(VpUnit::BandFromBase::kSigmaBase / VpUnit::BandFromBase::kSigmaFine)) / (s2Sq - s1Sq);
				p.midPeak = std::exp(-(s1Sq * wStarSq) / 2.0) - std::exp(-(s2Sq * wStarSq) / 2.0);
				p.a2PeakMidSq = p.midPeak * p.midPeak;
				p.gainMD3 = p.gains.mid + p.gains.d3;
				p.fSharp = AnalyticalEdgeFocusRatio(0.0);
				p.fDefocus = AnalyticalEdgeFocusRatio(VpUnit::BandFromBase::kSigmaBase);
				p.fShiftDelta = p.fSharp - p.fDefocus;
				p.pixelBoundSigma = std::sqrt(kHuberKneeSq);
				p.rBase = VpUnit::BandFromBase::BandRadius(VpUnit::BandFromBase::kSigmaBase);
				p.rFine = VpUnit::BandFromBase::BandRadius(VpUnit::BandFromBase::kSigmaFine);
				const double hsChBase = VpUnit::BandFromBase::HalfSigma(VpUnit::BandFromBase::kSigmaBase);
				p.rChHBase = VpUnit::BandFromBase::Radius(hsChBase, 3.0, true, 0.0);
				return p;
			}();
			return phys;
		}

		bool ClearChromaTexZeroRgba32(pl_gpu gpu, pl_tex tex, const float* fallbackZeros)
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

	bool TdV2ChromaGpuEngine::ProcessChromaGpu(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const ChromaGpuInput& in,
		ChromaGpuOutput& out,
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
		StandInRegistry* standIns)
	{
		out.cellsW = 0;
		out.cellsH = 0;
		out.codedW = 0;
		out.codedH = 0;
		out.activeRefCount = 0;
		out.dispatchCount = 0;
		out.guardViolationCells = 0;
		out.guardUnreachableCells = 0;
		out.anchorHeldOutVetoCells = 0;
		out.focusVetoCells = 0;
		out.faceMaskedCells = 0;
		out.nonFiniteCells = 0;
		out.a2InvalidCells = 0;
		out.singularCells = 0;
		out.singleRefA2Cells = 0;
		out.motionStandInRefs = 0;
		out.borderBilinearPixels = 0;
		out.coarseBandOnly = false;
		out.usedHalfResChromaL = false;
		out.usedNorm16ChromaL = false;
		out.usedNorm16ChromaMH = false;
		out.usedLeanLumaReuse = false;
		out.reusedLumaMotionGate = false;
		out.reusedLumaFocusMap = false;
		out.anchorReset = false;
		out.flashAbstained = false;
		out.resyncReset = false;
		out.fadeFrozenAnchor = false;
		out.pulldownRepeatSkipped = false;
		out.realTimeLmOnlyActive = false;
		out.fastObjectMaskedCells = 0;
		out.scratchShort = false;
		out.succeeded = false;
		out.lastError.clear();
		lastDispatchCount_ = 0;
		scratchShort_ = false;
		lastError_.clear();

		const ChromaSubsampling delivSubInit = DeliveredSubsampling(in.deliveredFormat);
		const bool coarseOnly = (in.gridStatus == ChromaGridStatus::Unidentified);
		const ChromaSubsampling effCodedSub = coarseOnly ? delivSubInit : in.codedSubsampling;

		const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
		if (in.lumaW > 0 && in.lumaH > 0)
		{
			out.cellsW = (in.lumaW + cellPx - 1) / cellPx;
			out.cellsH = (in.lumaH + cellPx - 1) / cellPx;
			out.codedW = ChromaDetail::SubsampledDim(in.lumaW, SubsampleX(effCodedSub));
			out.codedH = ChromaDetail::SubsampledDim(in.lumaH, SubsampleY(effCodedSub));
		}

		if (gpu != nullptr && ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);

		// Mode::Off -> 0 GPU dispatches!
		if (!cfg_.IsEnabled())
		{
			out.succeeded = true;
			return true;
		}

		auto failVisible = [&](const std::string& msg, StandInKind kind) -> bool
		{
			lastError_ = msg;
			out.lastError = msg;
			out.succeeded = false;
			++failures_;
			if (standIns != nullptr)
				standIns->Engage(kind, msg.c_str());
			return false;
		};

		if (!gpu || !dispatch)
			return failVisible("TdV2ChromaGpuEngine::ProcessChromaGpu null pl_gpu or pl_dispatch", StandInKind::GpuDispatchFailed);
		if (ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);
		ownerGpu_ = gpu;
		if (in.lumaW <= 0 || in.lumaH <= 0 || in.receivedTex == nullptr || out.outCodedDeltaTex == nullptr)
			return failVisible("TdV2ChromaGpuEngine::ProcessChromaGpu invalid dimensions or null required texture", StandInKind::GpuDispatchFailed);
		if (!(PeakCodeForBits(cfg_.sourceBits) > 0.0) || !in.psdShape.IsValid())
			return failVisible(
				!(PeakCodeForBits(cfg_.sourceBits) > 0.0)
					? "TdV2ChromaGpuEngine::ProcessChromaGpu invalid sourceBits"
					: "TdV2ChromaGpuEngine::ProcessChromaGpu invalid/non-finite psdShape",
				StandInKind::NonFiniteClosure);
		if (!std::isfinite(in.siting.shiftX) || !std::isfinite(in.siting.shiftY))
			return failVisible("TdV2ChromaGpuEngine::ProcessChromaGpu non-finite siting", StandInKind::NonFiniteClosure);

		const bool isRgb = (in.deliveredFormat == DeliveredChromaFormat::Rgb444);
		const ChromaSubsampling delivSub = delivSubInit;
		const int dSubX = SubsampleX(delivSub);
		const int dSubY = SubsampleY(delivSub);
		const int cSubX = SubsampleX(effCodedSub);
		const int cSubY = SubsampleY(effCodedSub);
		// TD-AUDIT-H2: Never discard real chroma on Unidentified grids (coarse-only on delivered grid), and reject
		// physically impossible codedSubsampling finer than deliveredFormat (cSub < dSub).
		if (coarseOnly)
		{
			out.coarseBandOnly = true;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::ChromaGridDetector, "TdV2ChromaGpuEngine coarse band only (coded chroma grid not identified)");
		}
		else if (cSubX < dSubX || cSubY < dSubY)
		{
			return failVisible("TdV2ChromaGpuEngine codedSubsampling finer than deliveredFormat", StandInKind::GpuDispatchFailed);
		}
		const int dW = ChromaDetail::SubsampledDim(in.lumaW, dSubX);
		const int dH = ChromaDetail::SubsampledDim(in.lumaH, dSubY);
		const int cW = out.codedW;
		const int cH = out.codedH;
		const int cw = out.cellsW;
		const int ch = out.cellsH;
		const size_t numCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);

		if (isRgb && (!std::isfinite(in.matrix.kr) || !std::isfinite(in.matrix.kg) || !std::isfinite(in.matrix.kb) || !(in.matrix.kg > kEngineNumFloor)))
			return failVisible("TdV2ChromaGpuEngine::ProcessChromaGpu invalid YCbCr matrix", StandInKind::NonFiniteClosure);

		// Strict input/output aliasing check (Rule 4 / H6).
		{
			const pl_tex inputs[] = {
				in.receivedTex, in.cleanUvTex, in.prevPeak.cleanUvTex, in.nextPeak.cleanUvTex,
				chromaAnchorUvTex_, in.motionVecTex, in.motionMetaTex, in.cellPriorTex,
				in.faceMaskTex, in.fastObjectMaskTex, in.lumaFocusMapTex, in.lumaCellWeightsTex,
				in.lumaCellDiagCTex, in.lumaMotionGateTex
			};
			const pl_tex outputs[] = {
				out.outCodedDeltaTex, out.outDeliveredUvTex, out.outDeliveredRgbTex, out.outDeliveredDeltaTex
			};
			for (pl_tex inT : inputs)
			{
				if (!inT) continue;
				for (pl_tex outT : outputs)
				{
					if (outT && inT == outT)
						return failVisible("TdV2ChromaGpuEngine input/output texture aliasing forbidden", StandInKind::GpuInputOutputAlias);
				}
			}
			for (size_t i = 0; i < 4; ++i)
			{
				if (!outputs[i]) continue;
				for (size_t j = i + 1; j < 4; ++j)
				{
					if (outputs[j] && outputs[i] == outputs[j])
						return failVisible("TdV2ChromaGpuEngine output/output texture aliasing forbidden", StandInKind::GpuInputOutputAlias);
				}
			}
		}

		// Exact dimension checks on all caller textures.
		auto checkDim = [](pl_tex t, int ew, int eh) -> bool { return t == nullptr || (t->params.w == ew && t->params.h == eh); };
		if (!checkDim(in.receivedTex, dW, dH))
			return failVisible("TdV2ChromaGpuEngine receivedTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if (!checkDim(out.outCodedDeltaTex, cW, cH))
			return failVisible("TdV2ChromaGpuEngine outCodedDeltaTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if (in.cleanUvTex != nullptr && !(checkDim(in.cleanUvTex, cW, cH) || checkDim(in.cleanUvTex, dW, dH)))
			return failVisible("TdV2ChromaGpuEngine cleanUvTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if ((in.motionVecTex != nullptr) != (in.motionMetaTex != nullptr))
			return failVisible("TdV2ChromaGpuEngine partial prepacked motion textures", StandInKind::GpuDispatchFailed);
		if (!checkDim(in.motionVecTex, 3 * cw, ch) || !checkDim(in.motionMetaTex, 3 * cw, ch))
			return failVisible("TdV2ChromaGpuEngine motion texture dimension mismatch", StandInKind::GpuDispatchFailed);
		if (!checkDim(in.cellPriorTex, cw, ch))
			return failVisible("TdV2ChromaGpuEngine cellPriorTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if (!checkDim(in.faceMaskTex, cw, ch))
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::FaceMaskSizeMismatch, "TdV2ChromaGpuEngine faceMaskTex dimension mismatch");
			return failVisible("TdV2ChromaGpuEngine faceMaskTex dimension mismatch", StandInKind::GpuDispatchFailed);
		}
		if (!checkDim(in.fastObjectMaskTex, cw, ch))
			return failVisible("TdV2ChromaGpuEngine fastObjectMaskTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if (!checkDim(out.outDeliveredUvTex, dW, dH) || !checkDim(out.outDeliveredRgbTex, dW, dH) || !checkDim(out.outDeliveredDeltaTex, dW, dH))
			return failVisible("TdV2ChromaGpuEngine delivered output texture dimension mismatch", StandInKind::GpuDispatchFailed);

		const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16);
		const pl_fmt fmtRG16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
		const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (!fmtR16 || !fmtR32 || !fmtRG32 || !fmtRGBA32)
			return failVisible("TdV2ChromaGpuEngine required FP32/R16 texture formats unsupported", StandInKind::GpuDispatchFailed);
		const bool halfChromaL = (!coarseOnly && cfg_.preset == Preset::RealTime && cfg_.enableHalfResChromaL);
		const bool norm16ChromaL = (!coarseOnly && ShouldUseNorm16Bands(cfg_) && (fmtRG16 != nullptr));
		const int cHalfW = (cW + 1) / 2;
		const int cHalfH = (cH + 1) / 2;
		const int lTexW = halfChromaL ? cHalfW : cW;
		const int lTexH = halfChromaL ? cHalfH : cH;
		const pl_fmt fmtChromaL = norm16ChromaL ? fmtRG16 : fmtRG32;
		const VpSkeleton::TexFormat texFmtChromaL = norm16ChromaL ? VpSkeleton::TexFormat::RG16 : VpSkeleton::TexFormat::RG32F;
		out.usedHalfResChromaL = halfChromaL;
		out.usedNorm16ChromaL = norm16ChromaL;

		// Assemble references with strict H9 missing-motion skip (NEVER whole-frame Still blend!).
		struct ChromaRefSpec
		{
			pl_tex tex = nullptr;
			int motionSlot = 0;
			int refRole = 0;
			const CellMotionField* motion = nullptr;
			bool isExactCopy = false;
			bool isAnchor = false;
			Homography3x3 cameraHomography;
			int frameSpan = 1;
		};
		const bool hasPrepackedMotion = (in.motionVecTex != nullptr && in.motionMetaTex != nullptr);
		std::array<ChromaRefSpec, kMaxChromaGpuRefs> refSpecs{};
		int refCount = 0;

		auto tryAddRef = [&](const ChromaGpuRefInput& rIn, int slot, int role, bool isAnchor = false)
		{
			if (rIn.cleanUvTex == nullptr || refCount >= kMaxChromaGpuRefs)
				return;
			if (!(checkDim(rIn.cleanUvTex, cW, cH) || checkDim(rIn.cleanUvTex, dW, dH)))
			{
				++out.motionStandInRefs;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::GpuDispatchFailed, "TdV2ChromaGpuEngine ref dimension mismatch; ref skipped");
				return;
			}
			ChromaRefSpec sp;
			sp.tex = rIn.cleanUvTex;
			sp.motionSlot = slot;
			sp.refRole = role;
			sp.isExactCopy = rIn.isExactCopyOfCurrent;
			sp.isAnchor = isAnchor;
			sp.cameraHomography = rIn.ResolvedCameraHomography();
			sp.frameSpan = NormalizeFrameSpan(rIn.frameSpan);
			if (!hasPrepackedMotion)
			{
				if (rIn.lumaMotion == nullptr)
				{
					++out.motionStandInRefs;
					if (standIns != nullptr)
					{
						standIns->Engage(StandInKind::MissingMotionNoWholeBlend, "TdV2ChromaGpuEngine null motion field; ref skipped");
						standIns->Engage(StandInKind::MotionFieldStandIn, "TdV2ChromaGpuEngine null motion field; ref skipped");
					}
					return;
				}
				if (!rIn.lumaMotion->IsWellFormed(cw, ch))
				{
					++out.motionStandInRefs;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::MotionFieldStandIn, "TdV2ChromaGpuEngine malformed motion field; ref rejected");
					return;
				}
				sp.motion = rIn.lumaMotion;
			}
			refSpecs[static_cast<size_t>(refCount++)] = sp;
		};

		bool fadeNonFinite = false;
		const double effFadeKeep = ResolveFadeKeep(in.fadeKeep, fadeNonFinite);
		if (fadeNonFinite)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ChromaGpuEngine non-finite fadeKeep; failing closed to 0.0");
			out.nonFiniteCells = numCells;
		}
		const bool isFadeActive = (effFadeKeep > 0.0 && effFadeKeep < 1.0);
		const bool effectiveCut = in.isCutOrSpanInvalid || (effFadeKeep <= 0.0);
		const bool isAuxChromaPass = (in.seq == kInvalidBandRingSeq);
		if (in.isResync)
		{
			Reset();
			out.anchorReset = true;
			out.resyncReset = true;
		}
		else if (in.isFlash && !effectiveCut)
		{
			out.flashAbstained = true;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::FlashFrameAbstained, "TdV2ChromaGpuEngine P4 flash abstained (K=0, anchor preserved)");
			if (hasChromaAnchor_ && !in.isPulldownRepeat && !isAuxChromaPass)
				++chromaAnchorAge_;
			if (!isAuxChromaPass)
			{
				hasLastSeq_ = true;
				lastSeq_ = in.seq;
			}
		}
		const ActiveRect lumaActive = in.activeRect.Empty()
			? ActiveRect::Full(in.lumaW, in.lumaH)
			: in.activeRect.ClampedTo(in.lumaW, in.lumaH);
		if (!in.isResync && !(in.isFlash && !effectiveCut))
		{
			const bool allowRepeatSameSeq = in.isPulldownRepeat && hasLastSeq_ && (in.seq == lastSeq_);
			const bool seqDiscontinuous = !isAuxChromaPass && !allowRepeatSameSeq && hasLastSeq_ &&
				!(in.seq == 0 && lastSeq_ == 0) && (in.seq != lastSeq_ + 1);
			const bool anchorDimChanged = !isAuxChromaPass && hasChromaAnchor_ && (chromaAnchorW_ != cW || chromaAnchorH_ != cH);
			const bool anchorActiveChanged = !isAuxChromaPass && hasChromaAnchor_ && !(chromaAnchorLumaActive_ == lumaActive);
			if (effectiveCut || seqDiscontinuous || anchorDimChanged || anchorActiveChanged)
			{
				Reset();
				out.anchorReset = true;
			}
			if (!isAuxChromaPass)
			{
				hasLastSeq_ = true;
				lastSeq_ = in.seq;
			}
			if (in.isPulldownRepeat)
				out.pulldownRepeatSkipped = true;
			if (!effectiveCut)
			{
				tryAddRef(in.prevPeak, 0, 0);
				tryAddRef(in.nextPeak, 1, 1);
				// H2: Wire persistent GPU chroma anchor bank cleanly into refSpecs (RefRole::PrevPeak2) BEFORE any snapshot overwrite!
				const int maxChAnchorAge = cfg_.maxDpbBankAgeFrames > 0 ? cfg_.maxDpbBankAgeFrames : 4 * kContractBackRefs;
				if (!isAuxChromaPass && cfg_.enableDpbDetailBankV2 && cfg_.enableAnchoredCarry &&
				    hasChromaAnchor_ && chromaAnchorUvTex_ != nullptr &&
				    chromaAnchorW_ == cW && chromaAnchorH_ == cH &&
				    chromaAnchorLumaActive_ == lumaActive &&
				    chromaAnchorAge_ >= 1 && chromaAnchorAge_ <= maxChAnchorAge &&
				    refCount < kMaxChromaGpuRefs &&
				    (hasPrepackedMotion || in.hasAnchorMotion) &&
				    chromaAnchorUvTex_ != in.prevPeak.cleanUvTex &&
				    chromaAnchorUvTex_ != in.nextPeak.cleanUvTex &&
				    chromaAnchorSourceTex_ != in.prevPeak.cleanUvTex &&
				    chromaAnchorSourceTex_ != in.nextPeak.cleanUvTex &&
				    !(in.prevPeak.hasCleanSeq && hasChromaAnchorSeq_ && in.prevPeak.cleanSeq == chromaAnchorSeq_) &&
				    !(in.nextPeak.hasCleanSeq && hasChromaAnchorSeq_ && in.nextPeak.cleanSeq == chromaAnchorSeq_))
				{
					ChromaGpuRefInput ancRef;
					ancRef.cleanUvTex = chromaAnchorUvTex_;
					ancRef.lumaMotion = in.hasAnchorMotion ? in.anchorLumaMotion : nullptr;
					ancRef.cameraHomography = in.anchorCameraHomography;
					ancRef.frameSpan = NormalizeFrameSpan(in.anchorFrameSpan);
					tryAddRef(ancRef, 2, static_cast<int>(RefRole::PrevPeak2), true);
				}
			}
		}
		const ActiveRect cActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, in.lumaW, in.lumaH, cSubX, cSubY, cW, cH);
		const ActiveRect dActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, in.lumaW, in.lumaH, dSubX, dSubY, dW, dH);

		const float uBokehMode = (cfg_.bokehMode == BokehMode::LowMidCellOnly)
			? 2.0f
			: ((cfg_.bokehMode == BokehMode::LowBandCellOnly) ? 1.0f : 0.0f);
		const float uSkipFineInBokeh = BokehFineRuleActive(cfg_) ? 1.0f : 0.0f;
		const float uCAx0 = static_cast<float>(cActive.x0), uCAy0 = static_cast<float>(cActive.y0);
		const float uCAx1 = static_cast<float>(cActive.x1), uCAy1 = static_cast<float>(cActive.y1);
		const float uDAx0 = static_cast<float>(dActive.x0), uDAy0 = static_cast<float>(dActive.y0);
		const float uDAx1 = static_cast<float>(dActive.x1), uDAy1 = static_cast<float>(dActive.y1);
		const float uCShiftX = in.siting.shiftX, uCShiftY = in.siting.shiftY;
		const float uDShiftX = in.siting.shiftX, uDShiftY = in.siting.shiftY;
		const float uKr = static_cast<float>(in.matrix.kr);
		const float uKg = static_cast<float>(in.matrix.kg);
		const float uKb = static_cast<float>(in.matrix.kb);
		const float uMidCodeAnchor = static_cast<float>(std::ldexp(1.0, cfg_.sourceBits - 1));
		const bool hasSplitCleanTex = (in.hasCleanSplit && in.cleanUvTex != nullptr);
		const bool useRecCodeScale = std::isfinite(in.receivedInputCodeScale) && (in.receivedInputCodeScale > 0.0);
		if (useRecCodeScale && !hasSplitCleanTex && in.inputCodeAffine &&
		    (in.prevPeak.cleanUvTex != nullptr || in.nextPeak.cleanUvTex != nullptr))
		{
			return failVisible("TdV2ChromaGpuEngine affine ref code scale conflicts with non-split receivedInputCodeScale",
			                   StandInKind::GpuDispatchFailed);
		}
		const double rawInScale = (std::isfinite(in.inputCodeScale) && in.inputCodeScale > 0.0) ? in.inputCodeScale : 1.0;
		const double effInScale = (!hasSplitCleanTex && useRecCodeScale && std::fabs(rawInScale - 1.0) <= 1e-12)
			? in.receivedInputCodeScale
			: rawInScale;
		const bool useInCodeScale = (std::fabs(effInScale - 1.0) > 1e-12);
		const bool useInCodeAffine = in.inputCodeAffine && !(useRecCodeScale && !hasSplitCleanTex);
		const float uInCodeScale = useInCodeScale ? static_cast<float>(effInScale) : 1.0f;
		const float uRecCodeScale = useRecCodeScale ? static_cast<float>(in.receivedInputCodeScale) : 1.0f;
		const float uUnitCodeScale = 1.0f;
		const std::string inCodeScaleDef = useInCodeScale
			? (VpvGpu::DefineInt("TD_IN_CODE_SCALE", 1) + (!useInCodeAffine ? VpvGpu::DefineInt("TD_IN_CODE_NO_ZERO", 1) : std::string()))
			: std::string();
		const std::string recCodeScaleDef = useRecCodeScale ? VpvGpu::DefineInt("TD_REC_CODE_SCALE", 1) : std::string();

		const ChromaEarlyHeaderKey earlyHdrKey{
			in.lumaW, in.lumaH, cw, ch, cellPx, cW, cH, dW, dH, cSubX, cSubY, dSubX, dSubY,
			useInCodeScale, useInCodeAffine, useRecCodeScale
		};
		if (!chromaEarlyHeaderCache_.valid || !(chromaEarlyHeaderCache_.key == earlyHdrKey))
		{
			chromaEarlyHeaderCache_.Clear();
			chromaEarlyHeaderCache_.valid = true;
			chromaEarlyHeaderCache_.key = earlyHdrKey;
		}
		auto getCodedDimHdr = [&]() -> const std::string&
		{
			if (chromaEarlyHeaderCache_.codedDimHdr.empty())
				chromaEarlyHeaderCache_.codedDimHdr = VpvGpu::DefineInt("TD_CH_W", cW) + VpvGpu::DefineInt("TD_CH_H", cH);
			return chromaEarlyHeaderCache_.codedDimHdr;
		};
		auto getAnchorSnapHdr = [&]() -> const std::string&
		{
			if (chromaEarlyHeaderCache_.anchorSnapHdr.empty())
			{
				chromaEarlyHeaderCache_.anchorSnapHdr =
					VpvGpu::DefineInt("TD_CH_W", cW) + VpvGpu::DefineInt("TD_CH_H", cH) +
					inCodeScaleDef + Shaders::kCoreHelpers;
			}
			return chromaEarlyHeaderCache_.anchorSnapHdr;
		};
		auto getDelivDimHdr = [&]() -> const std::string&
		{
			if (chromaEarlyHeaderCache_.delivDimHdr.empty())
				chromaEarlyHeaderCache_.delivDimHdr = VpvGpu::DefineInt("TD_CH_W", dW) + VpvGpu::DefineInt("TD_CH_H", dH);
			return chromaEarlyHeaderCache_.delivDimHdr;
		};
		auto getAnchorReduceHdr = [&]() -> const std::string&
		{
			if (chromaEarlyHeaderCache_.anchorReduceHdr.empty())
			{
				std::string rHdr = Detail::StaticGeomDefines(in.lumaW, in.lumaH, cw, ch, cellPx);
				rHdr += VpvGpu::DefineInt("TD_CH_W", cW) + VpvGpu::DefineInt("TD_CH_H", cH);
				rHdr += VpvGpu::DefineInt("TD_CSUB_X", cSubX) + VpvGpu::DefineInt("TD_CSUB_Y", cSubY);
				rHdr += VpvGpu::DefineInt("TD_DSUB_X", dSubX) + VpvGpu::DefineInt("TD_DSUB_Y", dSubY);
				rHdr += VpvGpu::DefineInt("TD_REDUCE_FROM_RGB", 0);
				rHdr += inCodeScaleDef;
				rHdr += Shaders::kCoreHelpers;
				rHdr += ChromaShaders::kPassChromaReduceHeader;
				chromaEarlyHeaderCache_.anchorReduceHdr = std::move(rHdr);
			}
			return chromaEarlyHeaderCache_.anchorReduceHdr;
		};
		auto getApplyHdr = [&](bool withVeto, bool writeDelivDelta) -> const std::string&
		{
			const size_t idx = (withVeto ? 2u : 0u) + (writeDelivDelta ? 1u : 0u);
			std::string& slot = chromaEarlyHeaderCache_.applyHdr[idx];
			if (slot.empty())
			{
				std::string aHdr;
				aHdr += VpvGpu::DefineInt("TD_DW", dW);
				aHdr += VpvGpu::DefineInt("TD_DH", dH);
				aHdr += VpvGpu::DefineInt("TD_DSUB_X", dSubX);
				aHdr += VpvGpu::DefineInt("TD_DSUB_Y", dSubY);
				aHdr += VpvGpu::DefineInt("TD_CSUB_X", cSubX);
				aHdr += VpvGpu::DefineInt("TD_CSUB_Y", cSubY);
				aHdr += VpvGpu::Define("TD_NUM_FLOOR", kEngineNumFloor);
				if (!writeDelivDelta)
					aHdr += VpvGpu::DefineInt("TD_CH_SKIP_DELIV_DELTA", 1);
				if (withVeto)
				{
					aHdr += VpvGpu::DefineInt("TD_CHROMA_APPLY_HAS_VETO", 1);
					aHdr += VpvGpu::DefineInt("TD_CW", cw);
					aHdr += VpvGpu::DefineInt("TD_CH", ch);
					aHdr += VpvGpu::DefineInt("TD_CELL_PX", cellPx);
				}
				aHdr += inCodeScaleDef + recCodeScaleDef;
				aHdr += Shaders::kCoreHelpers;
				aHdr += Shaders::kPassChromaDeltaHeader;
				slot = std::move(aHdr);
			}
			return slot;
		};

		// H2 + HIGH-2: Persistent GPU chroma anchor snapshot helper — allows post-cut frame 0 I-frame seeding
		// (effFadeKeep > 0.0 && !isFadeActive) and supports BOTH cW x cH AND dW x dH cleanUvTex (reducing on-the-fly if needed)!
		auto updateChromaAnchor = [&](int& dispCount, pl_tex snapshotSrcTex, float snapScale) -> bool
		{
			if (!cfg_.enableDpbDetailBankV2 || !cfg_.enableAnchoredCarry || in.isResync || in.isFlash || (in.seq == kInvalidBandRingSeq))
				return true;
			if (in.isAnchorFrame && isFadeActive)
			{
				out.fadeFrozenAnchor = true;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::CadenceSuspendedFade, "TdV2ChromaGpuEngine U7 fade froze chroma anchor bank");
				return true;
			}
			if (in.isAnchorFrame && !in.isPulldownRepeat && effFadeKeep > 0.0 && !isFadeActive && !in.hasCleanSplit)
			{
				++out.noSplitCarrySkips; // P-TD C8: chroma anchor snapshot not written without a grain-free split
				if (standIns != nullptr)
					standIns->Engage(StandInKind::NoSplitCarryAndBankSkipped, "TdV2ChromaGpuEngine no chroma split: anchor not written");
			}
			if (in.isAnchorFrame && !in.isPulldownRepeat && effFadeKeep > 0.0 && !isFadeActive &&
			    in.hasCleanSplit && snapshotSrcTex != nullptr)
			{
				const bool srcIsCoded = (snapshotSrcTex->params.w == cW && snapshotSrcTex->params.h == cH);
				const bool srcIsDeliv = (!srcIsCoded && snapshotSrcTex->params.w == dW && snapshotSrcTex->params.h == dH);
				if (srcIsCoded || srcIsDeliv)
				{
					if (!Detail::EnsureTex(gpu, chromaAnchorUvTex_, cW, cH, fmtRG32, true, true, false, false))
						return failVisible("TdV2ChromaGpuEngine chromaAnchorUvTex alloc failed", StandInKind::GpuDispatchFailed);
					if (srcIsCoded)
					{
						constexpr const char* kCopyRgBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_CH_W || p.y >= TD_CH_H) return;
imageStore(dst_uv, p, vec4(td_in_code2(texelFetch(src_uv, p, 0).xy), 0.0, 0.0));
)GLSL";
						pl_shader_desc dc[2] = {
							VpvGpu::Sampled("src_uv", snapshotSrcTex),
							VpvGpu::Storage("dst_uv", chromaAnchorUvTex_)
						};
						pl_shader_var vc[1] = { VpvGpu::Var("u_in_code_scale", &snapScale) };
						if (!VpvGpu::Pass(dispatch, "td_v2_chroma_anchor_snapshot", getAnchorSnapHdr(), kCopyRgBody, dc, 2,
						                  useInCodeScale ? vc : nullptr, useInCodeScale ? 1 : 0,
						                  Detail::GroupsFor(cW, 16), Detail::GroupsFor(cH, 16), 0, 16, 16))
							return failVisible("td_v2_chroma_anchor_snapshot dispatch failed", StandInKind::GpuDispatchFailed);
					}
					else
					{
						pl_shader_desc dr[2] = {
							VpvGpu::Sampled("src_deliv", snapshotSrcTex),
							VpvGpu::Storage("dst_coded", chromaAnchorUvTex_)
						};
						pl_shader_var vr[13] = {
							VpvGpu::Var("u_dax0", &uDAx0), VpvGpu::Var("u_day0", &uDAy0),
							VpvGpu::Var("u_dax1", &uDAx1), VpvGpu::Var("u_day1", &uDAy1),
							VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
							VpvGpu::Var("u_dshift_x", &uDShiftX), VpvGpu::Var("u_dshift_y", &uDShiftY),
							VpvGpu::Var("u_kr", &uKr), VpvGpu::Var("u_kg", &uKg), VpvGpu::Var("u_kb", &uKb),
							VpvGpu::Var("u_mid_code", &uMidCodeAnchor),
							VpvGpu::Var("u_in_code_scale", &snapScale)
						};
						if (!VpvGpu::Pass(dispatch, "td_v2_chroma_anchor_reduce_snapshot", getAnchorReduceHdr(), ChromaShaders::kPassChromaReduce,
						                  dr, 2, vr, useInCodeScale ? 13 : 12, Detail::GroupsFor(cW, 16), Detail::GroupsFor(cH, 16), 0, 16, 16))
							return failVisible("td_v2_chroma_anchor_reduce_snapshot dispatch failed", StandInKind::GpuDispatchFailed);
					}
					++dispCount;
					hasChromaAnchor_ = true;
					chromaAnchorSourceTex_ = snapshotSrcTex;
					chromaAnchorSeq_ = in.seq;
					hasChromaAnchorSeq_ = true;
					chromaAnchorW_ = cW;
					chromaAnchorH_ = cH;
					chromaAnchorAge_ = 1;
					chromaAnchorLumaActive_ = lumaActive;
					return true;
				}
			}
			if (hasChromaAnchor_ && !in.isPulldownRepeat)
				++chromaAnchorAge_;
			return true;
		};
		out.activeRefCount = static_cast<size_t>(refCount);

		const bool wantZeroCopyApply = cfg_.ModifiesPixels() &&
			((!isRgb && out.outDeliveredUvTex != nullptr) || (isRgb && out.outDeliveredRgbTex != nullptr));

		// Shared helper for zero-copy delivered chroma apply (normal veto-clamped path + all-zero passthrough closure).
		auto runZeroCopyApply = [&](bool allZeroDelta, pl_tex vetoPriorTex, pl_tex vetoFaceTex,
		                            pl_tex vetoWarpDiagTex, float vetoHasPrior, float vetoHasFace,
		                            float vetoHasWarpDiag, float vetoHasCrGrain, float vetoHasStepScale,
		                            int& dispCount) -> bool
		{
			if (wantZeroCopyApply)
			{
				const bool writeDelivDelta = (out.outDeliveredDeltaTex != nullptr);
				const bool identityGrid = (effCodedSub == delivSub && cW == dW && cH == dH);
				const float uAllZero = allZeroDelta ? 1.0f : 0.0f;
				const float uIdent = identityGrid ? 1.0f : 0.0f;
				const float uDShX = dSubX > 1 ? in.siting.shiftX : 0.0f;
				const float uDShY = dSubY > 1 ? in.siting.shiftY : 0.0f;
				const float uCShX = cSubX > 1 ? in.siting.shiftX : 0.0f;
				const float uCShY = cSubY > 1 ? in.siting.shiftY : 0.0f;
				const bool withVeto = (!allZeroDelta && vetoPriorTex != nullptr && vetoFaceTex != nullptr && vetoWarpDiagTex != nullptr);
				const std::string& aHdr = getApplyHdr(withVeto, writeDelivDelta);

				const int dGx = Detail::GroupsFor(dW, 16);
				const int dGy = Detail::GroupsFor(dH, 16);
				if (!isRgb)
				{
					pl_shader_desc da[7];
					int nd = 0;
					da[nd++] = VpvGpu::Sampled("deliv_uv", in.receivedTex);
					da[nd++] = VpvGpu::Sampled("coded_delta", out.outCodedDeltaTex);
					da[nd++] = VpvGpu::Storage("out_uv", out.outDeliveredUvTex);
					if (writeDelivDelta)
						da[nd++] = VpvGpu::Storage("out_delta", out.outDeliveredDeltaTex);
					if (withVeto)
					{
						da[nd++] = VpvGpu::Sampled("cell_prior", vetoPriorTex);
						da[nd++] = VpvGpu::Sampled("face_mask", vetoFaceTex);
						da[nd++] = VpvGpu::Sampled("warp_diag", vetoWarpDiagTex);
					}
					pl_shader_var va[22] = {
						VpvGpu::Var("u_dshift_x", &uDShX), VpvGpu::Var("u_dshift_y", &uDShY),
						VpvGpu::Var("u_cshift_x", &uCShX), VpvGpu::Var("u_cshift_y", &uCShY),
						VpvGpu::Var("u_all_zero_delta", &uAllZero), VpvGpu::Var("u_identity_grid", &uIdent),
						VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
						VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
						VpvGpu::Var("u_dax0", &uDAx0), VpvGpu::Var("u_day0", &uDAy0),
						VpvGpu::Var("u_dax1", &uDAx1), VpvGpu::Var("u_day1", &uDAy1),
						VpvGpu::Var("u_has_face_mask", &vetoHasFace),
						VpvGpu::Var("u_has_cell_prior", &vetoHasPrior),
						VpvGpu::Var("u_bokeh_mode", &uBokehMode),
						VpvGpu::Var("u_has_warp_diag", &vetoHasWarpDiag),
						VpvGpu::Var("u_cell_prior_has_cr_grain", &vetoHasCrGrain),
						VpvGpu::Var("u_cell_prior_has_step_scale", &vetoHasStepScale)
					};
					int nVa = withVeto ? 20 : 14;
					if (useInCodeScale)
						va[nVa++] = VpvGpu::Var("u_in_code_scale", &uInCodeScale);
					if (useRecCodeScale)
						va[nVa++] = VpvGpu::Var("u_rec_code_scale", &uRecCodeScale);
					if (!VpvGpu::Pass(dispatch, "td_v2_chroma_apply_yuv", aHdr, Shaders::kPassChromaApplyYuv,
					                  da, nd, va, nVa, dGx, dGy, 0, 16, 16))
						return failVisible("td_v2_chroma_apply_yuv dispatch failed", StandInKind::GpuDispatchFailed);
				}
				else
				{
					pl_shader_desc da[7];
					int nd = 0;
					da[nd++] = VpvGpu::Sampled("deliv_rgb", in.receivedTex);
					da[nd++] = VpvGpu::Sampled("coded_delta", out.outCodedDeltaTex);
					da[nd++] = VpvGpu::Storage("out_rgb", out.outDeliveredRgbTex);
					if (writeDelivDelta)
						da[nd++] = VpvGpu::Storage("out_delta", out.outDeliveredDeltaTex);
					if (withVeto)
					{
						da[nd++] = VpvGpu::Sampled("cell_prior", vetoPriorTex);
						da[nd++] = VpvGpu::Sampled("face_mask", vetoFaceTex);
						da[nd++] = VpvGpu::Sampled("warp_diag", vetoWarpDiagTex);
					}
					pl_shader_var va[25] = {
						VpvGpu::Var("u_dshift_x", &uDShX), VpvGpu::Var("u_dshift_y", &uDShY),
						VpvGpu::Var("u_cshift_x", &uCShX), VpvGpu::Var("u_cshift_y", &uCShY),
						VpvGpu::Var("u_all_zero_delta", &uAllZero), VpvGpu::Var("u_identity_grid", &uIdent),
						VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
						VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
						VpvGpu::Var("u_dax0", &uDAx0), VpvGpu::Var("u_day0", &uDAy0),
						VpvGpu::Var("u_dax1", &uDAx1), VpvGpu::Var("u_day1", &uDAy1),
						VpvGpu::Var("u_kr", &uKr), VpvGpu::Var("u_kg", &uKg), VpvGpu::Var("u_kb", &uKb),
						VpvGpu::Var("u_has_face_mask", &vetoHasFace),
						VpvGpu::Var("u_has_cell_prior", &vetoHasPrior),
						VpvGpu::Var("u_bokeh_mode", &uBokehMode),
						VpvGpu::Var("u_has_warp_diag", &vetoHasWarpDiag),
						VpvGpu::Var("u_cell_prior_has_cr_grain", &vetoHasCrGrain),
						VpvGpu::Var("u_cell_prior_has_step_scale", &vetoHasStepScale)
					};
					int nVa = withVeto ? 23 : 17;
					if (useInCodeScale)
						va[nVa++] = VpvGpu::Var("u_in_code_scale", &uInCodeScale);
					if (useRecCodeScale)
						va[nVa++] = VpvGpu::Var("u_rec_code_scale", &uRecCodeScale);
					if (!VpvGpu::Pass(dispatch, "td_v2_chroma_apply_rgb", aHdr, Shaders::kPassChromaApplyRgb,
					                  da, nd, va, nVa, dGx, dGy, 0, 16, 16))
						return failVisible("td_v2_chroma_apply_rgb dispatch failed", StandInKind::GpuDispatchFailed);
				}
				++dispCount;
			}
			else if (allZeroDelta && out.outDeliveredDeltaTex != nullptr)
			{
				constexpr const char* kZeroDelivBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_CH_W || p.y >= TD_CH_H) return;
imageStore(out_coded_delta, p, vec4(0.0));
)GLSL";
				pl_shader_desc dzd[1] = { VpvGpu::Storage("out_coded_delta", out.outDeliveredDeltaTex) };
				if (!VpvGpu::Pass(dispatch, "td_v2_chroma_zero_deliv_delta", getDelivDimHdr(), kZeroDelivBody, dzd, 1, nullptr, 0,
				                  Detail::GroupsFor(dW, 16), Detail::GroupsFor(dH, 16), 0, 16, 16))
				{
					return failVisible("td_v2_chroma_zero_deliv_delta dispatch failed", StandInKind::GpuDispatchFailed);
				}
				++dispCount;
			}
			return true;
		};

		// Helper to zero outCodedDeltaTex AND refresh delivered outputs cleanly on no-ref / cut / invalid-A2 closure.
		auto zeroCodedDeltaAndApply = [&]() -> bool
		{
			constexpr const char* kZeroBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_CH_W || p.y >= TD_CH_H) return;
imageStore(out_coded_delta, p, vec4(0.0));
)GLSL";
			pl_shader_desc dz[1] = { VpvGpu::Storage("out_coded_delta", out.outCodedDeltaTex) };
			if (!VpvGpu::Pass(dispatch, "td_v2_chroma_zero_delta", getCodedDimHdr(), kZeroBody, dz, 1, nullptr, 0,
			                  Detail::GroupsFor(cW, 16), Detail::GroupsFor(cH, 16), 0, 16, 16))
			{
				return failVisible("td_v2_chroma_zero_delta dispatch failed", StandInKind::GpuDispatchFailed);
			}
			int zDispatches = 1;
			if (!runZeroCopyApply(true, nullptr, nullptr, nullptr, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, zDispatches))
				return false;
			if (!updateChromaAnchor(zDispatches, in.cleanUvTex, uInCodeScale))
				return false;
			out.dispatchCount = zDispatches;
			lastDispatchCount_ = zDispatches;
			out.succeeded = true;
			return true;
		};

		if (refCount == 0)
		{
			const bool isAuxChK0 = (in.seq == kInvalidBandRingSeq);
			if (!effectiveCut && (effFadeKeep >= 1.0) && !in.isPulldownRepeat && !isAuxChK0 &&
			    (in.frameRole == QualityPattern::FrameRole::Peak || in.isAnchorFrame))
			{
				chEbGopEpoch_ = (chEbGopEpoch_ + 1u) & 0xFFFFu;
				a2eHistoryCb_.AdvanceGopEpoch();
				a2eHistoryCr_.AdvanceGopEpoch();
				for (auto& h : a2eHistoryCbPerRef_) h.AdvanceGopEpoch();
				for (auto& h : a2eHistoryCrPerRef_) h.AdvanceGopEpoch();
			}
			return zeroCodedDeltaAndApply();
		}

		// Validate coding step prior upfront (1:1 parity with TdV2ChromaEngine / TdV2GpuEngine).
		const Detail::ResolvedA2StepPrior a2 = Detail::ResolveA2StepPrior(
			in.hasStepPrior, in.estimatedStepDelta, in.deadZonePhi, in.zeroCoeffFraction, standIns, cfg_.sourceBits);
		if (!a2.stats.valid)
		{
			if (standIns != nullptr)
			{
				if (a2.inputNonFinite)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ChromaGpuEngine non-finite A2 step/phi stats");
				standIns->Engage(StandInKind::A2StatsInvalid, "TdV2ChromaGpuEngine invalid A2 stats; delta closed to 0");
			}
			out.a2InvalidCells = numCells;
			if (a2.inputNonFinite)
				out.nonFiniteCells = numCells;
			return zeroCodedDeltaAndApply();
		}

		// TD-AUDIT-L2: Determine upfront which coded-grid reduction scratch textures are actually needed
		// so native YUV frames acquire ZERO reduction scratch (-47..190 MiB VRAM at 4K!).
		const bool needReduceRec = isRgb || (in.receivedTex->params.w != cW || in.receivedTex->params.h != cH) || (effCodedSub != delivSub);
		const bool needReduceClean = (in.hasCleanSplit && in.cleanUvTex != nullptr) &&
		                             (in.cleanUvTex->params.w != cW || in.cleanUvTex->params.h != cH);
		bool needReduceRef = false;
		for (int k = 0; k < refCount; ++k)
		{
			const ChromaRefSpec& rs = refSpecs[static_cast<size_t>(k)];
			if (rs.tex->params.w != cW || rs.tex->params.h != cH)
			{
				needReduceRef = true;
				break;
			}
		}

		// Acquire per-frame scratch from shared ScratchArena (kChromaArenaScope = 0x0403, ZERO silent private fallback!).
		const bool needBandTmp = !halfChromaL;
		Detail::ArenaScopeGuard scopeGuard(arena, kChromaArenaScope);
		ChromaScratchSet sc{};
		if (arena != nullptr)
		{
			DestroyPrivateScratch(gpu);
			const uint32_t ucW = static_cast<uint32_t>(cW);
			const uint32_t ucH = static_cast<uint32_t>(cH);
			const uint32_t ulW = static_cast<uint32_t>(lTexW);
			const uint32_t ulH = static_cast<uint32_t>(lTexH);
			const uint32_t ucw = static_cast<uint32_t>(cw);
			const uint32_t uch = static_cast<uint32_t>(ch);
			const pl_fmt fmtRGBA16Arena = norm16ChromaL
				? VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA16)
				: nullptr;
			const VpSkeleton::TexFormat texFmtChromaMH = (norm16ChromaL && fmtRGBA16Arena != nullptr)
				? VpSkeleton::TexFormat::RGBA16
				: VpSkeleton::TexFormat::RGBA32F;
			const VpSkeleton::TexShape shRG{ ucW, ucH, VpSkeleton::TexFormat::RG32F };
			const VpSkeleton::TexShape shChL{ ulW, ulH, texFmtChromaL };
			const VpSkeleton::TexShape shRGBA{ ucW, ucH, texFmtChromaMH };
			const VpSkeleton::TexShape shR16{ ucW, ucH, VpSkeleton::TexFormat::R16 };
			const VpSkeleton::TexShape shCell3RGBA{ 3u * ucw, uch, VpSkeleton::TexFormat::RGBA32F };
			const VpSkeleton::TexShape shCellStats{ 3u * ucw, 3u * uch, VpSkeleton::TexFormat::RGBA32F };
			const VpSkeleton::TexShape shCellRG{ ucw, uch, VpSkeleton::TexFormat::RG32F };
			const VpSkeleton::TexShape shCellRGBA{ ucw, uch, VpSkeleton::TexFormat::RGBA32F };

			bool ok = scopeGuard.opened;
			if (ok)
			{
				sc.curL = arena->Acquire(kChromaArenaOwner, shChL);
				for (int i = 0; i < kMaxChromaGpuRefs; ++i)
					sc.refL[i] = arena->Acquire(kChromaArenaOwner, shChL);
				if (halfChromaL)
					sc.halfAreaTmp = arena->Acquire(kChromaArenaOwner, shChL);
				sc.warpedUv = arena->Acquire(kChromaArenaOwner, shRG);
				sc.codedDeltaRaw = arena->Acquire(kChromaArenaOwner, shRG);
				if (needReduceRec)
					sc.reducedRec = arena->Acquire(kChromaArenaOwner, shRG);
				if (needReduceClean)
					sc.reducedClean = arena->Acquire(kChromaArenaOwner, shRG);
				if (needReduceRef)
					sc.reducedRef = arena->Acquire(kChromaArenaOwner, shRG);

				sc.curMH = arena->Acquire(kChromaArenaOwner, shRGBA);
				for (int i = 0; i < kMaxChromaGpuRefs; ++i)
					sc.refMH[i] = arena->Acquire(kChromaArenaOwner, shRGBA);
				if (needBandTmp)
					sc.bandTmpCb = arena->Acquire(kChromaArenaOwner, shRGBA);
				// Carbon LOW-1 + Pass 3A + F3 Lean Chroma: dead sc.bandTmpCr eliminated & sc.bandTmpCb dropped in halfChromaL!

				sc.refFlags[0] = arena->Acquire(kChromaArenaOwner, shR16);
				sc.refFlags[1] = arena->Acquire(kChromaArenaOwner, shR16);

				sc.motionGate = arena->Acquire(kChromaArenaOwner, shCell3RGBA);
				sc.weightsCb = arena->Acquire(kChromaArenaOwner, shCell3RGBA);
				sc.weightsCr = arena->Acquire(kChromaArenaOwner, shCell3RGBA);
				sc.diagCb = arena->Acquire(kChromaArenaOwner, shCell3RGBA);
				sc.diagCr = arena->Acquire(kChromaArenaOwner, shCell3RGBA);

				sc.statsCb = arena->Acquire(kChromaArenaOwner, shCellStats);
				sc.statsCr = arena->Acquire(kChromaArenaOwner, shCellStats);

				sc.ownGrain = arena->Acquire(kChromaArenaOwner, shCellRGBA);
				sc.warpDiag = arena->Acquire(kChromaArenaOwner, shCellRG);
				sc.diagFlags = arena->Acquire(kChromaArenaOwner, shCellRGBA);
				sc.guardCell = arena->Acquire(kChromaArenaOwner, shCellRGBA);
				ok = sc.AllNonNull(needReduceRec, needReduceClean, needReduceRef, halfChromaL, needBandTmp);
			}
			if (!ok)
			{
				scratchShort_ = true;
				out.scratchShort = true;
				return failVisible("TdV2ChromaGpuEngine GPU scratch arena shortage (frame skipped visibly)", StandInKind::GpuScratchShortage);
			}
		}
		else
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::GpuPrivateScratchFallback, "TdV2ChromaGpuEngine arena == nullptr; using owned priv* scratch");
			const pl_fmt fmtRGBA16 = norm16ChromaL
				? pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE))
				: nullptr;
			const pl_fmt fmtChromaMH = (norm16ChromaL && fmtRGBA16 != nullptr) ? fmtRGBA16 : fmtRGBA32;
			if (!EnsurePrivateScratch(gpu, cW, cH, lTexW, lTexH, cw, ch, fmtR16, fmtChromaL, fmtRG32, fmtChromaMH, fmtRGBA32,
			                          needReduceRec, needReduceClean, needReduceRef, halfChromaL, needBandTmp, sc))
				return failVisible("TdV2ChromaGpuEngine private scratch allocation failed", StandInKind::GpuDispatchFailed);
		}

		// Resolve host-readable tiny cell-grid diagnostic targets when readbackCellDiagnostics is requested.
		pl_tex dstWarpDiag = sc.warpDiag;
		pl_tex dstDiagFlags = sc.diagFlags;
		pl_tex dstGuardCell = sc.guardCell;
		if (out.readbackCellDiagnostics)
		{
			if (!Detail::EnsureTex(gpu, outWarpDiagTex_, cw, ch, fmtRG32, true, true, false, true) ||
			    !Detail::EnsureTex(gpu, outDiagFlagsTex_, cw, ch, fmtRGBA32, true, true, false, true) ||
			    !Detail::EnsureTex(gpu, outGuardCellTex_, cw, ch, fmtRGBA32, true, true, false, true))
			{
				return failVisible("TdV2ChromaGpuEngine diagnostic readback target alloc failed", StandInKind::GpuDispatchFailed);
			}
			dstWarpDiag = outWarpDiagTex_;
			dstDiagFlags = outDiagFlagsTex_;
			dstGuardCell = outGuardCellTex_;
		}

		// Upload motion, cellPrior, and faceMask ONLY when prepacked GPU textures are absent.
		const int K = refCount;
		pl_tex motionVecTex = in.motionVecTex;
		pl_tex motionMetaTex = in.motionMetaTex;
		int motionMetaFbMask = 0;
		const bool stagedMotion = (!motionVecTex || !motionMetaTex);
		if (stagedMotion)
		{
			if (!Detail::EnsureTex(gpu, inMotionVecTex_, 3 * cw, ch, fmtRGBA32, true, false, true, false) ||
			    !Detail::EnsureTex(gpu, inMotionMetaTex_, 3 * cw, ch, fmtRGBA32, true, false, true, false))
				return failVisible("TdV2ChromaGpuEngine motion staging alloc failed", StandInKind::GpuDispatchFailed);
			const size_t motElems = static_cast<size_t>(3 * cw) * static_cast<size_t>(ch) * 4u;
			scratchMotVecBuf_.assign(motElems, 0.0f);
			scratchMotMetaBuf_.assign(motElems, 0.0f);
			for (int k = 0; k < K; ++k)
			{
				const CellMotionField& mf = *refSpecs[static_cast<size_t>(k)].motion;
				const int slot = (std::max)(0, (std::min)(2, refSpecs[static_cast<size_t>(k)].motionSlot));
				const bool hasConf = !mf.confidence.empty();
				const bool hasFb = mf.fbErrorPx.size() == numCells;
				if (hasFb)
					motionMetaFbMask |= (1 << slot);
				for (int cy = 0; cy < ch; ++cy)
				{
					for (int cx = 0; cx < cw; ++cx)
					{
						const size_t srcIdx = static_cast<size_t>(cy) * cw + cx;
						const size_t dst = static_cast<size_t>(cy) * (3 * cw) + static_cast<size_t>(slot * cw + cx);
						scratchMotVecBuf_[dst * 4u + 0u] = static_cast<float>(mf.vx[srcIdx]);
						scratchMotVecBuf_[dst * 4u + 1u] = static_cast<float>(mf.vy[srcIdx]);
						scratchMotVecBuf_[dst * 4u + 2u] = static_cast<float>(mf.camVx[srcIdx]);
						scratchMotVecBuf_[dst * 4u + 3u] = static_cast<float>(mf.camVy[srcIdx]);
						scratchMotMetaBuf_[dst * 4u + 0u] = static_cast<float>(static_cast<int>(mf.cls[srcIdx]));
						scratchMotMetaBuf_[dst * 4u + 1u] = mf.valid[srcIdx] ? 1.0f : 0.0f;
						scratchMotMetaBuf_[dst * 4u + 2u] = hasConf ? static_cast<float>(mf.confidence[srcIdx]) : 1.0f;
						scratchMotMetaBuf_[dst * 4u + 3u] = hasFb ? static_cast<float>(mf.fbErrorPx[srcIdx]) : 0.0f;
					}
				}
			}
			if (!Detail::UploadFloats(gpu, inMotionVecTex_, scratchMotVecBuf_.data()) ||
			    !Detail::UploadFloats(gpu, inMotionMetaTex_, scratchMotMetaBuf_.data()))
				return failVisible("TdV2ChromaGpuEngine motion upload failed", StandInKind::GpuDispatchFailed);
			motionVecTex = inMotionVecTex_;
			motionMetaTex = inMotionMetaTex_;
		}
		const int motionMetaComps = (motionMetaTex->params.format != nullptr) ? motionMetaTex->params.format->num_components : 2;
		const float uMotionMetaHasConf = (motionMetaComps >= 3) ? 1.0f : 0.0f;
		if (!stagedMotion)
			motionMetaFbMask = (motionMetaComps >= 4) ? static_cast<int>(in.motionMetaFbSlotMask & 0x7u) : 0;
		const float uMotionMetaHasFb = static_cast<float>(motionMetaFbMask);
		const float uEnableHardFbGate = cfg_.enableHardFbOcclusionGate ? 1.0f : 0.0f;

		pl_tex cellPriorTex = in.cellPriorTex;
		if (!cellPriorTex)
		{
			if (!Detail::EnsureTex(gpu, inCellPriorTex_, cw, ch, fmtRGBA32, true, false, true, false))
				return failVisible("TdV2ChromaGpuEngine cellPrior staging alloc failed", StandInKind::GpuDispatchFailed);
			const int grainCellPx = cfg_.grainCellPx > 0 ? cfg_.grainCellPx : cellPx;
			const int gW = (in.lumaW + grainCellPx - 1) / grainCellPx;
			scratchFloatBuf_.resize(numCells * 4u);
			bool oob = false;
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					const size_t cIdx = static_cast<size_t>(cy) * cw + cx;
					const int gcx = MapCellToGrainGrid(cx, cellPx, grainCellPx);
					const int gcy = MapCellToGrainGrid(cy, cellPx, grainCellPx);
					const size_t gIdx = static_cast<size_t>(gcy) * static_cast<size_t>(gW) + static_cast<size_t>(gcx);
					float gvCb = 0.0f;
					if (!in.retainedGrainVarCb.empty())
					{
						if (gIdx < in.retainedGrainVarCb.size()) gvCb = static_cast<float>(in.retainedGrainVarCb[gIdx]);
						else oob = true;
					}
					float gvCr = gvCb;
					if (!in.retainedGrainVarCr.empty())
					{
						if (gIdx < in.retainedGrainVarCr.size()) gvCr = static_cast<float>(in.retainedGrainVarCr[gIdx]);
						else oob = true;
					}
					float expFc = 0.0f;
					if (in.explicitFocusChangeCells != nullptr && cIdx < in.explicitFocusChangeCells->size() && (*in.explicitFocusChangeCells)[cIdx] != 0u)
						expFc += 1.0f;
					if (in.explicitDefocusedCells != nullptr && cIdx < in.explicitDefocusedCells->size() && (*in.explicitDefocusedCells)[cIdx] != 0u)
						expFc += 2.0f;
					float sScale = 1.0f;
					if (cIdx < in.cellStepScale.size())
						sScale = static_cast<float>(in.cellStepScale[cIdx]);
					scratchFloatBuf_[cIdx * 4u + 0u] = gvCb;
					scratchFloatBuf_[cIdx * 4u + 1u] = expFc;
					scratchFloatBuf_[cIdx * 4u + 2u] = sScale;
					scratchFloatBuf_[cIdx * 4u + 3u] = gvCr;
				}
			}
			if (oob && standIns != nullptr)
				standIns->Engage(StandInKind::GrainPriorOutOfRange, "TdV2ChromaGpuEngine retainedGrainVar undersized");
			if (!Detail::UploadFloats(gpu, inCellPriorTex_, scratchFloatBuf_.data()))
				return failVisible("TdV2ChromaGpuEngine cellPrior upload failed", StandInKind::GpuDispatchFailed);
			cellPriorTex = inCellPriorTex_;
		}
		const int priorComps = cellPriorTex->params.format ? cellPriorTex->params.format->num_components : 2;
		const float uPriorHasStep = (priorComps >= 3) ? 1.0f : 0.0f;
		const float uPriorHasCrGrain = (priorComps >= 4) ? 1.0f : 0.0f;

		pl_tex faceMaskTex = in.faceMaskTex;
		bool hasFaceMask = (faceMaskTex != nullptr);
		size_t cpuFaceMasked = 0;
		if (!hasFaceMask && in.faceMask != nullptr && !in.faceMask->empty())
		{
			if (in.faceMask->size() != numCells && standIns != nullptr)
				standIns->Engage(StandInKind::FaceMaskSizeMismatch, "TdV2ChromaGpuEngine faceMask size mismatch");
			scratchFloatBuf_.assign(numCells, 0.0f);
			for (size_t i = 0; i < numCells; ++i)
			{
				if (i >= in.faceMask->size() || (*in.faceMask)[i] != 0u) { scratchFloatBuf_[i] = 1.0f; ++cpuFaceMasked; }
			}
			if (cpuFaceMasked > 0)
			{
				if (!Detail::EnsureTex(gpu, inFaceMaskTex_, cw, ch, fmtR32, true, false, true, false) ||
				    !Detail::UploadFloats(gpu, inFaceMaskTex_, scratchFloatBuf_.data()))
					return failVisible("TdV2ChromaGpuEngine faceMask upload failed", StandInKind::GpuDispatchFailed);
				faceMaskTex = inFaceMaskTex_;
				hasFaceMask = true;
			}
		}
		const float uHasFaceMask = hasFaceMask ? 1.0f : 0.0f;
		pl_tex faceMaskBind = hasFaceMask ? faceMaskTex : sc.warpedUv;

		pl_tex fastObjMaskTex = in.fastObjectMaskTex;
		bool hasFastObjMask = (fastObjMaskTex != nullptr);
		size_t cpuFastObjMasked = 0;
		if (!hasFastObjMask && in.fastObjectMask != nullptr && !in.fastObjectMask->empty())
		{
			scratchFloatBuf_.assign(numCells, 0.0f);
			for (size_t i = 0; i < numCells; ++i)
			{
				if (i < in.fastObjectMask->size() && (*in.fastObjectMask)[i] != 0u)
				{
					scratchFloatBuf_[i] = 1.0f;
					++cpuFastObjMasked;
				}
			}
			if (cpuFastObjMasked > 0)
			{
				if (!Detail::EnsureTex(gpu, inFastObjectMaskTex_, cw, ch, fmtR32, true, false, true, false) ||
				    !Detail::UploadFloats(gpu, inFastObjectMaskTex_, scratchFloatBuf_.data()))
					return failVisible("TdV2ChromaGpuEngine fastObjectMask upload failed", StandInKind::GpuDispatchFailed);
				fastObjMaskTex = inFastObjectMaskTex_;
				hasFastObjMask = true;
			}
		}
		const float uHasFastObjMask = hasFastObjMask ? 1.0f : 0.0f;
		const float uEnableTrajDilation = cfg_.enableTrajectoryMotionDilation ? 1.0f : 0.0f;
		out.fastObjectMaskedCells = cpuFastObjMasked;
		if (hasFastObjMask && standIns != nullptr)
			standIns->Engage(StandInKind::FastObjectMaskActive, "TdV2ChromaGpuEngine fastObjectMask hard-0 veto active");
		// P-TD C8/C8b (owner 12-05 O2): without an upstream chroma split the fine band stays untouched (per-frame L+M-only).
		const bool chromaSplitAvailable = (in.hasCleanSplit && in.cleanUvTex != nullptr);
		const bool is4k60ChGpu = (static_cast<int64_t>(in.lumaW) * static_cast<int64_t>(in.lumaH) >= static_cast<int64_t>(kAuto4k60MinPixels)) &&
		                         std::isfinite(cfg_.sourceHz) && cfg_.sourceHz >= kAuto4k60MinHz;
		const ActiveRect effLumaArCh = in.activeRect.Empty() ? ActiveRect::Full(in.lumaW, in.lumaH) : in.activeRect.ClampedTo(in.lumaW, in.lumaH);
		const double actFracChGpu = (in.lumaW > 0 && in.lumaH > 0)
			? (static_cast<double>(effLumaArCh.Width()) * static_cast<double>(effLumaArCh.Height())) / (static_cast<double>(in.lumaW) * static_cast<double>(in.lumaH))
			: 1.0;
		const bool auto4k60LmOnlyChGpu = cfg_.enableAuto4k60LmOnly && is4k60ChGpu && (actFracChGpu > 0.5);
		const bool realTimeLmOnly = cfg_.realTimeLmOnly || auto4k60LmOnlyChGpu || !chromaSplitAvailable;
		const float uRealTimeLmOnly = realTimeLmOnly ? 1.0f : 0.0f;
		out.realTimeLmOnlyActive = realTimeLmOnly;
		out.noSplitFineBandUntouched = !chromaSplitAvailable;
		if (!chromaSplitAvailable && standIns != nullptr)
			standIns->Engage(StandInKind::NoSplitFineBandUntouched, "TdV2ChromaGpuEngine no chroma split: fine band untouched; low and middle bands are still averaged");
		if ((cfg_.realTimeLmOnly || auto4k60LmOnlyChGpu) && standIns != nullptr)
			standIns->Engage(StandInKind::RealTimeLmOnlyActive,
				auto4k60LmOnlyChGpu
					? "TdV2ChromaGpuEngine F6 4K60 overload tier realTimeLmOnly active (L+M only, H untouched, Layer-4 skipped)"
					: "TdV2ChromaGpuEngine realTimeLmOnly L+M tier active (H untouched, Layer-4 skipped)");

		const ChromaStaticPhysics& phys = GetChromaStaticPhysics();
		const BandWhiteNoiseGains& gains = phys.gains;
		const double midPeak = phys.midPeak;
		const double a2PeakMidSq = phys.a2PeakMidSq;

		const float uK = static_cast<float>(K);
		const float uEstimator = static_cast<float>(static_cast<int>(cfg_.estimator));
		const float uRefSlot0 = (K > 0) ? static_cast<float>(refSpecs[0].motionSlot) : 0.0f;
		const float uRefSlot1 = (K > 1) ? static_cast<float>(refSpecs[1].motionSlot) : 1.0f;
		const float uRefSlot2 = (K > 2) ? static_cast<float>(refSpecs[2].motionSlot) : 2.0f;
		const float uRefRole0 = (K > 0) ? static_cast<float>(refSpecs[0].refRole) : 0.0f;
		const float uRefRole1 = (K > 1) ? static_cast<float>(refSpecs[1].refRole) : 1.0f;
		const float uRefRole2 = (K > 2) ? static_cast<float>(refSpecs[2].refRole) : 2.0f;
		const float uExact0 = (K > 0 && refSpecs[0].isExactCopy) ? 1.0f : 0.0f;
		const float uExact1 = (K > 1 && refSpecs[1].isExactCopy) ? 1.0f : 0.0f;
		const float uExact2 = (K > 2 && refSpecs[2].isExactCopy) ? 1.0f : 0.0f;
		const float uHasSplit = (in.hasCleanSplit && in.cleanUvTex != nullptr) ? 1.0f : 0.0f;
		const float uEnableHuber = cfg_.enablePerCornerHuber ? 1.0f : 0.0f;
		const float uA2Valid = a2.stats.valid ? 1.0f : 0.0f;
		const float uA2Sent = a2.stats.valid ? static_cast<float>(a2.stats.sigmaSentSq) : 0.0f;
		const float uA2Zero = a2.stats.valid ? static_cast<float>(a2.stats.sigmaZeroSq) : 0.0f;
		const float uA2Total = a2.stats.valid ? static_cast<float>(a2.stats.totalVar) : 0.0f;
		const float uMidCode = static_cast<float>(std::ldexp(1.0, cfg_.sourceBits - 1));
		const float uPsdLow = static_cast<float>(in.psdShape.bandShareLow);
		const float uPsdMid = static_cast<float>(in.psdShape.bandShareMid);
		const float uPsdFine = static_cast<float>(in.psdShape.bandShareFine);
		const float uFadeKeep = static_cast<float>(effFadeKeep);

		const int chax0 = (std::max)(0, (std::min)(cHalfW, cActive.x0 / 2));
		const int chay0 = (std::max)(0, (std::min)(cHalfH, cActive.y0 / 2));
		const int chax1 = (std::max)(chax0, (std::min)(cHalfW, (cActive.x1 + 1) / 2));
		const int chay1 = (std::max)(chay0, (std::min)(cHalfH, (cActive.y1 + 1) / 2));
		const float uCHAx0 = static_cast<float>(chax0), uCHAy0 = static_cast<float>(chay0);
		const float uCHAx1 = static_cast<float>(chax1), uCHAy1 = static_cast<float>(chay1);
		const int cHalfGx = Detail::GroupsFor(cHalfW, 16);
		const int cHalfGy = Detail::GroupsFor(cHalfH, 16);

		const bool phaseAEarlyOut = cfg_.enablePhaseATileEarlyOut;
		const bool checkerboardStats = cfg_.enableCheckerboardCellStats;
		const bool bilinearWarp = (cfg_.preset == Preset::RealTime) && cfg_.enableBilinearHardwareWarp && !cfg_.enableBicubicRealTimeWarp;
		const bool norm16ChromaMH = (sc.curMH != nullptr && sc.curMH->params.format != nullptr &&
		                             sc.curMH->params.format->type == PL_FMT_UNORM &&
		                             sc.curMH->params.format->component_depth[0] == 16);
		out.usedNorm16ChromaMH = norm16ChromaMH;

		const bool hasLumaFocusTex = (in.lumaFocusMapTex != nullptr &&
		                              in.lumaFocusMapTex->params.w == cw &&
		                              in.lumaFocusMapTex->params.h == ch);
		const bool hasCpuLumaFocus = (!hasLumaFocusTex &&
		                              ((in.lumaBokehFocusConf != nullptr && in.lumaBokehFocusConf->size() == numCells) ||
		                               (in.lumaFocusChangeCells != nullptr && in.lumaFocusChangeCells->size() == numCells)));
		const bool reuseLumaFocusMap = hasLumaFocusTex || hasCpuLumaFocus;
		const bool useChromaFocusMap = cfg_.enableFocusMapBokehGate || reuseLumaFocusMap;
		out.reusedLumaFocusMap = reuseLumaFocusMap;

		const ChromaCoreHeaderKey coreHdrKey{
			in.lumaW, in.lumaH, cw, ch, cellPx,
			cW, cH, cHalfW, cHalfH, cSubX, cSubY, dSubX, dSubY,
			cfg_.sourceBits,
			coarseOnly, halfChromaL, norm16ChromaL, norm16ChromaMH,
			phaseAEarlyOut, checkerboardStats, bilinearWarp,
			cfg_.enableAqStepScaling, cfg_.enableActiveCornerHuberRenorm,
			cfg_.enableFocusMapBokehGate, useChromaFocusMap, useInCodeScale, useInCodeAffine, useRecCodeScale
		};
		if (!chromaCoreHeaderCache_.valid || !(chromaCoreHeaderCache_.key == coreHdrKey))
		{
			chromaCoreHeaderCache_.Clear();
			chromaCoreHeaderCache_.valid = true;
			chromaCoreHeaderCache_.key = coreHdrKey;
			chromaCoreHeaderCache_.coarseSigmaX = kUnidentifiedChromaSigmaLumaPx / static_cast<double>(cSubX);
			chromaCoreHeaderCache_.coarseSigmaY = kUnidentifiedChromaSigmaLumaPx / static_cast<double>(cSubY);
			chromaCoreHeaderCache_.coarseRadX = VpUnit::BandFromBase::BandRadius(chromaCoreHeaderCache_.coarseSigmaX);
			chromaCoreHeaderCache_.coarseRadY = VpUnit::BandFromBase::BandRadius(chromaCoreHeaderCache_.coarseSigmaY);
			chromaCoreHeaderCache_.effLowGain = gains.low;
			chromaCoreHeaderCache_.effLowOrigin = gains.originLow;
			if (coarseOnly)
			{
				const auto gxCoarse = VpUnit::BandFromBase::Taps<double>(chromaCoreHeaderCache_.coarseSigmaX, 3.0, true, 0.0);
				const auto gyCoarse = VpUnit::BandFromBase::Taps<double>(chromaCoreHeaderCache_.coarseSigmaY, 3.0, true, 0.0);
				double sumX2 = 0.0, sumY2 = 0.0;
				for (double v : gxCoarse) sumX2 += v * v;
				for (double v : gyCoarse) sumY2 += v * v;
				chromaCoreHeaderCache_.effLowGain = sumX2 * sumY2;
				const double g0X = !gxCoarse.empty() ? gxCoarse[gxCoarse.size() >> 1u] : 0.0;
				const double g0Y = !gyCoarse.empty() ? gyCoarse[gyCoarse.size() >> 1u] : 0.0;
				chromaCoreHeaderCache_.effLowOrigin = g0X * g0Y;
			}
			chromaCoreHeaderCache_.staticGeom = Detail::StaticGeomDefines(in.lumaW, in.lumaH, cw, ch, cellPx);
			std::string cg = chromaCoreHeaderCache_.staticGeom;
			cg += VpvGpu::DefineInt("TD_CH_W", cW);
			cg += VpvGpu::DefineInt("TD_CH_H", cH);
			cg += VpvGpu::DefineInt("TD_CH_HALF_W", cHalfW);
			cg += VpvGpu::DefineInt("TD_CH_HALF_H", cHalfH);
			cg += VpvGpu::DefineInt("TD_CSUB_X", cSubX);
			cg += VpvGpu::DefineInt("TD_CSUB_Y", cSubY);
			cg += VpvGpu::DefineInt("TD_DSUB_X", dSubX);
			cg += VpvGpu::DefineInt("TD_DSUB_Y", dSubY);
			chromaCoreHeaderCache_.chromaGeom = std::move(cg);

			std::string opt3;
			if (norm16ChromaL)
			{
				opt3 += VpvGpu::DefineInt("TD_BAND_NORM16", 1);
				opt3 += VpvGpu::Define("TD_NORM16_PEAK", PeakCodeForBits(cfg_.sourceBits));
			}
			if (norm16ChromaMH)
				opt3 += VpvGpu::DefineInt("TD_CH_MH_NORM16", 1);
			if (halfChromaL)
				opt3 += VpvGpu::DefineInt("TD_CH_HALF_L", 1);
			if (phaseAEarlyOut)
				opt3 += VpvGpu::DefineInt("TD_PHASE_A_EARLY_OUT", 1);
			chromaCoreHeaderCache_.chOpt3Defines = std::move(opt3);
		}
		const std::string& staticGeom = chromaCoreHeaderCache_.staticGeom;
		const std::string& chromaGeom = chromaCoreHeaderCache_.chromaGeom;
		const std::string& chOpt3Defines = chromaCoreHeaderCache_.chOpt3Defines;
		auto getChromaGeomCoreHdr = [&]() -> const std::string&
		{
			if (chromaCoreHeaderCache_.chromaGeomCoreHdr.empty())
				chromaCoreHeaderCache_.chromaGeomCoreHdr = chromaGeom + Shaders::kCoreHelpers;
			return chromaCoreHeaderCache_.chromaGeomCoreHdr;
		};
		auto getC4GeomSitedHdr = [&]() -> const std::string&
		{
			if (chromaCoreHeaderCache_.c4GeomSitedHdr.empty())
				chromaCoreHeaderCache_.c4GeomSitedHdr = chromaGeom + Shaders::kCoreHelpers + ChromaShaders::kSitedCoordHelpers;
			return chromaCoreHeaderCache_.c4GeomSitedHdr;
		};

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

		const int cGx = Detail::GroupsFor(cW, 16);
		const int cGy = Detail::GroupsFor(cH, 16);

		// ---- PASS C0 (Optional): Reduce Delivered Chroma -> Coded Grid (0 dispatches when coded == delivered YUV!) ----
		auto reduceIfNeeded = [&](pl_tex srcTex, bool srcIsRgb, pl_tex dstScratch, float srcScale, bool srcPureScale,
		                          pl_tex& outCodedTex, float& outCodedScale) -> bool
		{
			const bool alreadyCodedYuv = (!srcIsRgb && srcTex->params.w == cW && srcTex->params.h == cH &&
			                              effCodedSub == delivSub);
			if (alreadyCodedYuv || (!srcIsRgb && srcTex->params.w == cW && srcTex->params.h == cH))
			{
				outCodedTex = srcTex; // Exact identity: zero reduction dispatches!
				outCodedScale = srcScale;
				return true;
			}
			if (dstScratch == nullptr)
				return false;
			const bool passUsesScale = useInCodeScale || srcPureScale;
			const size_t rIdx = (srcIsRgb ? 1u : 0u) | (srcPureScale ? 2u : 0u);
			std::string& rHdr = chromaCoreHeaderCache_.reduceHdr[rIdx];
			if (rHdr.empty())
			{
				rHdr = chromaGeom;
				rHdr += VpvGpu::DefineInt("TD_REDUCE_FROM_RGB", srcIsRgb ? 1 : 0);
				if (srcPureScale)
				{
					rHdr += VpvGpu::DefineInt("TD_IN_CODE_SCALE", 1);
					rHdr += VpvGpu::DefineInt("TD_IN_CODE_NO_ZERO", 1);
				}
				else
				{
					rHdr += inCodeScaleDef;
				}
				rHdr += Shaders::kCoreHelpers;
				rHdr += ChromaShaders::kPassChromaReduceHeader;
			}
			pl_shader_desc dr[2] = {
				VpvGpu::Sampled("src_deliv", srcTex),
				VpvGpu::Storage("dst_coded", dstScratch)
			};
			pl_shader_var vr[13] = {
				VpvGpu::Var("u_dax0", &uDAx0), VpvGpu::Var("u_day0", &uDAy0),
				VpvGpu::Var("u_dax1", &uDAx1), VpvGpu::Var("u_day1", &uDAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_dshift_x", &uDShiftX), VpvGpu::Var("u_dshift_y", &uDShiftY),
				VpvGpu::Var("u_kr", &uKr), VpvGpu::Var("u_kg", &uKg), VpvGpu::Var("u_kb", &uKb),
				VpvGpu::Var("u_mid_code", &uMidCode),
				VpvGpu::Var("u_in_code_scale", &srcScale)
			};
			if (!runPass(srcIsRgb ? "td_v2_c0_reduce_rgb" : "td_v2_c0_reduce_yuv", rHdr,
			             ChromaShaders::kPassChromaReduce, dr, 2, vr, passUsesScale ? 13 : 12, cGx, cGy))
			{
				return false;
			}
			outCodedTex = dstScratch;
			outCodedScale = 1.0f;
			return true;
		};

		pl_tex codedRecTex = nullptr;
		float codedRecScale = 1.0f;
		if (!reduceIfNeeded(in.receivedTex, isRgb, sc.reducedRec, useRecCodeScale ? uRecCodeScale : uInCodeScale, useRecCodeScale, codedRecTex, codedRecScale))
			return failVisible("td_v2_c0_reduce current received chroma failed", StandInKind::GpuDispatchFailed);

		pl_tex codedCleanTex = codedRecTex;
		float codedCleanScale = codedRecScale;
		if (in.hasCleanSplit && in.cleanUvTex != nullptr)
		{
			if (!reduceIfNeeded(in.cleanUvTex, false, sc.reducedClean, uInCodeScale, false, codedCleanTex, codedCleanScale))
				return failVisible("td_v2_c0_reduce current clean chroma failed", StandInKind::GpuDispatchFailed);
		}
		else if (standIns != nullptr)
		{
			standIns->Engage(StandInKind::P10gGrainSeparator, "TdV2ChromaGpuEngine no upstream chroma split");
		}

		int anchorSlotK = -1;
		for (int k = 0; k < K; ++k)
			if (refSpecs[static_cast<size_t>(k)].refRole == static_cast<int>(RefRole::PrevPeak2))
				anchorSlotK = k;

		// ---- Motion Gate (Pass 3A: directly reuse Luma's motionGate when provided & role-aligned, else run kPass1MotionGate!) ----
		bool canReuseLumaMg = (in.lumaMotionGateTex != nullptr &&
		                       in.lumaMotionGateTex->params.w == 3 * cw &&
		                       in.lumaMotionGateTex->params.h == ch);
		if (canReuseLumaMg && in.lumaRefRoles != nullptr && in.lumaActiveRefCount > 0)
		{
			if (in.lumaActiveRefCount < K)
				canReuseLumaMg = false;
			else
			{
				for (int k = 0; k < K; ++k)
				{
					const int rInt = refSpecs[static_cast<size_t>(k)].refRole;
					const RefRole cRole = (rInt == 0) ? RefRole::PrevPeak
						: ((rInt == 1) ? RefRole::NextPeak : ((rInt == 2) ? RefRole::PrevPeak2 : RefRole::Carry));
					if (in.lumaRefRoles[k] != cRole)
					{
						canReuseLumaMg = false;
						break;
					}
				}
			}
		}
		// When anchor veto will run on chroma's own Pass 1 motion gate, stage Pass 1 into sc.diagCr
		// (same 3*cw x ch RGBA32F, unused until C2B) so td_v2_c1e_anchor_veto samples motion_gate_src
		// and writes write-only motion_gate_dst (sc.motionGate) without READWRITE UAV or an extra copy pass.
		pl_tex pass1MgDst = (anchorSlotK >= 0) ? sc.diagCr : sc.motionGate;
		pl_tex activeMotionGateTex = canReuseLumaMg ? in.lumaMotionGateTex : pass1MgDst;
		out.reusedLumaMotionGate = canReuseLumaMg;
		if (!canReuseLumaMg)
		{
			const float uFrameSpan0 = static_cast<float>((K > 0) ? NormalizeFrameSpan(refSpecs[0].frameSpan) : 1);
			const float uFrameSpan1 = static_cast<float>((K > 1) ? NormalizeFrameSpan(refSpecs[1].frameSpan) : 1);
			const float uFrameSpan2 = static_cast<float>((K > 2) ? NormalizeFrameSpan(refSpecs[2].frameSpan) : 1);
			pl_tex fastObjBind = hasFastObjMask ? fastObjMaskTex : sc.ownGrain;
			if (chromaCoreHeaderCache_.mgHdr.empty())
			{
				std::string mgHdr = staticGeom;
				mgHdr += VpvGpu::DefineInt("TD_CLS_OBJECT", static_cast<int>(RegionMotionClass::Object));
				mgHdr += VpvGpu::DefineInt("TD_CLS_OVERLAY", static_cast<int>(RegionMotionClass::Overlay));
				mgHdr += VpvGpu::DefineInt("TD_CLS_DYN_TEX", static_cast<int>(RegionMotionClass::DynamicTexture));
				mgHdr += VpvGpu::DefineInt("TD_MAX_TRAJ_CELLS", kMaxTrajectoryDilationCells);
				mgHdr += VpvGpu::Define("TD_STILL_SPEED", kStillObjectSpeedPx);
				mgHdr += VpvGpu::Define("TD_FAST_CUTOFF", kFastObjectCutoffPx);
				mgHdr += VpvGpu::Define("TD_FAST_FINE_CUTOFF", kFastFineCutoffPx);
				mgHdr += VpvGpu::Define("TD_HARD_FB_OCCLUSION_PX", kHardFbOcclusionPx);
				mgHdr += Shaders::kCoreHelpers;
				mgHdr += Shaders::kPass1MotionGateHeader;
				chromaCoreHeaderCache_.mgHdr = std::move(mgHdr);
			}
			pl_shader_desc dmg[4] = {
				VpvGpu::Sampled("motion_vec", motionVecTex),
				VpvGpu::Sampled("motion_meta", motionMetaTex),
				VpvGpu::Sampled("fast_object_mask", fastObjBind),
				VpvGpu::Storage("motion_gate", pass1MgDst)
			};
			const float uEnableEvidenceMotionGate = cfg_.enableEvidenceMotionGate ? 1.0f : 0.0f;
			pl_shader_var vmg[13] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_ref_motion_slot_0", &uRefSlot0),
				VpvGpu::Var("u_ref_motion_slot_1", &uRefSlot1),
				VpvGpu::Var("u_ref_motion_slot_2", &uRefSlot2),
				VpvGpu::Var("u_frame_span_0", &uFrameSpan0),
				VpvGpu::Var("u_frame_span_1", &uFrameSpan1),
				VpvGpu::Var("u_frame_span_2", &uFrameSpan2),
				VpvGpu::Var("u_motion_meta_has_conf", &uMotionMetaHasConf),
				VpvGpu::Var("u_motion_meta_has_fb", &uMotionMetaHasFb),
				VpvGpu::Var("u_enable_hard_fb_gate", &uEnableHardFbGate),
				VpvGpu::Var("u_enable_traj_dilation", &uEnableTrajDilation),
				VpvGpu::Var("u_has_fast_obj_mask", &uHasFastObjMask),
				VpvGpu::Var("u_enable_evidence_motion_gate", &uEnableEvidenceMotionGate)
			};
			if (!runPass("td_v2_c1_motion_gate", chromaCoreHeaderCache_.mgHdr, Shaders::kPass1MotionGate, dmg, 4, vmg, 13,
			             Detail::GroupsFor(K * cw, 16), Detail::GroupsFor(ch, 16), 16, 16))
			{
				return failVisible("td_v2_c1_motion_gate dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}

		// ---- PASS C1B/C1C Helper: Packed Separable L/M/H Band Split (or SC-07 Half-Res L + Full-Res M/H, or Branch-A Coarse-Only) ----
		if (standIns != nullptr)
			standIns->Engage(StandInKind::BandMemoW2);
		const int rBase = phys.rBase;
		const int rFine = phys.rFine;
		const int rChHBase = phys.rChHBase;
		const double coarseSigmaX = chromaCoreHeaderCache_.coarseSigmaX;
		const double coarseSigmaY = chromaCoreHeaderCache_.coarseSigmaY;
		const int coarseRadX = chromaCoreHeaderCache_.coarseRadX;
		const int coarseRadY = chromaCoreHeaderCache_.coarseRadY;
		const double effLowGain = chromaCoreHeaderCache_.effLowGain;
		const double effLowOrigin = chromaCoreHeaderCache_.effLowOrigin;
		const float uCoarseOnly = coarseOnly ? 1.0f : 0.0f;
		const float uCoarseSigmaX = static_cast<float>(coarseSigmaX);
		const float uCoarseSigmaY = static_cast<float>(coarseSigmaY);
		const float uCoarseRadX = static_cast<float>(coarseRadX);
		const float uCoarseRadY = static_cast<float>(coarseRadY);
		if (!coarseOnly)
		{
			if (halfChromaL)
			{
				if (chromaCoreHeaderCache_.cFineDownHdr.empty())
				{
					chromaCoreHeaderCache_.cFineDownHdr = chromaGeom + chOpt3Defines + inCodeScaleDef + Shaders::CachedFineTapHeader() +
						Shaders::kCoreHelpers + ChromaShaders::kChromaLFetchHelper + ChromaShaders::kPassChromaFineDownHeader;
				}
				if (chromaCoreHeaderCache_.cHalfL2DHdr.empty())
				{
					chromaCoreHeaderCache_.cHalfL2DHdr = chromaGeom + chOpt3Defines + ChromaShaders::CachedChromaHalfBaseTapHeader() +
						Shaders::kCoreHelpers + ChromaShaders::kChromaLFetchHelper + ChromaShaders::kPassChromaHalfL2DHeader;
				}
				if (chromaCoreHeaderCache_.cWarpFineDownHdr.empty())
				{
					chromaCoreHeaderCache_.cWarpFineDownHdr = chromaGeom + chOpt3Defines + inCodeScaleDef +
						(bilinearWarp ? VpvGpu::DefineInt("TD_BILINEAR_WARP", 1) : std::string()) +
						VpvGpu::DefineInt("TD_CLS_CAMERA", static_cast<int>(RegionMotionClass::Camera)) +
						Shaders::CachedFineTapHeader() + Shaders::kCoreHelpers +
						ChromaShaders::kChromaLFetchHelper + ChromaShaders::kSitedCoordHelpers +
						ChromaShaders::kPassChromaWarpFineDownHeader;
				}
			}
			else
			{
				if (chromaCoreHeaderCache_.cBandHdrH.empty())
				{
					const std::string& cBandTaps = ChromaShaders::CachedChromaBandTapsHeader();
					chromaCoreHeaderCache_.cBandHdrH = chromaGeom + chOpt3Defines + inCodeScaleDef + cBandTaps +
						Shaders::kCoreHelpers + ChromaShaders::kChromaLFetchHelper + ChromaShaders::kPassChromaBandHHeader;
					chromaCoreHeaderCache_.cBandHdrV = chromaGeom + chOpt3Defines + inCodeScaleDef + cBandTaps +
						Shaders::kCoreHelpers + ChromaShaders::kChromaLFetchHelper + ChromaShaders::kPassChromaBandVHeader;
				}
			}
		}
		const size_t shBandH = static_cast<size_t>(16 * (16 + 2 * rBase + 1)) * 2u * sizeof(float);
		const size_t shBandV = (static_cast<size_t>((16 + 2 * rBase) * 17) + static_cast<size_t>((16 + 2 * rFine) * 17)) * 2u * sizeof(float);
		const size_t chFineTile = static_cast<size_t>(16 + 2 * rFine);
		const size_t shChFineDown = (chFineTile * (chFineTile + 1u) + chFineTile * 17u) * 2u * sizeof(float);
		const size_t shChWarpFineDown = (30u * 31u * 2u + 36u * 4u + 6u) * sizeof(float) + shChFineDown;
		const size_t chHalfTile = static_cast<size_t>(16 + 2 * rChHBase);
		const size_t shChHalfL = (chHalfTile * (chHalfTile + 1u) + chHalfTile * 17u) * 2u * sizeof(float);

		auto runChromaBands = [&](pl_tex srcUv, float srcScale, pl_tex dstL, pl_tex dstMH) -> bool
		{
			if (coarseOnly)
			{
				const std::string& cCoarseVHdr = getChromaGeomCoreHdr();
				const std::string cCoarseHHdr = useInCodeScale ? (chromaGeom + inCodeScaleDef + Shaders::kCoreHelpers) : cCoarseVHdr;
				pl_shader_var rch[8] = {
					VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
					VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
					VpvGpu::Var("u_coarse_sigma_x", &uCoarseSigmaX),
					VpvGpu::Var("u_coarse_rad_x", &uCoarseRadX),
					VpvGpu::Var("u_mid_code", &uMidCodeAnchor),
					VpvGpu::Var("u_in_code_scale", &srcScale)
				};
				pl_shader_desc dch[2] = {
					VpvGpu::Sampled("src_uv", srcUv),
					VpvGpu::Storage("tmp_cb", sc.bandTmpCb)
				};
				if (!runPass("td_v2_c1_coarse_h", cCoarseHHdr, ChromaShaders::kPassChromaCoarseH, dch, 2, rch, useInCodeScale ? 8 : 7, cGx, cGy))
					return false;
				pl_shader_var rcv[7] = {
					VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
					VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
					VpvGpu::Var("u_coarse_sigma_y", &uCoarseSigmaY),
					VpvGpu::Var("u_coarse_rad_y", &uCoarseRadY),
					VpvGpu::Var("u_mid_code", &uMidCodeAnchor)
				};
				pl_shader_desc dcv[3] = {
					VpvGpu::Sampled("tmp_cb", sc.bandTmpCb),
					VpvGpu::Storage("bands_l", dstL),
					VpvGpu::Storage("bands_mh", dstMH)
				};
				return runPass("td_v2_c1_coarse_v", cCoarseVHdr, ChromaShaders::kPassChromaCoarseV, dcv, 3, rcv, 7, cGx, cGy);
			}
			if (halfChromaL)
			{
				// SC-07: 1-pass full coded-res G_fine (M/H full res!) + 2x2 downsample -> 1-pass 2D half-res L!
				pl_shader_var rvF[10] = {
					VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
					VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
					VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0),
					VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1),
					VpvGpu::Var("u_mid_code", &uMidCodeAnchor),
					VpvGpu::Var("u_in_code_scale", &srcScale)
				};
				pl_shader_desc df[3] = {
					VpvGpu::Sampled("src_uv", srcUv),
					VpvGpu::Storage("bands_mh", dstMH),
					VpvGpu::Storage("half_area_out", sc.halfAreaTmp)
				};
				if (!runPass("td_v2_c1_fine_down", chromaCoreHeaderCache_.cFineDownHdr, ChromaShaders::kPassChromaFineDown, df, 3, rvF, useInCodeScale ? 10 : 9, cGx, cGy, 16, 16, shChFineDown))
					return false;
				pl_shader_var rvH[4] = {
					VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0),
					VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1)
				};
				pl_shader_desc dh2[2] = {
					VpvGpu::Sampled("half_area_in", sc.halfAreaTmp),
					VpvGpu::Storage("bands_l", dstL)
				};
				return runPass("td_v2_c1_half_l_2d", chromaCoreHeaderCache_.cHalfL2DHdr, ChromaShaders::kPassChromaHalfL2D, dh2, 2, rvH, 4, cHalfGx, cHalfGy, 16, 16, shChHalfL);
			}
			pl_shader_var rv[6] = {
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_mid_code", &uMidCodeAnchor),
				VpvGpu::Var("u_in_code_scale", &srcScale)
			};
			pl_shader_desc dh[2] = {
				VpvGpu::Sampled("src_uv", srcUv),
				VpvGpu::Storage("tmp_cb", sc.bandTmpCb)
			};
			if (!runPass("td_v2_c1_band_h", chromaCoreHeaderCache_.cBandHdrH, ChromaShaders::kPassChromaBandH, dh, 2, rv, useInCodeScale ? 6 : 5, cGx, cGy, 16, 16, shBandH))
				return false;
			pl_shader_desc dv[4] = {
				VpvGpu::Sampled("src_uv", srcUv),
				VpvGpu::Sampled("tmp_cb", sc.bandTmpCb),
				VpvGpu::Storage("bands_l", dstL),
				VpvGpu::Storage("bands_mh", dstMH)
			};
			return runPass("td_v2_c1_band_v", chromaCoreHeaderCache_.cBandHdrV, ChromaShaders::kPassChromaBandV, dv, 4, rv, useInCodeScale ? 6 : 5, cGx, cGy, 16, 16, shBandV);
		};

		if (!runChromaBands(codedCleanTex, codedCleanScale, sc.curL, sc.curMH))
			return failVisible("td_v2_c1_band current chroma failed", StandInKind::GpuDispatchFailed);

		// ---- PASS C1A + C1B/C: Warp each reference + Band Split (F3: fused c1_warp_fine_down when halfChromaL!) ----
		if (!halfChromaL && chromaCoreHeaderCache_.cWarpHdr.empty())
		{
			chromaCoreHeaderCache_.cWarpHdr = chromaGeom + inCodeScaleDef +
				(phaseAEarlyOut ? VpvGpu::DefineInt("TD_PHASE_A_EARLY_OUT", 1) : std::string()) +
				(bilinearWarp ? VpvGpu::DefineInt("TD_BILINEAR_WARP", 1) : std::string()) +
				VpvGpu::DefineInt("TD_CLS_CAMERA", static_cast<int>(RegionMotionClass::Camera)) +
				Shaders::kCoreHelpers + ChromaShaders::kSitedCoordHelpers + ChromaShaders::kPassChromaWarpHeader;
		}
		const size_t shChWarp = (24u * 25u * 2u + 64u + 7u) * sizeof(float);
		int curFlagsSlot = 0;
		for (int k = K - 1; k >= 0; --k)
		{
			const ChromaRefSpec& rSpec = refSpecs[static_cast<size_t>(k)];
			const float rawRefScale = rSpec.isAnchor ? 1.0f : uInCodeScale;
			pl_tex refCodedTex = nullptr;
			float refCodedScale = 1.0f;
			if (!reduceIfNeeded(rSpec.tex, false, sc.reducedRef, rawRefScale, false, refCodedTex, refCodedScale))
				return failVisible("td_v2_c0_reduce ref chroma failed", StandInKind::GpuDispatchFailed);

			const bool isFirst = (k == K - 1);
			const int dstSlot = isFirst ? 0 : (1 - curFlagsSlot);
			const int srcSlot = isFirst ? 1 : curFlagsSlot;
			const bool sameRefCur = (refCodedTex == codedCleanTex);
			const float uRefIdx = static_cast<float>(k);
			const float uMotSlot = static_cast<float>(rSpec.motionSlot);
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
			const float uEnableSmoothWarp = cfg_.enableSmoothWarpVectors ? 1.0f : 0.0f;

			if (halfChromaL && !coarseOnly)
			{
				pl_shader_desc dwfd[8] = {
					VpvGpu::Sampled("ref_uv", refCodedTex),
					VpvGpu::Sampled("cur_uv", sameRefCur ? sc.diagFlags : codedCleanTex),
					VpvGpu::Sampled("motion_vec", motionVecTex),
					VpvGpu::Sampled("motion_meta", motionMetaTex),
					VpvGpu::Sampled("ref_flags_in", sc.refFlags[srcSlot]),
					VpvGpu::Storage("bands_mh", sc.refMH[k]),
					VpvGpu::Storage("half_area_out", sc.halfAreaTmp),
					VpvGpu::Storage("ref_flags_out", sc.refFlags[dstSlot])
				};
				pl_shader_var wvfd[28] = {
					VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
					VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
					VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0),
					VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1),
					VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
					VpvGpu::Var("u_ref_idx", &uRefIdx), VpvGpu::Var("u_motion_slot", &uMotSlot),
					VpvGpu::Var("u_flags_clear", &uFlagsClear), VpvGpu::Var("u_same_ref_cur", &uSameRefCur),
					VpvGpu::Var("u_use_homography", &uUseH),
					VpvGpu::Var("u_enable_smooth_warp", &uEnableSmoothWarp),
					VpvGpu::Var("u_mid_code", &uMidCodeAnchor),
					VpvGpu::Var("u_h0", &uH[0]), VpvGpu::Var("u_h1", &uH[1]), VpvGpu::Var("u_h2", &uH[2]),
					VpvGpu::Var("u_h3", &uH[3]), VpvGpu::Var("u_h4", &uH[4]), VpvGpu::Var("u_h5", &uH[5]),
					VpvGpu::Var("u_h6", &uH[6]), VpvGpu::Var("u_h7", &uH[7]), VpvGpu::Var("u_h8", &uH[8]),
					VpvGpu::Var("u_in_code_scale", &codedCleanScale),
					VpvGpu::Var("u_ref_code_scale", &refCodedScale)
				};
				if (!runPass("td_v2_c1_warp_fine_down", chromaCoreHeaderCache_.cWarpFineDownHdr,
				             ChromaShaders::CachedPassChromaWarpFineDownBody().c_str(),
				             dwfd, 8, wvfd, useInCodeScale ? 28 : 26, cGx, cGy, 16, 16, shChWarpFineDown))
					return failVisible("td_v2_c1_warp_fine_down dispatch failed", StandInKind::GpuDispatchFailed);
				curFlagsSlot = dstSlot;

				pl_shader_var rvH[4] = {
					VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0),
					VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1)
				};
				pl_shader_desc dh2[2] = {
					VpvGpu::Sampled("half_area_in", sc.halfAreaTmp),
					VpvGpu::Storage("bands_l", sc.refL[k])
				};
				if (!runPass("td_v2_c1_half_l_2d", chromaCoreHeaderCache_.cHalfL2DHdr, ChromaShaders::kPassChromaHalfL2D,
				             dh2, 2, rvH, 4, cHalfGx, cHalfGy, 16, 16, shChHalfL))
					return failVisible("td_v2_c1_half_l_2d ref chroma failed", StandInKind::GpuDispatchFailed);
			}
			else
			{
				pl_shader_desc dw[7] = {
					VpvGpu::Sampled("ref_uv", refCodedTex),
					VpvGpu::Sampled("cur_uv", sameRefCur ? sc.diagFlags : codedCleanTex),
					VpvGpu::Sampled("motion_vec", motionVecTex),
					VpvGpu::Sampled("motion_meta", motionMetaTex),
					VpvGpu::Sampled("ref_flags_in", sc.refFlags[srcSlot]),
					VpvGpu::Storage("warped_uv", sc.warpedUv),
					VpvGpu::Storage("ref_flags_out", sc.refFlags[dstSlot])
				};
				pl_shader_var wv[23] = {
					VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
					VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
					VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
					VpvGpu::Var("u_ref_idx", &uRefIdx), VpvGpu::Var("u_motion_slot", &uMotSlot),
					VpvGpu::Var("u_flags_clear", &uFlagsClear), VpvGpu::Var("u_same_ref_cur", &uSameRefCur),
					VpvGpu::Var("u_use_homography", &uUseH),
					VpvGpu::Var("u_enable_smooth_warp", &uEnableSmoothWarp),
					VpvGpu::Var("u_h0", &uH[0]), VpvGpu::Var("u_h1", &uH[1]), VpvGpu::Var("u_h2", &uH[2]),
					VpvGpu::Var("u_h3", &uH[3]), VpvGpu::Var("u_h4", &uH[4]), VpvGpu::Var("u_h5", &uH[5]),
					VpvGpu::Var("u_h6", &uH[6]), VpvGpu::Var("u_h7", &uH[7]), VpvGpu::Var("u_h8", &uH[8]),
					VpvGpu::Var("u_in_code_scale", &codedCleanScale),
					VpvGpu::Var("u_ref_code_scale", &refCodedScale)
				};
				if (!runPass("td_v2_c1_warp", chromaCoreHeaderCache_.cWarpHdr, ChromaShaders::kPassChromaWarp, dw, 7, wv, useInCodeScale ? 23 : 21, cGx, cGy, 16, 16, shChWarp))
					return failVisible("td_v2_c1_warp dispatch failed", StandInKind::GpuDispatchFailed);
				curFlagsSlot = dstSlot;

				if (!runChromaBands(sc.warpedUv, uUnitCodeScale, sc.refL[k], sc.refMH[k]))
					return failVisible("td_v2_c1_band ref chroma failed", StandInKind::GpuDispatchFailed);
			}
		}
		pl_tex finalFlagsTex = sc.refFlags[curFlagsSlot];

		// Plan 6.6 / CHR-HIGH-3 / RED-BUG-6 (`cfg_.chromaReuseLumaWeights`):
		// Never apply on Branch A (`coarseOnly == true`), strictly map chroma refs by RefRole,
		// and ALWAYS compute chroma's own residual variance (sc.diagCb/Cr) & blockOwnU without requiring lumaCellDiagCTex!
		const bool reuseLumaWeightsGpu =
			!coarseOnly &&
			cfg_.chromaReuseLumaWeights &&
			in.lumaCellWeightsTex != nullptr &&
			in.lumaCellWeightsTex->params.w == 3 * cw && in.lumaCellWeightsTex->params.h == ch;
		int lumaSlotForChroma[3] = { -1, -1, -1 };
		if (reuseLumaWeightsGpu || canReuseLumaMg)
		{
			const int lumaK = (in.lumaRefRoles != nullptr && in.lumaActiveRefCount > 0)
				? (std::min)(in.lumaActiveRefCount, 3)
				: 3;
			for (int k = 0; k < K; ++k)
			{
				// PROD-GPU-BUG-3: Canonical RefRole (0=PrevPeak, 1=NextPeak, 2=PrevPeak2, 3=Carry).
				const int rInt = refSpecs[static_cast<size_t>(k)].refRole;
				const RefRole cRole = (rInt == 0) ? RefRole::PrevPeak
					: ((rInt == 1) ? RefRole::NextPeak : ((rInt == 2) ? RefRole::PrevPeak2 : RefRole::Carry));
				if (in.lumaRefRoles != nullptr && in.lumaActiveRefCount > 0)
				{
					for (int lk = 0; lk < lumaK; ++lk)
					{
						if (in.lumaRefRoles[lk] == cRole)
						{
							lumaSlotForChroma[k] = lk;
							break;
						}
					}
				}
				else if (k < 3)
				{
					lumaSlotForChroma[k] = k;
				}
			}
		}
		const float uReuseLumaWeights = reuseLumaWeightsGpu ? 1.0f : 0.0f;
		// Pass 3A: True lean chromaReuseLumaWeights fast-path skips C2A / C2EB / C2B + GPU-CPU sync stall completely!
		const bool leanLumaReuseGpu =
			reuseLumaWeightsGpu &&
			cfg_.enableLeanChromaLumaReuse &&
			in.lumaCellDiagCTex != nullptr &&
			in.lumaCellDiagCTex->params.w == 3 * cw && in.lumaCellDiagCTex->params.h == ch;
		const float uLeanLumaReuse = leanLumaReuseGpu ? 1.0f : 0.0f;
		out.usedLeanLumaReuse = leanLumaReuseGpu;
		if (leanLumaReuseGpu && standIns != nullptr)
			standIns->Engage(StandInKind::ChromaLeanLumaReuse, "TdV2ChromaGpuEngine lean luma-weight reuse (C2 stats & solve skipped)");
		const double maxAllowedStepScale = cfg_.enableAqStepScaling ? kCellStepScaleMax : 1.0;

		// Derived physics for standalone chroma focus guard (CHR-MEDIUM-3) & M+H activity classification (CHR-HIGH-1).
		const double dScaleCh = DepthScale(cfg_.sourceBits);
		const double baseQuantVarCh = (dScaleCh * dScaleCh) / 12.0;
		const double stepNoiseVarCh = a2.stats.valid ? (std::max)(0.0, a2.stats.totalVar) : 0.0;
		const double effNoiseVarCh = (std::max)(baseQuantVarCh, stepNoiseVarCh);
		const int cCellPxXFocus = (std::max)(1, cellPx / (std::max)(1, cSubX));
		const int cCellPxYFocus = (std::max)(1, cellPx / (std::max)(1, cSubY));
		const double gainLowDemCh = ComputeDemeanedLowBandWhiteNoiseGain(cCellPxXFocus, cCellPxYFocus);
		const double gainMD3Ch = gains.mid + gainLowDemCh;
		const double structureFloorCh = 2.0 * gainMD3Ch * effNoiseVarCh;
		const double fSharpCh = AnalyticalDemeanedLowFocusRatio(0.0, cCellPxXFocus);
		const double fDefocusCh = AnalyticalDemeanedLowFocusRatio(VpUnit::BandFromBase::kSigmaBase, cCellPxXFocus);
		const double fShiftDeltaCh = fSharpCh - fDefocusCh;
		const float uStepNoiseVarCh = static_cast<float>(stepNoiseVarCh > 0.0 ? effNoiseVarCh : 0.0);
		const float uStructureFloorCh = static_cast<float>(structureFloorCh);
		const float uRawExplicitFocus = (in.explicitFocusChangeCells != nullptr) ? 1.0f : 0.0f;
		const float uHasExplicitFocus = (in.explicitFocusChangeCells != nullptr || useChromaFocusMap) ? 1.0f : 0.0f;
		const float uActivityTexFloor = static_cast<float>(2.0 * (gains.mid + gains.fine) * baseQuantVarCh);
		const float uPoolRL = static_cast<float>(cfg_.PoolRadiusForBand(0));
		const float uPoolRM = static_cast<float>(cfg_.PoolRadiusForBand(1));
		const float uPoolRH = static_cast<float>(cfg_.PoolRadiusForBand(2));
		const float uEnableEb = cfg_.enableEmpiricalBayesShrinkage ? 1.0f : 0.0f;
		const float uUseA2ePrior = (!in.hasStepPrior && cfg_.enableA2eEmpiricalPrior && !in.transformIdentified8x8) ? 1.0f : 0.0f;
		const float uUseEmpiricalU = (cfg_.enableA2eEmpiricalPrior && (coarseOnly || !in.transformIdentified8x8)) ? 1.0f : 0.0f;

		const bool sameCleanRec = (codedCleanTex == codedRecTex);
		const float uSameCleanRec = sameCleanRec ? 1.0f : 0.0f;
		const float uLumaSlot0 = static_cast<float>(lumaSlotForChroma[0]);
		const float uLumaSlot1 = static_cast<float>(lumaSlotForChroma[1]);
		const float uLumaSlot2 = static_cast<float>(lumaSlotForChroma[2]);

		// ---- P-TD2 D1: CHR-HIGH-4 anchor held-out veto (GPU mirror of TdV2Chroma.cpp; Cb only). Zeroes the anchor ref's gates in the gate texture. ----
		const bool useAsyncChSummary = !out.readbackCellDiagnostics && cfg_.enableGpuCounterSummary && (cfg_.preset == Preset::RealTime);
		const int chSummaryWriteSlot = useAsyncChSummary ? chCounterSummarySlot_ : 0;
		chSlotHasVetoCount_[chSummaryWriteSlot] = false;
		bool vetoCountWritten = false;
		const bool wantVetoCount = out.readbackCellDiagnostics || cfg_.enableGpuCounterSummary;
		if (anchorSlotK >= 0)
		{
			const double vetoQuant = baseQuantVarCh;
			const float uAnchorK = static_cast<float>(anchorSlotK);
			const int mgAnchorSlot = (canReuseLumaMg && lumaSlotForChroma[anchorSlotK] >= 0)
				? lumaSlotForChroma[anchorSlotK]
				: anchorSlotK;
			const int mgSlot0 = (canReuseLumaMg && lumaSlotForChroma[0] >= 0) ? lumaSlotForChroma[0] : 0;
			const int mgSlot1 = (canReuseLumaMg && lumaSlotForChroma[1] >= 0) ? lumaSlotForChroma[1] : 1;
			const int mgSlot2 = (canReuseLumaMg && lumaSlotForChroma[2] >= 0) ? lumaSlotForChroma[2] : 2;
			const float uMgSlot0 = static_cast<float>(mgSlot0);
			const float uMgSlot1 = static_cast<float>(mgSlot1);
			const float uMgSlot2 = static_cast<float>(mgSlot2);
			const float uMgAnchorK = static_cast<float>(mgAnchorSlot);
			const float uAvMidFloor = static_cast<float>(kAnchorHeldOutMidFloorFactor * gains.mid * vetoQuant);
			const float uAvCorrArea = static_cast<float>(2.0 * kDctPi * VpUnit::BandFromBase::kSigmaFine * VpUnit::BandFromBase::kSigmaFine);
			const float uAvNccCap = static_cast<float>(kAnchorHeldOutNccCap);
			const float uAvNccGamma = static_cast<float>(std::sqrt(kHuberKneeSq));
			const float uAvKappa = static_cast<float>(ClampPixelBoundKappa(cfg_.pixelBoundKappa));
			const float uAvQuant = static_cast<float>(vetoQuant);
			const float uAvGainLow = static_cast<float>(gains.low);
			const float uAvStepMin = static_cast<float>(kCellStepScaleMin);
			const float uAvStepMax = static_cast<float>(maxAllowedStepScale);
			std::string& avHdr = chromaCoreHeaderCache_.anchorVetoHdr;
			if (avHdr.empty())
				avHdr = chromaGeom + chOpt3Defines +
				        VpvGpu::Define("TD_CORR_AREA_L", 2.0 * kDctPi * VpUnit::BandFromBase::kSigmaBase * VpUnit::BandFromBase::kSigmaBase) +
				        Shaders::kCoreHelpers + ChromaShaders::kChromaLFetchHelper +
				        ChromaShaders::kPassChromaAnchorVetoHeader;
			pl_shader_desc dav[9] = {
				VpvGpu::Sampled("cur_l", sc.curL), VpvGpu::Sampled("cur_mh", sc.curMH),
				VpvGpu::Sampled("ref_l", sc.refL[anchorSlotK]), VpvGpu::Sampled("ref_mh", sc.refMH[anchorSlotK]),
				VpvGpu::Sampled("ref_flags", finalFlagsTex), VpvGpu::Sampled("cell_prior", cellPriorTex),
				VpvGpu::Sampled("motion_gate_src", activeMotionGateTex),
				VpvGpu::Storage("motion_gate_dst", sc.motionGate),
				VpvGpu::Storage("veto_flag", sc.statsCr) // sc.statsCr is free until C2A (and unused on the lean path)
			};
			const float uEnableAsymBlindCAv = cfg_.enableAsymmetricBlindC ? 1.0f : 0.0f;
			pl_shader_var vav[26] = {
				VpvGpu::Var("u_anchor_k", &uAnchorK),
				VpvGpu::Var("u_mg_anchor_k", &uMgAnchorK),
				VpvGpu::Var("u_mg_slot0", &uMgSlot0),
				VpvGpu::Var("u_mg_slot1", &uMgSlot1),
				VpvGpu::Var("u_mg_slot2", &uMgSlot2),
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0), VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0), VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1),
				VpvGpu::Var("u_coarse_only", &uCoarseOnly), VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_mid_floor", &uAvMidFloor), VpvGpu::Var("u_corr_area", &uAvCorrArea),
				VpvGpu::Var("u_ncc_cap", &uAvNccCap), VpvGpu::Var("u_ncc_gamma", &uAvNccGamma), VpvGpu::Var("u_limit_kappa", &uAvKappa),
				VpvGpu::Var("u_step_noise_var", &uStepNoiseVarCh), VpvGpu::Var("u_quant_var", &uAvQuant),
				VpvGpu::Var("u_gain_low", &uAvGainLow), VpvGpu::Var("u_step_scale_min", &uAvStepMin), VpvGpu::Var("u_step_scale_max", &uAvStepMax),
				VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymBlindCAv)
			};
			const size_t shAv = (64u * 4u + 64u) * sizeof(float);
			if (!runPass("td_v2_c1e_anchor_veto", avHdr, ChromaShaders::kPassChromaAnchorVeto, dav, 9, vav, 26, cw, ch, 8, 8, shAv))
				return failVisible("td_v2_c1e_anchor_veto dispatch failed", StandInKind::GpuDispatchFailed);
			activeMotionGateTex = sc.motionGate;
			if (wantVetoCount)
			{
				if (!Detail::EnsureTex(gpu, chCounterSummaryTex_, kChCounterTexW, 1, fmtRGBA32, true, true, false, true))
					return failVisible("TdV2ChromaGpuEngine chCounterSummaryTex_ alloc failed", StandInKind::GpuDispatchFailed);
				if (useAsyncChSummary &&
				    !Detail::EnsureTex(gpu, chCounterSummaryAsyncTex_, kChCounterTexW, 1, fmtRGBA32, true, true, false, true))
				{
					return failVisible("TdV2ChromaGpuEngine chCounterSummaryAsyncTex_ alloc failed", StandInKind::GpuDispatchFailed);
				}
				pl_tex vetoWriteSumTex = (useAsyncChSummary && chSummaryWriteSlot == 1) ? chCounterSummaryAsyncTex_ : chCounterSummaryTex_;
				std::string& avcHdr = chromaCoreHeaderCache_.anchorVetoCountHdr;
				if (avcHdr.empty())
					avcHdr = chromaGeom + ChromaShaders::kPassChromaAnchorVetoCountHeader;
				pl_shader_desc davc[2] = {
					VpvGpu::Sampled("veto_flag", sc.statsCr),
					VpvGpu::Storage("counter_summary", vetoWriteSumTex)
				};
				if (!runPass("td_v2_c1f_anchor_veto_count", avcHdr, ChromaShaders::kPassChromaAnchorVetoCount, davc, 2, nullptr, 0,
				             1, 1, 16, 16, 256u * sizeof(float)))
					return failVisible("td_v2_c1f_anchor_veto_count dispatch failed", StandInKind::GpuDispatchFailed);
				vetoCountWritten = true;
				chSlotHasVetoCount_[chSummaryWriteSlot] = true;
			}
		}

		// ---- PASS C1-FOCUS (Milestone 2B): Standalone Chroma Focus & Bokeh Map (SKIPPED when Luma focus map reused!) ----
		pl_tex activeFocusMapTex = nullptr;
		if (reuseLumaFocusMap)
		{
			if (hasLumaFocusTex)
			{
				activeFocusMapTex = in.lumaFocusMapTex;
			}
			else
			{
				if (!Detail::EnsureTex(gpu, inLumaFocusMapTex_, cw, ch, fmtRGBA32, true, false, true, false))
					return failVisible("TdV2ChromaGpuEngine inLumaFocusMapTex_ alloc failed", StandInKind::GpuDispatchFailed);
				scratchFloatBuf_.resize(numCells * 4u);
				for (size_t ci = 0; ci < numCells; ++ci)
				{
					const bool fc = (in.lumaFocusChangeCells != nullptr && ci < in.lumaFocusChangeCells->size() &&
					                 (*in.lumaFocusChangeCells)[ci] != 0u) ||
					                (in.explicitFocusChangeCells != nullptr && ci < in.explicitFocusChangeCells->size() &&
					                 (*in.explicitFocusChangeCells)[ci] != 0u);
					const bool def = (in.explicitDefocusedCells != nullptr && ci < in.explicitDefocusedCells->size() &&
					                  (*in.explicitDefocusedCells)[ci] != 0u);
					float bConf = def ? 0.0f : 1.0f;
					float nf = 0.0f;
					if (!def)
					{
						if (in.lumaBokehFocusConf != nullptr && ci < in.lumaBokehFocusConf->size())
						{
							const double v = (*in.lumaBokehFocusConf)[ci];
							if (!std::isfinite(v)) { bConf = 0.0f; nf = 1.0f; }
							else bConf = static_cast<float>(RampMath::Clamp01(v));
						}
						else if (in.p11FocusConfidence != nullptr && ci < in.p11FocusConfidence->size())
						{
							const double v = (*in.p11FocusConfidence)[ci];
							if (!std::isfinite(v)) { bConf = 0.0f; nf = 1.0f; }
							else if (v >= 0.0) bConf = static_cast<float>(EvaluateBokehFocusGateH(v, true));
						}
					}
					scratchFloatBuf_[ci * 4u + 0u] = fc ? 1.0f : 0.0f;
					scratchFloatBuf_[ci * 4u + 1u] = bConf;
					scratchFloatBuf_[ci * 4u + 2u] = def ? 1.0f : 0.0f;
					scratchFloatBuf_[ci * 4u + 3u] = nf;
				}
				if (!Detail::UploadFloats(gpu, inLumaFocusMapTex_, scratchFloatBuf_.data()))
					return failVisible("TdV2ChromaGpuEngine inLumaFocusMapTex_ upload failed", StandInKind::GpuDispatchFailed);
				activeFocusMapTex = inLumaFocusMapTex_;
			}
		}
		else if (useChromaFocusMap)
		{
			if (!Detail::EnsureTex(gpu, chFocusMapTex_, cw, ch, fmtRGBA32, true, true, false, false))
				return failVisible("TdV2ChromaGpuEngine chFocusMapTex_ alloc failed", StandInKind::GpuDispatchFailed);
			bool hasP11Cpu = (in.p11FocusConfidence != nullptr && !in.p11FocusConfidence->empty());
			if (hasP11Cpu)
			{
				if (!Detail::EnsureTex(gpu, inP11FocusTex_, cw, ch, fmtR32, true, false, true, false))
					return failVisible("TdV2ChromaGpuEngine inP11FocusTex_ alloc failed", StandInKind::GpuDispatchFailed);
				scratchFloatBuf_.assign(numCells, -1.0f);
				const size_t nCopy = (std::min)(numCells, in.p11FocusConfidence->size());
				for (size_t ci = 0; ci < nCopy; ++ci)
					scratchFloatBuf_[ci] = static_cast<float>((*in.p11FocusConfidence)[ci]);
				if (!Detail::UploadFloats(gpu, inP11FocusTex_, scratchFloatBuf_.data()))
					return failVisible("TdV2ChromaGpuEngine inP11FocusTex_ upload failed", StandInKind::GpuDispatchFailed);
			}
			const float uHasP11Focus = hasP11Cpu ? 1.0f : 0.0f;
			pl_tex p11Bind = hasP11Cpu ? inP11FocusTex_ : sc.diagFlags;
			if (chromaCoreHeaderCache_.cFocusHdr.empty())
			{
				std::string cfHdr = chromaGeom + chOpt3Defines;
				cfHdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				cfHdr += VpvGpu::Define("TD_GAIN_D3", gains.d3);
				cfHdr += VpvGpu::Define("TD_GAIN_LOW_DEMEAN",
					ComputeDemeanedLowBandWhiteNoiseGain((std::max)(1, cellPx / cSubX), (std::max)(1, cellPx / cSubY)));
				cfHdr += VpvGpu::Define("TD_F_SHARP", fSharpCh);
				cfHdr += VpvGpu::Define("TD_F_DEFOCUS", fDefocusCh);
				cfHdr += VpvGpu::Define("TD_F_SHIFT_DELTA", fShiftDeltaCh);
				cfHdr += VpvGpu::Define("TD_HM_PEAK", midPeak);
				cfHdr += VpvGpu::Define("TD_PIXEL_BOUND_SIGMA", phys.pixelBoundSigma);
				cfHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVarCh);
				cfHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				cfHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				cfHdr += VpvGpu::Define("TD_BOKEH_FOCUS_LO", kBokehFocusLo);
				cfHdr += VpvGpu::Define("TD_BOKEH_FOCUS_HI", kBokehFocusHi);
				cfHdr += Shaders::kCoreHelpers;
				cfHdr += ChromaShaders::kChromaLFetchHelper;
				cfHdr += ChromaShaders::kSitedCoordHelpers;
				cfHdr += ChromaShaders::kPassChromaFocusEvalHeader;
				chromaCoreHeaderCache_.cFocusHdr = std::move(cfHdr);
			}
			pl_shader_desc dcf[12] = {
				VpvGpu::Sampled("cur_l", sc.curL), VpvGpu::Sampled("cur_mh", sc.curMH),
				VpvGpu::Sampled("ref_l_0", sc.refL[0]), VpvGpu::Sampled("ref_l_1", sc.refL[1]), VpvGpu::Sampled("ref_l_2", sc.refL[2]),
				VpvGpu::Sampled("ref_mh_0", sc.refMH[0]), VpvGpu::Sampled("ref_mh_1", sc.refMH[1]), VpvGpu::Sampled("ref_mh_2", sc.refMH[2]),
				VpvGpu::Sampled("cell_prior", cellPriorTex),
				VpvGpu::Sampled("p11_focus_in", p11Bind),
				VpvGpu::Storage("ch_focus_map", chFocusMapTex_)
			};
			pl_shader_var vcf[15] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0),
				VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_has_explicit_focus", &uRawExplicitFocus),
				VpvGpu::Var("u_coarse_only", &uCoarseOnly),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_step_noise_var", &uStepNoiseVarCh)
			};
			pl_shader_var vcfAll[17] = {
				vcf[0], vcf[1], vcf[2], vcf[3], vcf[4], vcf[5], vcf[6], vcf[7], vcf[8], vcf[9], vcf[10],
				vcf[11], vcf[12], vcf[13], vcf[14],
				VpvGpu::Var("u_structure_floor", &uStructureFloorCh),
				VpvGpu::Var("u_has_p11_focus", &uHasP11Focus)
			};
			if (!runPass("td_v2_c1_focus_eval", chromaCoreHeaderCache_.cFocusHdr, ChromaShaders::kPassChromaFocusEval,
			             dcf, 11, vcfAll, 17, cw, ch, 8, 8, 1600u * sizeof(float)))
				return failVisible("td_v2_c1_focus_eval dispatch failed", StandInKind::GpuDispatchFailed);
			activeFocusMapTex = chFocusMapTex_;
		}

		if (!leanLumaReuseGpu)
		{
		const bool chAsymBlindC = cfg_.enableAsymmetricBlindC;
		const float uEnableAsymBlindC = chAsymBlindC ? 1.0f : 0.0f;
		const int ebPriorW = chAsymBlindC ? (6 * kMaxGpuEbRoles) : 6;
		const int ebScratchH = chAsymBlindC ? (2 * kMaxGpuEbRoles * ch) : (2 * ch);
		const int chEbHistH = chAsymBlindC ? (12 * kMaxGpuEbRoles) : 12;
		// Always ensure ebPriorTex_ (6x2 or 24x2 RGBA32F), ebScratchTex_ (3*cw x 2*ch or 8*ch), chProjIrTex_ & chRefEnergyTex_ (2*cw x 4*ch) are allocated!
		if (!Detail::EnsureTex(gpu, ebPriorTex_, ebPriorW, 2, fmtRGBA32, true, true, true, true) ||
		    !Detail::EnsureTex(gpu, ebScratchTex_, 3 * cw, ebScratchH, fmtRGBA32, true, true, false, false) ||
		    !Detail::EnsureTex(gpu, chProjIrTex_, 2 * cw, 2 * ch, fmtRGBA32, true, true, false, false) ||
		    !Detail::EnsureTex(gpu, chRefEnergyTex_, 2 * cw, 4 * ch, fmtRGBA32, true, true, false, false))
			return failVisible("TdV2ChromaGpuEngine ebPrior/ebScratch/chProjIr/chRefEnergy alloc failed", StandInKind::GpuDispatchFailed);

		// ---- PASS C2A: LDS Cell-Moment Reduction + Standalone Focus Fallback for Cb & Cr ----
		{
			if (chromaCoreHeaderCache_.c2aHdr.empty())
			{
				std::string c2aHdr = chromaGeom + chOpt3Defines + inCodeScaleDef + recCodeScaleDef;
				if (checkerboardStats)
					c2aHdr += VpvGpu::DefineInt("TD_CHECKERBOARD_STATS", 1);
				if (useChromaFocusMap)
					c2aHdr += VpvGpu::DefineInt("TD_USE_CHROMA_FOCUS_MAP", 1);
				c2aHdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				c2aHdr += VpvGpu::Define("TD_GAIN_D3", gains.d3);
				c2aHdr += VpvGpu::Define("TD_GAIN_LOW_DEMEAN", gainLowDemCh);
				c2aHdr += VpvGpu::Define("TD_F_SHARP", fSharpCh);
				c2aHdr += VpvGpu::Define("TD_F_SHIFT_DELTA", fShiftDeltaCh);
				c2aHdr += VpvGpu::Define("TD_HM_PEAK", midPeak);
				c2aHdr += VpvGpu::Define("TD_PIXEL_BOUND_SIGMA", phys.pixelBoundSigma);
				c2aHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVarCh);
				c2aHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				c2aHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				c2aHdr += Shaders::kCoreHelpers;
				c2aHdr += ChromaShaders::kChromaLFetchHelper;
				c2aHdr += ChromaShaders::kSitedCoordHelpers;
				c2aHdr += ChromaShaders::kPassChromaCellStatsHeader;
				chromaCoreHeaderCache_.c2aHdr = std::move(c2aHdr);
			}
			pl_shader_desc d2a[21] = {};
			int nD2a = 0;
			d2a[nD2a++] = VpvGpu::Sampled("cur_l", sc.curL);
			d2a[nD2a++] = VpvGpu::Sampled("cur_mh", sc.curMH);
			d2a[nD2a++] = VpvGpu::Sampled("ref_l_0", sc.refL[0]);
			d2a[nD2a++] = VpvGpu::Sampled("ref_l_1", sc.refL[1]);
			d2a[nD2a++] = VpvGpu::Sampled("ref_l_2", sc.refL[2]);
			d2a[nD2a++] = VpvGpu::Sampled("ref_mh_0", sc.refMH[0]);
			d2a[nD2a++] = VpvGpu::Sampled("ref_mh_1", sc.refMH[1]);
			d2a[nD2a++] = VpvGpu::Sampled("ref_mh_2", sc.refMH[2]);
			d2a[nD2a++] = VpvGpu::Sampled("ref_flags", finalFlagsTex);
			d2a[nD2a++] = VpvGpu::Sampled("motion_gate", activeMotionGateTex);
			d2a[nD2a++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
			d2a[nD2a++] = VpvGpu::Sampled("face_mask", faceMaskBind);
			d2a[nD2a++] = VpvGpu::Sampled("rec_uv", codedRecTex);
			d2a[nD2a++] = VpvGpu::Sampled("cur_uv", sameCleanRec ? sc.weightsCb : codedCleanTex);
			if (useChromaFocusMap)
				d2a[nD2a++] = VpvGpu::Sampled("ch_focus_map", activeFocusMapTex); // SRV #15 (<= 16 CS 5.0 samplers!)
			d2a[nD2a++] = VpvGpu::Storage("cell_stats_cb", sc.statsCb);
			d2a[nD2a++] = VpvGpu::Storage("cell_stats_cr", sc.statsCr);
			d2a[nD2a++] = VpvGpu::Storage("cell_own_grain", sc.ownGrain);
			d2a[nD2a++] = VpvGpu::Storage("warp_diag", dstWarpDiag);
			d2a[nD2a++] = VpvGpu::Storage("proj_ir", chProjIrTex_);
			d2a[nD2a++] = VpvGpu::Storage("ch_ref_energy", chRefEnergyTex_);
			pl_shader_var v2a[24] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0),
				VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_has_clean_split", &uHasSplit),
				VpvGpu::Var("u_same_clean_rec", &uSameCleanRec),
				VpvGpu::Var("u_bokeh_mode", &uBokehMode),
				VpvGpu::Var("u_has_explicit_focus", &uHasExplicitFocus),
				VpvGpu::Var("u_coarse_only", &uCoarseOnly),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_step_noise_var", &uStepNoiseVarCh),
				VpvGpu::Var("u_structure_floor", &uStructureFloorCh),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly)
			};
			int nV2a = 22;
			if (useInCodeScale) v2a[nV2a++] = VpvGpu::Var("u_in_code_scale", &codedCleanScale);
			if (useRecCodeScale) v2a[nV2a++] = VpvGpu::Var("u_rec_code_scale", &codedRecScale);
			const size_t sh2a = (2340u + 480u + 64u + 60u + 8u) * sizeof(float);
			if (!runPass("td_v2_c2a_cell_stats", chromaCoreHeaderCache_.c2aHdr, ChromaShaders::CachedPassChromaCellStatsBody().c_str(), d2a, nD2a, v2a, nV2a, cw, ch, 8, 8, sh2a))
				return failVisible("td_v2_c2a_cell_stats dispatch failed", StandInKind::GpuDispatchFailed);

			// ---- PASS C2EB (PROD-GPU-BUG-1 / PROD-GPU-BUG-4 / PROD-GPU-BUG-18): Parallel Prep + Radix Q3 + tau^2 ----
			if (chromaCoreHeaderCache_.c2ebPrepHdr.empty())
			{
				std::string c2bCommon = chromaGeom;
				c2bCommon += VpvGpu::Define("TD_GAIN_LOW", effLowGain);
				c2bCommon += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				c2bCommon += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				c2bCommon += VpvGpu::Define("TD_ORIGIN_LOW", effLowOrigin);
				c2bCommon += VpvGpu::Define("TD_ORIGIN_MID", gains.originMid);
				c2bCommon += VpvGpu::Define("TD_ORIGIN_FINE", gains.originFine);
				c2bCommon += VpvGpu::Define("TD_A2_PEAK_MID_SQ", a2PeakMidSq);
				c2bCommon += VpvGpu::Define("TD_MIN_VAR_RETENTION", TdGuardPort::kMinVarianceRetention);
				c2bCommon += VpvGpu::Define("TD_TRACE_REG", kDefaultTraceRegScale);
				c2bCommon += VpvGpu::Define("TD_SOLVE_FLOOR", kSolveNumericalFloor);
				c2bCommon += VpvGpu::Define("TD_PIVOT_FLOOR", kSolvePivotFloor);
				c2bCommon += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				c2bCommon += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				if (bilinearWarp)
					c2bCommon += VpvGpu::DefineInt("TD_BILINEAR_WARP", 1);
				c2bCommon += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVarCh);
				c2bCommon += Shaders::CachedBandTapsHeader();
				c2bCommon += Shaders::kCoreHelpers;
				c2bCommon += Shaders::CachedPass2MergeSolveHeader();
				chromaCoreHeaderCache_.c2ebPrepHdr = c2bCommon + ChromaShaders::kChromaProjIrHelpers;
				chromaCoreHeaderCache_.c2bHdr = c2bCommon +
					(useChromaFocusMap ? VpvGpu::DefineInt("TD_USE_CHROMA_FOCUS_MAP", 1) : std::string()) +
					Shaders::CachedPass2SolverHeader() + ChromaShaders::kChromaProjIrHelpers;
			}

			pl_shader_desc d2ebPrep[11] = {
				VpvGpu::Sampled("cell_stats_cb", sc.statsCb),
				VpvGpu::Sampled("cell_stats_cr", sc.statsCr),
				VpvGpu::Sampled("motion_gate", activeMotionGateTex),
				VpvGpu::Sampled("motion_vec", motionVecTex),
				VpvGpu::Sampled("cell_prior", cellPriorTex),
				VpvGpu::Sampled("face_mask", faceMaskBind),
				VpvGpu::Sampled("cell_own_grain", sc.ownGrain),
				VpvGpu::Sampled("warp_diag", dstWarpDiag),
				VpvGpu::Sampled("proj_ir", chProjIrTex_),
				VpvGpu::Sampled("ch_ref_energy", chRefEnergyTex_),
				VpvGpu::Storage("eb_scratch", ebScratchTex_)
			};
			pl_shader_var v2ebPrep[27] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_pool_r_l", &uPoolRL), VpvGpu::Var("u_pool_r_m", &uPoolRM), VpvGpu::Var("u_pool_r_h", &uPoolRH),
				VpvGpu::Var("u_ref_role_0", &uRefRole0), VpvGpu::Var("u_ref_role_1", &uRefRole1), VpvGpu::Var("u_ref_role_2", &uRefRole2),
				VpvGpu::Var("u_ref_motion_slot_0", &uRefSlot0), VpvGpu::Var("u_ref_motion_slot_1", &uRefSlot1), VpvGpu::Var("u_ref_motion_slot_2", &uRefSlot2),
				VpvGpu::Var("u_exact_copy_0", &uExact0), VpvGpu::Var("u_exact_copy_1", &uExact1), VpvGpu::Var("u_exact_copy_2", &uExact2),
				VpvGpu::Var("u_has_clean_split", &uHasSplit), VpvGpu::Var("u_bokeh_mode", &uBokehMode),
				VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_psd_low", &uPsdLow), VpvGpu::Var("u_psd_mid", &uPsdMid), VpvGpu::Var("u_psd_fine", &uPsdFine),
				VpvGpu::Var("u_coarse_only", &uCoarseOnly),
				VpvGpu::Var("u_activity_tex_floor", &uActivityTexFloor),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
				VpvGpu::Var("u_a2_valid", &uA2Valid),
				VpvGpu::Var("u_a2_total_var", &uA2Total),
				VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymBlindC)
			};
			if (!runPass("td_v2_c2eb_prep", chromaCoreHeaderCache_.c2ebPrepHdr, ChromaShaders::CachedPassChromaEbPriorPrepBody().c_str(), d2ebPrep, 11, v2ebPrep, 27,
			             Detail::GroupsFor(cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
				return failVisible("td_v2_c2eb_prep dispatch failed", StandInKind::GpuDispatchFailed);

			// Speedup #2 + M1: In live zero-copy RealTime mode, keep Chroma A2ePriorHistory 100% GPU-resident via
			// kPassChromaEbHistoryUpdate (ZERO mid-frame pl_tex_download/upload sync stall!). Freeze clock on pulldown repeat!
			const bool isAuxChEb = (in.seq == kInvalidBandRingSeq);
			const double chHz = (std::isfinite(cfg_.sourceHz) && cfg_.sourceHz > 0.0) ? cfg_.sourceHz : kDefaultSourceHz;
			if (!in.isPulldownRepeat && !isAuxChEb)
				chElapsedSec_ += (1.0 / chHz);
			const bool useGpuChEbHist = !out.readbackCellDiagnostics && (cfg_.preset == Preset::RealTime);
			bool gpuChHistReady = false;
			if (useGpuChEbHist)
			{
				const bool rgba32Blittable = (fmtRGBA32->caps & PL_FMT_CAP_BLITTABLE) != 0;
				const bool needClear0 = (chEbHistTex_[0] == nullptr || chEbHistTex_[0]->params.w != 32 ||
				                         chEbHistTex_[0]->params.h != chEbHistH || chEbHistTex_[0]->params.blit_dst != rgba32Blittable);
				const bool needClear1 = (chEbHistTex_[1] == nullptr || chEbHistTex_[1]->params.w != 32 ||
				                         chEbHistTex_[1]->params.h != chEbHistH || chEbHistTex_[1]->params.blit_dst != rgba32Blittable);
				if (Detail::EnsureTex(gpu, ebPriorRawTex_, ebPriorW, 2, fmtRGBA32, true, true, false, false) &&
				    Detail::EnsureTex(gpu, chEbHistTex_[0], 32, chEbHistH, fmtRGBA32, true, true, true, false, rgba32Blittable) &&
				    Detail::EnsureTex(gpu, chEbHistTex_[1], 32, chEbHistH, fmtRGBA32, true, true, true, false, rgba32Blittable))
				{
					static const float kZeroChEbHist[32u * static_cast<size_t>(12 * kMaxGpuEbRoles) * 4u] = {};
					if (needClear0)
						ClearChromaTexZeroRgba32(gpu, chEbHistTex_[0], kZeroChEbHist);
					if (needClear1)
						ClearChromaTexZeroRgba32(gpu, chEbHistTex_[1], kZeroChEbHist);
					gpuChHistReady = true;
				}
			}

			if (chromaCoreHeaderCache_.c2ebRedHdr.empty())
				chromaCoreHeaderCache_.c2ebRedHdr = chromaGeom + ChromaShaders::kPassChromaEbPriorHeader;
			pl_shader_desc d2eb[2] = {
				VpvGpu::Sampled("eb_scratch", ebScratchTex_),
				VpvGpu::Storage("eb_prior", gpuChHistReady ? ebPriorRawTex_ : ebPriorTex_)
			};
			const size_t sh2eb = (256u * 8u + 14u) * sizeof(float);
			if (!runPass("td_v2_c2eb_prior_reduce", chromaCoreHeaderCache_.c2ebRedHdr, ChromaShaders::kPassChromaEbPriorReduce, d2eb, 2, nullptr, 0, ebPriorW, 2, 16, 16, sh2eb))
				return failVisible("td_v2_c2eb_prior_reduce dispatch failed", StandInKind::GpuDispatchFailed);

			if (gpuChHistReady)
			{
				const int srcH = chEbHistSlot_;
				const int dstH = 1 - srcH;
				const bool freezeHist = (effFadeKeep < 1.0) || in.isPulldownRepeat || isAuxChEb;
				const float uResetCut = chEbHistResetPending_ ? 1.0f : 0.0f;
				const float uFreezeHist = freezeHist ? 1.0f : 0.0f;
				const float uElapsedSec = static_cast<float>(chElapsedSec_);
				const float uHorizonSec = static_cast<float>(kA2eHistoryHorizonSec);
				if (chEbHistResetPending_)
					chEbGopEpoch_ = 0;
				else if (!freezeHist && (in.frameRole == QualityPattern::FrameRole::Peak || in.isAnchorFrame))
					chEbGopEpoch_ = (chEbGopEpoch_ + 1u) & 0xFFFFu;
				const float uFrameRoleF = static_cast<float>(static_cast<int>(in.frameRole));
				const float uWriteSlot = static_cast<float>(chEbHistWriteIdx_);
				const float uCapFactor = static_cast<float>(kA2eOverEstimateCapFactor);
				const float uEbHistSlots = static_cast<float>(chEbHistH);
				const float uGopEpoch = static_cast<float>(chEbGopEpoch_ & 0xFFFFu);
				pl_shader_desc dchh[4] = {
					VpvGpu::Sampled("eb_prior_in", ebPriorRawTex_),
					VpvGpu::Sampled("eb_hist_in", chEbHistTex_[srcH]),
					VpvGpu::Storage("eb_hist_out", chEbHistTex_[dstH]),
					VpvGpu::Storage("eb_prior_out", ebPriorTex_)
				};
				pl_shader_var vchh[9] = {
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
				if (!runPass("td_v2_c2eb_hist", getChromaGeomCoreHdr(), ChromaShaders::kPassChromaEbHistoryUpdate,
				             dchh, 4, vchh, 9, 1, 1, chEbHistH, 1))
					return failVisible("td_v2_c2eb_hist dispatch failed", StandInKind::GpuDispatchFailed);
				chEbHistSlot_ = dstH;
				chEbHistResetPending_ = false;
				if (!freezeHist)
					chEbHistWriteIdx_ = (chEbHistWriteIdx_ + 1) & 31;
			}
			else
			{
				// Apply CPU-identical empty-class fallback + temporal rolling-median A2e cap & one-sided K=1 hold on host.
				float ebBuf[static_cast<size_t>(6 * kMaxGpuEbRoles) * 2u * 4u] = {};
				if (!Detail::DownloadFloats(gpu, ebPriorTex_, ebBuf))
					return failVisible("TdV2ChromaGpuEngine ebPriorTex download failed", StandInKind::GpuDispatchFailed);
				const int numRefSlots = chAsymBlindC ? kMaxGpuEbRoles : 1;
				for (int chIdx = 0; chIdx < 2; ++chIdx)
				{
					const float savedUnsplitG = ebBuf[static_cast<size_t>(chIdx * ebPriorW) * 4u + 3u];
					for (int rSlot = 0; rSlot < numRefSlots; ++rSlot)
					{
						A2ePriorHistory& hist = chAsymBlindC
							? ((chIdx == 0) ? a2eHistoryCbPerRef_[static_cast<size_t>(rSlot)] : a2eHistoryCrPerRef_[static_cast<size_t>(rSlot)])
							: ((chIdx == 0) ? a2eHistoryCb_ : a2eHistoryCr_);
						EmpiricalOwnErrorPrior rawA2e;
						float tauGrid[3][2] = {};
						bool anyV = false;
						for (int b = 0; b < 3; ++b)
						{
							for (int ac = 0; ac < 2; ++ac)
							{
								const size_t idx = static_cast<size_t>(chIdx * ebPriorW + rSlot * 6 + b * 2 + ac) * 4u;
								const float uVal = ebBuf[idx + 0u];
								const float tVal = ebBuf[idx + 1u];
								const float cVal = ebBuf[idx + 2u];
								if (cVal > 0.5f && std::isfinite(uVal) && uVal >= 0.0f)
								{
									rawA2e.U[b][ac] = static_cast<double>(uVal);
									rawA2e.cellCount[b][ac] = static_cast<uint32_t>(Detail::NonNegRoundToSize(cVal));
									tauGrid[b][ac] = (std::isfinite(tVal) && tVal > 0.0f) ? tVal : 0.0f;
									anyV = true;
								}
							}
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
						const EmpiricalOwnErrorPrior effA2e = hist.ApplyCapAndRecord(
							rawA2e, in.frameRole, cfg_.sourceHz, (effFadeKeep < 1.0) || in.isPulldownRepeat || isAuxChEb, false, in.isPulldownRepeat || isAuxChEb, in.isAnchorFrame);
						for (int b = 0; b < 3; ++b)
						{
							for (int ac = 0; ac < 2; ++ac)
							{
								const size_t idx = static_cast<size_t>(chIdx * ebPriorW + rSlot * 6 + b * 2 + ac) * 4u;
								const double effU = effA2e.valid ? effA2e.ForBandClass(b, ac) : 0.0;
								const bool cellOk = effA2e.valid && std::isfinite(effU) && effU >= 0.0;
								ebBuf[idx + 0u] = cellOk ? static_cast<float>(effU) : 0.0f;
								ebBuf[idx + 1u] = (cellOk && !effA2e.heldFromHistory && std::isfinite(tauGrid[b][ac]) && tauGrid[b][ac] > 0.0f)
									? tauGrid[b][ac] : 0.0f;
								ebBuf[idx + 2u] = cellOk ? static_cast<float>((std::max<uint32_t>)(1u, effA2e.cellCount[b][ac])) : 0.0f;
								ebBuf[idx + 3u] = (rSlot == 0 && b == 0 && ac == 0) ? savedUnsplitG : 0.0f;
							}
						}
					}
				}
				if (!Detail::UploadFloats(gpu, ebPriorTex_, ebBuf))
					return failVisible("TdV2ChromaGpuEngine ebPriorTex capped upload failed", StandInKind::GpuDispatchFailed);
			}
		}

		// ---- PASS C2B: Chan-Pebay Merge + Chroma cellDiagC/blockOwnU + Active-Set Solve (skipped when reuseLumaWeightsGpu) ----
		{
			float uSolverMode = (cfg_.solverMode == SolverMode::LegacyClipRescale) ? 1.0f : 0.0f;

			pl_shader_desc d2b[17] = {};
			int nD2b = 0;
			d2b[nD2b++] = VpvGpu::Sampled("cell_stats_cb", sc.statsCb);
			d2b[nD2b++] = VpvGpu::Sampled("cell_stats_cr", sc.statsCr);
			d2b[nD2b++] = VpvGpu::Sampled("motion_gate", activeMotionGateTex);
			d2b[nD2b++] = VpvGpu::Sampled("motion_vec", motionVecTex);
			d2b[nD2b++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
			d2b[nD2b++] = VpvGpu::Sampled("face_mask", faceMaskBind);
			d2b[nD2b++] = VpvGpu::Sampled("cell_own_grain", sc.ownGrain);
			d2b[nD2b++] = VpvGpu::Sampled("warp_diag", dstWarpDiag);
			d2b[nD2b++] = VpvGpu::Sampled("eb_prior", ebPriorTex_);
			d2b[nD2b++] = VpvGpu::Sampled("proj_ir", chProjIrTex_);
			d2b[nD2b++] = VpvGpu::Sampled("ch_ref_energy", chRefEnergyTex_);
			if (useChromaFocusMap)
				d2b[nD2b++] = VpvGpu::Sampled("ch_focus_map", activeFocusMapTex); // SRV #12 (<= 16 CS 5.0 samplers!)
			d2b[nD2b++] = VpvGpu::Storage("cell_weights_cb", sc.weightsCb);
			d2b[nD2b++] = VpvGpu::Storage("cell_weights_cr", sc.weightsCr);
			d2b[nD2b++] = VpvGpu::Storage("cell_diag_cb", sc.diagCb);
			d2b[nD2b++] = VpvGpu::Storage("cell_diag_cr", sc.diagCr);
			d2b[nD2b++] = VpvGpu::Storage("cell_diag_flags", dstDiagFlags);
			const float uEnableDpbBankV2 = cfg_.enableDpbDetailBankV2 ? 1.0f : 0.0f;
			pl_shader_var v2b[37] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_pool_r_l", &uPoolRL), VpvGpu::Var("u_pool_r_m", &uPoolRM), VpvGpu::Var("u_pool_r_h", &uPoolRH),
				VpvGpu::Var("u_estimator", &uEstimator),
				VpvGpu::Var("u_solver_mode", &uSolverMode),
				VpvGpu::Var("u_ref_role_0", &uRefRole0), VpvGpu::Var("u_ref_role_1", &uRefRole1), VpvGpu::Var("u_ref_role_2", &uRefRole2),
				VpvGpu::Var("u_ref_motion_slot_0", &uRefSlot0), VpvGpu::Var("u_ref_motion_slot_1", &uRefSlot1), VpvGpu::Var("u_ref_motion_slot_2", &uRefSlot2),
				VpvGpu::Var("u_exact_copy_0", &uExact0), VpvGpu::Var("u_exact_copy_1", &uExact1), VpvGpu::Var("u_exact_copy_2", &uExact2),
				VpvGpu::Var("u_a2_valid", &uA2Valid), VpvGpu::Var("u_a2_sigma_sent", &uA2Sent), VpvGpu::Var("u_a2_sigma_zero", &uA2Zero),
				VpvGpu::Var("u_a2_total_var", &uA2Total),
				VpvGpu::Var("u_has_clean_split", &uHasSplit), VpvGpu::Var("u_bokeh_mode", &uBokehMode),
				VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_psd_low", &uPsdLow),
				VpvGpu::Var("u_psd_mid", &uPsdMid),
				VpvGpu::Var("u_psd_fine", &uPsdFine),
				VpvGpu::Var("u_coarse_only", &uCoarseOnly),
				VpvGpu::Var("u_enable_eb", &uEnableEb),
				VpvGpu::Var("u_use_a2e_prior", &uUseA2ePrior),
				VpvGpu::Var("u_use_empirical_u", &uUseEmpiricalU),
				VpvGpu::Var("u_activity_tex_floor", &uActivityTexFloor),
				VpvGpu::Var("u_reuse_luma_weights", &uReuseLumaWeights),
				VpvGpu::Var("u_fade_keep", &uFadeKeep),
				VpvGpu::Var("u_enable_dpb_bank_v2", &uEnableDpbBankV2),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
				VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymBlindC)
			};
			if (!runPass("td_v2_c2b_merge_solve", chromaCoreHeaderCache_.c2bHdr, ChromaShaders::CachedPassChromaMergeSolveBody().c_str(), d2b, nD2b, v2b, 37,
			             Detail::GroupsFor(cw, 8), Detail::GroupsFor(2 * ch, 8), 8, 8))
			{
				return failVisible("td_v2_c2b_merge_solve dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}
		} // end if (!leanLumaReuseGpu)
		else
		{
			// HIGH-NEW-01 (SC-12): Always run ultra-light lean cell diagnostic / non-finite reduction so chroma NaN/Inf
			// in cur_uv, rec_uv, ref_uv, cell_prior, motion_gate, or luma exports NEVER skips cell-level closure or
			// zeroes nonFiniteCells / StandInKind::NonFiniteClosure!
			if (chromaCoreHeaderCache_.c2LdHdr.empty())
			{
				chromaCoreHeaderCache_.c2LdHdr = chromaGeom + inCodeScaleDef + recCodeScaleDef +
					(useChromaFocusMap ? VpvGpu::DefineInt("TD_USE_CHROMA_FOCUS_MAP", 1) : std::string()) +
					Shaders::kCoreHelpers + ChromaShaders::kSitedCoordHelpers +
					ChromaShaders::kPassChromaLeanDiagHeader;
			}
			pl_shader_desc d2ld[12] = {};
			int nD2ld = 0;
			d2ld[nD2ld++] = VpvGpu::Sampled("ref_flags", finalFlagsTex);
			d2ld[nD2ld++] = VpvGpu::Sampled("motion_gate", activeMotionGateTex);
			d2ld[nD2ld++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
			d2ld[nD2ld++] = VpvGpu::Sampled("face_mask", faceMaskBind);
			d2ld[nD2ld++] = VpvGpu::Sampled("rec_uv", codedRecTex);
			d2ld[nD2ld++] = VpvGpu::Sampled("cur_uv", sameCleanRec ? sc.weightsCb : codedCleanTex);
			d2ld[nD2ld++] = VpvGpu::Sampled("luma_weights", in.lumaCellWeightsTex);
			d2ld[nD2ld++] = VpvGpu::Sampled("luma_diag_c", in.lumaCellDiagCTex);
			if (useChromaFocusMap)
				d2ld[nD2ld++] = VpvGpu::Sampled("ch_focus_map", activeFocusMapTex); // SRV #9 (all Sampled before Storage)
			d2ld[nD2ld++] = VpvGpu::Storage("cell_own_grain", sc.ownGrain);
			d2ld[nD2ld++] = VpvGpu::Storage("warp_diag", dstWarpDiag);
			d2ld[nD2ld++] = VpvGpu::Storage("cell_diag_flags", dstDiagFlags);
			pl_shader_var v2ld[16] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_same_clean_rec", &uSameCleanRec),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_luma_slot_0", &uLumaSlot0),
				VpvGpu::Var("u_luma_slot_1", &uLumaSlot1),
				VpvGpu::Var("u_luma_slot_2", &uLumaSlot2)
			};
			int nV2ld = 14;
			if (useInCodeScale) v2ld[nV2ld++] = VpvGpu::Var("u_in_code_scale", &codedCleanScale);
			if (useRecCodeScale) v2ld[nV2ld++] = VpvGpu::Var("u_rec_code_scale", &codedRecScale);
			const size_t sh2ld = 64u * sizeof(uint32_t) + (64u + 64u * 4u) * sizeof(float);
			if (!runPass("td_v2_c2_lean_diag", chromaCoreHeaderCache_.c2LdHdr, ChromaShaders::kPassChromaLeanDiag, d2ld, nD2ld, v2ld, nV2ld, cw, ch, 8, 8, sh2ld))
				return failVisible("td_v2_c2_lean_diag dispatch failed", StandInKind::GpuDispatchFailed);
		}

		// ---- PASS C3: Coded-Grid Chroma Blend + 3-Sigma Huber + Honest Output Limit (TD-U3) ----
		{
			const float uPixelBoundKappa = static_cast<float>(ClampPixelBoundKappa(cfg_.pixelBoundKappa));
			const float uEnableJointBound = cfg_.enableJointCrossBandBound ? 1.0f : 0.0f;

			const int effChK = (std::max)(1, (std::min)(kMaxChromaGpuRefs, K));
			const size_t c3HdrIdx =
				static_cast<size_t>(effChK - 1) * 4u +
				((reuseLumaWeightsGpu ? 1u : 0u) | (leanLumaReuseGpu ? 2u : 0u));
			std::string& c3Hdr = chromaCoreHeaderCache_.c3Hdr[c3HdrIdx];
			if (c3Hdr.empty())
			{
				c3Hdr = chromaGeom + chOpt3Defines;
				c3Hdr += VpvGpu::DefineInt("TD_REF_K", effChK);
				c3Hdr += VpvGpu::DefineInt("TD_CH_REUSE_LUMA", reuseLumaWeightsGpu ? 1 : 0);
				c3Hdr += VpvGpu::DefineInt("TD_CH_LEAN_REUSE", leanLumaReuseGpu ? 1 : 0);
				c3Hdr += VpvGpu::Define("TD_GAIN_LOW", effLowGain);
				c3Hdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				c3Hdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				c3Hdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVarCh);
				c3Hdr += VpvGpu::Define("TD_HUBER_KNEE_SQ", kHuberKneeSq);
				c3Hdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				c3Hdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				c3Hdr += VpvGpu::DefineInt("TD_ACTIVE_CORNER_HUBER_RENORM", cfg_.enableActiveCornerHuberRenorm ? 1 : 0);
				c3Hdr += Shaders::kCoreHelpers;
				c3Hdr += ChromaShaders::kChromaLFetchHelper;
				c3Hdr += ChromaShaders::kSitedCoordHelpers;
				c3Hdr += R"GLSL(
float td_band_gain(int b) { if (b == 0) return TD_GAIN_LOW; if (b == 1) return TD_GAIN_MID; return TD_GAIN_FINE; }
float td_vec_comp(vec4 v, int k) { if (k == 0) return v.x; if (k == 1) return v.y; return v.z; }
int td_luma_slot(int k) { if (k == 0) return int(round(u_luma_slot_0)); if (k == 1) return int(round(u_luma_slot_1)); return int(round(u_luma_slot_2)); }
)GLSL";
				c3Hdr += ChromaShaders::kPassChromaBlendHeader;
			}

			// RED-BUG-6 + Pass 3A lean reuse + HIGH-NEW-01 + M4-10: bind in.lumaCellWeightsTex on cell_weights_cb,
			// sc.ownGrain (local chroma gradient Huber floor) on idle cell_weights_cr when leanLumaReuseGpu,
			// in.lumaCellDiagCTex on cell_diag_cb, and dstWarpDiag on idle cell_diag_cr (16 SRVs exact, zero aliasing!).
			pl_tex bindWeightsCb = reuseLumaWeightsGpu ? in.lumaCellWeightsTex : sc.weightsCb;
			pl_tex bindWeightsCr = leanLumaReuseGpu ? sc.ownGrain : sc.weightsCr;
			pl_tex bindDiagCb = leanLumaReuseGpu ? in.lumaCellDiagCTex : sc.diagCb;
			pl_tex bindDiagCr = leanLumaReuseGpu ? dstWarpDiag : sc.diagCr;

			pl_shader_desc d3[17] = {
				VpvGpu::Sampled("cur_l", sc.curL), VpvGpu::Sampled("cur_mh", sc.curMH),
				VpvGpu::Sampled("ref_l_0", sc.refL[0]), VpvGpu::Sampled("ref_l_1", sc.refL[1]), VpvGpu::Sampled("ref_l_2", sc.refL[2]),
				VpvGpu::Sampled("ref_mh_0", sc.refMH[0]), VpvGpu::Sampled("ref_mh_1", sc.refMH[1]), VpvGpu::Sampled("ref_mh_2", sc.refMH[2]),
				VpvGpu::Sampled("ref_flags", finalFlagsTex),
				VpvGpu::Sampled("motion_gate", activeMotionGateTex),
				VpvGpu::Sampled("cell_weights_cb", bindWeightsCb), VpvGpu::Sampled("cell_weights_cr", bindWeightsCr),
				VpvGpu::Sampled("cell_diag_cb", bindDiagCb), VpvGpu::Sampled("cell_diag_cr", bindDiagCr),
				VpvGpu::Sampled("cell_prior", cellPriorTex), VpvGpu::Sampled("face_mask", faceMaskBind),
				VpvGpu::Storage("coded_delta_raw", sc.codedDeltaRaw)
			};
			const float uEnableAsymBlindC3 = cfg_.enableAsymmetricBlindC ? 1.0f : 0.0f;
			const int effLumaActiveK = (in.lumaActiveRefCount > 0) ? (std::min)(in.lumaActiveRefCount, 3) : K;
			const float uLumaActiveK = static_cast<float>(effLumaActiveK);
			const float uExactCopyMask = (uExact0 > 0.5f ? 1.0f : 0.0f) +
			                             (uExact1 > 0.5f ? 2.0f : 0.0f) +
			                             (uExact2 > 0.5f ? 4.0f : 0.0f);
			pl_shader_var v3[29] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0),
				VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_a2_valid", &uA2Valid), VpvGpu::Var("u_a2_total_var", &uA2Total),
				VpvGpu::Var("u_enable_per_corner_huber", &uEnableHuber),
				VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_pixel_bound_kappa", &uPixelBoundKappa),
				VpvGpu::Var("u_enable_joint_bound", &uEnableJointBound),
				VpvGpu::Var("u_reuse_luma_weights", &uReuseLumaWeights),
				VpvGpu::Var("u_lean_luma_reuse", &uLeanLumaReuse),
				VpvGpu::Var("u_bokeh_mode", &uBokehMode),
				VpvGpu::Var("u_luma_slot_0", &uLumaSlot0),
				VpvGpu::Var("u_luma_slot_1", &uLumaSlot1),
				VpvGpu::Var("u_luma_slot_2", &uLumaSlot2),
				VpvGpu::Var("u_luma_active_k", &uLumaActiveK),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
				VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymBlindC3),
				VpvGpu::Var("u_exact_copy_mask", &uExactCopyMask)
			};
			const size_t c3Vec4Slots =
				48u + (reuseLumaWeightsGpu ? (leanLumaReuseGpu ? 16u : 0u) : 48u) +
				48u + (leanLumaReuseGpu ? 16u : 48u) +
				(reuseLumaWeightsGpu ? static_cast<size_t>(effChK) * 16u : 0u) + 16u;
			const size_t shC3 = (c3Vec4Slots * 4u + 16u) * sizeof(float);
			if (!runPass("td_v2_c3_blend_bound", c3Hdr, ChromaShaders::CachedPassChromaBlendBoundBody().c_str(), d3, 17, v3, 29, cGx, cGy, 16, 16, shC3))
				return failVisible("td_v2_c3_blend_bound dispatch failed", StandInKind::GpuDispatchFailed);
			if (standIns != nullptr)
				standIns->Engage(StandInKind::TransformUnknownBound);
		}

		// ---- PASS C4 (+ optional C4B L-3 Smooth Layer-4 Guard): Fused LDS Layer-4 TdGuardPort (skipped on SC-11 realTimeLmOnly) ----
		if (realTimeLmOnly)
		{
			pl_tex c4FaceBind = hasFaceMask ? faceMaskTex : sc.motionGate;
			const float uFadeKeepChroma = (reuseLumaWeightsGpu || cfg_.enableDpbDetailBankV2) ? 1.0f : uFadeKeep;
			pl_shader_desc d4lm[7] = {
				VpvGpu::Sampled("coded_delta_raw", sc.codedDeltaRaw),
				VpvGpu::Sampled("cell_prior", cellPriorTex),
				VpvGpu::Sampled("face_mask", c4FaceBind),
				VpvGpu::Sampled("cell_own_grain", sc.ownGrain),
				VpvGpu::Sampled("warp_diag", dstWarpDiag),
				VpvGpu::Storage("out_coded_delta", out.outCodedDeltaTex),
				VpvGpu::Storage("guard_cell", dstGuardCell)
			};
			pl_shader_var v4lm[11] = {
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_bokeh_mode", &uBokehMode), VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_fade_keep", &uFadeKeepChroma)
			};
			if (!runPass("td_v2_c4_apply_lm_only", getC4GeomSitedHdr(), ChromaShaders::kPassChromaApplyLmOnly, d4lm, 7, v4lm, 11, cw, ch, 8, 8))
				return failVisible("td_v2_c4_apply_lm_only dispatch failed", StandInKind::GpuDispatchFailed);
		}
		else
		{
			const bool smoothGuard = cfg_.enableSmoothLayer4Guard;
			const float uStoreFineDiff = smoothGuard ? 1.0f : 0.0f;
			const size_t c4HdrIdx = (sameCleanRec ? 1u : 0u) | (smoothGuard ? 2u : 0u);
			// F3 Lean Chroma: 4-quadrant 16x16 C4 when 4:2:0 8x8 cells (LDS <= 20,656 B, -38% halo loads!).
			const bool use4QuadC4 = (cSubX == 2 && cSubY == 2 && cellPx == 16 &&
			                         in.siting.shiftX >= -0.5f && in.siting.shiftX <= 0.5f &&
			                         in.siting.shiftY >= -0.5f && in.siting.shiftY <= 0.5f);

			// Use sc.motionGate (read-only/dead after C3) as dummy face_mask so Pass C4/C4B NEVER alias sc.warpedUv or null sc.bandTmpCb!
			pl_tex c4FaceBind = hasFaceMask ? faceMaskTex : sc.motionGate;
			pl_shader_desc d4[9] = {
				VpvGpu::Sampled("rec_uv", codedRecTex),
				VpvGpu::Sampled("cur_uv", sameCleanRec ? sc.weightsCr : codedCleanTex),
				VpvGpu::Sampled("coded_delta_raw", sc.codedDeltaRaw),
				VpvGpu::Sampled("cell_prior", cellPriorTex),
				VpvGpu::Sampled("face_mask", c4FaceBind),
				VpvGpu::Sampled("cell_own_grain", sc.ownGrain),
				VpvGpu::Sampled("warp_diag", dstWarpDiag),
				VpvGpu::Storage("out_coded_delta", smoothGuard ? sc.warpedUv : out.outCodedDeltaTex),
				VpvGpu::Storage("guard_cell", dstGuardCell)
			};
			// H1 / HIGH-1: When Pass 3C DPB v2 is active (or chroma reuses post-fade Luma weights), NEVER scale post-guard delta!
			const float uFadeKeepChroma = (reuseLumaWeightsGpu || cfg_.enableDpbDetailBankV2) ? 1.0f : uFadeKeep;
			pl_shader_var v4[17] = {
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_has_clean_split", &uHasSplit), VpvGpu::Var("u_same_clean_rec", &uSameCleanRec),
				VpvGpu::Var("u_bokeh_mode", &uBokehMode), VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh),
				VpvGpu::Var("u_fade_keep", &uFadeKeepChroma),
				VpvGpu::Var("u_store_fine_diff", &uStoreFineDiff)
			};
			int nV4 = 15;
			if (useInCodeScale) v4[nV4++] = VpvGpu::Var("u_in_code_scale", &codedCleanScale);
			if (useRecCodeScale) v4[nV4++] = VpvGpu::Var("u_rec_code_scale", &codedRecScale);
			if (use4QuadC4)
			{
				const size_t fineTile4 = static_cast<size_t>(16 + 2 * rFine);
				const size_t shC4Quad = ((sameCleanRec ? 2u : 3u) * fineTile4 * fineTile4 +
				                         fineTile4 * 17u + 8u) * 2u * sizeof(float) + sizeof(uint32_t);
				std::string& c4qHdr = chromaCoreHeaderCache_.c4QuadHdr[c4HdrIdx];
				if (c4qHdr.empty())
				{
					c4qHdr = chromaGeom + inCodeScaleDef + recCodeScaleDef;
					c4qHdr += VpvGpu::DefineInt("TD_SAME_CLEAN_REC", sameCleanRec ? 1 : 0);
					c4qHdr += VpvGpu::DefineInt("TD_CH_STORE_FINE_DIFF", smoothGuard ? 1 : 0);
					c4qHdr += Shaders::CachedFineTapHeader();
					c4qHdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
					c4qHdr += VpvGpu::Define("TD_MIN_VAR_RETENTION", TdGuardPort::kMinVarianceRetention);
					c4qHdr += Shaders::kCoreHelpers;
					c4qHdr += Shaders::kGuardAddBackLawGlsl;
					c4qHdr += ChromaShaders::kSitedCoordHelpers;
					c4qHdr += ChromaShaders::kPassChromaGuard4QuadHeader;
				}
				if (!runPass("td_v2_c4_guard_delta_4q", c4qHdr, ChromaShaders::CachedPassChromaGuard4QuadBody().c_str(),
				             d4, 9, v4, nV4,
				             Detail::GroupsFor(cw, 2), Detail::GroupsFor(ch, 2), 16, 16, shC4Quad))
					return failVisible("td_v2_c4_guard_delta_4q dispatch failed", StandInKind::GpuDispatchFailed);
			}
			else
			{
				const size_t fineTile = static_cast<size_t>(8 + 2 * rFine);
				const size_t shC4 = ((sameCleanRec ? 2u : 3u) * fineTile * fineTile +
				                     (sameCleanRec ? 2u : 3u) * fineTile * 9u +
				                     (smoothGuard ? 0u : 64u) + (sameCleanRec ? 0u : 128u) + 2u) /* P-TD C6: +64 td_cg_inout */ * 2u * sizeof(float);
				std::string& c4Hdr = chromaCoreHeaderCache_.c4Hdr[c4HdrIdx];
				if (c4Hdr.empty())
				{
					c4Hdr = chromaGeom + inCodeScaleDef + recCodeScaleDef;
					c4Hdr += VpvGpu::DefineInt("TD_SAME_CLEAN_REC", sameCleanRec ? 1 : 0);
					c4Hdr += VpvGpu::DefineInt("TD_CH_STORE_FINE_DIFF", smoothGuard ? 1 : 0);
					c4Hdr += Shaders::CachedFineTapHeader();
					c4Hdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
					c4Hdr += VpvGpu::Define("TD_MIN_VAR_RETENTION", TdGuardPort::kMinVarianceRetention);
					c4Hdr += Shaders::kCoreHelpers;
					c4Hdr += Shaders::kGuardAddBackLawGlsl;
					c4Hdr += ChromaShaders::kSitedCoordHelpers;
					c4Hdr += ChromaShaders::kPassChromaGuardHeader;
				}
				if (!runPass("td_v2_c4_guard_delta", c4Hdr, ChromaShaders::CachedPassChromaGuardBody().c_str(),
				             d4, 9, v4, nV4, cw, ch, 8, 8, shC4))
					return failVisible("td_v2_c4_guard_delta dispatch failed", StandInKind::GpuDispatchFailed);
			}

			if (smoothGuard)
			{
				// Reuse intra-frame scratch sc.statsCb (3*cw x 3*ch RGBA32F, dead after C2B/C3) for C4C -> C4B guard dilation.
				pl_shader_desc d4c[2] = {
					VpvGpu::Sampled("guard_cell", dstGuardCell),
					VpvGpu::Storage("guard_dil_uv", sc.statsCb)
				};
				if (!runPass("td_v2_c4c_dilate_guard", getChromaGeomCoreHdr(),
				             ChromaShaders::kPassChromaDilateGuard, d4c, 2, nullptr, 0,
				             Detail::GroupsFor(cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
					return failVisible("td_v2_c4c_dilate_guard dispatch failed", StandInKind::GpuDispatchFailed);
				pl_shader_desc d4b[8] = {
					VpvGpu::Sampled("coded_delta_raw", sc.codedDeltaRaw),
					VpvGpu::Sampled("fine_diff", sc.warpedUv),
					VpvGpu::Sampled("guard_dil_uv", sc.statsCb),
					VpvGpu::Sampled("cell_prior", cellPriorTex),
					VpvGpu::Sampled("face_mask", c4FaceBind),
					VpvGpu::Sampled("cell_own_grain", sc.ownGrain),
					VpvGpu::Sampled("warp_diag", dstWarpDiag),
					VpvGpu::Storage("out_coded_delta", out.outCodedDeltaTex)
				};
				pl_shader_var v4b[12] = {
					VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
					VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
					VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
					VpvGpu::Var("u_bokeh_mode", &uBokehMode), VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
					VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
					VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
					VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh),
					VpvGpu::Var("u_fade_keep", &uFadeKeepChroma)
				};
				if (!runPass("td_v2_c4b_smooth_guard", getC4GeomSitedHdr(), ChromaShaders::kPassChromaSmoothGuard, d4b, 8, v4b, 12, cGx, cGy))
					return failVisible("td_v2_c4b_smooth_guard dispatch failed", StandInKind::GpuDispatchFailed);
			}
			if (standIns != nullptr)
				standIns->Engage(StandInKind::GrainGuardW4c);
		}

		// ---- Optional Zero-Copy GPU Chroma Delta Apply (ZERO CPU roundtrip; post-upsample face/focus/bokeh/non-finite veto parity!) ----
		if (!runZeroCopyApply(false, cellPriorTex, faceMaskBind, dstWarpDiag,
		                      1.0f, uHasFaceMask, 1.0f, uPriorHasCrGrain, uPriorHasStep, dispatches))
			return false;
		if (!updateChromaAnchor(dispatches, codedCleanTex, codedCleanScale))
			return false;

		out.dispatchCount = dispatches;
		lastDispatchCount_ = dispatches;

		if (out.readbackCellDiagnostics)
		{
			chCounterSummaryHasUnread_ = false;
			scratchDiagBuf_.resize(numCells * 4u);
			scratchGuardBuf_.resize(numCells * 4u);
			scratchWarpBuf_.resize(numCells * 2u);
			if (!Detail::DownloadFloats(gpu, dstDiagFlags, scratchDiagBuf_.data()) ||
			    !Detail::DownloadFloats(gpu, dstGuardCell, scratchGuardBuf_.data()) ||
			    !Detail::DownloadFloats(gpu, dstWarpDiag, scratchWarpBuf_.data()))
			{
				return failVisible("TdV2ChromaGpuEngine diagnostic download failed", StandInKind::GpuDispatchFailed);
			}
			float vetoBuf[4 * kChCounterTexW] = {};
			if (vetoCountWritten && Detail::DownloadFloats(gpu, chCounterSummaryTex_, vetoBuf))
				out.anchorHeldOutVetoCells = Detail::NonNegRoundToSize(vetoBuf[8]);
			for (size_t i = 0; i < numCells; ++i)
			{
				if (scratchDiagBuf_[i * 4u + 0u] > 0.5f) ++out.focusVetoCells;
				const bool nfDiag = scratchDiagBuf_[i * 4u + 1u] > 0.5f;
				if (scratchDiagBuf_[i * 4u + 2u] > 0.5f) ++out.singularCells;
				if (scratchDiagBuf_[i * 4u + 3u] > 0.5f) ++out.singleRefA2Cells;
				const unsigned gFlCb = static_cast<unsigned>(Detail::NonNegRoundToSize(scratchGuardBuf_[i * 4u + 1u]));
				const unsigned gFlCr = static_cast<unsigned>(Detail::NonNegRoundToSize(scratchGuardBuf_[i * 4u + 3u]));
				if (((gFlCb & 1u) != 0u && scratchGuardBuf_[i * 4u + 0u] > 0.0f) ||
				    ((gFlCr & 1u) != 0u && scratchGuardBuf_[i * 4u + 2u] > 0.0f))
					++out.guardViolationCells;
				if (((gFlCb | gFlCr) & 16u) != 0u)
					++out.guardUnreachableCells;
				out.borderBilinearPixels += Detail::NonNegRoundToSize(scratchWarpBuf_[i * 2u + 0u]);
				const unsigned wMask = static_cast<unsigned>(Detail::NonNegRoundToSize(scratchWarpBuf_[i * 2u + 1u]));
				if ((wMask & 8u) != 0u) ++out.faceMaskedCells;
				if (nfDiag || ((wMask & (7u | 16u | 32u)) != 0u)) ++out.nonFiniteCells;
			}
			if (standIns != nullptr)
			{
				if (out.borderBilinearPixels > 0) standIns->Engage(StandInKind::BorderBilinearFallback);
				if (out.nonFiniteCells > 0) standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ChromaGpuEngine non-finite closure");
				if (out.singularCells > 0) standIns->Engage(StandInKind::SingularSolveClosure, "TdV2ChromaGpuEngine singular solve");
				if (out.singleRefA2Cells > 0) standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
				if (out.faceMaskedCells > 0) standIns->Engage(StandInKind::FaceNonRigidMask);
				if (out.guardUnreachableCells > 0)
					standIns->Engage(StandInKind::GuardTargetUnreachable, "TdV2ChromaGpuEngine add-back target unreachable");
			}
		}
		else
		{
			// HIGH-NEW-01 / PROD-14: Compact 2-slot async chroma GPU counter summary readback!
			bool summaryRead = false;
			pl_tex writeSumTex = nullptr;
			pl_tex readSumTex = nullptr;
			int readSlot = 0;
			if (cfg_.enableGpuCounterSummary &&
			    Detail::EnsureTex(gpu, chCounterSummaryTex_, kChCounterTexW, 1, fmtRGBA32, true, true, false, true))
			{
				bool asyncReady = false;
				if (useAsyncChSummary &&
				    Detail::EnsureTex(gpu, chCounterSummaryAsyncTex_, kChCounterTexW, 1, fmtRGBA32, true, true, false, true))
				{
					asyncReady = true;
					writeSumTex = (chSummaryWriteSlot == 0) ? chCounterSummaryTex_ : chCounterSummaryAsyncTex_;
					if (!chCounterSummaryPrimed_)
					{
						readSlot = chSummaryWriteSlot;
						readSumTex = writeSumTex;
					}
					else if (!chCounterSummaryHasUnread_)
					{
						readSlot = -1;
						readSumTex = nullptr;
					}
					else
					{
						readSlot = 1 - chSummaryWriteSlot;
						readSumTex = (readSlot == 0) ? chCounterSummaryTex_ : chCounterSummaryAsyncTex_;
					}
				}
				else
				{
					writeSumTex = chCounterSummaryTex_;
					readSlot = 0;
					readSumTex = chCounterSummaryTex_;
				}
				if (chromaCoreHeaderCache_.csumHdr.empty())
					chromaCoreHeaderCache_.csumHdr = chromaGeom + ChromaShaders::kPassChromaCounterSummaryHeader;
				pl_shader_desc dcs[4] = {
					VpvGpu::Sampled("cell_diag_flags", dstDiagFlags),
					VpvGpu::Sampled("guard_cell", dstGuardCell),
					VpvGpu::Sampled("warp_diag", dstWarpDiag),
					VpvGpu::Storage("counter_summary", writeSumTex)
				};
				const size_t shmemCs = (256u * 8u) * sizeof(float);
				if (runPass("td_v2_c5_counter_summary", chromaCoreHeaderCache_.csumHdr, ChromaShaders::kPassChromaCounterSummary,
				            dcs, 4, nullptr, 0, 1, 1, 16, 16, shmemCs))
				{
					if (asyncReady)
					{
						if (!chCounterSummaryPrimed_)
						{
							chCounterSummaryPrimed_ = true;
							chCounterSummaryHasUnread_ = false;
							chCounterSummarySlot_ = 1 - chSummaryWriteSlot;
						}
						else if (!chCounterSummaryHasUnread_)
						{
							chCounterSummaryHasUnread_ = true;
							chCounterSummarySlot_ = 1 - chSummaryWriteSlot;
						}
						else
						{
							chCounterSummarySlot_ = 1 - chSummaryWriteSlot;
						}
					}
					out.dispatchCount = dispatches;
					lastDispatchCount_ = dispatches;
					float sBuf[4 * kChCounterTexW] = {};
					if (readSumTex != nullptr && Detail::DownloadFloats(gpu, readSumTex, sBuf))
					{
						out.focusVetoCells = Detail::NonNegRoundToSize(sBuf[0]);
						out.nonFiniteCells = Detail::NonNegRoundToSize(sBuf[1]);
						out.guardViolationCells = Detail::NonNegRoundToSize(sBuf[2]);
						out.singularCells = Detail::NonNegRoundToSize(sBuf[3]);
						out.singleRefA2Cells = Detail::NonNegRoundToSize(sBuf[4]);
						out.faceMaskedCells = Detail::NonNegRoundToSize(sBuf[5]);
						out.borderBilinearPixels = Detail::NonNegRoundToSize(sBuf[6]);
						out.guardUnreachableCells = Detail::NonNegRoundToSize(sBuf[7]);
						if (readSlot >= 0 && chSlotHasVetoCount_[readSlot])
							out.anchorHeldOutVetoCells = Detail::NonNegRoundToSize(sBuf[8]);
						summaryRead = true;
						if (standIns != nullptr)
						{
							if (out.borderBilinearPixels > 0) standIns->Engage(StandInKind::BorderBilinearFallback);
							if (out.nonFiniteCells > 0) standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ChromaGpuEngine live summary: non-finite cell(s)");
							if (out.singularCells > 0) standIns->Engage(StandInKind::SingularSolveClosure, "TdV2ChromaGpuEngine live summary: singular solve");
							if (out.singleRefA2Cells > 0) standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
							if (out.faceMaskedCells > 0) standIns->Engage(StandInKind::FaceNonRigidMask);
							if (out.guardUnreachableCells > 0)
								standIns->Engage(StandInKind::GuardTargetUnreachable, "TdV2ChromaGpuEngine live summary: add-back target unreachable");
						}
					}
				}
			}
			if (!summaryRead)
				out.faceMaskedCells = cpuFaceMasked;
			if (hasFaceMask && standIns != nullptr) standIns->Engage(StandInKind::FaceNonRigidMask);
			if (K == 1 && cfg_.estimator != VarianceEstimator::A2_RoundingCells && standIns != nullptr)
				standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
			if (standIns != nullptr && !cActive.Empty())
			{
				// TD-AUDIT-L1: Evaluate degenerate-homography bbox strictly over sited coded-to-luma coordinates.
				const int minLx = static_cast<int>(std::floor(in.siting.CodedToLumaX(static_cast<double>(cActive.x0), cSubX)));
				const int maxLx = static_cast<int>(std::ceil(in.siting.CodedToLumaX(static_cast<double>(cActive.x1 - 1), cSubX))) + 1;
				const int minLy = static_cast<int>(std::floor(in.siting.CodedToLumaY(static_cast<double>(cActive.y0), cSubY)));
				const int maxLy = static_cast<int>(std::ceil(in.siting.CodedToLumaY(static_cast<double>(cActive.y1 - 1), cSubY))) + 1;
				for (int k = 0; k < refCount; ++k)
				{
					const ChromaRefSpec& rs = refSpecs[static_cast<size_t>(k)];
					if (!rs.cameraHomography.HasDegenerateProjection(minLx, minLy, maxLx, maxLy))
						continue;
					bool mayHaveCamera = (rs.motion == nullptr || rs.motion->cls.empty());
					if (rs.motion != nullptr)
					{
						for (RegionMotionClass c : rs.motion->cls)
							if (c == RegionMotionClass::Camera) { mayHaveCamera = true; break; }
					}
					if (mayHaveCamera)
					{
						standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ChromaGpuEngine degenerate or non-finite cameraHomography");
						break;
					}
				}
			}
		}

		out.succeeded = true;
		return true;
	}

} // namespace Gpu
} // namespace TdV2
