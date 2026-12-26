// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Minimal C++14 seam declaration included once at the top of LibplaceboVideoRenderer.cpp.
// Declares ONLY struct VpvHostAccess and its two concrete RAII guards (zero heavy VP-V
// headers at the top of Bill's TU; zero VP-V members or methods in LibplaceboVideoRenderer
// or LibplaceboVideoRenderer::Impl). Thin template thunks live in src/VP-V/host/LvrHostThunk.inl
// (included once at the bottom of LibplaceboVideoRenderer.cpp), and all heavy compiled bodies
// live in src/VP-V/host/VpvHostImpl.cpp (including VpvHostState.h and LvrHostAccess.inl).

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class ConfigFile;
struct ConfiguredShaderRule;
class IVideoFrameFormatter;
class LibplaceboVideoRenderer;
class VideoFrame;
class VideoState;
struct AlphaDxgiPresentationSample;
struct ID3D11Device;
struct IDXGISwapChain;
struct SceneDetectorResult;
struct VideoFrameFormatterOutputContract;
struct Hdr10PlusMetadata;
struct pl_d3d11_params;
struct pl_frame;
struct pl_hook;
struct pl_render_params;
enum class VideoConversionOverride;
enum class VideoFrameEncoding;
struct IntentStatus;
struct ContentIntentStatus;
struct FileFrameTiming;
extern "C" typedef void(__cdecl* VpDiagnosticHistorySink)(
	void* context, const char* data, size_t length);
namespace MotionConfig
{
	struct Settings;
}
namespace Calibration
{
	struct PatternOutputInfo;
	struct PatternRequest;
}
namespace UnifiedProfileRuntime
{
	struct Snapshot;
}
namespace VpvActivityToast
{
	struct LiveActivitySnapshot;
}
namespace Vpv
{
	struct HostBridge;
	struct LvrStaticHooks;
	namespace Ingress
	{
		class CallbackGate;
	}
}

struct VpvDeviceParamsGuard
{
	void* adapter = nullptr;
	void (*releaseFn)(void*) noexcept = nullptr;

	VpvDeviceParamsGuard() noexcept = default;
	VpvDeviceParamsGuard(void* ptr, void (*fn)(void*) noexcept) noexcept
		: adapter(ptr), releaseFn(fn)
	{
	}
	~VpvDeviceParamsGuard() noexcept { Release(); }
	VpvDeviceParamsGuard(const VpvDeviceParamsGuard&) = delete;
	VpvDeviceParamsGuard& operator=(const VpvDeviceParamsGuard&) = delete;
	VpvDeviceParamsGuard(VpvDeviceParamsGuard&& other) noexcept
		: adapter(other.adapter), releaseFn(other.releaseFn)
	{
		other.adapter = nullptr;
		other.releaseFn = nullptr;
	}
	VpvDeviceParamsGuard& operator=(VpvDeviceParamsGuard&&) = delete;

	void Release() noexcept
	{
		if (adapter && releaseFn)
		{
			void* ptr = adapter;
			adapter = nullptr;
			releaseFn(ptr);
		}
	}
};

struct VpvS3FrameGuard
{
	void* host = nullptr;
	void (*releaseFn)(void*) noexcept = nullptr;

	VpvS3FrameGuard() noexcept = default;
	VpvS3FrameGuard(void* ptr, void (*fn)(void*) noexcept) noexcept
		: host(ptr), releaseFn(fn)
	{
	}
	~VpvS3FrameGuard() noexcept { Release(); }
	VpvS3FrameGuard(const VpvS3FrameGuard&) = delete;
	VpvS3FrameGuard& operator=(const VpvS3FrameGuard&) = delete;
	VpvS3FrameGuard(VpvS3FrameGuard&& other) noexcept
		: host(other.host), releaseFn(other.releaseFn)
	{
		other.host = nullptr;
		other.releaseFn = nullptr;
	}
	VpvS3FrameGuard& operator=(VpvS3FrameGuard&&) = delete;

