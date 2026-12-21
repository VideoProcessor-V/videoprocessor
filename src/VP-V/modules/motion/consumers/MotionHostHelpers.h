// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Renderer-host motion, de-judder, resync, and sigma-delta vector-source helpers moved out of
// LibplaceboVideoRenderer.cpp::Impl and DitherVectorSourceHost.inl into a compiled VP-V unit.

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysisHost.h>
#include <VP-V/modules/motion/consumers/DejudderAhead.h>
#include <VP-V/modules/motion/consumers/DejudderCameraBindings.h>
#include <VP-V/modules/motion/consumers/DejudderExtrasPresent.h>
#include <VP-V/modules/motion/consumers/InterpolationPolicy.h>
#include <VP-V/modules/motion/consumers/IntentMotionState.h>
#include <VP-V/modules/motion/consumers/RenderedWarp.h>
#include <VP-V/modules/motion/estimation/MotionValidity.h>
#include <VP-V/modules/motion/estimation/VectorDemand.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/renderer.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>

namespace FastObjects { struct FastObjectTrackSet; }

namespace Vpv
{
	namespace MotionHost
	{
		bool MotionVectorsRun(const PipelineSlots::Registry& pipelineSlots);

		bool DitherVectorsSupported(const PipelineSlots::Registry& pipelineSlots);

		struct VectorDemandHost
		{
			const VpvRenderer::Fields& activeSettings;
			const PipelineSlots::Registry& pipelineSlots;
			bool lowLatency = false;
			int queueAheadCapacity = 0;
			bool smoothMotionEngine = false;
			bool temporalActive = false;
			bool temporalMixing = false;
			bool sigmaDeltaRanLast = false;
			bool ditherVectorsSupported = false;
			bool adaptiveGrainMapWanted = false;
			bool entranceOnce = false;
			bool motionIntentActive = false;
			bool temporalDetailActive = false;   // FP4: temporal_detail shadow / on (TdHostConnection::WantsVectors); false = Input identical to before
			VpSkeleton::Admission::LatencyMode latencyMode = VpSkeleton::Admission::LatencyMode::Standard;
		};

		VectorDemand::Input BuildVectorDemandInput(const VectorDemandHost& h, bool interlaced);

		bool SameGeometry(const DejudderRendered::Geometry& a, const DejudderRendered::Geometry& b);

		float AdaptiveFallbackFramePeriod(double customHookRefreshHz);

		::Dejudder::Settings RenderedWarpSettings(const ::Dejudder::MotionWarp& dejudder, int outputHeight);

		double SourceRateHz(double pulldownFilmHz, double displayModeRefreshHz);

		void RequestMotionInvalidate(MotionValidity::State& motionValidity,
			VpFrameAnalysis::Host& frameAnalysis, MotionValidity::Cause cause);

		void ApplyResyncLibplaceboFlush(VpResync::Shadow& resync, VpResync::Drive& resyncDrive,
			pl_renderer renderer, bool originalPathway, unsigned long long& flushCount,
			uint64_t sourceSequence, const std::function<void()>& clearTemporal);

		struct MotionInvalidateHost
		{
			bool originalPathway = false;
			VpResync::Shadow& resync;
			VpMotion::VectorEngine& vectorEngine;
			std::unique_ptr<::Dejudder::MotionWarp>& dejudder;
			::Dejudder::AheadSchedule& dejudderAhead;
			Dejudder::ExtrasState& dejudderExtras;
			uint64_t& dejudderEstimatedSequence;
			uint64_t& dejudderEstimatedEpoch;
			uint64_t& dejudderLiveFieldFrom;
			bool& motionEngineWarmPending;
			AdaptiveDownscale::Module& adaptiveDownscale;
			VpDebander::Module& debander;
			DetailPulse::Module& detailPulse;
			TextureRestore::Module& textureRestore;
			std::function<void()> endSnapshotLease;
			std::function<void()> releaseDejudder;
			std::function<void()> clearAheadPayload;
		};

		void ApplyMotionInvalidate(MotionInvalidateHost& h);

