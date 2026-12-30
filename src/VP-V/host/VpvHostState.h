// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// =========================================================================
// VpvHostState.h — Per-Renderer & Per-Impl Sidecar State Declarations
// =========================================================================
// Purpose:
//   Declares VpvHostAccess::ImplState, VpvHostAccess::RendererState,
//   VpvHostAccess::ImplFn, and the VpvHostStore / VpvHostBridgeStore APIs
//   with ZERO VP-V members or methods inside Bill's LibplaceboVideoRenderer
//   or Impl. Both ImplState and RendererState are nested classes of friend
//   struct VpvHostAccess (C++14 [class.access.nest]) and therefore inherit
//   full private access to Bill's LibplaceboVideoRenderer while reaching
//   Impl through Vpv::HostBridge.
//
// Ownership & Lifetime:
//   - All process-wide maps, mutexes, static hook tables, and thread_local
//     staging live strictly out-of-line in src/VP-V/host/VpvHostStore.cpp
//     (zero header-inline static storage -> zero multi-TU split-brain).
//   - Member declaration order inside ImplState and RendererState encodes
//     strict reverse-order destructor invariants (e.g. dynamicDrive before
//     outputColour; captureBinding before vpv; m_ingressBinding last). Do NOT
//     reorder members without auditing every destructor dependency.
//
// Thread-Affinity Contract:
//   - ImplState members: primarily Render thread (renderMutex held), with
//     explicit mutexes / atomics guarding cross-thread status & settings.
//   - RendererState members: Capture, File, Conversion, Render, and UI/ABI
//     threads coordinated by m_queueMutex, m_stateMutex, m_ruleContextMutex,
//     m_queueHoldMutex, and m_pendingHdr10PlusMutex.
//   - VpvHostStore: cross-thread mutex-guarded via StoreMutex() (leaf lock;
//     never held across ImplState / RendererState destruction).
//
// TU Membership:
//   - Included ONLY by renderer-DLL host TUs (VpvHostImpl.cpp,
//     VpvHostStore.cpp, LvrHostTeardown.cpp, and future LvrHost*.cpp slices)
//     registered in src/VP-V/build/VpvRendererCommon.items.props.
//   - NEVER included by Bill's LibplaceboVideoRenderer.cpp and NEVER compiled
//     into VideoProcessor-Lib.lib.
// =========================================================================

#include <VP-V/host/VpvHostBridge.h>
#include <VP-V/abi/VpvInterfaces.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/core/DelayBudgetLadder.h>
#include <VP-V/core/EntranceEpoch.h>
#include <VP-V/core/EntranceStages.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/OutputHookOrder.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/core/SlotSwitchSettings.h>
#include <VP-V/core/StatusText.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/hub/HostState.h>
#include <VP-V/core/lib/BlackIntent.h>
#include <VP-V/core/lib/ContentIntentObserver.h>
#include <VP-V/core/lib/DisplayIntent.h>
#include <VP-V/core/lib/DisplayProfile.h>
#include <VP-V/core/lib/DolbyVisionTunnelPresentation.h>
#include <VP-V/core/lib/GeneralRateLog.h>
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <VP-V/core/lib/RetiredChoiceNotice.h>
#include <VP-V/core/lib/IntentInterpreterObserver.h>
#include <VP-V/core/lib/IntentInterpreterSupport.h>
#include <VP-V/core/lib/MappingPolicy.h>
#include <VP-V/core/lib/QueuedFrameStatistics.h>
#include <VP-V/core/lib/RefreshKey.h>
#include <VP-V/core/lib/SceneDescriptor.h>
#include <VP-V/core/vprenderer/CaptureTimestampGap.h>
#include <VP-V/core/vprenderer/DisplayRateHold.h>
#include <VP-V/core/vprenderer/EarlyUploadPolicy.h>
#include <VP-V/core/vprenderer/EdgeBlanking.h>
#include <VP-V/core/vprenderer/FeatureTextureIdle.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/core/vprenderer/FileFrameClock.h>
#include <VP-V/core/vprenderer/FileFrameSlotGate.h>
#include <VP-V/core/vprenderer/GpuSpanTimers.h>
#include <VP-V/core/vprenderer/GrainPreserve.h>
#include <VP-V/core/vprenderer/PassTimerHook.h>
#include <VP-V/core/vprenderer/QueueLookaheadWalk.h>
#include <VP-V/core/vprenderer/QueueFlightState.h>
#include <VP-V/core/vprenderer/QueueTimingPolicy.h>
#include <VP-V/core/vprenderer/StartupCropHold.h>
#include <VP-V/host/RendererExtension.h>
#include <VP-V/host/RendererSettingsExtension.h>
#include <VP-V/modules/colour/display_mapping/AmbientAdaptation.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <VP-V/modules/colour/extended_range/ExtendedRangeStage.h>
#include <VP-V/modules/colour/sdr_tone_shape/SdrToneShape.h>
#include <VP-V/modules/control/config/TargetShaderPolicy.h>
#include <VP-V/modules/control/config/VpvProfilePolicy.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/repair/deband/DebandYield.h>
#include <VP-V/modules/control/diagnostics/DiagnosticOverrides.h>
#include <VP-V/modules/control/diagnostics/DiagnosticsAdapter.h>
#include <VP-V/modules/control/skeleton/RendererHostHelpers.h>
#include <VP-V/modules/control/skeleton/ShaderSelectionRecord.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveFrame.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveHost.h>
#include <VP-V/modules/drive/led_compensation/LedIntentMethods.h>
#include <VP-V/modules/drive/led_compensation/LedSdrLiftMethods.h>
#include <VP-V/modules/input/capture/CTwoPlane420VideoFrameFormatter.h>
#include <VP-V/modules/input/capture/CaptureHost.h>
#include <VP-V/modules/input/capture/CapturePayload.h>
#include <VP-V/modules/input/capture/EarlyUpload.h>
#include <VP-V/modules/input/capture/EarlyUploadHandoff.h>
#include <VP-V/modules/input/capture/GpuCaptureUnpack.h>
#include <VP-V/modules/input/capture/GpuRgbUnpack.h>
#include <video_frame_formatter/CDeckLinkRGBToP010VideoFrameFormatter.h>
#include <VP-V/modules/input/capture/UploadReuse.h>
#include <VP-V/modules/input/queue_timing/VpQueueRules.h>
#include <VP-V/modules/input/queue_timing/IngressPolicy.h>
#include <VP-V/modules/input/queue_timing/IngressState.h>
#include <VP-V/modules/input/queue_timing/PulldownDetector.h>
#include <VP-V/modules/input/queue_timing/QueueLookahead.h>
#include <VP-V/modules/input/queue_timing/TimedFileState.h>
#include <VP-V/modules/input/queue_timing/VpFixedBudgetPolicy.h>
#include <VP-V/modules/input/signal/DvCompareCaptureSink.h>
#include <VP-V/modules/input/signal/DvGpuUnpackSession.h>
#include <VP-V/modules/input/signal/ResyncCallSites.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceAheadWalk.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysisHost.h>
#include <VP-V/modules/motion/consumers/DejudderAhead.h>
#include <VP-V/modules/motion/consumers/DejudderCacheStage.h>
#include <VP-V/modules/motion/consumers/DejudderEstimateCall.h>
#include <VP-V/modules/motion/consumers/DejudderExtension.h>
#include <VP-V/modules/motion/consumers/DejudderExtrasPresent.h>
#include <VP-V/modules/motion/consumers/DejudderHistory.h>
#include <VP-V/modules/motion/consumers/DejudderPolicy.h>
#include <VP-V/modules/motion/consumers/DejudderViews.h>
#include <VP-V/modules/motion/consumers/FrameInterpolator.h>
#include <VP-V/modules/motion/consumers/IntentMotionMethods.h>
#include <VP-V/modules/motion/consumers/InterpolationPolicy.h>
#include <VP-V/modules/motion/consumers/InterpolationTimeline.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/consumers/OcclusionMaskHook.h>
#include <VP-V/modules/motion/consumers/RenderedWarp.h>
#include <VP-V/modules/motion/consumers/TemporalHistoryPolicy.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/MotionAheadWalk.h>
#include <VP-V/modules/motion/estimation/MotionEngineIdle.h>
#include <VP-V/modules/motion/estimation/MotionSegment.h>
#include <VP-V/modules/motion/estimation/MotionValidity.h>
#include <VP-V/modules/motion/estimation/VectorEngineHost.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectHostConnection.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutHost.h>
#include <VP-V/modules/output/calibration_lut/pattern_lib/CalibrationPattern.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>
#include <VP-V/modules/output/dither/DitherSlot.h>
#include <VP-V/modules/output/dither/HdmiLinkDepthQuery.h>
#include <VP-V/modules/output/dither/OutputDepthPolicy.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>
#include <VP-V/modules/output/dither/SigmaDeltaDomain.h>
#include <VP-V/modules/output/dither/SigmaDeltaVectors.h>
#include <VP-V/modules/input/queue_timing/LowLatencyScheduler.h>
#include <VP-V/modules/input/queue_timing/LowLatencySlip.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusParser.h>
#include <VP-V/modules/repair/grain_split/GrainSeparationHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>
#include <VP-V/modules/output/presentation/OpenLoopDisplayRate.h>
#include <VP-V/modules/output/presentation/PresentationHostHelpers.h>
#include <VP-V/modules/output/presentation/PresentationOwner.h>
#include <VP-V/modules/output/presentation/RenderAheadPolicy.h>
#include <VP-V/modules/output/presentation/RepeatReuseGlue.h>
#include <VP-V/modules/output/presentation/RepeatReuseRegistryKey.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/texture_restore/CrossfadeMix.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleStage.h>
#include <VP-V/modules/scaling/output/DownscaleLight.h>
#include <VP-V/modules/scaling/geometry/NlsRetryHooks.h>
#include <VP-V/modules/scaling/output/NlsMaskMapping.h>
#include <VP-V/modules/scaling/rebase/EntranceGpuDrain.h>
#include <VP-V/modules/scaling/rebase/KernelInverse.h>
#include <VP-V/modules/scaling/rebase/RebaseDecision.h>
#include <VP-V/modules/scaling/rebase/RebaseWarmupJob.h>
#include <VP-V/modules/motion/estimation/MotionWarmupJob.h>
#include <VP-V/modules/colour/display_mapping/ContrastRecoveryWarmupJob.h>
#include <VP-V/core/ShaderCompileCounter.h>
#include <VP-V/core/WarmupWorkerReaper.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/segments/OutputSegments.h>
#include <VP-V/segments/OutputSegmentsMerge.h>

#pragma warning(push)
#pragma warning(disable : 4201 4244 4324)
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/tone_mapping.h>
#pragma warning(pop)

#include <dwmapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

double MonitorRefreshHz(HWND);
double ExtractDisplayConfigRefreshHz(
	const DISPLAYCONFIG_PATH_INFO&,
	const DISPLAYCONFIG_MODE_INFO*,
	UINT32);
bool DwmCompositionTiming(double&, int64_t&);
DisplayProfile BuildRendererDisplayProfile(
	double,
	double,
	enum pl_color_transfer,
	enum pl_color_primaries,
	const std::string&);
DisplayProfile EvaluateSceneDisplayProfileShadow(
	const SceneDescriptor&,
	const pl_hdr_metadata&,
	double,
	double,
	enum pl_color_transfer,
	enum pl_color_primaries,
	const std::string&,
	uint32_t&,
	uint32_t&);
DisplayProfile EvaluateSceneDisplayProfileShadow(
	const SceneDescriptor&,
	const pl_hdr_metadata&,
	double,
	double,
	enum pl_color_transfer,
	enum pl_color_primaries,
	const std::string&,
	uint32_t&,
	uint32_t&,
	const OutputDepthPolicy::OutputDepthDecision*,
	const MappingPolicy* = nullptr);

namespace VpvHostBridgeStore
{
	// Out-of-line singleton defined once in src/VP-V/host/VpvHostStore.cpp (renderer DLLs only).
	// Registered once at DLL load by LvrHostThunk.inl; read-only thereafter from any thread.
	Vpv::LvrStaticHooks& LvrHooks() noexcept;
}

namespace VpvHostStore
{
	uint64_t NextHostInstanceId() noexcept;
}

namespace VpvLvrUtil
{
	inline bool SameDejudderVideoState(const VideoStateComPtr& a, const VideoStateComPtr& b)
	{
		if (!a || !b || !a->valid || !b->valid)
			return false;
		if (a->videoFrameEncoding != b->videoFrameEncoding ||
			a->eotf != b->eotf ||
			a->colorspace != b->colorspace ||
			a->invertedVertical != b->invertedVertical)
		{
			return false;
		}
		if (!a->displayMode || !b->displayMode)
			return a->displayMode == b->displayMode;
		return *a->displayMode == *b->displayMode;
	}

	inline bool DequeuedSourceTransitionBoundary(
		bool metaStateTransitionBefore,
		const VideoStateComPtr& lastDequeuedState,
		const VideoStateComPtr& currentState)
	{
		const bool lastValid = lastDequeuedState && lastDequeuedState->valid;
		const bool curValid = currentState && currentState->valid;
		const bool same = lastValid && curValid && SameDejudderVideoState(lastDequeuedState, currentState);
		return CaptureTimestampGap::DequeuedSourceTransitionBoundary(
			metaStateTransitionBefore, lastValid, curValid, same);
	}