	void Release() noexcept
	{
		if (host && releaseFn)
		{
			void* ptr = host;
			host = nullptr;
			releaseFn(ptr);
		}
	}
};

struct VpvHostAccess
{
	struct ImplState;
	struct RendererState;
	struct ImplFn;

	// ---- Static LVR hook registration & test settings-dump helpers (compiled in VpvHostImpl.cpp) ----
	static Vpv::HostBridge BuildHostBridge(void* rawImpl);
	static void RegisterStaticHooksFromLvr() noexcept;
	static void RegisterLvrStaticHooks(const Vpv::LvrStaticHooks& hooks) noexcept;
	static bool BeginTestSettingsLoad() noexcept;
	static void EndTestSettingsLoad(bool previous) noexcept;
	static std::string GetStagedVpvFingerprint(bool includeLive);
	static void AppendStagedVpvSettingsDump(std::ostream& out);
	static std::string DescribeStagedVpvSettings(
		const std::string& motionFingerprint,
		const std::string& rule);

	// ---- S6: Settings load & display-rule tracking ----
	static void OnProfileRuleApplied(
		const ConfigFile& config,
		const std::string& section,
		const std::string& ruleName);

	static void OnSettingsLoaded(
		const ConfigFile& config,
		bool& presentEveryVsync,
		std::string& chromaUpscaler,
		std::string& dithering,
		int& subtitleHoldMs,
		int& subtitleNearBarDistance);

	template<class SettingsT>
	static void OnSettingsLoaded(const ConfigFile& config, SettingsT& settings);

	// ---- S7: GPU & queue lifecycle ----
	static VpvDeviceParamsGuard PrepareGpuDevice(void* h, pl_d3d11_params& deviceParams);

	template<class HostImpl, class DeviceParamsT>
	static VpvDeviceParamsGuard PrepareGpuDevice(HostImpl& h, DeviceParamsT& deviceParams);

	static void OnGpuCreated(void* h, const void* gpu, ID3D11Device* device);

	template<class HostImpl, class GpuT>
	static void OnGpuCreated(HostImpl& h, GpuT gpu, ID3D11Device* device);

	static void OnGpuReleased(void* h);

	template<class HostImpl>
	static void OnGpuReleased(HostImpl& h);

	// ---- Downgrade notify hooks (grant HOOK-P3-CFD-SWEEP-NOTIFY): notify-only, no-ops on the Original pathway ----
	// After Bill's refresh-rate switch attempt: input rate, interlaced flag and whether the switch was asked for.
	static void OnRefreshSwitchDone(void* h, double inputHz, bool interlaced, bool switchWanted);

	template<class HostImpl, class StateT>
	static void OnRefreshSwitchDone(HostImpl& h, const StateT& state, bool switchWanted);

	// A copy of the counters Bill's own TakeDiagnostics just returned (VP-V never calls TakeDiagnostics itself).
	static void OnSubtitleWorkerWindow(void* h, uint64_t failed, uint64_t dropped, uint64_t expired);

	template<class HostImpl>
	static void OnSubtitleWorkerWindow(HostImpl& h, uint64_t failed, uint64_t dropped, uint64_t expired);

	// CF-C LUT: ConfigureDisplayLutForTarget, right after Bill's target.lut resets. True = VP's calibration LUT stage
	// takes the LUT this frame (target.lut stays empty; the caller returns). False on the Original pathway before
	// anything is touched, and whenever libplacebo's target LUT applies.
	static bool TakeDisplayLut(void* h, pl_frame& target);

	template<class HostImpl>
	static bool TakeDisplayLut(HostImpl& h, pl_frame& target);

	// CF-C SHADERSEL: Bill's SetConfiguredShaderSelection hands VP-V the resolved selection (notify only).
	static void StageShaderSelectionOnOriginal(void* h, const std::string& selector,
		const std::vector<ConfiguredShaderRule>& selection);

	static void OnShaderSelection(void* h, const std::string& selector,
		const std::vector<ConfiguredShaderRule>& selection);