		struct DitherVectorsHost
		{
			const void* host = nullptr;
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			const VpvRenderer::Fields& activeSettings;
			const PipelineSlots::Registry& pipelineSlots;
			CustomHookChain::Chain& customHooks;
			const VectorDemand::Decision& vectorDemand;
			VpMotion::VectorEngine& vectorEngine;
			MotionValidity::State& motionValidity;
			Dejudder::ExtrasState& dejudderExtras;
			std::unique_ptr<::Dejudder::MotionWarp>& dejudder;
			uint64_t dejudderEstimatedEpoch = 0;
			bool interpolating = false;
			bool vpTimelineActive = false;
			std::function<bool(uint64_t)> liveFieldFor;
			std::function<void(const FallbackCatalog::Decision&)> syncFallback;
		};

		void BuildSigmaDeltaVectorsWithoutExtras(DitherVectorsHost& h, uint64_t sourceSequence, uint64_t nextSourceSequence);

		void PrepareDejudderCamera(VpMotion::DejudderCameraState& bindings, const void* host, uint64_t sourceSequence, float phaseT);
		void SyncDejudderCameraSettings(VpMotion::DejudderCameraState& bindings, const void* host, bool originalPathway);
		void ResetCameraBlend(const void* host);
		bool CameraUseDejudderEnabled(const void* host);
		void AcquireCameraHomographyAndLabels(const void* host, VpSkeleton::SkeletonMemo* memo, uint64_t pairFrom, uint64_t pairTo, int estW, int estH, float homographyOut[9], bool& hasHomography, VpSkeleton::AcquireResult& labelsPinOut, pl_tex& labelsOut, float phase = 1.0f, float* cameraWeightOut = nullptr, CameraModel::Params* activeParamsOut = nullptr, CameraModel::Rect* pictureOut = nullptr);
		// D3 #7: evaluates a validated camera model at phase `phase` via CameraPhase::AtPhase into a full-rate equivalent
		// pixel-domain 3x3 homography (so phase * (H(sp) - sp) == AtPhase(p, pic, phase).Displacement(sp - centre)).
		bool EvaluateCameraHomographyAtPhase(const CameraModel::Params& params, const CameraModel::Rect& picture, float phase, float homographyOut[9]);
		bool RunFrameInterpolationWithMemo(Interpolator::FrameInterpolator& frameInterpolator, const ::Dejudder::Planes& a, const ::Dejudder::Planes& b, const Interpolator::Motion& motion, float t, InterpolationPolicy::Fallback fallbackMode, ::Dejudder::Planes& out, VpSkeleton::SkeletonMemo* memo, uint64_t seqA, uint64_t seqB, const std::function<void(const FallbackCatalog::Decision&)>& syncFallback);

		void AppendDejudderStatusExtras(std::string& text, bool pulldown, uint32_t pulldownCadence, double pulldownFilmHz,
			unsigned long long pulldownSkipped, bool occlusionMask, uint64_t maskUsedTick, uint64_t now,
			const std::string& maskState, const VpMotion::DejudderCameraState& cameraBindings);

		struct DejudderStatusHost
		{
			const VpvRenderer::Fields& activeSettings;
			const Dejudder::ExtrasState& dejudderExtras;
			const ::Dejudder::AheadSchedule& dejudderAhead;
			const VpMotion::VectorEngine& vectorEngine;
			const VectorDemand::Decision& vectorDemand;
			const VpMotion::DejudderCameraState& cameraBindings;
			DejudderPolicy::Reason dejudderReason = DejudderPolicy::Reason::Off;
			InterpolationPolicy::Reason interpReason = InterpolationPolicy::Reason::Off;
			double interpRatio = 0.0;
			bool interpolating = false, vpTimelineActive = false, dejudderExtrasAllowed = false;
			bool renderAheadActive = false, motionVectorsRun = false;
			unsigned long long vpPhasePictures = 0, vpHeldPictures = 0, vpSkippedFrames = 0, vpGapPairs = 0, vpTimelineRestarts = 0;
			unsigned long long raFrames = 0, raLate = 0, raDropped = 0;
			double raLead = 0.0;
			int raGateLevel = 0;
			uint32_t pulldownCadence = 0;
			double pulldownFilmHz = 0.0;
			unsigned long long pulldownSkipped = 0;
			uint64_t maskUsedTick = 0, now = 0;
			const std::string& maskState;
			const std::string& motionSourceLogged;
		};
		std::string FormatDejudderStatus(const DejudderStatusHost& h);