	inline double MonitorDisplayConfigHz(HWND window)
	{
		const auto fn = VpvHostBridgeStore::LvrHooks().monitorDisplayConfigHz;
		return fn ? fn(window) : 0.0;
	}

}

// Per-sequence metadata stored off Bill's QueuedFrame so Bill's QueuedFrame stays untouched.
struct VpvQueuedFrameMeta
{
	int64_t callbackQpc = 0;
	int64_t arrivalQpc = 0;
	bool arrivalIsFrameStart = false;
	bool dequeuedOnce = false;
	bool gapBefore = false;
	const char* gapCause = nullptr;
	uint32_t gapFrames = 0;
	double filmHz = 0.0;
	bool filmUpdate = false;
	Vpv::Ingress::CadenceFacts cadenceFacts;
	bool fileFrame = false;
	int64_t filePresentationQpc = 0;
	bool filePaused = false;
	bool fileMotionOff = false;
	bool stateTransitionBefore = false;
	bool fileDiscontinuity = false;
	uint8_t fileNominalRange = 0;
	bool hasHdr10Plus = false;
	Hdr10PlusMetadata hdr10Plus;
};

// What the last VP-V upload attempt put into plane 0 (A-1): Bill's SourceUploadBatch::Restore re-labels a repeated
// output with its default repr, so FinishUploadedImageRepr re-applies this when the restored texture matches.
struct VpvUploadedRepr
{
	bool valid = false;
	pl_tex tex0 = nullptr;
	int planes = 0;
	bool rgbRaw = false;
	VideoFrameEncoding rgbEncoding = VideoFrameEncoding::UNKNOWN;
	GpuRgbUnpack::RangeOverride rgbRange = GpuRgbUnpack::RangeOverride::Auto;
	bool cpuFallback = false;
	VideoFrameFormatterOutputContract cpuContract{};
};

struct VpvHostAccess::ImplState
{
	using ConvertedPayload = LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload;
	using QueuedFrame = LibplaceboVideoRenderer::QueuedFrame;
	using DejudderEstimateCall =
		VpMotion::DejudderEstimateCallT<ConvertedPayload, VideoFrameFormatterOutputContract>;
	using OwnedEntrance = EntranceSegment::OwnedEntrance;
	using SteadyClock = std::chrono::steady_clock;

	struct EarlyTake
	{
		bool late = false;
		double waitedMs = 0.0;
	};

	struct DejudderPlaneUpload
	{
		UploadReuse::Record record;
		std::weak_ptr<const ConvertedPayload> payload;
		pl_plane planes[2] = {};
		void Clear()
		{
			record = UploadReuse::Record{};
			payload.reset();
			planes[0] = pl_plane{};
			planes[1] = pl_plane{};
		}
	};

	struct BillActiveSettingsView
	{
		explicit BillActiveSettingsView(const Vpv::BillActiveSettingsPtrs& p) noexcept
			: calibrationLutEnabled(*p.calibrationLutEnabled)
			, displayBitDepth(*p.displayBitDepth)
			, motion(*p.motion)
			, subtitleBoxPadding(*p.subtitleBoxPadding)
			, toneMapping(*p.toneMapping)
			, sdrTargetNits(*p.sdrTargetNits)
			, sdrBlackNits(*p.sdrBlackNits)
			, downscaler(*p.downscaler)
			, quality(*p.quality)
			, hdrToneMapTargetGamma(*p.hdrToneMapTargetGamma)
			, toneTuning(*p.toneTuning)
			, sdrInputTransfer(*p.sdrInputTransfer)
			, outputGamma(*p.outputGamma)
			, hasContrastRecovery(*p.hasContrastRecovery)
			, contrastRecovery(*p.contrastRecovery)
			, scaleOsd(*p.scaleOsd)
			, presentEveryVsync(*p.presentEveryVsync)
			, chromaUpscaler(*p.chromaUpscaler)
			, dithering(*p.dithering)
			, debandStrength(*p.debandStrength)
			, subtitleHoldMs(*p.subtitleHoldMs)
			, subtitleNearBarDistance(*p.subtitleNearBarDistance)
		{
		}

		bool& calibrationLutEnabled;
		std::string& displayBitDepth;
		MotionConfig::Settings& motion;
		SubtitleBoxPadding& subtitleBoxPadding;
		std::string& toneMapping;
		double& sdrTargetNits;
		double& sdrBlackNits;
		std::string& downscaler;
		std::string& quality;
		std::string& hdrToneMapTargetGamma;
		ToneMappingTuning::Overrides& toneTuning;
		std::string& sdrInputTransfer;
		std::string& outputGamma;
		bool& hasContrastRecovery;
		float& contrastRecovery;
		bool& scaleOsd;
		bool& presentEveryVsync;
		std::string& chromaUpscaler;
		std::string& dithering;
		std::string& debandStrength;
		int& subtitleHoldMs;
		int& subtitleNearBarDistance;
	};

	struct BillSubtitleSourcePrepView
	{
		explicit BillSubtitleSourcePrepView(const Vpv::BillSubtitleSourcePrepPtrs& p) noexcept
			: valid(*p.valid)
			, generation(*p.generation)
			, sequence(*p.sequence)
			, padding(*p.padding)
		{
		}

		bool& valid;
		uint64_t& generation;
		uint64_t& sequence;
		SubtitleBoxPadding& padding;
	};

	struct BillImplFacade
	{
		explicit BillImplFacade(const Vpv::HostBridge& b) noexcept
			: bridge(b)
			, formatterState(*bridge.formatterState)
			, subtitleSourcePreparation(bridge.subtitleSourcePreparation)
			, colorMapParams(*bridge.colorMapParams)
			, configuredScreenTarget(*bridge.configuredScreenTarget)
			, configuredScreenAspect(*bridge.configuredScreenAspect)
			, anamorphicScale(*bridge.anamorphicScale)
			, verticalAlignment(*bridge.verticalAlignment)
			, screenEdgePadding(*bridge.screenEdgePadding)
			, appliedPresentationDepth(*bridge.appliedPresentationDepth)
		{
		}

		Vpv::HostBridge bridge;
		VideoStateComPtr& formatterState;
		BillSubtitleSourcePrepView subtitleSourcePreparation;
		struct pl_color_map_params& colorMapParams;
		bool& configuredScreenTarget;
		double& configuredScreenAspect;
		double& anamorphicScale;
		std::string& verticalAlignment;
		int& screenEdgePadding;
		UINT& appliedPresentationDepth;

		bool RecreateSwapchain(bool blit, bool suppressLimited, const char* reason)
		{
			return bridge.recreateSwapchain(bridge.impl, blit, suppressLimited, reason);
		}
		void EnsureAutoLimitedFallback(const char* trigger)
		{
			bridge.ensureAutoLimitedFallback(bridge.impl, trigger);
		}
		void LoadDisplayLut(bool forceReload = false)
		{
			bridge.loadDisplayLutFromActive(bridge.impl, forceReload);
		}
		bool ReadR10Texture(
			ID3D11Texture2D* backbuffer,
			std::vector<uint32_t>& pixels,
			D3D11_TEXTURE2D_DESC& desc,
			std::string& err)
		{
			return bridge.readR10Texture(bridge.impl, backbuffer, pixels, desc, err);
		}
		void CaptureRenderedOutputIfRequested(
			ID3D11Texture2D* authoritativeBackbuffer,
			const char* presentOwner,
			uint64_t frameGeneration,
			uint64_t sourceSequence,
			const struct pl_frame& sourceImage)
		{
			if (bridge.captureRenderedOutputIfRequested)
			{
				bridge.captureRenderedOutputIfRequested(
					bridge.impl,
					authoritativeBackbuffer,
					presentOwner,
					frameGeneration,
					sourceSequence,
					sourceImage);
			}
		}
		void PublishSettingsState()
		{
			bridge.publishActiveSettingsState(bridge.impl);
		}
		bool TargetIsBt2020() const
		{
			return bridge.targetIsBt2020(bridge.impl);
		}
		bool ActiveDebandIsAuto() const
		{
			return bridge.activeDebandIsAuto(bridge.impl);
		}
		std::map<std::string, std::string> FixedNlsParameters(
			const ConfiguredShaderRule& rule) const
		{
			const auto fn = VpvHostBridgeStore::LvrHooks().fixedNlsParameters;
			return fn ? fn(rule) : std::map<std::string, std::string>{};
		}
		enum pl_color_levels EncodingLevels(LibplaceboOutput::DxgiEncoding encoding) const
		{
			const auto fn = VpvHostBridgeStore::LvrHooks().encodingLevels;
			return fn ? fn(encoding) : PL_COLOR_LEVELS_LIMITED;
		}
	};

	explicit ImplState(const Vpv::HostBridge& billBridge)
		: bill(billBridge)
	{
		rebaseWarmup.SetReaperOwnerId(warmupReaperOwnerId);
		motionWarmup.SetReaperOwnerId(warmupReaperOwnerId);
		contrastRecoveryWarmup.SetReaperOwnerId(warmupReaperOwnerId);
		ReadRgbCpuFailSeam();
		if (contentIntent)
			contentIntent->BindSceneOwner(this);
		if (vpv.motion.intent.intentInterpreter)
			vpv.motion.intent.intentInterpreter->BindSceneOwner(this);
	}

	~ImplState();

	ImplState(const ImplState&) = delete;
	ImplState& operator=(const ImplState&) = delete;

	// ---- Bridge facade to Bill's Impl and direct references to Bill members ----
	BillImplFacade bill;
	SceneDetector& sceneDetector = *bill.bridge.sceneDetector;
	AlphaPresentationTelemetry& presentationTelemetry = *bill.bridge.presentationTelemetry;
	pl_log& log = *bill.bridge.log;
	pl_d3d11& d3d11 = *bill.bridge.d3d11;
	pl_cache& cache = *bill.bridge.cache;
	pl_swapchain& swapchain = *bill.bridge.swapchain;
	CComPtr<IDXGISwapChain1>& vpOwnedSwapchain = *bill.bridge.vpOwnedSwapchain;
	DXGI_FORMAT& negotiatedSwapchainFormat = *bill.bridge.negotiatedSwapchainFormat;
	pl_renderer& renderer = *bill.bridge.renderer;
	std::atomic<ULONGLONG>& libplaceboRenderStartedTick = *bill.bridge.libplaceboRenderStartedTick;
	pl_tex (&textures)[2] = *bill.bridge.textures;
	AlphaD3D11FrameGpuTimer& gpuFrameTimer = *bill.bridge.gpuFrameTimer;
	CComPtr<ID3D11DeviceContext>& renderTimingContext = *bill.bridge.renderTimingContext;
	TemporalRenderer& temporalRenderer = *bill.bridge.temporalRenderer;
	pl_custom_lut*& displayLut = *bill.bridge.displayLut;
	LibplaceboDisplayLut::AppliedCache& displayLutCache = *bill.bridge.displayLutCache;
	bool& displayLutParsed = *bill.bridge.displayLutParsed;
	std::string& displayLutPath = *bill.bridge.displayLutPath;
	std::string& displayLutStatus = *bill.bridge.displayLutStatus;
	std::unique_ptr<IVideoFrameFormatter>& formatter = *bill.bridge.formatter;
	std::mutex& formatterMutex = *bill.bridge.formatterMutex;
	LibplaceboOutput::Actual& actualOutput = *bill.bridge.actualOutput;
	bool& outputResourcesRetired = *bill.bridge.outputResourcesRetired;
	bool& swapchainBlit = *bill.bridge.swapchainBlit;
	bool& suppressLimitedNegotiation = *bill.bridge.suppressLimitedNegotiation;
	HWND& videoHwnd = *bill.bridge.videoHwnd;
	BillActiveSettingsView activeSettings{ bill.bridge.activeSettings };
	std::atomic<double>& renderLoadDisplayRefreshHz = *bill.bridge.renderLoadDisplayRefreshHz;
	std::mutex& renderMutex = *bill.bridge.renderMutex;
	std::mutex& shaderStatusMutex = *bill.bridge.shaderStatusMutex;
	std::mutex& ingressStatusMutex = *bill.bridge.ingressStatusMutex;
	ConfiguredShaderRule& nlsRule = *bill.bridge.nlsRule;
	NlsMappingDecision& nlsDecision = *bill.bridge.nlsDecision;
	double& sdrTargetNits = *bill.bridge.sdrTargetNits;
	double& sdrBlackNits = *bill.bridge.sdrBlackNits;
	bool& shaderCacheEnabled = *bill.bridge.shaderCacheEnabled;
	bool& nlsPreparationNoCompute = *bill.bridge.nlsPreparationNoCompute;
	std::atomic<bool>& nlsPreparationFailed = *bill.bridge.nlsPreparationFailed;
	uint64_t& nlsPreparationRevision = *bill.bridge.nlsPreparationRevision;
	std::string& nlsShaderSource = *bill.bridge.nlsShaderSource;
	uint64_t& pictureProcessingEpoch = *bill.bridge.pictureProcessingEpoch;
	struct pl_render_params& renderParams = *bill.bridge.renderParams;
	struct pl_deband_params& debandParams = *bill.bridge.debandParams;
	SubtitleBoxResult& subtitleBoxResult = *bill.bridge.subtitleBoxResult;