	template<class HostImpl>
	static void OnShaderSelection(HostImpl& h, const std::string& selector,
		const std::vector<ConfiguredShaderRule>& selection);

	static void OnQueueFlush(
		LibplaceboVideoRenderer& r,
		uint64_t generation,
		const char* reason);

	static void OnBacklogDrop(
		LibplaceboVideoRenderer& r,
		size_t droppedFrames);

	static void OnStateAccepted(
		LibplaceboVideoRenderer& r,
		bool materialSourceTransition);

	// ---- S1: Ingress & conversion ----
	static bool DecideIngress(
		LibplaceboVideoRenderer& r,
		VideoFrame& videoFrame,
		const void* frameStatePtr);

	template<class VideoStatePtrT>
	static bool DecideIngress(
		LibplaceboVideoRenderer& r,
		VideoFrame& videoFrame,
		const VideoStatePtrT& frameState);

	static void OnFrameEnqueued(LibplaceboVideoRenderer& r, void* queuedFramePtr);

	template<class QueuedFrameT>
	static void OnFrameEnqueued(
		LibplaceboVideoRenderer& r,
		QueuedFrameT& queued);

	static bool ConvertFrame(
		LibplaceboVideoRenderer& r,
		const VideoFrame& frame,
		const void* statePtr,
		void* convertedPtr,
		std::string& error);

	template<class VideoStatePtrT, class ConvertedPtrT>
	static bool ConvertFrame(
		LibplaceboVideoRenderer& r,
		const VideoFrame& frame,
		const VideoStatePtrT& state,
		ConvertedPtrT& converted,
		std::string& error);

	static void OnConvertedPublished(
		LibplaceboVideoRenderer& r,
		bool ok,
		const VideoFrame& frame,
		const void* statePtr,
		uint64_t sequence);

	template<class VideoStatePtrT>
	static void OnConvertedPublished(
		LibplaceboVideoRenderer& r,
		bool ok,
		const VideoFrame& frame,
		const VideoStatePtrT& state,
		uint64_t sequence);

	// ---- S2: RenderLoop lookahead, dequeue, output planning & queue target ----
	static void CollectPreviewAhead(LibplaceboVideoRenderer& r);
	static void CollectPreviewAheadForArrival(LibplaceboVideoRenderer& r);
	static void CollectPreviewAheadImpl(LibplaceboVideoRenderer& r, bool recordQueueHistogram);
	static void RunPreviewAheadWalks(LibplaceboVideoRenderer& r);

	static void OnFrameDequeued(LibplaceboVideoRenderer& r, const void* statePtr, const VideoFrame& frame, uint64_t sourceSequence, uint64_t frameGeneration);
	template<class VideoStatePtrT>
	static void OnFrameDequeued(LibplaceboVideoRenderer& r, const VideoStatePtrT& state, const VideoFrame& frame, uint64_t sourceSequence, uint64_t frameGeneration);
	static MotionConfig::Settings ResolveMotionEngine(LibplaceboVideoRenderer& r, const MotionConfig::Settings& billMotion);
	static bool TryResolvedMotionSettings(const LibplaceboVideoRenderer& r, MotionConfig::Settings& out);
	// Begins the temporal renderer with VP-V's resolved motion settings; false (nothing done) means Bill's own Begin runs.
	static double EffectiveCaptureRateHz(void* h, double captureRateHz, double fallbackHz);
	template<class VideoStatePtrT>
	static bool BeginResolvedMotion(LibplaceboVideoRenderer& r, double captureRateHz, const VideoStatePtrT& state,
		uint64_t epoch, uint64_t sequence, double pts, bool discontinuity, bool subtitleComposition, bool cadenceRepeat);
	// True when VP-V leaves the display-repeat cadence to Bill's rule; false when VP's own timeline schedules the refreshes.
	static bool KeepsDisplayRepeat(LibplaceboVideoRenderer& r, bool presentEveryVsync, bool mixing);
	static bool VpSchedulesRefreshes(LibplaceboVideoRenderer& r);
	static bool StageVpPhaseFrame(void* h, uint64_t sourceSequence, const pl_frame& image, bool nativeRgbUpload, bool lossless422Upload);
	static void AdjustPresentSample(void* h, AlphaDxgiPresentationSample& sample, IDXGISwapChain* nativeSwapchain);
	static bool TryPresentCalibrationPattern(LibplaceboVideoRenderer& r);
	static bool WaitForDequeueLocked(LibplaceboVideoRenderer& r, std::unique_lock<std::mutex>& lock, bool alreadyReady, bool wakeOnCalibrationPattern);

