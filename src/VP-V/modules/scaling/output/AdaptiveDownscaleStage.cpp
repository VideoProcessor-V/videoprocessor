// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "AdaptiveDownscaleStage.h"
#include <VP-V/core/Ramp.h>

#include <DebugLog.h>
#include <VP-V/core/Products.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/focus_map/FocusMap.h>
#include <VP-V/modules/input/source_analysis/identity/SourceGeometryView.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdProduct.h>
#include <VP-V/modules/motion/estimation/P3FieldFill.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>
#include <VP-V/modules/repair/grain_split/P10gFacts.h>
#include <VP-V/modules/scaling/output/DownscaleLight.h>
#include <VP-V/modules/scaling/shared/HybridBlend.h>
#include <libplacebo/filters.h>
#include <VP-V/core/vprenderer/GrainPreserve.h>

#include <algorithm>
#include <cmath>

// WP-13: moved from LibplaceboVideoRenderer.cpp (RenderLocked, Stage 8-2 / 8b and 8-1).
// Statement order, the host reads and the log text are unchanged.
namespace AdaptiveDownscaleStage
{
	bool UseVpvDefaultDownscaler(bool originalPathway, const std::string& downscaler, const std::string& quality)
	{
		return !originalPathway && downscaler == "auto" && quality != "fast";
	}

	namespace
	{
		float FramePeriod(const Frame& frame, const Host& host)
		{
			return frame.nominalSourceRateHz > 0.0 ? static_cast<float>(1.0 / frame.nominalSourceRateHz) :
				host.fallbackFramePeriod();
		}

		// Stage 12 §2c / S8-1 + T2#1: the motion for holding the CNN / SSIM residual and the motion-adapted blend
		// (vectors of this source frame only; carries known NLS mapping when NLS is active so the motion-adapted
		// blend warps through nls_coordinate while residual hold stays off; optionally wires P8 camera labels from
		// MotionSource or the live skeleton memo when host.acquire is not overridden).
		void SetResidualMotion(AdaptiveDownscale::Module& module, const Frame& frame, const Host& host, const MotionSource& m,
			const std::shared_ptr<const void>& pin, const NlsMaskMapping::Mapping& nlsMap, bool nlsUnknown, int sharpRadius = 3)
		{
			module.ClearMotion();
			AdaptiveDownscale::Motion motion;
			bool hasAnyState = false;
			const int cropW = RampMath::ClampFiniteSpanToInt(frame.sourceCrop.x0, frame.sourceCrop.x1, true);
			const int cropH = RampMath::ClampFiniteSpanToInt(frame.sourceCrop.y0, frame.sourceCrop.y1, true);
			// Estimate full delivered raster dimensions by factoring symmetric active-crop origins (letterbox/pillarbox)
			// or P3 field grid extent when available so ConfidentOf sees the delivered container rather than cropped height.
			const int blockPx = m.fieldBlockPx > 0 ? m.fieldBlockPx : 16;
			const int fieldRasterW = (m.field && m.field->params.w > 0) ? (m.field->params.w * blockPx) : 0;
			const int fieldRasterH = (m.field && m.field->params.h > 0) ? (m.field->params.h * blockPx) : 0;
			const bool cropXFinite = std::isfinite(frame.sourceCrop.x0) && std::isfinite(frame.sourceCrop.x1);
			const bool cropYFinite = std::isfinite(frame.sourceCrop.y0) && std::isfinite(frame.sourceCrop.y1);
			const int symCropW = cropXFinite
				? RampMath::ClampFiniteSpanToInt(0.0, static_cast<double>((std::max)(frame.sourceCrop.x0, frame.sourceCrop.x1)) +
					static_cast<double>((std::max)(0.0f, (std::min)(frame.sourceCrop.x0, frame.sourceCrop.x1))), false)
				: 0;
			const int symCropH = cropYFinite
				? RampMath::ClampFiniteSpanToInt(0.0, static_cast<double>((std::max)(frame.sourceCrop.y0, frame.sourceCrop.y1)) +
					static_cast<double>((std::max)(0.0f, (std::min)(frame.sourceCrop.y0, frame.sourceCrop.y1))), false)
				: 0;
			const int delivW = fieldRasterW > 0 ? fieldRasterW : (symCropW > cropW ? symCropW : cropW);
			const int delivH = fieldRasterH > 0 ? fieldRasterH : (symCropH > cropH ? symCropH : cropH);

			// T3-02: read P14g kSourceGeometry (sourceNyquistGate) and P14 kSourceIdentity (quantStepNorm)
			// from the bound SourceResolutionMonitor HeldState (falling back to SkeletonMemo only when an explicit
			// test owner fill is registered) so faithfulScaler and wBase stay protected.
			if (!host.acquire)
			{
				const bool wasRebased = (frame.rebaseFactor < 1.0 - 1e-6 || frame.rebaseFactorX < 1.0 - 1e-6);
				const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::CurrentFrameMemo();
				const SourceResolutionMonitor::Monitor* mon = SourceResolutionMonitor::CurrentRenderMonitor();
				if (mon != nullptr)
				{
					const uint64_t seq = fm.Valid() ? fm.seq : 0u;
					const SourceResolutionMonitor::Monitor::ScalingForensics sf =
						mon->ReadScalingForensics(seq, delivW, delivH, cropW, cropH);
					if (!wasRebased && sf.haveCodedRatio)
					{
						motion.sourceNyquistGate = HybridBlend::SourceNyquistGate(sf.codedRatioX, sf.codedRatioY, (std::max)(2, sharpRadius));
						hasAnyState = true;
					}
					if (sf.haveQuantStep)
					{
						bool limitedSource = false;
						if (fm.Valid() && fm.memo->HasOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu))
						{
							const VpSkeleton::AcquireResult rsp = fm.memo->Acquire(VpSkeleton::kP13SourceRing, fm.seq, VpSkeleton::AcquireForm::Gpu);
							if (const auto* sp = Vpv::Capture::SourcePlanes::FactsOf(rsp))
								limitedSource = (sp->repr.levels == PL_COLOR_LEVELS_LIMITED);
						}
						const double codeSpan = limitedSource ? 876.0 : 1023.0;
						motion.quantStepNorm = static_cast<float>(static_cast<double>(sf.quantStepCodes10) / codeSpan);
						motion.sigmaGradFloor = static_cast<float>(std::sqrt(1.5) * (static_cast<double>(sf.quantStepCodes10) / (codeSpan * std::sqrt(12.0))));
						hasAnyState = true;
					}
				}
				else if (fm.Valid())
				{
					if (!wasRebased && delivW > 0 && delivH > 0 &&
						fm.memo->HasOwnerFill(VpSkeleton::kSourceGeometry, VpSkeleton::AcquireForm::Cpu))
					{
						const VpSkeleton::AcquireResult rg = fm.memo->Acquire(VpSkeleton::kSourceGeometry, fm.seq, VpSkeleton::AcquireForm::Cpu);
						SourceGeometry::Record gRec{};
						if (rg.Ok() && rg.cpu != nullptr && rg.cpuBytes >= SourceGeometry::kHeaderBytes + SourceGeometry::kPayloadBytes)
						{
							SourceGeometry::Packed gPacked{};
							std::memcpy(gPacked.bytes, rg.cpu, (std::min)(rg.cpuBytes, sizeof(gPacked.bytes)));
							if (SourceGeometry::Unpack(gPacked, gRec) &&
								(gRec.flags & SourceIdentity::Geometry::kFlagShadow) == 0u)
							{
								SourceGeometry::ConfidentGeometry cg = SourceGeometry::ConfidentOf(gRec, SourceGeometry::Delivered{ delivW, delivH });
								if (!cg.AnyConfident() && (delivW != cropW || delivH != cropH) && cropW > 0 && cropH > 0)
									cg = SourceGeometry::ConfidentOf(gRec, SourceGeometry::Delivered{ cropW, cropH });
								if (cg.AnyConfident())
								{
									const float rx = cg.axis[0].confident ? static_cast<float>(cg.axis[0].ratio) : 1.0f;
									const float ry = cg.axis[1].confident ? static_cast<float>(cg.axis[1].ratio) : 1.0f;
									motion.sourceNyquistGate = HybridBlend::SourceNyquistGate(rx, ry, (std::max)(2, sharpRadius));
									hasAnyState = true;
								}
							}
						}
					}
					if (fm.memo->HasOwnerFill(VpSkeleton::kSourceIdentity, VpSkeleton::AcquireForm::Cpu))
					{
						const VpSkeleton::AcquireResult ri = fm.memo->Acquire(VpSkeleton::kSourceIdentity, fm.seq, VpSkeleton::AcquireForm::Cpu);
						SourceIdentity::Record idRec{};
						if (ri.Ok() && ri.cpu != nullptr && ri.cpuBytes >= sizeof(SourceIdentity::Packed))
						{
							SourceIdentity::Packed idPacked{};
							std::memcpy(idPacked.bytes, ri.cpu, sizeof(idPacked.bytes));
							if (SourceIdentity::Unpack(idPacked, idRec) &&
								(idRec.flags & SourceIdentity::kFlagConsensusOn) != 0u &&
								(idRec.flags & SourceIdentity::kFlagShadow) == 0u &&
								idRec.maxAgeUs > 0 && idRec.bitDepthOrigin != 0u &&
								idRec.quantStepCodes > 0.0f && std::isfinite(idRec.quantStepCodes))
							{
								bool limitedSource = false;
								if (fm.memo->HasOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu))
								{
									const VpSkeleton::AcquireResult rsp = fm.memo->Acquire(VpSkeleton::kP13SourceRing, fm.seq, VpSkeleton::AcquireForm::Gpu);
									if (const auto* sp = Vpv::Capture::SourcePlanes::FactsOf(rsp))
										limitedSource = (sp->repr.levels == PL_COLOR_LEVELS_LIMITED);
								}
								const double codeSpan = limitedSource ? 876.0 : 1023.0;
								motion.quantStepNorm = static_cast<float>(static_cast<double>(idRec.quantStepCodes) / codeSpan);
								motion.sigmaGradFloor = static_cast<float>(std::sqrt(1.5) * (static_cast<double>(idRec.quantStepCodes) / (codeSpan * std::sqrt(12.0))));
								hasAnyState = true;
							}
						}
					}
				}
			}