	// ---- VP-V settings (separate from Bill's RendererSettings) ----
	RendererSettingsExtension vpvSettings;
	RendererSettingsExtension configuredVpvSettings;       // L2-6: preserved across unattachedOriginalLock
	bool hasConfiguredVpvSettings = false;
	std::atomic<bool> unattachedOriginalLock{ false };
	// Test-harness capture scope gate (default false = normal user captures take any presented frame,
	// including de-judder extras; true = skip extra subframes so main-loop anchor captures stay deterministic).
	std::atomic<bool> captureAnchorOnly{ false };
	bool hasLockedBillChromaUpscaler = false;
	std::string lockedBillChromaUpscaler;
	std::string preOverrideBillChromaUpscaler;
	bool vpvChromaOverrideApplied = false;
	std::string lastFailedChromaRestoreValue;              // L2-2: retry log-suppression key
	std::string lastFailedChromaRestoreErr;
	uint64_t vpvChromaRestoreFailures = 0;                 // L2-2: visible counter (Rule 4)
	uint64_t hostInstanceId = VpvHostStore::NextHostInstanceId();
	uint64_t warmupReaperOwnerId = VpWarmupReaper::BindHostOwner(this);
	mutable std::mutex publishedVpvMutex;
	RendererSettingsExtension publishedVpvSettings;
	bool publishedOriginalPathway = true;
	bool publishedVpvAvailable = false;
	std::mutex pendingVpvMutex;
	RendererSettingsExtension pendingVpvSettings;
	bool hasPendingVpvSettings = false;
	bool publishedBillDebandExplicit = true;
	bool pendingBillDebandExplicit = true;
	bool hasPendingBillDebandExplicit = false;
	bool latestBillDebandExplicit = true;
	bool hasLatestBillDebandExplicit = false;
	uint64_t activeSettingsGeneration = 0;

	// ---- Capture / GPU unpack / early upload ----
	std::atomic<bool> captureGpuWanted{ true };
	std::atomic<bool> captureGpuFailed{ false };
	std::atomic<bool> nativePlanarEarlyUnpackDisabled{ false };
	std::unique_ptr<GpuCaptureUnpack> captureUnpack;
	bool captureGpuLogged = false;
	std::atomic<bool> rgbGpuWanted{ true };
	std::shared_ptr<std::atomic<int>> rawBuffersHeld = std::make_shared<std::atomic<int>>(0);
	std::atomic<bool> earlyWanted{ false };
	std::atomic<bool> earlyAuto{ false };
	std::atomic<bool> earlyGuardBlocked{ false };
	std::atomic<bool> earlyEfficiency{ false };
	bool earlyGuardChecked = false;
	SteadyClock::time_point earlyGuardCheckedAt{};
	const std::unique_ptr<EarlyUpload> earlyUpload = std::make_unique<EarlyUpload>();
	bool earlyOpenFailed = false;
	std::atomic<bool> earlyOpenPending{ false };
	std::atomic<bool> earlyOpenAllowed{ true };
	std::atomic<bool> earlyOpenFailedAsync{ false };
	std::atomic<bool> earlyOpenSyncFallbackNeeded{ false };
	std::atomic<size_t> earlyUploadQueueTarget{ AlphaQueuePolicy::DEFAULT_DESIRED_DEPTH + 1 };
	uint64_t rawAnalysisLoggedGeneration = 0;
	bool drawAnalysisValid = false;
	bool testShaderCacheLoaded = false;
	uint64_t earlyUsed = 0;
	uint64_t earlyFallback = 0;
	uint64_t earlyLate = 0;
	uint64_t earlyWaited = 0;
	FallbackCatalog::EarlyUploadRenderUploads earlyRenderUploads;
	unsigned long long earlyPoolFullAtMs = 0;   // IN-C3: when it was last published (GetTickCount64)
	unsigned long long earlyPoolFullShown = 0;   // IN-C3: the no-free-slot count last published to the fallback list
	unsigned long long earlyPoolFullLastSeen = 0;    // 64-bit cumulative noFreeSlot last observed
	unsigned long long earlyPoolFullLastIncMs = 0;   // monotonic ms when noFreeSlot last incremented (0 = none)
	std::atomic<int> rawBuffersPeak{ 0 };
	std::atomic<bool> rgbGpuFailed{ false };
	std::unique_ptr<GpuRgbUnpack> rgbUnpack;
	std::atomic<bool> dvGpuWanted{ false };
	std::atomic<bool> dvGpuFailed{ false };
	DvGpuUnpackSession dvUnpack;
	bool dvUnrecoverableLogged = false;
	pl_tex rgbIngestLuma = nullptr;
	pl_tex dejudderRgbLuma = nullptr;
	bool dejudderRgbBt2020 = false;
	bool dejudderRgbBt601 = false;
	pl_tex dejudderRgbScratch = nullptr;
	bool rgbGpuLogged = false;
	// IN-A-04: Bill's packed RGB formatter, called (never edited) for raw RGB frames queued before a GPU unpack failure.
	// Render thread only. The signature names the state it was last told about.
	std::unique_ptr<CDeckLinkRGBToP010VideoFrameFormatter> rgbCpuFormatter;
	std::string rgbCpuFormatterSignature;
	std::vector<BYTE> rgbCpuPixels;
	// "native RGB CPU conversion" row: engaged while a CPU conversion of a raw RGB frame fails, released on the next success.
	bool rgbCpuConvEngaged = false;
	bool rgbCpuFalseLogged = false;
	// Test seam, read once at construction: VP_TEST_RGB_CPU_FAIL = throw:N | false:N (N >= 1); the first N conversions fail.
	int rgbCpuTestFailMode = 0;   // 0 inert, 1 throw, 2 false
	int rgbCpuTestFailLeft = 0;
	void ReadRgbCpuFailSeam()
	{
		char v[32]{};
		const DWORD n = GetEnvironmentVariableA("VP_TEST_RGB_CPU_FAIL", v, sizeof(v));
		if (n == 0 || n >= sizeof(v))
			return;
		const std::string text(v);
		const size_t colon = text.find(':');
		const std::string kind = text.substr(0, colon);
		const std::string count = colon == std::string::npos ? std::string() : text.substr(colon + 1);
		const double parsedCount = VpDiagnostics::StrictNumber(count, 0.0, 0.0, 999999.0);
		if ((kind != "throw" && kind != "false") || count.empty() || count.size() > 6 ||
			count.find_first_not_of("0123456789") != std::string::npos || parsedCount < 1.0)
		{
			return;
		}
		rgbCpuTestFailLeft = static_cast<int>(parsedCount);
		rgbCpuTestFailMode = kind == "throw" ? 1 : 2;
	}
	std::vector<BYTE> dvFallbackPixels;
	std::vector<uint32_t> tunnelSdrBgra;

	// ---- Re-base / entrance stages / repair ----
	SourceRebase::Module sourceRebase;
	pl_dispatch rebaseDispatch = nullptr;
	double rebaseFactor = 1.0;
	double rebaseFade = 1.0;
	double rebaseFromFactor = 1.0;
	double rebaseFromFactorX = 1.0;
	bool rebaseFromKernelOverride = false;
	int rebaseFromKernel = -1;
	uint64_t rebaseFadeRender = 0;
	bool rebaseFadeFailedLogged = false;
	CrossfadeMix::Mixer crossfadeMixer;
	int crossfadeMixLogged = -1;
	pl_color_adjustment frameColorAdjustment{};
	unsigned long long rebaseFailuresSeen = 0;
	SteadyClock::time_point rebasePausedUntil{};
	int rebasePauseSeconds = 5;
	double rebaseFactorX = 1.0;
	unsigned long long rebaseKernelLastMoments = 0;
	std::string rebaseLogged;
	VpRebaseWarmup::Controller rebaseWarmup;
	// Fix soak-shader: the motion engine's shader warm-up (a worker compiles into the shared pl_cache before the engine's first estimate)
	// and the render-thread shader-compile counter (cache growth between the frame's Begin and AfterRender, worker jobs excluded).
	VpMotionWarmup::Controller motionWarmup;
	// L2 Stage B: warm the opposite contrast_recovery polarity (0 <-> >0) on a private device before switching.
	VpContrastRecoveryWarmup::Controller contrastRecoveryWarmup;
	pl_color_map_params contrastRecoveryHeldColorMap{};
	bool contrastRecoveryWarmupHeld = false;
	ShaderCompileCounter shaderCompile;   // one per renderer: the render thread's frame window and the worker's jobs
	std::vector<std::string> liveHooks;   // the last frame's hook chain by name, in the live order (NoteLiveHooks)
	VpDebander::Module debander;
	VpDebander::Params vpDebandParams;
	double debandThreshold = 0.0;
	bool debandThresholdMeasured = false;   // F115: true once EntrancePlanner evaluates debandThreshold on a non-temporal frame
	std::string debandLogged;
	DetailPulse::Module detailPulse;
	DetailPulse::Params detailPulseParams;
	TextureRestore::Module textureRestore;
	TextureRestore::Params textureRestoreParams;
	bool detailPulseRuns = false;
	bool textureRestoreRuns = false;
	std::string detailPulseLogged;
	std::string textureRestoreLogged;
	uint64_t detailPulseAheadSequence = 0;
	std::string detailPulseInactive;
	std::string textureRestoreInactive;
	double bitrateWeightScale = 1.0;
	EntranceGpuDrain::Drain entranceDrain;

	// ---- Pipeline skeleton & slots (declared before entranceHost / entrance) ----
	PipelineSlots::Registry pipelineSlots;
	std::string pipelineStateLogged;
	bool renderAheadBudgetVeto = false;
	size_t renderAheadBudgetCredit = 0;
	bool customHooksPublishedLowLatency = false;
	double customHookRefreshHz = 0.0;
	ULONGLONG customHookRefreshTick = 0;
	struct pl_color_adjustment colorAdjustment = pl_color_adjustment_neutral;
	float billDebandGrain = 0.0f;
	bool hasBillDebandGrain = false;
	Vpv::DebandYield::BillDebandSnapshot billDeband{};
	bool billDebandCaptured = false;
	// True unless OnSettingsLoaded proved raw VideoProcessor.cfg has no explicit non-auto deband/deband_strength
	// in base or matched sections (fail-safe: unknown callers never treat explicit "default" as migrated "auto").
	std::atomic<bool> billDebandExplicit{ true };
	std::string lastRawDebandStrength;
	bool lastRawDebandIsAuto = false;
	bool billDebandMigratedDefault = false;
	bool billDebandDefaultLogValid = false;
	bool billDebandDefaultLogExplicit = false;
	struct pl_deband_params yieldedDebandParams{};
	bool debandYieldedToVp = false;
	bool yieldedDebandOn = false;
	bool yieldedDebandLogged = false;
	// F54: pre-relabel source transfer HDR state (captured before extendedRange.Prepare).
	bool lastSourceTransferIsHdr = false;
	std::string hdrDebandStatusLogged;
	// Recomputes billDeband.eligible from (lastRawDebandStrength, lastRawDebandIsAuto, billDebandExplicit).
	void RecomputeBillDebandEligibility();
	// deband_vp_exclusive: decide (DebandYield::Decide) and apply on renderParams from the captured Bill snapshot.
	void RefreshDebandYield(bool originalPathway);
	// VP-V grain policy for the yielded (temporal-frame) deband params.
	void ApplyYieldedDebandGrainPolicy();
	EdgeBlanking::Insets edgeBlanking;
	bool edgeBlankingLogged = false;
	bool hasEdgeBlankedCrop = false;
	pl_rect2df lastEdgeBlankedCrop{};
	void ApplyEdgeBlankingToTargetCrop(pl_frame& targetFrame);

	// ---- Entrance-once & B3 state ----
	uint64_t entranceOnceSnapFor = 0;
	uint64_t entranceOnceSnapEpoch = 0;
	bool entranceOnceAheadNow = false;
	uint64_t entranceOnceAheadFailedFor = 0;
	std::string entranceOnceAheadFailure;
	pl_frame entranceOnceExtraFrame{};