	static void PlanOutputs(LibplaceboVideoRenderer& r, uint64_t sourceSequence, uint64_t frameGeneration,
		double captureRateHz, const void* statePtr, const VideoFrame& frame, const void* convertedPayloadPtr,
		size_t queueDepthAfterDequeue, size_t desiredQueueDepth);
	template<class VideoStatePtrT, class ConvertedPayloadPtrT>
	static void PlanOutputs(LibplaceboVideoRenderer& r, uint64_t sourceSequence, uint64_t frameGeneration,
		double captureRateHz, const VideoStatePtrT& state, const VideoFrame& frame,
		const ConvertedPayloadPtrT& convertedPayload, size_t queueDepthAfterDequeue, size_t desiredQueueDepth);

	// Original: false (Bill's own formula stands). VP-V: out = RendererExtension::ResolveQueueTarget over Bill's formula.
	static bool TryResolveQueueTarget(const LibplaceboVideoRenderer& r, size_t& out);

	// GRANT-CONVERSION-WINDOW: expands conversion preparation window by +1 while delay hold is active.
	static size_t ConversionWindowTarget(
		const LibplaceboVideoRenderer& r,
		size_t billTarget) noexcept;

	// ---- S3 / S4 / S5: RenderLocked upload, analysis, entrance, hooks, draw, present ----
	static bool PrepareRawPayload(
		void* h,
		const VideoState& state,
		const void* convertedPayloadPtr,
		VideoFrameFormatterOutputContract& formattedContract);

	template<class HostImpl, class ConvertedPayloadPtr>
	static bool PrepareRawPayload(
		HostImpl& h,
		const VideoState& state,
		const ConvertedPayloadPtr& convertedPayload,
		VideoFrameFormatterOutputContract& formattedContract);

	static bool ConsumeSceneDetectorSentinel(void* h) noexcept;

	static SceneDetectorResult AnalyzeScene(
		void* h,
		bool cadenceRepeat,
		const void* analysisSourcePtr,
		// PRECISION-OK 119#1: byte-addressable pointer to 16-bit P010 luma rows (p010RowBytes)
		const uint8_t* yPixels,
		int width,
		int height,
		size_t p010RowBytes,
		uint64_t sourceSequence,
		int64_t timingTimestamp,
		uint64_t sceneDetectorGeneration,
		const VideoState& state,
		bool enabled);

	// Returns false (out untouched) on the Original pathway: Bill's own scene-detector lines follow the call.
	// Returns true with out set on the VP-V pathway.
	template<class HostImpl, class AnalysisSourceT>
	static bool AnalyzeScene(
		HostImpl& h,
		SceneDetectorResult& out,
		bool cadenceRepeat,
		const AnalysisSourceT& analysisSource,
		// PRECISION-OK 119#1: byte-addressable pointer to 16-bit P010 luma rows (p010RowBytes)
		const uint8_t* yPixels,
		int width,
		int height,
		size_t p010RowBytes,
		uint64_t sourceSequence,
		int64_t timingTimestamp,
		uint64_t sceneDetectorGeneration,
		const VideoState& state,
		bool enabled);

	static void RestoreLockedBillChroma(void* h);

	// HIGH-1: drains GPU / D3D11 resource releases deferred by off-render-thread SettingsApplied(code != 0)
	// on the render thread even while on the Original pathway (single atomic load in steady-state Original).
	static void DrainOriginalPathwayRenderThreadIfPending(void* h);