			if (!nlsUnknown && m.live && m.field && m.frameTrust)
			{
				motion.field = m.field;
				motion.frameTrust = m.frameTrust;
				motion.pin = pin;
				motion.cameraLabels = m.cameraLabels;
				if (!motion.cameraLabels && !host.acquire)
				{
					const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::CurrentFrameMemo();
					if (fm.Valid() && fm.memo->HasOwnerFill(VpSkeleton::kP8CameraLabels, VpSkeleton::AcquireForm::Gpu))
					{
						const VpSkeleton::AcquireResult p8 = fm.memo->Acquire(VpSkeleton::kP8CameraLabels, fm.seq, VpSkeleton::AcquireForm::Gpu);
						if (p8.Ok() && p8.gpu.Valid() && p8.gpu.resource != nullptr)
						{
							motion.cameraLabels = static_cast<pl_tex>(p8.gpu.resource);
							motion.labelsPin = p8.pin;
						}
					}
				}
				motion.minTrustedShare = m.minTrustedShare;
				motion.fieldBlockPx = blockPx;
				motion.scaleToSourcePx = (m.fieldScaleToSourcePx > 0.0f && std::isfinite(m.fieldScaleToSourcePx)) ? m.fieldScaleToSourcePx : 1.0f;
				motion.sourceCrop = frame.sourceCrop;
				motion.nls = frame.nlsSubmitted ? nlsMap : NlsMaskMapping::Mapping{};
				motion.physicsPhase = true;
				if (!host.acquire)
				{
					const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::CurrentFrameMemo();
					if (fm.Valid())
					{
						const VpSkeleton::AcquireResult rf =
							(fm.memo->HasOwnerFill(VpSkeleton::kFocusMap, VpSkeleton::AcquireForm::Cpu) || fm.memo->HasLaneSource())
								? fm.memo->Acquire(VpSkeleton::kFocusMap, fm.seq, VpSkeleton::AcquireForm::Cpu)
								: fm.memo->TryReadPublishedCpu(VpSkeleton::kFocusMap, fm.seq);
						if (rf.Ok() && rf.cpu != nullptr && rf.cpuBytes >= static_cast<size_t>(FocusMap::kBytesPerBlock) &&
							(rf.cpuBytes % static_cast<size_t>(FocusMap::kBytesPerBlock)) == 0u)
						{
							const size_t nBlocks = rf.cpuBytes / static_cast<size_t>(FocusMap::kBytesPerBlock);
							int fw = 0, fh = 0;
							if (rf.gpu.width > 0u && rf.gpu.height > 0u)
							{
								if (static_cast<size_t>(rf.gpu.width) * static_cast<size_t>(rf.gpu.height) == nBlocks)
								{
									fw = static_cast<int>(rf.gpu.width);
									fh = static_cast<int>(rf.gpu.height);
								}
								else
								{
									const FocusMap::Geometry fg = FocusMap::Geometry::Make(static_cast<int>(rf.gpu.width), static_cast<int>(rf.gpu.height));
									if (static_cast<size_t>(fg.gw) * static_cast<size_t>(fg.gh) == nBlocks)
									{
										fw = fg.gw;
										fh = fg.gh;
									}
								}
							}
							if ((fw <= 0 || fh <= 0) && cropW > 0 && cropH > 0)
							{
								const FocusMap::Geometry fg = FocusMap::Geometry::Make(cropW, cropH);
								if (static_cast<size_t>(fg.gw) * static_cast<size_t>(fg.gh) == nBlocks)
								{
									fw = fg.gw;
									fh = fg.gh;
								}
							}
							if ((fw <= 0 || fh <= 0) && m.field != nullptr &&
								static_cast<size_t>(m.field->params.w) * static_cast<size_t>(m.field->params.h) == nBlocks)
							{
								fw = m.field->params.w;
								fh = m.field->params.h;
							}
							if (fw > 0 && fh > 0 && static_cast<size_t>(fw) * static_cast<size_t>(fh) == nBlocks)
							{
								motion.focusW = fw;
								motion.focusH = fh;
								motion.focusRG16.resize(nBlocks * 2u);
								const uint8_t* raw = rf.cpu;
								for (size_t i = 0; i < nBlocks; ++i)
								{
									const FocusMap::Block blk = FocusMap::Unpack(raw + i * static_cast<size_t>(FocusMap::kBytesPerBlock));
									const bool validBlk = (blk.flags & FocusMap::kValid) != 0u;
									const float d = validBlk ? HybridBlend::SanitizeUnit(blk.defocus) : 0.0f;
									const float c = validBlk ? HybridBlend::SanitizeUnit(blk.confidence) : 0.0f;
									motion.focusRG16[i * 2u + 0u] = static_cast<uint16_t>(std::lround(d * 65535.0f));
									motion.focusRG16[i * 2u + 1u] = static_cast<uint16_t>(std::lround(c * 65535.0f));
								}
							}
						}
					}
				}
				hasAnyState = true;
			}
			if (hasAnyState)
				module.SetMotion(motion);
		}

		// M1#1: upscale motion term via Acquire(kP3AnalysisField, AcquireForm::Gpu), symmetric with ReadGrain.
		// Never silently falls back to host.motion().field; host.motion is consulted ONLY for auxiliary
		// frameTrust (when P3FieldFactsOf(r)->trust is absent) and minTrustedShare.
		struct UpscaleMotionRead
		{
			MotionSource motion;
			std::shared_ptr<const void> pin;
			std::string cause;   // empty when kP3AnalysisField + frameTrust are live
		};

		UpscaleMotionRead ReadUpscaleMotion(const Frame& frame, const Host& host)
		{
			UpscaleMotionRead out;
			VpSkeleton::AcquireResult r;
			if (host.acquire)
				r = host.acquire(VpSkeleton::kP3AnalysisField, frame.sourceSequence, VpSkeleton::VariantKey());
			else
			{
				const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::CurrentFrameMemo();
				if (!fm.Valid())
				{
					out.cause = "no skeleton memo for this renderer";
					return out;
				}
				r = fm.memo->Acquire(VpSkeleton::kP3AnalysisField, fm.seq, VpSkeleton::AcquireForm::Gpu);
			}
			if (!r.Ok() || !r.gpu.Valid() || r.gpu.resource == nullptr)
			{
				out.cause = std::string("kP3AnalysisField ") + (r.Ok() ? "has no GPU texture" : VpSkeleton::Token(r.cause));
				return out;
			}
			pl_tex p3Field = static_cast<pl_tex>(r.gpu.resource);
			const VpMotion::VerifiedField* facts = VpMotion::P3FieldFactsOf(r);
			const MotionSource aux = host.motion ? host.motion() : MotionSource();
			pl_tex frameTrust = (facts && facts->trust) ? facts->trust : aux.frameTrust;
			const float minTrustedShare = aux.minTrustedShare;
			if (frameTrust == nullptr)
			{
				out.cause = "kP3AnalysisField has no frame trust";
				return out;
			}
			out.motion.live = true;
			out.motion.field = p3Field;
			out.motion.frameTrust = frameTrust;
			out.motion.cameraLabels = aux.cameraLabels;
			out.motion.minTrustedShare = minTrustedShare;
			if (facts != nullptr)
			{
				if (facts->blockSize > 0)
					out.motion.fieldBlockPx = facts->blockSize;
				if (facts->scaleToSourcePx > 0.0f && std::isfinite(facts->scaleToSourcePx))
					out.motion.fieldScaleToSourcePx = facts->scaleToSourcePx;
			}
			out.pin = r.pin;
			return out;
		}

		// SC-06 / PROD-BUG-3 (refs/123 N1.2): resolve upscale_sharp, upscale_safe, and upscale_sharp_antiring
		// through the shared ScalerKernels::ParseToken + ScalerPass::FilterConfig tables.
		void ParseBranches(const AdaptiveDownscale::Settings& a, ScalerKernels::Spec& sharp, ScalerKernels::Spec& safe,
			std::string& sharpName, std::string& safeName, std::string& note)
		{
			note.clear();
			sharpName = a.upscaleSharp;
			safeName = a.upscaleSafe;
			if (!ScalerKernels::ParseToken(a.upscaleSharp, sharp))
			{
				(void)ScalerKernels::ParseToken("lanczos3", sharp);
				note = "upscale_sharp '" + a.upscaleSharp + "' unknown: lanczos3 used";
				sharpName = "lanczos3";
			}
			if (!ScalerKernels::ParseToken(a.upscaleSafe, safe))
			{
				safe = ScalerKernels::DefaultAliasSafe();
				note += std::string(note.empty() ? "" : "; ") + "upscale_safe '" + a.upscaleSafe +
					"' unknown: " + ScalerKernels::kDefaultAliasSafeToken + " used";
				safeName = ScalerKernels::kDefaultAliasSafeToken;
			}
		}

		// CF-2 switch-over: the grain term's single seam. kP10gGrainLevel (id 35, "grain.level", the repair.grain_split owner
		// fill; RGBA32F, one texel per 16 x 16 source-luma block, x = N_b) through the skeleton: published = the module reads it;
		// anything else = grain_floor (no private grain term), with the cause. One ask per upscale frame.
		TermSource ReadGrain(const Frame& frame, const Host& host, AdaptiveDownscale::Module& module,
			const NlsMaskMapping::Mapping& nlsMap)
		{
			module.ClearGrainLevel();
			TermSource t;
			if (frame.nlsSubmitted && !nlsMap.valid)
			{
				t.cause = "NLS map unknown";
				return t;
			}
			VpSkeleton::AcquireResult r;
			if (host.acquire)
				r = host.acquire(VpSkeleton::kP10gGrainLevel, frame.sourceSequence, VpSkeleton::VariantKey());
			else
			{
				const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::CurrentFrameMemo();
				if (!fm.Valid())
				{
					t.cause = "no skeleton memo for this renderer";
					return t;
				}
				r = fm.memo->Acquire(VpSkeleton::kP10gGrainLevel, fm.seq, VpSkeleton::AcquireForm::Gpu);
			}
			if (!r.Ok() || !r.gpu.Valid() || r.gpu.resource == nullptr)
			{
				t.cause = std::string("kP10gGrainLevel ") + (r.Ok() ? "has no GPU texture" : VpSkeleton::Token(r.cause));
				return t;
			}
			AdaptiveDownscale::GrainLevelSource gs;
			gs.level = static_cast<pl_tex>(r.gpu.resource);
			gs.pin = r.pin;
			gs.sourceCrop = frame.sourceCrop;
			if (const auto* gf = GrainSplit::LevelGpu::FactsOf(r))
			{
				if (gf->codeToEightBit > 0.0 && std::isfinite(gf->codeToEightBit))
					gs.codeToEightBit = static_cast<float>(gf->codeToEightBit);
				if (gf->blockPx > 0)
					gs.blockPx = gf->blockPx;
				gs.originPx[0] = gf->originPx[0];
				gs.originPx[1] = gf->originPx[1];
			}
			gs.nls = (frame.nlsSubmitted && nlsMap.valid) ? nlsMap : NlsMaskMapping::Mapping{};
			module.SetGrainLevel(gs);
			t.published = true;
			return t;
		}
	}

	FallbackCatalog::Decision UpscaleScalingFallback(const UpscaleFallbackInputs& in)
	{
		const bool stageFloor = in.motionAdaptiveOn && !in.oneAxis && !in.stageMotionCause.empty();
		const bool floor = stageFloor || (in.motionAdaptiveOn && !in.oneAxis && in.moduleFloorUsed);
		const FallbackCatalog::Decision base = FallbackCatalog::OutputScalingUpscale(in.requested, in.failureHeld, in.scalerError,
			floor, stageFloor ? in.stageMotionCause : in.moduleFloorCause);
		if (base.engaged || !in.requested)
			return base;
		if (!in.cutAvailable)
			return FallbackCatalog::Engaged("output scaling: missing input", "adaptive downscale: no cut verdict this frame (" + in.cutCause + ")");
		if (!in.oneAxis && !in.grainCause.empty())
			return FallbackCatalog::Engaged("output scaling: missing input",
				"adaptive upscale: no grain level, alias-safe grain weight (" + in.grainCause + ")");
		if (!in.edgeMapStatus.empty())
		{
			static const std::string kDownscalePrefix = "Adaptive downscale: ";
			const std::string detail = (in.edgeMapStatus.rfind(kDownscalePrefix, 0) == 0)
				? in.edgeMapStatus.substr(kDownscalePrefix.size())
				: in.edgeMapStatus;
			return FallbackCatalog::Engaged("output scaling", "adaptive upscale: " + detail);
		}
		return base;
	}

	const char* MotionDiscontinuity(bool vectorsRun, bool nls, bool live, bool haveLast, uint64_t lastSequence, uint64_t sequence)
	{
		if (!vectorsRun) return "motion vectors off";
		if (nls) return "NLS active";
		if (haveLast && sequence < lastSequence) return "resync";
		if (haveLast && sequence > lastSequence + 1) return "dropped source frames";
		if (!live) return "no live estimate";
		return nullptr;
	}

	void Stage::Register(const Frame& frame, const Host& host, SharedState state, std::vector<const pl_hook*>& hooks)
	{
		// Stage 8-2: the blend measures at PREKERNEL and blends after the user hooks at POSTKERNEL
		// (after the SSIM shader's passes); it needs the SSIM downscaler in the chain.
		// Stage 8b: a source shorter than the destination with the upscale blend on takes the module
		// in its upscale form (no SSIM needed: the perceptual branch is whatever upscales, CNN +
		// SuperRes when enabled).
		// Stage 12: the height libplacebo will sample (re-based when the factor is below 1).
		const float sourceCropH = std::fabs(frame.sourceCrop.y1 - frame.sourceCrop.y0) * static_cast<float>(frame.rebaseFactor);
		const float targetCropH = std::fabs(frame.targetCrop.y1 - frame.targetCrop.y0);
		// N9-P12: either axis upscaled (a width-only upscale, e.g. an anamorphic squeeze, was missed
		// by the height-only gate); exactly one axis upscaled = the one-axis form (faithful only).
		const float sourceCropW = std::fabs(frame.sourceCrop.x1 - frame.sourceCrop.x0) * static_cast<float>(frame.rebaseFactorX);
		const float targetCropW = std::fabs(frame.targetCrop.x1 - frame.targetCrop.x0);
		const AdaptiveDownscale::UpscaleAxes axes = AdaptiveDownscale::UpscaleAxesOf(sourceCropW, sourceCropH, targetCropW, targetCropH);
		const bool upscaleBlend = frame.slotRuns && frame.adaptiveUpscale && axes.any;
		const bool oneAxis = upscaleBlend && axes.oneAxis;
		oneAxisThisFrame = oneAxis;
		droppedPrescalers = 0;
		motionStrengthActive = (frame.slotRuns && frame.adaptive && (upscaleBlend || frame.adaptiveDownscale))
			? AdaptiveDownscale::MotionSanitizeUnit(frame.adaptive->motionStrength) : 0.0f;
		motionAdaptiveOn = motionStrengthActive > 0.0f;
		const NlsMaskMapping::Mapping nlsMap = (frame.nlsSubmitted && host.nlsMapping)
			? host.nlsMapping() : NlsMaskMapping::Mapping{};
		const bool nlsUnknown = frame.nlsSubmitted && !nlsMap.valid;
		const bool downscaleOn = frame.slotRuns && frame.adaptiveDownscale;   // slot off: as adaptive_downscale off
		upscaleThisFrame = upscaleBlend;
		// F121: non-main passes (e.g. interpolated phase pictures) pass false so residualSequence / rs_prev stay intact.
		module.SetAllowResidualStore(frame.allowResidualStore);
		if (!upscaleBlend && !downscaleOn)
		{
			module.ClearGrainLevel();   // G9: do not hold kP10gGrainLevel pin past adaptive upscale / downscale
			grainTerm = TermSource();
		}
		if (!upscaleBlend)
		{
			module.ClearMotion();       // M1#1: do not hold an upscale P3 motion pin past the upscale form
			upscaleMotionCause.clear();
			haveMotionSequence = false;   // the next upscale run starts a new motion history
		}
		// Findings 2026-10-25 #1: what Fallback() reports (no effect on the picture).
		NoteFailures(module.Failures() - failuresSeen, GetTickCount64());
		failuresSeen = module.Failures();
		requested = upscaleBlend || downscaleOn;
		ssimMissing = false;
		vectorUser = false;   // set below by the hybrid forms that really register on this frame
		// SSimSuperRes takes the grain term through alpha only when the blend runs (its
		// vp_grain_strength; 0 otherwise).
		// One-axis: SuperRes takes the (zero) grain term through alpha whatever the setting, so it
		// adds nothing on the faithful-only picture.
		const pl_hook* superresHook = nullptr;
		for (const pl_hook* hook : hooks)
			if (CustomHookChain::SetHookParameter(hook, "vp_grain_strength",
				upscaleBlend && (frame.upscaleSuperresScale || oneAxis) ? 1.0 : 0.0))
				superresHook = hook;
		// One-axis: the CNN doubler would invent detail on the axis that is not upscaled (and
		// costs a full doubling): dropped from this frame's hooks, so PRE_KERNEL is the source.
		if (oneAxis && host.isPrescaler)
		{
			const auto end = std::remove_if(hooks.begin(), hooks.end(), [&](const pl_hook* hook) { return host.isPrescaler(hook); });
			droppedPrescalers = static_cast<int>(hooks.end() - end);
			hooks.erase(end, hooks.end());
		}
		const bool superresFound = superresHook != nullptr;
		const AdaptiveDownscale::Settings& adaptive = *frame.adaptive;
		// Stage 12 §2c / delta 15 S8-2: at a low bitrate quality the CNN's and SSIM's weights fall
		// towards the floor and the faithful branch's anti-ringing rises (low_bitrate_handling off:
		// every source clean).
		AdaptiveDownscale::Settings adaptiveNow = adaptive;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
		adaptiveNow.float32Picture = frame.fboFloat32 != 0;
#endif
		state.bitrateWeightScale = 1.0;
		// R1-W1-RES: read the temporal-detail products (absent in reset 1: nothing changes below; a requested engine with a missing
		// product shows in StatusLines and keeps the classical bitrate-quality weights that follow).
		tdRead = TdProducts::ReadToday(TdProducts::Consumer::AdaptiveScaler);
		if (frame.slotRuns && !frame.lowBitrateOff && (upscaleBlend || frame.ssimBitrateAware))
		{
			double reading = 1.0;
			double quality = host.bitrate(reading) ? reading : 1.0;
			if (frame.lowBitrateOn) quality = (std::min)(quality, 0.4);
			state.bitrateWeightScale = AdaptiveDownscale::BitrateScale(quality, frame.ssimBitrateFloor);
			adaptiveNow.antiring = AdaptiveDownscale::BitrateAntiring(adaptive.antiring, state.bitrateWeightScale,
				frame.ssimBitrateFloor);
			if (!upscaleBlend)
				adaptiveNow.wBase = static_cast<float>(adaptive.wBase * state.bitrateWeightScale);
		}
		// residual_stabilise_grain_guard: the held residual change limited to the coding noise the
		// bitrate reading implies (no reading: no limit).
		adaptiveNow.residualCodingNoiseCodes = 0.0f;
		if (adaptiveNow.residualGrainGuard)
		{
			double quality = 0.0;
			if (host.bitrate(quality))
				adaptiveNow.residualCodingNoiseCodes = static_cast<float>(GrainPreserve::CodingNoiseCodes(quality));
		}
		// FIX-X5-CUT-P4 / C5: the grain term's cut event is the shared one, the skeleton scene product's delivered cut (asked through
		// the skeleton's SceneOf, also with frame_analysis_store off; never re-classified here); the module asks it once per new source frame.
		if (!module.HasCutSource())
			module.SetCutSource(AdaptiveDownscale::SceneCutSource());
		sharpOverride = false;
		branchNote.clear();
		if (upscaleBlend)
		{
			ScalerKernels::Spec sharpSpec, safeSpec;
			ParseBranches(adaptiveNow, sharpSpec, safeSpec, sharpName, safeName, branchNote);
			sharpConfig = ScalerPass::FilterConfig(sharpSpec);
			const double clampedAr = std::isfinite(adaptiveNow.upscaleSharpAntiring)
				? (std::max)(0.0, (std::min)(1.0, adaptiveNow.upscaleSharpAntiring)) : 0.5;
			sharpConfig.antiring = static_cast<float>(clampedAr);
			sharpOverride = true;

			module.SetFrame(adaptiveNow, frame.sourceSequence, FramePeriod(frame, host));
			AdaptiveDownscale::Upscale up;
			up.on = true;
			up.wBase = static_cast<float>(frame.upscaleWBase * state.bitrateWeightScale);
			up.superresAlpha = (frame.upscaleSuperresScale || oneAxis) && superresFound;
			up.nativeHeight = sourceCropH;
			up.nativeWidth = sourceCropW;
			up.oneAxis = oneAxis;
			up.hasSafeFilter = true;
			up.safeFilter = safeSpec;
			// M1#1: upscale motion comes through Acquire(kP3AnalysisField, AcquireForm::Gpu) once per upscale frame
			// when !oneAxis && vectorsRun && !nlsUnknown (never falling back to host.motion().field). Discontinuity
			// verdicts (motion vectors off, NLS active, resync, dropped source frames) and repeated-frame persistence
			// stay intact; unavailability surfaces the Acquire cause visibly in status & Fallback().
			UpscaleMotionRead um;
			if (!oneAxis && frame.vectorsRun && !nlsUnknown)
				um = ReadUpscaleMotion(frame, host);
			const bool motionLive = um.motion.live && um.motion.field && um.motion.frameTrust;
			if (!(haveMotionSequence && frame.sourceSequence == motionSequenceSeen))
			{
				const char* why = MotionDiscontinuity(frame.vectorsRun, nlsUnknown, motionLive,
					haveMotionSequence, motionSequenceSeen, frame.sourceSequence);
				if (why != nullptr)
					upscaleMotionCause = (!motionLive && !um.cause.empty() && std::string(why) == "no live estimate")
						? um.cause : std::string(why);
				else
					upscaleMotionCause.clear();
				haveMotionSequence = true;
				motionSequenceSeen = frame.sourceSequence;
			}
			up.vectorsInvalid = !upscaleMotionCause.empty();
			grainTerm = ReadGrain(frame, host, module, nlsMap);
			if (oneAxis != oneAxisLogged)
			{
				oneAxisLogged = oneAxis;
				DebugLog::Log("Adaptive upscale: %s", oneAxis ?
					"faithful only (one-axis upscale; CNN doubler skipped)" : "both axes (hybrid: sharp + alias-safe blend)");
			}
			module.SetUpscale(up);
			vectorUser = frame.vectorsRun;   // batch B Q1: the hybrid upscaler reads the motion (residual hold, grain map, motion-adapted blend)
			// Switch-over: the upscale form's grain term is kP10gGrainLevel (ReadGrain), so no private grain map here; the
			// estimate is still wanted for the residual hold and the motion-adapted blend.
			module.ClearGrainField();
			const int sharpRadius = sharpSpec.kind == ScalerKernels::Kind::Lanczos ? (std::max)(2, sharpSpec.radius) : 2;
			SetResidualMotion(module, frame, host, um.motion, um.pin, nlsMap, nlsUnknown, sharpRadius);
			state.grainMapWanted = (AdaptiveDownscale::MotionSanitizeUnit(adaptive.motionStrength) > 0.0f) && module.Active() && frame.vectorsRun;
			hooks.insert(hooks.begin(), module.Measure());
			// The blend before SSimSuperRes (both POST_KERNEL): SuperRes refines the blended picture
			// with its strength scaled by the grain term.
			const auto superres = std::find(hooks.begin(), hooks.end(), superresHook);
			if (superresHook && superres != hooks.end())
				hooks.insert(superres, module.Blend());
			else
				hooks.push_back(module.Blend());
			const int ratio = module.LastUpscaleRatio();
			if (ratio != upscaleRatioLogged)
			{
				upscaleRatioLogged = ratio;
				DebugLog::Log("Adaptive upscale: %s", ratio == 2 ? "faithful branch from the doubler's output at source resolution" :
					ratio == 1 ? "faithful branch from the source picture" : "not applied on the last frame (prescale ratio not 1 or 2)");
			}
		}
		else if (downscaleOn)
		{
			module.SetUpscale(AdaptiveDownscale::Upscale());
			if (host.ssimInChain())
			{
				module.SetFrame(adaptiveNow, frame.sourceSequence,   // GEM-W1B V3 MUST-3: float32Picture + coding-noise guard survive ssim_bitrate_aware off
					FramePeriod(frame, host));
				// SSIM's `//!WHEN NATIVE_CROPPED.h POSTKERNEL.h >`: the source crop against the
				// destination, not the (prescaled) PRE_KERNEL picture (audit stage8-rs232 item 3).
				// Audit 2026-10-16: the shader now runs when either axis shrinks (a width-only
				// downscale ran pass 2 without L2); the blend follows.
				{
					const float sourceCropW = std::fabs(frame.sourceCrop.x1 - frame.sourceCrop.x0) * static_cast<float>(frame.rebaseFactorX);
					module.SetSourceDownscales(sourceCropH > std::fabs(frame.targetCrop.y1 - frame.targetCrop.y0) + 0.5f ||
						sourceCropW > std::fabs(frame.targetCrop.x1 - frame.targetCrop.x0) + 0.5f);
				}
				// 8-3: the matcher's field for this source frame, when it ran for it (A->B, estimated
				// at upload); the map follows NLS's own map (bundled NLS / NLS+ only; otherwise the
				// scalar).
				vectorUser = frame.vectorsRun;   // batch B Q1: the hybrid downscaler reads the motion (residual hold, grain map, motion-adapted blend)
				module.ClearGrainField();
				grainTerm = ReadGrain(frame, host, module, nlsMap);
				const MotionSource m = host.motion ? host.motion() : MotionSource();
				SetResidualMotion(module, frame, host, m, std::shared_ptr<const void>(), nlsMap, nlsUnknown);
				if (adaptive.grainMap && m.live && m.grainError)
				{
					AdaptiveDownscale::GrainField field;
					field.error = m.grainError;
					field.field = m.field;
					field.frameTrust = m.frameTrust;
					field.minTrustedShare = m.minTrustedShare;
					field.fieldBlockPx = m.fieldBlockPx > 0 ? m.fieldBlockPx : 16;
					field.scaleToSourcePx = (m.fieldScaleToSourcePx > 0.0f && std::isfinite(m.fieldScaleToSourcePx)) ? m.fieldScaleToSourcePx : 1.0f;
					field.sourceCrop = frame.sourceCrop;
					bool known = true;
					if (frame.nlsSubmitted)
					{
						field.nls = nlsMap;
						known = field.nls.valid;
					}
					if (known)
						module.SetGrainField(field);
					else if (!mapNlsLogged)
					{
						mapNlsLogged = true;
						DebugLog::Log("Adaptive downscale: grain map not used with NLS shader '%s' (its map is not known); per-frame grain",
							frame.nlsFile);
					}
				}
				// The next source frame's estimate runs for the map when the blend acts on this
				// picture (a downscale; Active() is the last measured frame's).
				// The motion-adapted blend needs this frame's vectors as much as the map does.
				state.grainMapWanted = (adaptive.grainMap || AdaptiveDownscale::MotionSanitizeUnit(adaptive.motionStrength) > 0.0f) && module.Active() && frame.vectorsRun;
				hooks.insert(hooks.begin(), module.Measure());
				hooks.push_back(module.Blend());
				state.noSsimLogged = false;
			}
			else
			{
				module.ClearGrainLevel();
				grainTerm = TermSource();
				ssimMissing = true;
				if (!state.noSsimLogged)
				{
					state.grainMapWanted = false;
					state.noSsimLogged = true;
					DebugLog::Log("Adaptive downscale: on, but the SSimDownscaler shader is not in the chain; not used");
				}
			}
			if (statsTick == 0 || GetTickCount64() - statsTick >= 1000)
			{
				statsTick = GetTickCount64();
				if (host.publishStatus)
					host.publishStatus();
			}
		}
		if (!downscaleOn && !upscaleBlend)
			state.grainMapWanted = false;
		// The stage's own status lines are republished when they change (the 8b form, the
		// motion-adapted state), not only on the downscale's once-a-second tick.
		std::string status;
		for (const std::string& line : StatusLines())
			status += line + "\n";
		if (status != statusPublished)
		{
			statusPublished = status;
			if (host.publishStatus)
				host.publishStatus();
		}
	}

	std::vector<std::string> Stage::StatusLines() const
	{
		std::vector<std::string> lines;
		// The module's readouts are the last measured frame's (audit: never claim a blend that did not run).
		if (upscaleThisFrame)
		{
			if (!module.Active() || module.LastUpscaleRatio() == 0)
				lines.push_back(oneAxisThisFrame && droppedPrescalers > 0 ?
					"Adaptive upscale: not applied on the last frame (no picture yet or prescale ratio not 1 or 2; CNN doubler skipped: one-axis)" :
					"Adaptive upscale: not applied on the last frame (no picture yet or prescale ratio not 1 or 2)");
			else
				lines.push_back(oneAxisThisFrame ?
					(droppedPrescalers > 0 ? "Adaptive upscale: faithful only (one-axis upscale; CNN doubler skipped)" :
						"Adaptive upscale: faithful only (one-axis upscale)") :
					module.LastUpscaleRatio() == 2 ?
					"Adaptive upscale: hybrid (sharp = CNN prescaler + main scaler: the CNN evaluation arm; alias-safe = ScalerPass)" :
					"Adaptive upscale: hybrid (sharp = main scaler, alias-safe = ScalerPass)");
			// CF-2 switch-over: kP10gGrainLevel not read or refused on linear/HDR domain: the grain floor (alias-safe lean), with cause.
			if (!oneAxisThisFrame && !grainTerm.published)
				lines.push_back("Adaptive upscale grain: no grain level (alias-safe weight; " + grainTerm.cause + ")");
			else if (!oneAxisThisFrame && module.PublishedGrainDomainRefused())
				lines.push_back("Adaptive upscale grain: kP10gGrainLevel refused (alias-safe weight; measure domain is linear / HDR)");
			// N1.4: no / invalid vectors with adaptive_motion > 0: the motion floor, with the cause (one-axis: faithful only already).
			if (motionAdaptiveOn && !oneAxisThisFrame && !upscaleMotionCause.empty())
				lines.push_back("Adaptive upscale motion: no vectors (alias-safe weight) (" + upscaleMotionCause + ")");
			// FIX1 (gate M1): the module's own floor (no usable factor map) while the stage found the vectors usable.
			else if (motionAdaptiveOn && !oneAxisThisFrame && module.MotionFloorUsed())
				lines.push_back("Adaptive upscale motion: no vectors (alias-safe weight) (" + module.MotionFloorCauseText() + ")");
		}
		if (motionAdaptiveOn)
		{
			const int pct = static_cast<int>(std::lround(AdaptiveDownscale::MotionSanitizeUnit(motionStrengthActive) * 100.0f));
			const std::string strengthText = std::to_string(pct / 100) + "." +
				(pct % 100 < 10 ? "0" : "") + std::to_string(pct % 100);
			const AdaptiveDownscale::MotionState m = module.LastMotionState();
			lines.push_back(upscaleThisFrame && module.MotionFloorUsed() ?
				"Motion-adapted blend: strength " + strengthText + " (no vectors on this frame; upscale: alias-safe lean)" :
				m == AdaptiveDownscale::MotionState::Used ?
				"Motion-adapted blend: strength " + strengthText + " (vectors; untracked or fast motion uses the faithful scaler)" :
				m == AdaptiveDownscale::MotionState::NoVectors ?
				"Motion-adapted blend: strength " + strengthText + " (no vectors on this frame; plain blend)" :
				"Motion-adapted blend: idle (strength " + strengthText + "; the blend did not run on the last frame)");
		}
		// FIX-X5-CUT-P4 / C5: never a silent downgrade. No scene group for this frame: no cut verdict this frame.
		if (!module.CutAvailable())
			lines.push_back("Adaptive downscale: no cut verdict this frame (" + module.CutCause() + ")");
		// GEM-W1B V3 MUST-6: fbo_float32 asked, the GPU gave 16-bit float for the faithful picture: shown, never silent.
		// Gated on `requested`: the flag is reset only when the module measures again, so a switch to off must not leave it on screen.
		if (requested && module.HalfFloatPictureFallback())
			lines.push_back("Adaptive scaler: 16-bit float picture (32-bit float not available)");
		// The APL (diagnostic mean luma) was not read from the P4 record: shown, not a cut fault.
		if (!module.AplCause().empty())
			lines.push_back("Adaptive downscale: APL not read (" + module.AplCause() + ")");
		// CB-18 S3 (plan line 69): the measure's edge map not served by the memo (unavailable: the measure did not run; or
		// computed in the module without a skeleton memo). The last measured frame's, while the blend is asked for.
		if (requested && !module.EdgeMapStatus().empty())
			lines.push_back(module.EdgeMapStatus());
		// G9 (no silent fallbacks): report kP10gGrainLevel availability / domain refusal visibly on downscale too.
		if (!upscaleThisFrame && requested && !ssimMissing)
		{
			if (!grainTerm.published)
				lines.push_back("Adaptive downscale grain: no grain level (alias-safe weight; " + grainTerm.cause + ")");
			else if (module.PublishedGrainDomainRefused())
				lines.push_back("Adaptive downscale grain: kP10gGrainLevel refused (alias-safe weight; measure domain is linear / HDR)");
			else if (module.Active())
				lines.push_back("Adaptive downscale grain: from kP10gGrainLevel");
		}
		const std::string td = TdProducts::StatusLine(TdProducts::Consumer::AdaptiveScaler, tdRead);
		if (!td.empty())
			lines.push_back(td);
		return lines;
	}

	void Stage::ApplyLight(pl_render_params& params, const Light& light)
	{
		// Stage 8-1: a downscaling frame in gamma light when chosen (the de-judder extras reuse
		// these parameters).
		const bool downscaleGamma = light.slotRuns && light.downscaleGamma;   // slot off: linear (libplacebo's)
		// GEM-W1B V3 MUST-1: the size libplacebo will sample is the crop x the re-base factor
		// (as Register measures it), so a re-based frame that upscales is not taken as a downscale.
		pl_rect2df sampled = light.sourceCrop;
		{
			const float fx = static_cast<float>(light.rebaseFactorX), fy = static_cast<float>(light.rebaseFactor);
			sampled.x1 = sampled.x0 + (light.sourceCrop.x1 - light.sourceCrop.x0) * fx;
			sampled.y1 = sampled.y0 + (light.sourceCrop.y1 - light.sourceCrop.y0) * fy;
		}
		const bool gamma = downscaleGamma && DownscaleLight::Downscales(sampled, light.targetCrop);
		if (gamma)
			params.disable_linear_scaling = true;
		// G12: VP-V pathway default downscaler is Lanczos when scaling.output runs, downscaler=auto,
		// and quality!=fast (Original pathway or slot-off leaves upstream hermite untouched).
		if (light.slotRuns && light.vpvDefaultDownscaler)
			params.downscaler = &pl_filter_lanczos;
		// SC-06 / PROD-BUG-3: honor upscale_sharp and upscale_sharp_antiring on the sharp branch when
		// adaptive_upscale owns the upscale (upscale_route == off). Keep antiring per-filter on sharpConfig
		// (sampling.h: filter.antiring overrides global antiringing_strength) so it never leaks onto chroma plane_upscaler.
		if (upscaleThisFrame && light.slotRuns && sharpOverride)
			params.upscaler = &sharpConfig;
		// 8b: both branches in one light domain: linear (no sigmoid) or gamma.
		if (upscaleThisFrame && light.slotRuns)
		{
			if (light.upscaleGamma)
				params.disable_linear_scaling = true;
			else
				params.sigmoid_params = nullptr;
		}
		const int logged = downscaleGamma ? (gamma ? 2 : 1) : 0;
		if (logged != lightLogged)
		{
			lightLogged = logged;
			DebugLog::Log("Downscale light: %s", logged == 2 ? "gamma (downscaling frame)" :
				logged == 1 ? "gamma chosen; linear on this frame (not downscaling)" : "linear");
		}
	}

	FallbackCatalog::Decision Stage::Fallback() const
	{
		// CF-2 B1 / FIX1: the upscale form's own entry (the alias-safe ScalerPass failed: the main scaler alone; no vectors,
		// by the stage's verdict or the module's own floor: the floor; no cut verdict; no grain level: the grain floor).
		if (upscaleThisFrame)
		{
			UpscaleFallbackInputs in;
			in.requested = requested;
			in.failureHeld = failureHeld;
			in.scalerError = module.ScalerError();
			in.motionAdaptiveOn = motionAdaptiveOn;
			in.oneAxis = oneAxisThisFrame;
			in.stageMotionCause = upscaleMotionCause;
			in.moduleFloorUsed = module.MotionFloorUsed();
			in.moduleFloorCause = module.MotionFloorCauseText();
			in.cutAvailable = module.CutAvailable();
			in.cutCause = in.cutAvailable ? std::string() : module.CutCause();
			in.grainCause = oneAxisThisFrame ? std::string() :
				(!grainTerm.published ? grainTerm.cause :
				(module.PublishedGrainDomainRefused() ? std::string("measure domain is linear / HDR") : std::string()));
			in.edgeMapStatus = module.EdgeMapStatus();
			const FallbackCatalog::Decision up = UpscaleScalingFallback(in);
			if (!up.engaged && requested && !branchNote.empty())
				return FallbackCatalog::Engaged("output scaling", "adaptive upscale: " + branchNote);
			if (!up.engaged && requested && module.HalfFloatPictureFallback())
				return FallbackCatalog::Engaged("output scaling", "adaptive scaler: 16-bit float picture (32-bit float not available)");
			return up;
		}
		const FallbackCatalog::Decision base = FallbackCatalog::OutputScaling(requested, failureHeld ? 1u : 0u, ssimMissing);
		// FIX-X5-CUT-P4 / C5: no scene group (the skeleton's scene product) for this frame: no cut verdict this frame (also on StatusLines()).
		if (!base.engaged && requested && !module.CutAvailable())
			return FallbackCatalog::Engaged("output scaling: missing input",
				"adaptive downscale: no cut verdict this frame (" + module.CutCause() + ")");
		// GEM-W1B V3 MUST-6 (audit-W1B SHOULD-1): the 32 -> 16-bit float picture fallback reaches Config status and the
		// problem report too, not only StatusLines().
		if (!base.engaged && requested && module.HalfFloatPictureFallback())
			return FallbackCatalog::Engaged("output scaling", "adaptive scaler: 16-bit float picture (32-bit float not available)");
		// G9: report missing / linear-HDR-refused kP10gGrainLevel visibly on downscale (matching UpscaleScalingFallback).
		if (!base.engaged && requested && !ssimMissing)
		{
			const std::string downscaleGrainCause = !grainTerm.published ? grainTerm.cause :
				(module.PublishedGrainDomainRefused() ? std::string("measure domain is linear / HDR") : std::string());
			if (!downscaleGrainCause.empty())
				return FallbackCatalog::Engaged("output scaling: missing input",
					"adaptive downscale: no grain level, alias-safe grain weight (" + downscaleGrainCause + ")");
		}
		return base;
	}
}