	// ---- De-judder policy, extras, render-ahead & timeline ----
	VpMotion::DejudderPolicyState dejudderPolicy;
	DejudderPolicy::Reason& dejudderReason = dejudderPolicy.dejudderReason;
	unsigned long long& dejudderReasonChangesNotLogged = dejudderPolicy.dejudderReasonChangesNotLogged;
	uint32_t& diagLastHoldCode = dejudderPolicy.diagLastHoldCode;
	bool& dejudderExtrasAllowed = dejudderPolicy.dejudderExtrasAllowed;
	bool& interpolating = dejudderPolicy.interpolating;
	float& dejudderEffectiveStrength = dejudderPolicy.dejudderEffectiveStrength;
	int& dejudderEvenCycle = dejudderPolicy.dejudderEvenCycle;
	bool& smoothMotionEngine = dejudderPolicy.smoothMotionEngine;
	double& dejudderSourceHz = dejudderPolicy.dejudderSourceHz;
	DejudderPolicy::LatencyFloor& dejudderLatencyFloor = dejudderPolicy.dejudderLatencyFloor;
	double& dejudderCallLatency = dejudderPolicy.dejudderCallLatency;
	double& dejudderLoggedFloor = dejudderPolicy.dejudderLoggedFloor;
	uint64_t& dejudderPhaseGeneration = dejudderPolicy.dejudderPhaseGeneration;
	bool& dejudderPhaseLogPending = dejudderPolicy.dejudderPhaseLogPending;
	double& dejudderPredictedVsync = dejudderPolicy.dejudderPredictedVsync;
	uint64_t& dejudderPredictedGeneration = dejudderPolicy.dejudderPredictedGeneration;
	uint64_t& dejudderPredictedSequence = dejudderPolicy.dejudderPredictedSequence;
	bool& vpTimelineActive = dejudderPolicy.vpTimelineActive;
	bool& vpSkipOutput = dejudderPolicy.vpSkipOutput;
	double& vpOutputPhase = dejudderPolicy.vpOutputPhase;
	unsigned long long dejudderEstimates = 0;
	unsigned long long dejudderFailures = 0;
	HdrPeakAnalysisCrop::TrustedPicture dejudderPicture;
	Vpv::Dejudder::ExtrasState dejudderExtras;
	VpDiagnostics::HoldLog dejudderHoldLog;
	RenderAhead::Presenter renderAheadPresenter;
	RenderAhead::Schedule& renderAheadSchedule = renderAheadPresenter.schedule;
	RenderAhead::CostWindow& renderAheadNewFrameCost = renderAheadPresenter.newFrameCost;
	RenderAhead::KnownCost& renderAheadExtraCostOwn = renderAheadPresenter.extraCostOwn;
	RenderAhead::KnownCost& renderAheadExtraCostExternal = renderAheadPresenter.extraCostExternal;
	RenderAhead::KnownCost& renderAheadEstimateCost = renderAheadPresenter.estimateCost;
	RenderAhead::GateEpoch& renderAheadEpoch = renderAheadPresenter.epoch;
	RenderAhead::SustainedLateness& renderAheadDriftLateness = renderAheadPresenter.driftLateness;
	RenderAhead::CreditLatch& renderAheadCredit = renderAheadPresenter.credit;
	RenderAhead::ChainDepth& renderAheadChainDepth = renderAheadPresenter.chainDepth;
	std::atomic<int> delaySwapchainFrames{ DelayBudget::kSwapchainFrames };
	double renderAheadChainWantedSince = -1.0;
	AlphaD3D11FrameGpuTimer renderAheadExtraTimer;
	AlphaD3D11FrameGpuTimer renderAheadEstimateTimer;
	bool renderAheadTimersReady = false;
	bool gpuCreatedNotified = false;
	OpenLoopDisplayRate::Choice dejudderDisplayRateLogged;
	ULONGLONG openLoopCandidatesTick = 0;
	ULONGLONG openLoopCadenceTick = 0;
	double openLoopDisplayConfigHz = 0.0;
	double openLoopModeIntegerHz = 0.0;
	OpenLoopDisplayRate::VBlankCadence openLoopCadence;
	OpenLoopDisplayRate::VBlankGridRate openLoopGridRate;
	bool openLoopGridRateLogged = false;
	uint32_t diagRendererGeneration = 0;
	uint64_t diagExtrasCounter = 0;
	uint64_t diagExtrasSequence = 0;
	bool dejudderDolbyVisionTunnel = false;
	uint64_t dejudderNextSourceSequence = 0;
	double dejudderNextPts = 0.0;
	std::shared_ptr<const ConvertedPayload> dejudderNextConvertedPayload;
	int64_t dejudderArrivalQpc = 0;
	bool dejudderArrivalIsFrameStart = false;
	bool dejudderExtrasSpentTime = false;
	double lastRenderMs = 0.0;
	std::unique_ptr<Interpolator::FrameInterpolator> frameInterpolator;
	bool vpPhasePlanesValid = false;
	Dejudder::Planes vpPhasePlanes;
	bool vpPhaseDeferred = false;
	bool vpPhaseVectors = false;
	Dejudder::Planes vpPhaseA;
	Dejudder::Planes vpPhaseB;
	Interpolator::Motion vpPhaseMotion;
	float vpPhaseT = 0.0f;
	uint64_t dejudderNextUploadedSequence = 0;
	DejudderPlaneUpload dejudderNextUpload;
	DejudderPlaneUpload dejudderAheadUpload;
	unsigned long long uploadsReused = 0;
	unsigned long long uploadsReuseMissed = 0;
	ULONGLONG uploadReuseLogTick = 0;
	uint64_t vpFillNextSequence = 0;
	int vpFillMaxSpan = InterpolationTimeline::kMaxSpanFrames;
	std::atomic<uint32_t> vpFillGapFrames{ 0 };
	bool vpGapFillStandalone = false;
	pl_plane vpUploadedPlanes[2] = {};
	uint64_t vpUploadedSequence = 0;
	uint64_t vpUploadedGeneration = 0;
	unsigned long long vpUploadsSaved = 0;
	std::atomic<bool> motionLastStateReset{ false };
	unsigned long long vpSkippedFrames = 0;
	unsigned long long vpPhasePictures = 0;
	unsigned long long vpHeldPictures = 0;
	unsigned long long vpGapPairs = 0;
	unsigned long long vpGapPairsRefused = 0;
	FallbackCatalog::HiccupRepairNotice hiccupRepairNotice;
	std::atomic<bool> hiccupRepairNoticeResetPending{ false };
	std::atomic<unsigned long long> dequeueAnalysisFallbackCount{ 0 };
	bool dejudderMaskParamSet = false;
	bool grainToleranceParamSet = false;
	bool dejudderFillIgnoredLogged = false;
	bool sourceRangeRowEngaged = false;
	int sigmaDeltaDomainLogged = -1;
	bool sigmaDeltaReorderLogged = false;
	bool dejudderMaskNoSigmaLogged = false;
	bool dejudderMaskNlsLogged = false;
	ULONGLONG dejudderMaskUsedTick = 0;
	std::string dejudderMaskState;
	unsigned long long dejudderMaskFrames = 0;
	OcclusionMask::Hook occlusionMaskHook;
	bool repeatNextQueued = false;
	uint32_t repeatReuseWindowRemaining = 0;
	uint64_t repeatReuseLastSourceSeq = 0;
	uint64_t repeatReuseWindowGeneration = 0;
	VpRepeatReuse::Glue repeatReuse{
		[this](const char* id, const std::string& reason) { EngageFallback(id, reason); },
		[this](const char* id) { ReleaseFallback(id); }
	};
	DejudderCacheStage::Stage dejudderCacheStage{
		dejudderExtras.dejudderCache,
		dejudderExtras.dejudderGeometry,
		dejudderExtras.dejudderGeometryValid
	};
	AdaptiveDownscale::Module adaptiveDownscale;
	bool adaptiveNoSsimLogged = false;
	bool adaptiveGrainMapWanted = false;

	// ---- Vector engine & estimate state ----
	VpMotion::VectorEngine vectorEngine{ this, &VpMotion::InvalidateHost<ImplState> };
	VectorDemand::Decision& vectorDemand = vectorEngine.vectorDemand;
	std::atomic<int>& queueAheadCapacity = vectorEngine.queueAheadCapacity;
	MotionValidity::State& motionValidity = vectorEngine.motionValidity;
	using MotionShadowField = VpMotion::VectorEngineState::MotionShadowField;
	VpMotion::MotionSegment<MotionShadowField>& motionSegment = vectorEngine.motionSegment;
	std::atomic<double>& motionHandoffMaxMs = vectorEngine.motionHandoffMaxMs;
	std::atomic<double>& motionHandoffTotalMs = vectorEngine.motionHandoffTotalMs;
	std::atomic<unsigned long long>& motionHandoffCount = vectorEngine.motionHandoffCount;
	// F20 S4: measured Dynamic Drive look-ahead walk time included in arrival-walk margin guard.
	std::atomic<double> ledWalkTotalMs{ 0.0 };
	std::atomic<unsigned long long> ledWalkCount{ 0 };
	// BH1-6: bounded EWMA arrival-walk costs (reset on format/mode/depth epoch change; skips no-op walks).
	std::atomic<double> motionWalkEwmaMs{ 0.0 };
	std::atomic<bool> motionWalkEwmaValid{ false };
	std::atomic<uint64_t> motionWalkEwmaEpoch{ 0 };
	std::atomic<double> ledWalkEwmaMs{ 0.0 };
	std::atomic<bool> ledWalkEwmaValid{ false };
	std::atomic<uint64_t> ledWalkEwmaEpoch{ 0 };
	uint64_t& motionInvalidations = vectorEngine.motionInvalidations;
	VpMotion::EstimateState<ConvertedPayload> vectorEstimate{ vectorEngine };
	pl_tex (&dejudderNextTextures)[2] = vectorEstimate.dejudderNextTextures;
	std::shared_ptr<const ConvertedPayload>& dejudderAheadPayload =
		vectorEstimate.dejudderAheadPayload;
	uint64_t& dejudderAheadPayloadSequence = vectorEstimate.dejudderAheadPayloadSequence;
	pl_tex (&dejudderAheadTextures)[2] = vectorEstimate.dejudderAheadTextures;
	Dejudder::AheadSchedule& dejudderAhead = vectorEstimate.dejudderAhead;
	using DejudderUploadLayout =
		VpMotion::EstimateState<ConvertedPayload>::DejudderUploadLayout;
	DejudderUploadLayout& dejudderLayout = vectorEstimate.dejudderLayout;
	std::unique_ptr<Dejudder::MotionWarp>& dejudder = vectorEstimate.dejudder;
	uint64_t& dejudderEstimatedSequence = vectorEstimate.dejudderEstimatedSequence;
	uint64_t& dejudderEstimatedEpoch = vectorEstimate.dejudderEstimatedEpoch;
	CComPtr<IDXGIAdapter3>& motionEngineBudgetAdapter = vectorEstimate.motionEngineBudgetAdapter;
	bool& motionEngineWarmPending = vectorEstimate.motionEngineWarmPending;
	uint64_t& dejudderLiveFieldFrom = vectorEstimate.dejudderLiveFieldFrom;
	bool sigmaDeltaRanLast = false;
	const bool debugPhaseNoVectors = [] {
		char f[4] = {};
		return GetEnvironmentVariableA("VP_DEBUG_PHASE_NOVECTORS", f, sizeof(f)) > 0 && f[0] == '1';
	}();
	const bool debugPhaseAb = [] {
		char f[4] = {};
		return GetEnvironmentVariableA("VP_DEBUG_PHASE_AB", f, sizeof(f)) > 0 && f[0] == '1';
	}();
	AdaptiveDownscaleStage::Stage adaptiveStage{ adaptiveDownscale };
	ExtendedRangeStage::Stage extendedRange;
	ExtendedRange::Hooks& extendedRangeHooks = extendedRange.CarryHooks();
	mutable std::mutex dejudderStatusMutex;
	std::string dejudderStatus;
	ULONGLONG dejudderStatusTick = 0;