	// Records Bill's projected deband (strength, auto flag, render params) right after Bill's projection;
	// runs before the Original early return so the snapshot is always current.
	static void CaptureBillDeband(void* h, const std::string& debandStrength, bool debandIsAuto);

	static void ApplyRenderParameters(
		void* h,
		const std::string& chromaUpscaler);

	template<class HostImpl, class SettingsT>
	static void ApplyRenderParameters(
		HostImpl& h,
		const SettingsT& settings);

	static std::unique_ptr<IVideoFrameFormatter> TryCreateAlphaFormatter(
		VideoFrameEncoding encoding,
		bool dolbyVisionTunnel);

	static bool FillNativeAnalysisBytes(
		const VideoState& state,
		size_t& nativeBytes,
		size_t& nativeRowBytes);

	template<class StateT, class InputT>
	static bool FillNativeAnalysisBytes(const StateT& state, InputT& input);

	static void AppendProfileDeltaText(const void* h, std::string& changedFields);

	template<class HostImpl>
	static void AppendProfileDeltaText(const HostImpl& h, std::string& changedFields);

	static bool IsExtraTunnelRgbFallback(
		void* h,
		const VideoState& state,
		const void* convertedPayloadPtr);

	template<class HostImpl, class ConvertedPayloadPtr>
	static bool IsExtraTunnelRgbFallback(
		HostImpl& h,
		const VideoState& state,
		const ConvertedPayloadPtr& convertedPayload);

	static bool IsRawRgbUpload(
		void* h,
		const VideoState& state,
		const void* convertedPayloadPtr,
		bool tunnelRgbFallback);

	template<class HostImpl, class ConvertedPayloadPtr>
	static bool IsRawRgbUpload(
		HostImpl& h,
		const VideoState& state,
		const ConvertedPayloadPtr& convertedPayload,
		bool tunnelRgbFallback);

	static int TryUploadRawOrDv(
		void* h,
		const VideoState& state,
		const VideoFrame& videoFrame,
		const void* convertedPayloadPtr,
		int width,
		int height,
		pl_frame& image,
		bool nativeRgbUpload,
		bool lossless422Upload,
		bool tunnelRgbFallback,
		void* statusCtx,
		void (*setIngressStatus)(void*, const std::string&));

	template<class HostImpl, class ConvertedPayloadPtr, class SetStatusFn>
	static int TryUploadRawOrDv(
		HostImpl& h,
		const VideoState& state,
		const VideoFrame& videoFrame,
		const ConvertedPayloadPtr& convertedPayload,
		int width,
		int height,
		pl_frame& image,
		bool nativeRgbUpload,
		bool lossless422Upload,
		bool tunnelRgbFallback,
		const SetStatusFn& setIngressStatus);

	static void FinishUploadedImageRepr(
		void* h,
		const VideoState& state,
		const void* convertedPayloadPtr,
		bool tunnelRgbFallback,
		pl_frame& image);

	template<class HostImpl, class ConvertedPayloadPtr>
	static void FinishUploadedImageRepr(
		HostImpl& h,
		const VideoState& state,
		const ConvertedPayloadPtr& convertedPayload,
		bool tunnelRgbFallback,
		pl_frame& image);

	static void OnEntrance(
		void* h,
		pl_frame& renderImage,
		pl_frame& target,
		const pl_frame& image,
		uint64_t sourceSequence,
		double captureRateHz,
		const VideoState& state,
		const void* convertedPayloadPtr,
		const VideoFrame& videoFrame,
		VideoConversionOverride videoConversionOverride);

	template<class HostImpl, class ConvertedPayloadPtr>
	static void OnEntrance(
		HostImpl& h,
		pl_frame& renderImage,
		pl_frame& target,
		const pl_frame& image,
		uint64_t sourceSequence,
		double captureRateHz,
		const VideoState& state,
		const ConvertedPayloadPtr& convertedPayload,
		const VideoFrame& videoFrame,
		VideoConversionOverride videoConversionOverride);