		// Computes the native source-luma crop origin offset (in native source pixels) when comparing a source frame's
		// crop against a processed/rebased plane's crop. Full-plane rescaling (SourceRebase / Route4k) scales both the
		// plane and its crop proportionally, so inverse-scaling drawnCrop0 by (drawnW/srcW, drawnH/srcH) yields 0.0f
		// (with a 0.5 px deadband absorbing odd-dimension Scaled() rounding), while true plane trimming preserves the
		// native source crop origin.
		inline void ProcessedPlaneCropOriginInSourcePx(
			const pl_rect2df& srcCrop, int srcLumaW, int srcLumaH,
			const pl_rect2df& drawnCrop, int drawnLumaW, int drawnLumaH,
			float& outCropOriginX, float& outCropOriginY)
		{
			const float srcX0 = (std::min)(srcCrop.x0, srcCrop.x1);
			const float srcY0 = (std::min)(srcCrop.y0, srcCrop.y1);
			const float drwX0 = (std::min)(drawnCrop.x0, drawnCrop.x1);
			const float drwY0 = (std::min)(drawnCrop.y0, drawnCrop.y1);
			const double sx = (srcLumaW > 0 && drawnLumaW > 0) ? (static_cast<double>(drawnLumaW) / static_cast<double>(srcLumaW)) : 1.0;
			const double sy = (srcLumaH > 0 && drawnLumaH > 0) ? (static_cast<double>(drawnLumaH) / static_cast<double>(srcLumaH)) : 1.0;
			const float drwX0InSrc = (sx > 1e-6) ? static_cast<float>(static_cast<double>(drwX0) / sx) : drwX0;
			const float drwY0InSrc = (sy > 1e-6) ? static_cast<float>(static_cast<double>(drwY0) / sy) : drwY0;
			const float dx = srcX0 - drwX0InSrc;
			const float dy = srcY0 - drwY0InSrc;
			outCropOriginX = (std::isfinite(dx) && dx > 0.5f) ? dx : 0.0f;
			outCropOriginY = (std::isfinite(dy) && dy > 0.5f) ? dy : 0.0f;
		}

		// Wave B: populate measured-valid fast-object warp/disocclusion regions onto Interpolator::Motion.
		// Strictly honours FastObjects::IsMeasuredValid and exact frameIndex match (when expectedFrameIndex != 0).
		void PopulateInterpolatorFastObjects(const FastObjects::FastObjectTrackSet* tracks, float phaseT, Interpolator::Motion& motion,
			uint64_t expectedFrameIndex = 0, float cropOriginX = 0.0f, float cropOriginY = 0.0f);

		// POD1-H1: compiled helper for Stage B RunVpPhaseInterpolation wiring live SkeletonMemo + kBandMemo fallback status + camera P7/P8/P9.
		bool RunVpPhaseInterpolationHost(const void* host, std::unique_ptr<Interpolator::FrameInterpolator>& frameInterpolator,
			pl_log log, pl_gpu gpu, const VpvRenderer::Fields& activeSettings,
			const ::Dejudder::Planes& a, const ::Dejudder::Planes& b, const Interpolator::Motion& motion,
			float t, ::Dejudder::Planes& out, VpMotion::VectorEngine& vectorEngine,
			Dejudder::ExtrasState& dejudderExtras, uint64_t nowTickMs,
			const std::function<void(const FallbackCatalog::Decision&)>& syncFallback,
			const FastObjects::FastObjectTrackSet* fastObjects = nullptr);
		bool RunEntranceOncePhaseInterpolationHost(const void* host, std::unique_ptr<Interpolator::FrameInterpolator>& frameInterpolator,
			pl_log log, pl_gpu gpu, const VpvRenderer::Fields& activeSettings,
			const ::Dejudder::Planes& a, const ::Dejudder::Planes& b, const Interpolator::Motion& motion,
			float t, ::Dejudder::Planes& out, int estW, int estH, VpMotion::VectorEngine& vectorEngine,
			uint64_t seqA, uint64_t seqB,
			const FastObjects::FastObjectTrackSet* fastObjects = nullptr,
			float cropOriginX = 0.0f, float cropOriginY = 0.0f);
		void SyncEstimatorFallbacks(const ::Dejudder::MotionWarp& dejudder,
			const std::function<void(const FallbackCatalog::Decision&)>& syncFallback);
		void LogDebugPhaseAb(pl_gpu gpu, pl_dispatch dispatch, pl_tex aLuma, pl_tex bLuma, pl_tex motionField,
			uint64_t sourceSequence, uint64_t nextSourceSequence, double vpOutputPhase, bool vectors);
	}
}