	// ---- Diagnostics, scene, startup hold, hooks, LED & segments ----
	bool subtitleCueLossInWindow = false;
	bool subtitleWorkerLoss = false;
	bool subtitleFloat32Last = false;
	SceneDescriptor sceneDescriptor;
	DisplayProfile sceneDisplayProfile;
	bool sceneDescriptorObserved = false;
	uint32_t sceneMappingMatchLoggedSources = 0;
	uint32_t sceneMappingMismatchLoggedSources = 0;
	StartupCropHold startupCropHold;
	std::atomic<uint64_t> startupHoldRequests{ 1 };
	uint64_t startupHoldSeen = 0;
	bool startupHoldBlack = false;
	StartupCropHold::Action startupHoldLogged = StartupCropHold::Action::Present;
	CustomHookChain::Chain customHooks{ GlslHookLoader() };
	std::shared_ptr<QueuedFrameStatistics::IObserver> queuedFrameObserver;
	const std::shared_ptr<ContentIntent::Observer> contentIntent =
		std::make_shared<ContentIntent::Observer>();
	OutputEncodingRepair::Hook outputEncodingRepair;
	bool outputEncodingRepairLogged = false;
	// The one-time "repair active" line, from ANY path that inserts the repair (the frame's chain, the crossfade mix).
	void NoteEncodingRepairActive(const pl_color_repr& targetRepr);
	CustomHookChain::Chain sdrToneShape{ GlslHookLoader() };
	FallbackStatus::Registry fallbacks;
	uint64_t lastToastFallbackRev = ~uint64_t(0);
	std::string lastToastFallbackHeading;
	uint64_t retiredChoiceSynced = ~uint64_t(0); // D11: RetiredChoice::SessionGeneration() last synced (never equal at first)
	uint64_t invalidChoiceSynced = ~uint64_t(0); // SR-13: InvalidChoice::SessionGeneration() last synced (never equal at first)
	uint64_t rateAssumedSynced = ~uint64_t(0);   // P6-RATE: GeneralRate::AssumedRatesGeneration() last synced
	DvHostStage dvStage{
		GlslHookLoader(),
		[this](const char* id, const std::string& reason) { EngageFallback(id, reason); },
		[this](const char* id) { ReleaseFallback(id); }
	};
	VpDiagnostics::RenderedFrameCaptures captures = DvCompareCapture::RendererCaptures();
	bool sdrToneShapeConfigured = false;
	int sdrToneShapeLogged = -1;
	pl_tex lastSdrToneShapeTex = nullptr;
	uint64_t sdrToneShapeTexGen = 0;
	// B5 S2 (F131): last pre-compensation rendered picture (at gain 1.0) retained for neutral idle repaint.
	pl_tex lastPreCompPictureTex = nullptr;
	pl_gpu lastPreCompPictureGpu = nullptr;
	bool lastPreCompPictureValid = false;
	pl_rect2df lastPreCompTargetCrop{};
	pl_color_repr lastPreCompTargetRepr{};
	bool lastPreCompTargetValid = false;
	pl_hook preCompCaptureHook{};
	// F140: set by seek/discontinuity resets off the render thread; consumed on the next frame.
	std::atomic<bool> ledSeekJumpPending{ false };
	std::vector<const pl_hook*> frameHooks;
	Vpv::NlsRetry::Hooks nlsRetryHooks;
	// Wave B (T-A1): VP-V-only vp_NLS.glsl / vp_NLSPlus.glsl substitute hook (never created on Original).
	const pl_hook* vpNlsHook = nullptr;
	std::string vpNlsHookKey;
	std::string vpNlsMissingReason;
	// B13: debug-only output frame stamp (VP_DEBUG_OUTPUT_STAMP=1); nullptr when off (byte-identical).
	const pl_hook* debugOutputStampHook = nullptr;
	pl_gpu debugOutputStampGpu = nullptr;
	uint64_t debugOutputStampWord = 0;
	uint32_t debugOutputStampIndex = 0;
	bool debugOutputStampWordValid = false;
	std::vector<std::pair<const pl_hook*, PipelineSlots::Id>> frameSlotHooks;
	struct S3FrameState
	{
		SigmaDeltaVectors::NextVectorGuard nextVectorGuard;
		TemporalHistoryPolicy::Decision temporalEntrance;
		pl_render_errors renderErrors{};
		bool extendedRangeRelabelled = false;
	} s3Frame;
	CalibrationLutHost::Adapter calibrationHost;
	std::string lastNotedDisplayLutPath;
	uint64_t lastNotedDisplayLutSignature = 0;
	std::vector<const pl_hook*> userFrameHooks;
	std::unique_ptr<OutputSegments::Merger> outputMerger;
	std::vector<std::string> activeCustomShaders;
	std::atomic<bool> lowLatencyQueueActive{ false };
	std::atomic<bool> queueProfileLowLatency{ false };
	// Wave B (T-A3): low-latency mode scheduler, slip diagnostics, and bounded pacing state (active only in Games/Competitive on VP-V).
	std::atomic<int> activeLatencyMode{ static_cast<int>(VpSkeleton::Admission::LatencyMode::Standard) };
	VpQueueTiming::LowLatency::LowLatencyScheduler lowLatencyScheduler;
	VpQueueTiming::LowLatency::ScheduleDecision lastLowLatencyDecision;
	std::atomic<uint32_t> lastLowLatencyRepeatVsyncs{ 0u };
	std::atomic<bool> lowLatencyDiscontinuityPending{ false };
	bool llHasPtsToQpcOffset = false;
	double llPtsToQpcOffsetSec = 0.0;
	struct LowLatencyPaceAnchor
	{
		bool valid = false;
		double anchorSourceQpcSec = 0.0;
		double anchorVsyncQpcSec = 0.0;
		double ptsToQpcOffsetSec = 0.0;
		bool hasPtsOffset = false;
		double maxHoldBoundSec = 0.0;
		double ticksPerSec = 0.0;
	};
	mutable std::mutex llPaceMutex;
	LowLatencyPaceAnchor llPaceAnchor;
	mutable std::mutex lowLatencyStatusMutex;
	std::string lowLatencyStatus;
	// Wave B (T-A4): live temporal grain separation host connection (0 VRAM when Off/Original).
	Vpv::GrainSeparationHost::Connection grainSeparationHost;
	// Wave B (T-A5): HDMI link bit-depth backend & per-monitor cache (queried off hot render path; never loaded on Original).
	OutputDepthPolicy::NvapiLinkDepthBackend linkDepthBackend;
	OutputDepthPolicy::CachedLinkDepthQuery linkDepthQuery{ &linkDepthBackend };
	OutputDepthPolicy::OutputDepthDecision lastOutputDepthDecision;
	std::atomic<int> resolvedOutputBitDepth{ 0 };
	mutable std::mutex outputDepthStatusMutex;
	std::string outputDepthStatus;
	// Wave B (T-A6): per-frame HDR10+ ST 2094-40 dynamic metadata and measured luminance for DTM fallback.
	std::atomic<bool> hdr10PlusResetPending{ false };
	bool drawHasHdr10Plus = false;
	Hdr10PlusMetadata drawHdr10Plus;
	double lastMeasuredPeakNits = 0.0;
	double lastMeasuredAvgNits = 0.0;
	std::atomic<size_t> queuedFutureFrames{ 0 };
	std::array<std::atomic<unsigned long long>, 10> queuedAheadCounts{};
	std::atomic<bool> sourceAutoActive{ false };
	bool sourceAheadLogged = false;
	std::string motionSourceLogged;
	VpFrameAnalysis::Host frameAnalysis;
	// Guarded by Bill's m_queueMutex; tracks highest bypassed-ingress seq staged for off-thread backfill.
	uint64_t lastBackfilledBypassedAnalysisSeq = 0;
	VpResync::Shadow resync;
	VpResync::Drive resyncDrive;
	Vpv::Resync::HostBinding resyncBinding{ this, resync, resyncDrive };
	VpRebase::DecisionTracker rebaseDecision;
	VpRebase::StatusCell rebaseP0Status;
	unsigned long long resyncLibplaceboFlushes = 0;
	// dynamicDrive MUST precede outputColour (outputColour holds references into dynamicDrive).
	LedDrive::DynamicDriveFrame dynamicDrive{ queuedFrameObserver, fallbacks, GlslHookLoader() };
	OutputSegments::OutputColourSegment outputColour{
		sdrToneShape,
		dvStage.TrimsHook(),
		dynamicDrive.Measurement(),
		dynamicDrive.Compensation(),
		calibrationHost.Stage()
	};
	OutputSegments::OutputFinishSegment outputFinish{ outputEncodingRepair, occlusionMaskHook };
	PassTimerHook::Hook passTimerHook;   // L2 stage A: attached to shaderCompile at the dequeue (it names the pass behind a compile)
	GpuSpanTimers entranceSpans;
	FeatureTextureIdle::Releaser extendedRangeIdle;
	// P6-IDLE: the repair stack's textures, released after the feature has been off/idle (efficiencyFixes).
	FeatureTextureIdle::Releaser debanderIdle, detailPulseIdle, textureRestoreIdle;
	void NoteRepairTextureIdle(pl_gpu gpu);
	// Wave B: live Fast Objects / Sports Ball tracker (default off; 0 B VRAM / 0 GPU passes / 0 threads when off or Original).
	FastObjects::FastObjectHostConnection fastObjectsHost;
	int64_t fastObjectsPrevQpc = 0;
	uint64_t fastObjectsPrevSeq = 0;
	void NoteFastObjectsHost(const pl_frame& renderImage, uint64_t sourceSequence, double captureRateHz, double nominalSourceRateHz, const VideoState& state);
	// FP4: the temporal-detail read path (demand, shared-product reads, status). Off / Original: the first statement of OnFrame returns.
	TdV2::TdHostConnection tdHost;
	void NoteTemporalDetailHost(const pl_frame& renderImage, uint64_t sourceSequence);
	FallbackCatalog::LookAheadFailures motionAheadFailures = FallbackCatalog::MotionAheadWorker();
	// CB-A-4: the de-judder pair's GPU unpack results (the look-ahead worker and the render thread both feed it).
	FallbackCatalog::LookAheadFailures dejudderPairFailures = FallbackCatalog::DejudderPairUnpackFailures();
	std::mutex dejudderPairFailuresMutex;
	void NoteDejudderPairUnpack(bool failed, const std::string& what);
	FallbackCatalog::LookAheadFailures sourceAheadFailures =
		FallbackCatalog::SourceResolutionWorker();
	double pulldownFilmHz = 0.0;
	bool fileFrameSource = false;
	int pulldownCadence = 0;
	bool pulldownAcquiring = false;
	uint64_t pulldownSkipped = 0;
	// CF-C SHADERSEL: the user's resolved shader selection, recorded by Bill's SetConfiguredShaderSelection through
	// VpvHostAccess::OnShaderSelection; the chain reconfigures when its generation moves past the applied one.
	Vpv::RendererHost::ShaderSelectionRecord shaderSelection;
	uint64_t appliedShaderGeneration = 0;
	std::string appliedTemporalDither;   // empty until the first frame configures the chain
	// Immutable custom-shader param_* snapshot pre-extracted on the config-load thread (atomic_load/store).
	std::shared_ptr<const Vpv::TargetShaderPolicy::CustomShaderParamTable> customShaderParams;
	std::shared_ptr<const Vpv::TargetShaderPolicy::CustomShaderParamTable> appliedCustomShaderParams;
	std::vector<double> vpPlannedPhases;
	size_t vpPlannedDrawIndex = 0;
	uint64_t lastRenderLockedGeneration = 0;
	uint64_t currentSourceSequence = 0;
	uint64_t currentFrameGeneration = 0;
	MotionConfig::Settings resolvedMotionSettings;
	bool hasResolvedMotionSettings = false;
	int drawWidth = 0;
	int drawHeight = 0;
	size_t drawRowBytes = 0;
	uint64_t drawSourceSequence = 0;
	bool drawCadenceRepeat = false;
	bool drawUploadAttempted = false;
	bool drawUploadReused = false;
	bool drawUploadedRgbRaw = false;
	bool drawRgbCpuFallback = false;
	bool vpUploadedRgbCpuFallback = false;
	VpvUploadedRepr vpUploadedRepr;
	VideoFrameFormatterOutputContract drawRgbCpuContract{};
	GpuRgbUnpack::RangeOverride drawRgbRange = GpuRgbUnpack::RangeOverride::Auto;
	uint8_t drawFileNominalRange = 0;
	GpuRgbUnpack::RangeOverride EffectiveDrawRgbRange() const
	{
		if (drawRgbRange != GpuRgbUnpack::RangeOverride::Auto)
			return drawRgbRange;
		if (drawFileNominalRange == FileFrameTiming::kNominalRangeFull)
			return GpuRgbUnpack::RangeOverride::Full;
		if (drawFileNominalRange == FileFrameTiming::kNominalRangeLimited)
			return GpuRgbUnpack::RangeOverride::Limited;
		return GpuRgbUnpack::RangeOverride::Auto;
	}
	std::atomic<uint64_t> publishedFrameGeneration{ 0 };
	std::atomic<uint64_t> publishedFormatKey{ 0 };
	std::atomic<uint8_t> publishedDrawFileNominalRange{ 0 };
	// F45: lock-free cached scene-cut flag sampled in PlanOutputs outside r.m_queueMutex so
	// TryResolveQueueTarget never invokes SkeletonModule::SceneOf / st.sceneMutex under m_queueMutex.
	std::atomic<bool> lastPlannedSceneCut{ false };
	std::string unknownSourceRangeLogged;
	bool drawNativeRgbUpload = false;
	bool lastLossless422Upload = false;
	bool lastRawFullRange = false;
	LibplaceboVideoRenderer* ownerRenderer = nullptr;
	int64_t entranceStartQpc = 0;
	uint64_t currentFrameCounter = 0;
	int64_t currentCallbackQpc = 0;
	// Sub-ms QPC exit-latency gauge state for Vpv::Renderer::ExitLatencyMs() on VP-V pathway.
	std::atomic<int64_t> dequeuedTimingTimestamp{ 0 };
	std::atomic<bool> hasDequeuedTimingTimestamp{ false };
	std::atomic<double> vpvExitLatencyMs{ -1.0 };
	// M7: count DV 12-bit ShareViewOf12 refusals on the render-entrance tap path (mirrors P1CpuFill).
	std::atomic<uint64_t> dv12TapFallbacks{ 0 };
	// M8: per-instance cache for VP_TEST_RENDER_HOLD_MS (replaces static thread_local globals).
	bool testRenderHoldLoaded = false;
	uint64_t testRenderHoldGen = 0;
	uint32_t testRenderHoldMs = 0;
	std::function<bool()> dejudderNextFrameArrived;

	// ---- Adapters & bindings (destroyed in reverse order BEFORE the members above!) ----
	EntranceSegment::HostAdapter<ImplState> entranceHost{ *this };
	EntranceSegment::Segment entrance{ entranceHost, EntranceBindings() };
	VpMotion::DejudderView dejudderView{
		dejudderPolicy,
		dejudderEstimatedSequence,
		[](void* self, const char* why) { static_cast<ImplState*>(self)->DejudderHold(why); },
		this
	};
	VpMotion::PhaseTimelineView phaseTimelineView{ dejudderPolicy };
	VpMotion::DejudderHostBinding dejudderBinding{
		this,
		VpMotion::DejudderBindingSpec{
			&dejudderView,
			&phaseTimelineView,
			[](void* self, RendererExtension::OutputPlan& plan) {
				return static_cast<ImplState*>(self)->PlanVpOutputs(plan);
			},
			[](void* self) {
				static_cast<ImplState*>(self)->dejudderPolicy.vpQueueErrorReset.store(
					true, std::memory_order_release);
			},
			this
		}
	};
	// Stage 2 capture-only host binding: CaptureImplHost::ReleaseGpu() frees capture GPU resources
	// only; Stage 3 in LvrHostTeardown.cpp owns the 16 post-worker host GPU releases.
	Vpv::Capture::HostBinding captureBinding{ this, Vpv::Capture::MakeCaptureOnlyHost(*this) };
	// S8 state anchor: LAST member (destroyed first, before captureBinding).
	Vpv::HostState vpv;