	static VpvS3FrameGuard CollectFrameHooks(
		void* hostImpl,
		pl_frame& baseTarget,
		pl_frame& renderImage,
		pl_frame& target,
		int width,
		int height,
		bool cadenceRepeat,
		uint64_t frameGeneration,
		uint64_t sourceSequence,
		double captureRateHz,
		const VideoState& state,
		const VideoFrame& videoFrame,
		const void* convertedPayloadPtr,
		void* hdrTrustedPicturePtr,
		void* relocatedSubtitlePtr,
		bool subtitleCompositionSucceeded,
		const pl_hook*& submittedNls,
		pl_render_params& frameParams);

	template<class HostImpl, class ConvertedPayloadPtr, class TrustedPicture, class RelocatedSub>
	static VpvS3FrameGuard CollectFrameHooks(
		HostImpl& h,
		pl_frame& baseTarget,
		pl_frame& renderImage,
		pl_frame& target,
		int width,
		int height,
		bool cadenceRepeat,
		uint64_t frameGeneration,
		uint64_t sourceSequence,
		double captureRateHz,
		const VideoState& state,
		const VideoFrame& videoFrame,
		const ConvertedPayloadPtr& convertedPayload,
		TrustedPicture& hdrTrustedPicture,
		RelocatedSub& relocatedSubtitle,
		bool subtitleCompositionSucceeded,
		const pl_hook*& submittedNls,
		pl_render_params& frameParams);

	static bool IsOriginalPathway(const void* h) noexcept;

	template<class HostImpl>
	static bool IsOriginalPathway(const HostImpl& h) noexcept;

	static bool DrawFrame(
		void* h,
		const pl_frame& source,
		const pl_frame& destination,
		pl_render_params& parameters,
		const pl_frame& image,
		uint64_t sourceSequence,
		bool cadenceRepeat);

	template<class HostImpl>
	static bool DrawFrame(
		HostImpl& h,
		const pl_frame& source,
		const pl_frame& destination,
		pl_render_params& parameters,
		const pl_frame& image,
		uint64_t sourceSequence,
		bool cadenceRepeat);

	static void AfterRender(
		void* h,
		uint64_t sourceSequence,
		uint64_t frameGeneration,
		bool rendered,
		bool retried,
		uint32_t errors);

	template<class HostImpl>
	static void AfterRender(
		HostImpl& h,
		uint64_t sourceSequence,
		uint64_t frameGeneration,
		bool rendered,
		bool retried,
		uint32_t errors);

	static unsigned int PlanPresentInterval(void* h);

	template<class HostImpl>
	static unsigned int PlanPresentInterval(HostImpl& h);

	static void AfterPresent(
		void* h,
		const pl_frame& renderImage,
		const pl_frame& target,
		const pl_render_params& frameParams,
		uint64_t sourceSequence,
		uint64_t frameGeneration,
		bool rendered,
		bool submitted,
		bool cadenceRepeat,
		int64_t swapEndQpc,
		bool targetTimingKnown,
		double& presentationTargetLeadMs,
		double captureRateHz);

	template<class HostImpl>
	static void AfterPresent(
		HostImpl& h,
		const pl_frame& renderImage,
		const pl_frame& target,
		const pl_render_params& frameParams,
		uint64_t sourceSequence,
		uint64_t frameGeneration,
		bool rendered,
		bool submitted,
		bool cadenceRepeat,
		int64_t swapEndQpc,
		bool targetTimingKnown,
		double& presentationTargetLeadMs,
		double captureRateHz);

	// ---- Cross-TU hooks called from Vpv::Renderer (VpvRenderer.cpp) ----
	static Vpv::Ingress::CallbackGate& IngressGate(LibplaceboVideoRenderer& r);
	static void SetUnattachedOriginalLock(LibplaceboVideoRenderer& r, bool locked);
	static void BeginThreadUnattachedLock(const LibplaceboVideoRenderer& r) noexcept;
	static void BeginThreadRuleContext(LibplaceboVideoRenderer& r, VideoState* videoState) noexcept;
	static void BeginThreadRuleContext(
		LibplaceboVideoRenderer& r,
		const UnifiedProfileRuntime::Snapshot& snapshot) noexcept;
	static void ClearThreadStagedSettings() noexcept;
	static void BeforeBuild(LibplaceboVideoRenderer& r);
	static void AfterBuild(LibplaceboVideoRenderer& r);
	static VpvS3FrameGuard BeforeVideoFrame(LibplaceboVideoRenderer& r, VideoFrame& videoFrame);
	static void BeforeStop(LibplaceboVideoRenderer& r) noexcept;
	static void AfterRetire(LibplaceboVideoRenderer& r) noexcept;
	static void BeforeRendererDestroying(LibplaceboVideoRenderer& r) noexcept;
	static void BeforeReset(LibplaceboVideoRenderer& r);
	static void BeforeResetLiveQueue(LibplaceboVideoRenderer& r);
	static void BeforeDisplayChange(LibplaceboVideoRenderer& r);
	static bool IsRebaseWarmupPending(const LibplaceboVideoRenderer& r);
	static bool IsRendererOriginalPathway(const LibplaceboVideoRenderer& r) noexcept;
	static uint64_t GetPostStallResetTelemetrySuppressedUntilForTest(const LibplaceboVideoRenderer& r) noexcept;
	// P6-CUTLAW test seam (VideoProcessorLibplaceboAnalyzeSceneVpvHostForTest): a VP-V ImplState registered under the key `h`
	// on a bridge of dummy objects; false when it cannot be built. Read gives the host's sceneDetector12.AnalysisCount() and whether
	// fallback input.scene_cut_u7_unknown is engaged. Unregister destroys the ImplState and the dummies.
	static bool RegisterSceneTestHost(const void* h, double sourceRateHz) noexcept;
	static bool ReadSceneTestHost(const void* h, uint64_t& billSceneAnalyses, bool& u7UnknownFallbackEngaged) noexcept;
	static void UnregisterSceneTestHost(const void* h) noexcept;
	// CORE-9 test seam: true while a VP-V RendererState exists for `r` (a plain renderer must never have one).
	static bool HasRendererStateForTest(const LibplaceboVideoRenderer& r) noexcept;
	// CORE-9 test seam: the renderer pathway predicate with the Impl looked up by `implKey` instead of r.m_impl (a registered scene test
	// host stands in for a built Impl). A renderer with no RendererState (a plain one) is Original whatever the Impl says.
	static bool IsRendererOriginalPathwayForTest(const LibplaceboVideoRenderer& r, const void* implKey) noexcept;
	// Test seam: the extension host key (the ImplState) of a registered scene test host, with its frame-analysis store owner registered
	// the way settings-apply does (configured off). nullptr when `h` is not registered.
	static const void* PrepareSceneLiveHost(const void* h) noexcept;
	static bool OnVideoStateCheckRebuild(LibplaceboVideoRenderer& r);
	static void OnStateRefused(LibplaceboVideoRenderer& r, const VideoState* refusedState);
	static void AppendActiveCustomShaders(
		const LibplaceboVideoRenderer& r,
		std::vector<CString>& shaders);
	static void AppendPresentationTimingStatus(
		const LibplaceboVideoRenderer& r,
		CString& status);
	static void OnQueueFramePolicyUpdated(LibplaceboVideoRenderer& r);
	static void OnFrameQueueMaxSizeUpdated(LibplaceboVideoRenderer& r);
	static void OnApplyApplicationState(
		LibplaceboVideoRenderer& r,
		const UnifiedProfileRuntime::Snapshot& snapshot,
		bool accepted,
		bool& rendererRestartRequired,
		bool& liveResetRequired);