	// ---- Inline convenience predicates ----
	bool EntranceOnce() const { return entrance.Once(); }
	bool EntranceOnceCrossfading() const { return rebaseFade < 1.0 && !temporalRenderer.Active(); }
	bool RenderAheadActive() const { return vpvSettings.renderAhead && !renderAheadBudgetVeto; }
	VpSkeleton::Admission::LatencyMode EffectiveLatencyMode() const
	{
		if (pipelineSlots.OriginalPathway() || !pipelineSlots.Runs(PipelineSlots::Id::InputQueueTiming))
			return VpSkeleton::Admission::LatencyMode::Standard;
		return static_cast<VpSkeleton::Admission::LatencyMode>(
			activeLatencyMode.load(std::memory_order_acquire));
	}
	bool EffectiveLowLatency() const
	{
		if (pipelineSlots.OriginalPathway())
			return queueProfileLowLatency.load(std::memory_order_acquire);
		return queueProfileLowLatency.load(std::memory_order_acquire) ||
			VpQueueTiming::IsLowLatencyMode(EffectiveLatencyMode());
	}
	void SyncEffectiveLowLatency()
	{
		lowLatencyQueueActive.store(EffectiveLowLatency(), std::memory_order_release);
	}
	int EffectiveTdLookaheadFrames() const
	{
		if (pipelineSlots.OriginalPathway() || vpvSettings.temporalDetail == "off" ||
			TdV2::TdHostConnection::HasTemporalDetailSlotOff(&vpvSettings))
			return DelayBudget::kDesignDepth;
		if (VpQueueTiming::IsLowLatencyMode(EffectiveLatencyMode()))
			return DelayBudget::kDesignDepth;
		return TdV2::ClampLookaheadFrames(vpvSettings.tdLookaheadFrames);
	}
	std::string LowLatencyStatusShown() const
	{
		std::lock_guard<std::mutex> guard(lowLatencyStatusMutex);
		return lowLatencyStatus;
	}
	std::string GrainSeparationStatusShown() const
	{
		return grainSeparationHost.StatusShown();
	}
	std::string OutputDepthStatusShown() const
	{
		std::lock_guard<std::mutex> guard(outputDepthStatusMutex);
		return outputDepthStatus;
	}
	void SyncGrainSeparationConfig(const RendererSettingsExtension& settings);
	void OfferGrainSeparationFrame(const pl_frame& renderImage, uint64_t sourceSequence, double sourceRateHz, bool discontinuity, bool isPreOffer = false);
	void SyncGrainSeparationStatusAndFallbacks();
	void InvalidateOutputDepthCache();
	void ReleaseOutputDepthState();
	OutputDepthPolicy::OutputDepthDecision ResolveAndApplyOutputDepth(pl_frame& primaryTarget, pl_frame* secondaryTarget = nullptr);
	void ResetLowLatencyState(bool releaseFallbacks);

	// ---- Thin Bill forwarding helpers ----
	bool RecreateSwapchain(bool blit, bool suppressLimited, const char* reason)
	{
		return bill.RecreateSwapchain(blit, suppressLimited, reason);
	}
	void EnsureAutoLimitedFallback(const char* trigger)
	{
		bill.EnsureAutoLimitedFallback(trigger);
	}
	void LoadDisplayLut(const BillActiveSettingsView&, bool forceReload = false)
	{
		bill.LoadDisplayLut(forceReload);
	}
	void LoadDisplayLut(bool forceReload = false)
	{
		bill.LoadDisplayLut(forceReload);
	}
	bool ReadR10Texture(
		ID3D11Texture2D* backbuffer,
		std::vector<uint32_t>& pixels,
		D3D11_TEXTURE2D_DESC& desc,
		std::string& err)
	{
		return bill.ReadR10Texture(backbuffer, pixels, desc, err);
	}

	// ---- Method declarations (implemented in LvrHostAccess.inl & refactored .inl files) ----
	void FlushDejudderHolds();
	void DejudderHold(const char* why);
	bool EarlyRequested() const;
	bool EarlyActive() const;
	void CaptureApplySettings();
	void CaptureReleaseGpu();
	bool CaptureConvert(RendererExtension::ConvertContext& cc);
	void CaptureAfterPublish(RendererExtension::PublishView& pv);
	bool UnpackRgbPayload(
		const ConvertedPayload& payload,
		int width,
		int height,
		bool bt2020,
		pl_tex& rgb,
		pl_tex& luma);
	void EngageRgbCpuConversionRow();
	void ReleaseRgbCpuConversionRow();
	bool UnpackRgbOnCpu(const ConvertedPayload& payload, const VideoState& state);
	bool UnpackRgbFrameOnCpu(const VideoFrame& frame, VideoFrameEncoding encoding, const VideoState& state);
	bool UnpackDolbyVisionOnCpu(
		const ConvertedPayload& payload,
		int width,
		int height,
		std::vector<BYTE>& pixels);
	bool UnpackRawPayload(
		const ConvertedPayload& payload,
		int width,
		int height,
		pl_tex (&planes)[2],
		bool sessionFallback = true);
	// Fix soak-shader: one call per picture from the entrance planner (MotionWarmupHost.inl).
	void PlanMotionWarmup(const pl_frame& renderImage, const pl_frame& target);
	// The motion engine is wanted but its shaders are not compiled yet (the warm-up gate holds the estimate, visibly).
	bool MotionEstimateHeld();
	void NoteLiveHooks(const std::vector<const pl_hook*>& hooks, const pl_hook* nls);
	void PlanEntrance(
		pl_frame& renderImage,
		pl_frame& target,
		const pl_frame& image,
		uint64_t sourceSequence,
		double captureRateHz,
		double nominalSourceRateHz,
		const VideoState& state);
	void ResetEntrancePlan();
	void ResetDetailRestoreParams();
	bool EntranceOnceSnapshotFor(uint64_t aSequence) const;
	bool EntranceOnceFieldAhead(uint64_t aSequence, uint64_t bSequence, std::string& why);
	bool DejudderLiveFieldFor(uint64_t sequence) const;
	double TimelineDisplayHz() const;
	void PrepareVpPhasePicture(
		uint64_t sourceSequence,
		uint64_t nextSourceSequence,
		bool lossless422,
		bool fullRange);
	bool VpStageBFrame(
		uint64_t sourceSequence,
		uint64_t nextSourceSequence,
		bool phaseUploadable,
		bool lossless422Upload,
		bool fullRange);
	template<class AsADone>
	bool DrawVpPhasePicture(
		const pl_frame& source,
		const pl_frame& image,
		pl_frame& frame,
		uint64_t sourceSequence,
		uint64_t nextSourceSequence,
		bool& entranceOnceDone,
		bool& bAlreadyA,
		const AsADone& bAsADone);
	MotionConfig::Settings ResolveMotionEngine(bool fileMotionOff);
	bool PlanVpOutputs(RendererExtension::OutputPlan& plan);
	void NoteTimelinePlanned(bool planned);
	void RegisterDejudderCacheFrame(
		const pl_frame& target,
		const pl_frame& renderImage,
		const SubtitleCutPasteGeometry& relocatedSubtitle,
		bool subtitleCompositionSucceeded,
		bool nlsSubmitted,
		bool cadenceRepeat,
		uint64_t sourceSequence);
	void PublishDejudderStatus(bool force = false);
	void ReleaseDejudder();
	void BuildSigmaDeltaVectorsWithoutExtras(uint64_t sourceSequence, uint64_t nextSourceSequence);
	void UpdatePipelineSlots(const RendererSettingsExtension& settings);
	void OrderFrameSlotHooks();
	void ReportRenderErrors();
	void RunDejudderPolicy(const DejudderEstimateCall& call);
	static VpvPreparedAnalysisFrame PrepareFrameAnalysis(
		const VideoFrame& frame,
		const VideoState& state,
		const std::shared_ptr<const ConvertedPayload>& converted,
		const std::shared_ptr<LibplaceboVideoRenderer::QueuedFrame::AnalysisPayload>& cache,
		AnalysisSourceProfile profile,
		uint64_t generation,
		bool rendererUsesNative = false,
		bool converted422 = false,
		const char** failureReason = nullptr,
		AnalysisLumaRange sourceRangeOverride = AnalysisLumaRange::Unknown);
	bool TakeNextPlanes(
		const std::shared_ptr<const ConvertedPayload>& payload,
		uint64_t sourceSequence,
		int width,
		int height,
		int chromaHeight,
		size_t rowBytes,
		bool flipped,
		pl_plane* out);
	bool RunDejudderEstimate(
		const Dejudder::Planes& a,
		const Dejudder::Planes& b,
		uint64_t aSequence,
		uint64_t bSequence,
		bool ahead = false,
		uint64_t* outUsedEpoch = nullptr);
	void NoteLaneAheadHost();   // CFA-3B: binds the slot job's matcher + ring once, then the per-frame decision (VectorEngineEstimate.inl)
	void UpdateDejudderEstimate(
		const std::shared_ptr<const ConvertedPayload>& next,
		const std::shared_ptr<const ConvertedPayload>& current,
		const VideoFrameFormatterOutputContract& contract,
		int width,
		int height,
		size_t rowBytes,
		int chromaHeight,
		bool lossless422,
		bool flipped,
		uint64_t sourceSequence,
		bool cadenceRepeat,
		bool nativeRgb,
		bool interlaced,
		double sourceHz,
		uint64_t nextSourceSequence);
	void ConfigureIntentInterpreter();
	void ConfigureIntentMotion();
	void ConfigureIntentAmbient();
	double IntentTargetBlackNits(uint64_t sourceSequence);
	double EaseBlackShare(double measured, bool haveMeasurement);
	void EvaluateIntentBlackDisplay(const SceneDescriptor& scene, const DisplayProfile& display);
	static double LedDisplayGamma(enum pl_color_transfer transfer);
	bool PresentCalibrationPattern();
	// F131: render one neutral non-video frame on the swapchain before raising projector light on idle restore.
	bool PresentNeutralIdleFrame();
	// B5 S2 (F131): PRE_OUTPUT hook capturing the pre-compensation picture (gain == 1.0) into lastPreCompPictureTex.
	static pl_hook_res CapturePreCompPictureHook(void* priv, const pl_hook_params* params);
	const pl_hook* PreCompCaptureHook();
	static double RenderAheadNow();
	void RenderAheadBreak();
	void ResetRenderAheadGate(const char* why);
	static double OpenLoopGridVsync(double displayHz, double now, double qpcFrequency);
	void ResolveRenderAheadTimers();
	int UpdateRenderAheadGate(
		double now,
		double sourcePeriod,
		double displayPeriod,
		bool late,
		int maxExtras);
	UINT DejudderExtrasBetween(UINT from, UINT to) const;
	void AdjustSampleForDejudderExtras(
		AlphaDxgiPresentationSample& sample,
		IDXGISwapChain* native) const;
	double RenderAheadChainRatio() const;
	uint64_t DisplayLutSignature() const;
	OpenLoopDisplayRate::Choice SelectDejudderDisplayRate();
	void UpdateRenderAheadBudget(double captureRateHz);
	void CheckRenderAheadChainDepthLocked();
	VpRepeatReuse::VpContext RepeatReuseContext(const pl_frame& image, const pl_frame& target);
	bool MotionVectorsRun() const;
	bool DitherVectorsSupported() const;
	static bool SameGeometry(const DejudderRendered::Geometry& a, const DejudderRendered::Geometry& b);
	float AdaptiveFallbackFramePeriod() const;
	Dejudder::Settings RenderedWarpSettings(int outputHeight) const;
	double SourceRateHz(const VideoState& state) const;
	// F11/F141: normalize captureRateHz to locked pulldownFilmHz when present across all host hooks.
	static double EffectiveCaptureRateHz(const ImplState& s, double captureRateHz, double fallbackHz) noexcept
	{
		const double baseHz = captureRateHz > 0.0 ? captureRateHz : fallbackHz;
		return Vpv::MotionHost::SourceRateHz(s.pulldownFilmHz, baseHz);
	}
	void RequestMotionInvalidate(MotionValidity::Cause cause);
	void ApplyResyncLibplaceboFlush(uint64_t sourceSequence);
	VectorDemand::Input VectorDemandInput(bool interlaced) const;
	void ApplyMotionInvalidate();
	void EnsureRebaseDispatch();
	void TagSlotHooks(size_t start, PipelineSlots::Id slot);
	void EngageFallback(const char* id, const std::string& reason);
	void ReleaseFallback(const char* id);
	void SyncFallback(const FallbackCatalog::Decision& decision);
	CustomHookChain::Loader GlslHookLoader();
	void MaybeReloadDisplayLut();
	static bool IsSigmaDeltaRule(const ConfiguredShaderRule& rule);
	static std::vector<ConfiguredShaderRule> TemporalDitherSelection(
		const std::vector<ConfiguredShaderRule>& requested,
		const std::string& mode);
	NlsMaskMapping::Mapping KnownNlsMapping() const;
	static void SetNlsSampling(const struct pl_hook* hook, bool catmull);
	void PublishCustomShaderStatus();
	EntranceSegment::Bindings EntranceBindings();
	void PlanMotionProducer();
};