	// ---- Cross-TU ABI bridge methods (zero LibplaceboVideoRenderer::* OOL methods!) ----
	static bool TryGetExitLatencyMs(const LibplaceboVideoRenderer& r, double& outMs);
	static bool GetModuleStatus(const LibplaceboVideoRenderer& r, const char* module, CString& status);
	static bool InvokeModuleCommand(LibplaceboVideoRenderer& r, const char* module, const char* command, CString& reply);
	static bool GetDejudderStatus(const LibplaceboVideoRenderer& r, CString& status);
	static bool GetSourceResolutionStatus(const LibplaceboVideoRenderer& r, CString& status);
	static bool GetFallbacksStatus(const LibplaceboVideoRenderer& r, CString& status);
	static bool WriteDiagnosticHistory(const LibplaceboVideoRenderer& r, VpDiagnosticHistorySink sink, void* context, int64_t referenceQpc);
	static bool GetLedDriveStatus(const LibplaceboVideoRenderer& r, CString& status);
	static bool SuspendLedDriveForTest(LibplaceboVideoRenderer& r, CString& reason);
	static void ResumeLedDriveAfterTest(LibplaceboVideoRenderer& r);
	static bool StopLedDriveForShutdown(LibplaceboVideoRenderer& r);
	static bool GetIntentStatus(const LibplaceboVideoRenderer& r, IntentStatus& status);
	static bool GetContentIntentStatus(const LibplaceboVideoRenderer& r, ContentIntentStatus& status);
	static void SetAmbientLux(LibplaceboVideoRenderer& r, double lux, bool valid, double nowSeconds);
	static bool GetCalibrationOutput(const LibplaceboVideoRenderer& r, Calibration::PatternOutputInfo& info);
	static bool SetCalibrationPattern(LibplaceboVideoRenderer& r, const Calibration::PatternRequest& request, CString& reason);
	static bool SupportsTimedFileFrames(const LibplaceboVideoRenderer& r);
	static void OnTimedVideoFrame(LibplaceboVideoRenderer& r, VideoFrame& videoFrame, const FileFrameTiming& timing);
	static bool WaitForFileFrameSlot(LibplaceboVideoRenderer& r, uint32_t timeoutMs);
	static void CancelFileFrameWait(LibplaceboVideoRenderer& r);
	static void SetQueueDelayBudget(LibplaceboVideoRenderer& r, int totalMs);
	static void SetActivePictureLookaheadAutomatic(LibplaceboVideoRenderer& r, bool automatic);
	static bool ToggleDvCompareCapture(LibplaceboVideoRenderer& r, CString& status);
	static bool SetActivityToastOverlay(
		LibplaceboVideoRenderer& r,
		const uint32_t* bgraPixels,
		int width,
		int height,
		int strideBytes,
		int corner);
	static bool GetActivityToastSnapshot(
		const LibplaceboVideoRenderer& r,
		VpvActivityToast::LiveActivitySnapshot& snapshot);
	static uint64_t GetActivityToastHostInstanceId(const LibplaceboVideoRenderer& r);
	static void SyncHdrVetoSceneDemand(LibplaceboVideoRenderer& r, bool running);
	static bool ResolveHdrVetoCaptureSequence(
		const LibplaceboVideoRenderer& r,
		uint64_t captureCounter,
		int64_t timestampTicks,
		uint64_t& sourceSeqOut);
	static bool PeekHdrVetoSceneCut(
		const LibplaceboVideoRenderer& r,
		uint64_t sequence,
		bool& cutOut);
	static uint64_t LatestSealedHdrVetoSceneSequence(
		const LibplaceboVideoRenderer& r,
		uint64_t* storeDepthOut);
	static void NoteNextFrameHdr10Plus(
		LibplaceboVideoRenderer& r,
		const Hdr10PlusMetadata& meta);
	static bool NoteNextFrameHdr10PlusT35(
		LibplaceboVideoRenderer& r,
		const uint8_t* data,
		size_t size);
	static void ClearPendingHdr10Plus(LibplaceboVideoRenderer& r);
};