struct VpvHostAccess::RendererState : public Vpv::Ingress::IngressState
{
	using QueuedFrame = LibplaceboVideoRenderer::QueuedFrame;
	using QueueHold = QueueTimingPolicy::HoldPlan;

	// F131: lifetime-safe bridge allowing LedDriveModule's idle worker thread to wake RenderLoop for
	// one neutral non-video repaint without raw RendererState* UAF across ParkForHoldover / teardown.
	struct IdleRepaintBridge
	{
		std::mutex mutex;
		bool alive = true;
		std::atomic_bool pending{ false };
		std::mutex* queueMutex = nullptr;
		std::condition_variable* queueChanged = nullptr;
	};

	explicit RendererState(LibplaceboVideoRenderer& billRenderer)
		: bill(billRenderer)
		, m_dynamicDrive(billRenderer.m_stateMutex)
		, m_idleRepaintBridge(std::make_shared<IdleRepaintBridge>())
		, m_ingressBinding(
			&billRenderer,
			&RendererState::IngressDecideThunk,
			this,
			&RendererState::QueueTargetThunk,
			&RendererState::IngressFaultThunk)
	{
		m_idleRepaintBridge->queueMutex = &billRenderer.m_queueMutex;
		m_idleRepaintBridge->queueChanged = &billRenderer.m_queueChanged;
	}

	~RendererState();

	RendererState(const RendererState&) = delete;
	RendererState& operator=(const RendererState&) = delete;

	// ---- Reference to Bill's LibplaceboVideoRenderer and its members ----
	LibplaceboVideoRenderer& bill;
	std::mutex& m_stateMutex = bill.m_stateMutex;
	std::mutex& m_queueMutex = bill.m_queueMutex;
	std::condition_variable& m_queueChanged = bill.m_queueChanged;
	std::deque<QueuedFrame>& m_frameQueue = bill.m_frameQueue;
	std::atomic<::RendererState>& m_state = bill.m_state;
	ITimingClock*& m_timingClock = bill.m_timingClock;
	HWND& m_videoHwnd = bill.m_videoHwnd;
	VideoStateComPtr& m_videoState = bill.m_videoState;
	std::atomic<uint64_t>& m_droppedFrames = bill.m_droppedFrames;
	std::atomic<uint64_t>& m_missingFrameStateDrops = bill.m_missingFrameStateDrops;
	std::atomic<uint64_t>& m_frameCounter = bill.m_frameCounter;
	std::atomic<double>& m_measuredFrameRate = bill.m_measuredFrameRate;
	std::atomic<double>& m_presentationTargetLeadMs = bill.m_presentationTargetLeadMs;
	std::atomic_bool& m_presentationTargetTimingKnown = bill.m_presentationTargetTimingKnown;
	std::atomic<size_t>& m_activePictureLookaheadFrames = bill.m_activePictureLookaheadFrames;
	std::atomic_bool& m_implInitialized = bill.m_implInitialized;
	uint64_t& m_queueGeneration = bill.m_queueGeneration;
	bool& m_stopRequested = bill.m_stopRequested;
	bool& m_useFrameQueue = bill.m_useFrameQueue;
	size_t& m_frameQueueMaxSize = bill.m_frameQueueMaxSize;
	size_t& m_frameQueueDesiredDepth = bill.m_frameQueueDesiredDepth;
	const uint32_t& m_callbackGeneration = bill.m_callbackGeneration;
	VideoConversionOverride& m_videoConversionOverride = bill.m_videoConversionOverride;
	std::shared_ptr<const ConfigFile>& m_rendererConfiguration = bill.m_rendererConfiguration;
	std::shared_ptr<const ConfigFile>& m_applicationConfiguration = bill.m_applicationConfiguration;
	std::map<std::string, std::string>& m_manualUnifiedProfiles = bill.m_manualUnifiedProfiles;

	// ---- VP-V outer-renderer state ----
	const uint64_t m_hostInstanceId = VpvHostStore::NextHostInstanceId();
	FileFrameSlotGate m_fileSlotGate;
	Vpv::QueueTiming::TimedFileState m_timedFile;
	std::atomic<int> m_queueDelayBudgetMs{ 0 };
	std::atomic<bool> m_queueDelayBudgetConfigured{ false };
	mutable std::mutex m_queueHoldMutex;
	QueueHold m_queueHold;
	std::string m_queueHoldLogged;
	VpQueueTiming::VpFixedBudgetPolicy m_vpQueuePolicy;
	QueueTimingPolicy::BillQueuePolicy m_upstreamQueuePolicy;
	std::atomic<bool> m_activePictureLookaheadAutomatic{ false };
	std::atomic<uint64_t> m_captureMissedFrames{ 0 };
	std::atomic<bool> m_motionHistoryFixes{ true };
	uint32_t m_repeatPreservingDrops = 0;
	std::atomic<bool> m_queueTimingFixes{ true };
	std::atomic<size_t> m_queueTargetFloor{ 0 };
	std::atomic<ULONGLONG> m_captureMissedLogTick{ 0 };
	uint64_t m_captureMissedLogCount = 0;
	// RC3 / RC5: VP-V capture-thread timestamp-gap & early continuous capture-rate seeding state.
	std::atomic<uint64_t> m_ingressTimestampResetEpoch{ 0 };
	uint64_t m_seenIngressTimestampResetEpoch = 0;
	uint64_t m_prevIngressGeneration = 0;
	timingclocktime_t m_prevIngressTimestamp = 0;
	timingclocktime_t m_earlyRateFirstTimestamp = 0;
	uint64_t m_earlyRateFrameCount = 0;
	bool m_ingressClassifiedBeforeRate = false;
	std::string m_requestedShaderFingerprint;
	LedDrive::DynamicDriveHost m_dynamicDrive;
	std::shared_ptr<IdleRepaintBridge> m_idleRepaintBridge;
	std::atomic<bool> m_lowLatencyQueue{ false };
	std::atomic<bool> m_unattachedOriginalLock{ false };
	std::atomic_bool m_calibrationPatternActive{ false };
	void EndCalibrationPatternsForTeardown(ImplState* implHint = nullptr);
	struct VpvMotionAheadFrame : public QueuedFrame
	{
		double filmHz = 0.0;
		int64_t arrivalQpc = 0;
		bool gapBefore = false;
		bool steadySubRateGap = false;
		bool filmUpdate = false;
		bool pendingEpochBoundary = false;
		VideoFrameEncoding payloadCaptureEncoding = VideoFrameEncoding::UNKNOWN;

		VpvMotionAheadFrame() = default;
		VpvMotionAheadFrame(const QueuedFrame& base)
			: QueuedFrame(base)
		{
		}
	};

	VideoStateComPtr m_motionLastState;
	std::vector<VpvMotionAheadFrame> m_motionAheadFrames;
	std::vector<QueuedFrame> m_sourceAheadFrames;
	struct VpvPendingBypassedAnalysisFrame
	{
		QueuedFrame queued;
		VpvQueuedFrameMeta meta;
		VideoConversionOverride conversionOverride = VideoConversionOverride::VIDEOCONVERSION_NONE;
	};
	struct PendingBypassedAnalysisQueue
	{
		std::vector<VpvPendingBypassedAnalysisFrame> items;
		void Release() noexcept
		{
			for (auto& pending : items)
				pending.queued.frame.SourceBufferRelease();
			items.clear();
		}
		~PendingBypassedAnalysisQueue() noexcept { Release(); }
	};
	PendingBypassedAnalysisQueue m_pendingBypassedAnalysis;
	void ReleasePreviewAheadFrames() noexcept;
	// Pending ingress decision captured by DecideIngress and attached in OnFrameEnqueued (capture thread).
	VpvQueuedFrameMeta m_pendingIngressMeta;
	uint64_t m_pendingIngressGeneration = 0;
	bool m_hasPendingIngressMeta = false;
	uint64_t m_lastObservedCapacityDrops = 0;
	uint64_t m_lastObservedSceneCorrectionDrops = 0;
	bool m_ingressSourceDiscontinuity = false;
	// Last-dequeued frame metadata (writes guarded by m_queueMutex; read under m_queueMutex on capture thread or on render thread).
	VpvQueuedFrameMeta m_currentFrameMeta;
	// Pointer to the Impl currently paired with this renderer (for clean teardown).
	LibplaceboVideoRenderer::Impl* m_boundImpl = nullptr;
	// Narrow test-only key used exclusively by RunQueueFlightCycleForTest when bill.m_impl is null.
	const void* m_testImplKey = nullptr;
	// Unique ConfigFile* cloned for an unattached renderer's build so m_renderThread
	// OnSettingsLoaded enforces Original pathway before PublishSettingsState / ConfigureRenderParams.
	const ConfigFile* m_unattachedBuildConfig = nullptr;
	// Per-renderer VP-V rule context ($source/$ambient/$content/$hdr_inferred + latest Bill lookup).
	mutable std::mutex m_ruleContextMutex;
	Vpv::ProfileRules::RuleVariables m_ruleVariables;
	DisplayRuleExpression::ValueLookup m_lastRuleLookup;
	DisplayRuleExpression::ValueLookup m_lastSnapshotLookup;
	// Wave B (T-A6): one-shot pending per-frame SMPTE ST 2094-40 (HDR10+) metadata from filter/capture ingress.
	mutable std::mutex m_pendingHdr10PlusMutex;
	bool m_hasPendingHdr10Plus = false;
	Hdr10PlusMetadata m_pendingHdr10Plus;
	// Narrow test-only cadence-repeat injection counter (default 0; reset on flush/teardown).
	std::atomic<uint32_t> m_testInjectCadenceRepeats{ 0 };
	// Per-renderer hook fault counters & latched fallback flags (F63; reset on teardown/destroy).
	enum class HookFaultSlot : size_t
	{
		OnFrameDequeued = 0,
		TryPresentCalibrationPattern,
		WaitForDequeueLocked,
		OnConvertedPublished,
		CollectPreviewAhead,
		RunPreviewAheadWalks,
		OnGpuReleased,
		Count
	};
	struct HookFaultState
	{
		std::atomic<uint64_t> count{ 0 };
		std::atomic<bool> fallbackRaised{ false };
		void Reset() noexcept
		{
			count.store(0u, std::memory_order_relaxed);
			fallbackRaised.store(false, std::memory_order_relaxed);
		}
	};
	HookFaultState m_hookFaults[static_cast<size_t>(HookFaultSlot::Count)];
	void ResetHookFaults() noexcept
	{
		for (HookFaultState& st : m_hookFaults)
			st.Reset();
	}
	// Consolidated per-generation queue/flight state (13 fields: frameMeta, backlogRun, 4 in-flight guards,
	// pendingLowLatencyDrop, pendingDequeuedStateTransition, startupSlackOverrideCount, and 4 postRenderBacklog*
	// fields coherently locked under r.m_queueMutex). Declared strictly before m_ingressBinding.
	using QueueFlightState = Vpv::QueueFlight::QueueFlightStateT<VpvQueuedFrameMeta>;
	QueueFlightState m_queueFlight;
	// Deferred restart-path state captured by OnApplyApplicationState when (rendererRestartRequired && implReady)
	// and consumed on the subsequent AfterBuild so in-instance Stop()->Build()->Start() applies the new pathway cleanly.
	struct DeferredRestartState
	{
		bool valid = false;
		bool hasExplicitPathway = false;
		bool candidateOriginalPathway = false;
		bool projectorRuns = false;
		bool lowLatencyQueue = false;
		std::shared_ptr<const ConfigFile> effectiveDriveCandidate;
		std::shared_ptr<const ConfigFile> effectiveDriveSnapshot;
		std::string sourceKind;
	};
	mutable std::mutex m_deferredRestartMutex;
	DeferredRestartState m_deferredRestart;
	// Cold-start / post-Build DynamicDrive attach coordination: AfterBuild runs before RenderLoop sets
	// m_implInitialized = true, so VP-V builds arm m_pendingDynamicDriveAttach for post-Initialize Attach().
	std::atomic<bool> m_pendingDynamicDriveAttach{ false };
	std::atomic<bool> m_hasAcceptedDriveSnapshot{ false };
	std::atomic<bool> m_acceptedDriveProjectorRuns{ false };
	// F43: count of stale-backlog recoveries promoted to immediate skip when planned/elapsed draw exceeds budget.
	mutable std::atomic<uint64_t> m_unaffordableRecoverySkipCount{ 0 };
	// Last member: unregisters before any state above is destroyed.
	Vpv::Ingress::HostBinding m_ingressBinding;

	// ---- Helpers for ImplState access ----
	ImplState* FindImpl() const;
	std::shared_ptr<ImplState> FindImplShared() const;
	ImplState& EnsureImpl() const;

	// ---- Friend-access teardown & queue-flight helpers ----
	static void* BillImplPtr(const LibplaceboVideoRenderer& billRenderer) noexcept;
	static void JoinWorkerThreadsForDestroy(LibplaceboVideoRenderer& billRenderer);
	// Caller must hold r.m_queueMutex (and have checked !fileSource where policy exempts file frames).
	// Pops front() from bill.m_frameQueue, preserves/erases frameMeta & propagates stateTransitionBefore,
	// marks ActivePictureTimeline discarded, releases source buffer, increments m_droppedFrames. Never notifies/logs.
	bool PopFrontWithMetaAndTransitionLocked();
	static int RunQueueFlightCycleForTest(void* outVoid) noexcept;
	static int RunUnaffordableRecoveryForTest(void* outVoid) noexcept;
	static int RunGrainOnEntranceForTest(void* outVoid, size_t outSize) noexcept;
	static int RunGrainPinHostForTest(void* outVoid, size_t outSize) noexcept;
	static const void* EmptyConvertedPayloadPtr() noexcept;

	// ---- Methods implemented in Queue/Ingress/TimedFile/Status .inl files ----
	LedDrive::HostContext DynamicDriveContext() const;
	void IngressHardwareArrival(VideoFrame& videoFrame);
	void IngressClassifyTimestamp(const VideoFrame& videoFrame, uint64_t currentGeneration, bool beforeUpdateRate);
	void IngressCountersBefore();
	void IngressAfterRate(int64_t callbackQpc);
	bool IngressPulldown(RendererExtension::IngressContext& ic);
	static bool IngressDecideThunk(void* self, RendererExtension::IngressContext& ic);
	static void QueueTargetThunk(const void* self, RendererExtension::QueueTargetContext& qc);
	static void IngressFaultThunk(void* self);
	size_t QueueTargetVp() const;
	size_t LockedFilmQueueTarget(size_t desired) const;
	void SetQueueDelayBudget(int totalMs);
	QueueHold CurrentQueueHold() const;
	double CurrentQueueHoldFraction() const;
	bool CurrentQueueHoldTarget(size_t& outTarget, double& outFraction) const;
	const QueueTimingPolicy::IQueueTimingPolicy& QueuePolicy() const;
	void UpdateQueueDelayHold(double sourceRateHz, double signalRateHz);
	int64_t HoldTicksUntilDueLocked() const;
	void WaitForDequeueLocked(
		std::unique_lock<std::mutex>& lock,
		bool wakeOnCalibrationPattern = false);
	void OnTimedVideoFrame(VideoFrame& videoFrame, const FileFrameTiming& timing);
	bool FileFrameSlotFreeLocked() const;
	bool WaitForFileFrameSlot(uint32_t timeoutMs);
	void CancelFileFrameWait();
	int64_t FileHeadTicksUntilDueLocked() const;
	bool GetCalibrationOutput(Calibration::PatternOutputInfo& info) const;
	bool SetCalibrationPattern(const Calibration::PatternRequest& request, CString& reason);
	bool SuspendLedDriveForTest(CString& reason);
	bool StopLedDriveForShutdown();
	void ResumeLedDriveAfterTest();
	bool GetDejudderStatus(CString& status) const;
	bool GetFallbacksStatus(CString& status) const;
	bool GetModuleStatus(const char* module, CString& status) const;
	bool InvokeModuleCommand(const char* module, const char* command, CString& reply);
	bool ToggleDvCompareCapture(CString& status);
	bool GetLedDriveStatus(CString& status) const;
	bool GetSourceResolutionStatus(CString& status) const;
	bool GetContentIntentStatus(ContentIntentStatus& status) const;
	bool GetIntentStatus(IntentStatus& status) const;
	void SetAmbientLux(double lux, bool valid, double nowSeconds);
	void NoteNextFrameHdr10Plus(const Hdr10PlusMetadata& meta);
	bool NoteNextFrameHdr10PlusT35(const uint8_t* data, size_t size);
	void ClearPendingHdr10Plus();
	bool ConsumePendingHdr10Plus(Hdr10PlusMetadata& out);
};

struct VpvHostAccess::ImplFn
{
	static void SyncEarlyUpload(VpvHostAccess::ImplState& self, size_t frameBytes);
	static pl_tex EarlyTexture(
		VpvHostAccess::ImplState& self,
		const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload& payload,
		EarlyUpload::Slot*& slot,
		VpvHostAccess::ImplState::EarlyTake* take = nullptr);
	static void BookUploadTimers(
		VpvHostAccess::ImplState& self,
		pl_tex early,
		const VpvHostAccess::ImplState::EarlyTake& take,
		double startMs);
	static bool UnpackDolbyVisionPayload(
		VpvHostAccess::ImplState& self,
		const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload& payload,
		int width,
		int height,
		pl_tex (&planes)[2],
		bool sessionFallback);
	static void DrainEntranceBeforeRender(VpvHostAccess::ImplState& self);
	static bool EntranceOncePhasePicture(
		VpvHostAccess::ImplState& self,
		const pl_frame& source,
		uint64_t sequence,
		uint64_t nextSequence,
		const pl_frame* image,
		pl_frame& frame,
		const EntranceSegment::OwnedEntrance** heldA = nullptr);
	static bool EntranceOnceExtra(
		VpvHostAccess::ImplState& self,
		const pl_frame& image,
		uint64_t sequence,
		uint64_t nextSequence,
		bool interpolating,
		const ::Dejudder::Planes& a,
		::Dejudder::Planes& processedA,
		::Dejudder::Planes& processedB,
		const pl_frame*& processedFrame);
	static bool RenderCrossfadeMix(
		VpvHostAccess::ImplState& self,
		const pl_frame& from,
		const pl_frame& to,
		const pl_frame& destination,
		const pl_render_params& parameters,
		const pl_color_space* historyColor,
		double weight);
	static bool RunVpPhaseInterpolation(VpvHostAccess::ImplState& self);
	static bool VpTimelineWanted(const VpvHostAccess::ImplState& self);
	static bool VpPhaseDrawn(const VpvHostAccess::ImplState& self, const pl_frame& image);
	static void LogVpTimeline(VpvHostAccess::ImplState& self, const char* what);
	static void WarmIdleMotionEngine(
		VpvHostAccess::ImplState& self,
		const VideoFrameFormatterOutputContract& contract,
		bool lossless422,
		bool nativeRgb);
	static void PollMotionEngineBudget(
		VpvHostAccess::ImplState& self,
		int width,
		int height,
		bool engineHeld);
	static bool QueryMotionEngineBudget(
		VpvHostAccess::ImplState& self,
		uint64_t& usage,
		uint64_t& budget);
	static void LogInterpolationDecision(
		VpvHostAccess::ImplState& self,
		const InterpolationPolicy::Input& in);
	static void LogDejudderAhead(VpvHostAccess::ImplState& self);
	static bool UploadDejudderPlanes(
		VpvHostAccess::ImplState& self,
		const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>& payloadPtr,
		pl_tex (&dst)[2],
		VpvHostAccess::ImplState::DejudderPlaneUpload* upload = nullptr,
		uint64_t sequence = 0);
	static bool EstimateAhead(
		VpvHostAccess::ImplState& self,
		uint64_t sourceSequence,
		uint64_t nextSourceSequence,
		bool renderedPath,
		Vpv::Dejudder::FrameGpuTimingScope* timing = nullptr,
		bool forEntranceOnce = false);
};
using VpvImpl = VpvHostAccess::ImplFn;

namespace VpvHostStore
{
	struct MatchedRule
	{
		const ConfigFile* config = nullptr;
		std::string section;
		std::string name;
		bool contentGated = false;
	};

	struct ThreadSettingsStaging
	{
		std::vector<MatchedRule> matchedRules;
		RendererSettingsExtension lastLoaded;
		std::shared_ptr<const Vpv::TargetShaderPolicy::CustomShaderParamTable> customShaderParams;
		DisplayRuleExpression::ValueLookup activeRuleLookup;
		bool hasLastLoaded = false;
		bool unattachedOriginalLock = false;
		bool allowSettingsLoadInTest = false;
		bool hasPreOverrideBillSettings = false;
		bool preOverridePresentEveryVsync = false;
		std::string preOverrideChromaUpscaler;
		std::string preOverrideDithering;
		int preOverrideSubtitleHoldMs = 0;
		int preOverrideSubtitleNearBarDistance = 0;
		bool billDebandExplicit = true;
	};

	// ---- Out-of-line authoritative storage & accessors (defined once in VpvHostStore.cpp) ----
	// Thread affinity:
	//   - ThreadSettings(): thread-local (UI/Config, VideoState, Render, or Test thread).
	//   - All StoreMutex / map / config-set / lookup functions: cross-thread mutex-guarded.
	//     StoreMutex() is strictly a leaf lock and is NEVER held across ImplState or
	//     RendererState destruction.
	ThreadSettingsStaging& ThreadSettings();
	std::mutex& StoreMutex();
	uint64_t NextHostInstanceId() noexcept;
	DisplayRuleExpression::ValueLookup& LatestRuleLookupStorage();
	void SetLatestRuleLookup(const DisplayRuleExpression::ValueLookup& lookup) noexcept;
	DisplayRuleExpression::ValueLookup LatestRuleLookup() noexcept;
	std::set<const ConfigFile*>& UnattachedBuildConfigSet();
	void RegisterUnattachedBuildConfig(const ConfigFile* cfg);
	void UnregisterUnattachedBuildConfig(const ConfigFile* cfg) noexcept;
	bool IsUnattachedBuildConfig(const ConfigFile* cfg) noexcept;
	std::unordered_map<const void*, std::shared_ptr<VpvHostAccess::ImplState>>& ImplMap();
	std::unordered_map<const LibplaceboVideoRenderer*, std::unique_ptr<VpvHostAccess::RendererState>>& RendererMap();

	VpvHostAccess::ImplState& ImplOf(void* billImpl);
	VpvHostAccess::ImplState* FindImpl(const void* billImpl);
	// Returns an owning shared_ptr so cross-thread ABI/status/ingress/shutdown callers hold
	// ImplState alive across the call even if OnGpuReleased -> DestroyImpl erases it concurrently.
	std::shared_ptr<VpvHostAccess::ImplState> FindImplShared(const void* billImpl);

	// Looks up ImplState under StoreMutex and invokes fn(*impl) while StoreMutex is held so concurrent
	// DestroyImpl() cannot free ImplState mid-call (caller must perform only non-blocking work).
	template <class Fn>
	inline bool WithImplLocked(const void* billImpl, Fn&& fn)
	{
		if (!billImpl)
			return false;
		std::lock_guard<std::mutex> lock(StoreMutex());
		const auto it = ImplMap().find(billImpl);
		if (it == ImplMap().end() || !it->second)
			return false;
		fn(*it->second);
		return true;
	}

	// Atomically removes billImpl from ImplMap() under StoreMutex() and returns the owning
	// shared_ptr so DestroyImpl() can release it outside StoreMutex() without deadlock.
	std::shared_ptr<VpvHostAccess::ImplState> EraseImplSlot(const void* billImpl) noexcept;

	// Kept as a thin inline wrapper delegating storage removal to out-of-line EraseImplSlot():
	// captures implHost (doomed.get()) BEFORE doomed.reset(), destroys outside StoreMutex(),
	// and unconditionally forgets both implHost and billImpl in ExtensionHub.
	inline void DestroyImpl(const void* billImpl) noexcept
	{
		if (!billImpl)
			return;
		std::shared_ptr<VpvHostAccess::ImplState> doomed = EraseImplSlot(billImpl);
		const void* const implHost = doomed.get();
		// Destroy outside StoreMutex so destructors/callbacks cannot deadlock on StoreMutex.
		doomed.reset();
		// The hub keys its host entry, Original-pathway fact, fix switches and current frame by the ImplState address
		// (NotifyLifecycle / NotifyFrame pass ImplState*): forget implHost here so every DestroyImpl-only branch (not
		// just GpuReleased) leaves nothing behind. Idempotent. A host the hub still holds as gpuLive was freed without
		// GpuReleased: said once per destroy, never silent.
		try
		{
			auto& hub = Vpv::Hub::ExtensionHub::Instance();
			if (implHost != nullptr)
			{
				if (hub.HasHost(implHost))
					DebugLog::Log("VP-V host %p destroyed without GpuReleased", implHost);
				hub.ForgetHost(implHost);
			}
			if (billImpl != implHost && hub.HasHost(billImpl))
			{
				DebugLog::Log("VP-V host %p destroyed without GpuReleased", billImpl);
				hub.ForgetHost(billImpl);
			}
		}
		catch (...)
		{
		}
	}

	VpvHostAccess::RendererState& RendererOf(LibplaceboVideoRenderer& billRenderer);
	VpvHostAccess::RendererState* FindRenderer(const LibplaceboVideoRenderer* billRenderer);
	// True while a VP-V RendererState exists for this renderer address. Only Vpv::Renderer creates one (its constructor); a plain
	// LibplaceboVideoRenderer never gets one (every host hook reads the pathway first and a renderer without state is Original).
	bool HasRendererState(const LibplaceboVideoRenderer* billRenderer);
	void DestroyRenderer(const LibplaceboVideoRenderer* billRenderer) noexcept;
}

inline VpvHostAccess::ImplState* VpvHostAccess::RendererState::FindImpl() const
{
	return VpvHostStore::FindImpl(bill.m_impl.get());
}

inline std::shared_ptr<VpvHostAccess::ImplState> VpvHostAccess::RendererState::FindImplShared() const
{
	const void* const key = bill.m_impl.get() ? static_cast<const void*>(bill.m_impl.get()) : m_testImplKey;
	return VpvHostStore::FindImplShared(key);
}

inline VpvHostAccess::ImplState& VpvHostAccess::RendererState::EnsureImpl() const
{
	return VpvHostStore::ImplOf(bill.m_impl.get());
}
