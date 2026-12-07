// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Single include in src/VP-V/host/VpvHostImpl.cpp (outside Bill's LibplaceboVideoRenderer.cpp TU).
// Implements VpvHostAccess, VpvHostAccess::ImplState, and VpvHostAccess::RendererState
// with ZERO out-of-line LibplaceboVideoRenderer::* or Impl::* method definitions.
//
// =========================================================================
// Table of Contents
// =========================================================================
//  1. Includes, Original-Pathway Dispatch Helpers & ImplState .inl Imports
//  2. ImplState Destructor & Subsystem Forwarding Methods
//       2a. Destructor & frame-analysis preparation
//       2b. LED / ambient intent forwarding
//       2c. Presentation, render-ahead & repeat-reuse forwarding
//       2d. Motion estimation, de-judder & sigma-delta vector forwarding
//       2e. Renderer hooks, calibration LUT, NLS, shader status & entrance bindings
//       2f. Intent motion, SDR lift & motion-producer planning
//  3. Internal Host Helpers (VpvLvrHelpers)
//       Adapter release, rule gating, frame-meta pruning, ApplyVpvSettingsToImpl,
//       ConsumePendingVpvSettingsLocked, PresentDejudderExtrasImpl
//  4. S6: Settings Load & Display-Rule Tracking
//       OnProfileRuleApplied, OnSettingsLoaded
//  5. S7: GPU & Queue Lifecycle
//       PrepareGpuDevice, OnGpuCreated, OnGpuReleased (teardown & DestroyImpl),
//       OnQueueFlush, ConsumeSceneDetectorSentinel, OnBacklogDrop, OnStateAccepted
//  6. S1: Ingress & Frame Conversion
//       DecideIngress, OnFrameEnqueued, ConvertFrame, OnConvertedPublished
//  7. S2: RenderLoop Lookahead, Dequeue, Output Planning & Queue Target
//       CollectPreviewAhead, RunPreviewAheadWalks, OnFrameDequeued,
//       ResolveMotionEngine, TryResolvedMotionSettings, PlanOutputs, KeepsDisplayRepeat,
//       VpSchedulesRefreshes, TryPresentCalibrationPattern, WaitForDequeueLocked,
//       TryResolveQueueTarget
//  8. S3 / S4 / S5: RenderLocked Upload, Scene Analysis, Entrance, Draw & Present
//       PrepareRawPayload, AnalyzeScene, RestoreLockedBillChroma,
//       ApplyRenderParameters, TryCreateAlphaFormatter, FillNativeAnalysisBytes,
//       AppendProfileDeltaText, IsExtraTunnelRgbFallback, IsRawRgbUpload,
//       TryUploadRawOrDv, FinishUploadedImageRepr, StageVpPhaseFrame,
//       AdjustPresentSample, OnEntrance, IsOriginalPathway, AfterRender,
//       PlanPresentInterval, AfterPresent
//  9. Cross-TU Hooks Called from Vpv::Renderer (VpvRenderer.cpp)
//       IngressGate, unattached-lock & staged-settings guards, BeforeBuild, AfterBuild,
//       BeforeStop, AfterRetire, BeforeRendererDestroying (~Vpv::Renderer() teardown:
//       thread join & OnGpuReleased before base RetireOutput()), BeforeReset,
//       BeforeResetLiveQueue, BeforeDisplayChange, IsRebaseWarmupPending,
//       SetActivityToastOverlay, GetActivityToastSnapshot, IsRendererOriginalPathway,
//       OnVideoStateCheckRebuild, AppendActiveCustomShaders,
//       AppendPresentationTimingStatus, OnQueueFramePolicyUpdated,
//       OnFrameQueueMaxSizeUpdated, OnApplyApplicationState
// 10. Static LVR Hook Registration & Test Settings-Dump Helpers
//       RegisterLvrStaticHooks, BeginTestSettingsLoad, EndTestSettingsLoad,
//       GetStagedVpvFingerprint, AppendStagedVpvSettingsDump, DescribeStagedVpvSettings
// 11. Refactored RendererState .inl Imports
//       IngressPolicy, TimedFileFrames, QueueDelayHold, QueueTarget, StatusMethods
// =========================================================================

// =========================================================================
// 1. Includes, Original-Pathway Dispatch Helpers & ImplState .inl Imports
// =========================================================================

#include <PresentationConfig.h>
#include <VP-V/abi/RendererAbiBridge.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/core/lib/ShortcutDefaults.h>
#include <VP-V/host/VpvHostState.h>
#include <VP-V/host/VpvSceneTestHost.h>
#include <VP-V/modules/control/config/VpvProfileQueueAdvice.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/control/config/TargetShaderPolicy.h>
#include <VP-V/modules/control/config/VpvSettingsDump.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/config_pages/VpvDitherChoices.h>
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>

#include <cctype>
#include <fstream>
#include <set>

namespace
{
	inline bool OriginalPathwayOf(const LibplaceboVideoRenderer& r) noexcept
	{
		return VpvHostAccess::IsRendererOriginalPathway(r);
	}

	inline bool OriginalPathwayOf(const void* h) noexcept
	{
		return VpvHostAccess::IsOriginalPathway(h);
	}

	inline void ClearSceneSeamDemand(Vpv::SourceAnalysisState& sa, const void* owner)
	{
		if (!sa.billSceneDemandActive)
			return;
		if (Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand())
			if (sa.billSceneDemandHost != nullptr)
				demand->ClearExternalDemand(sa.billSceneDemandHost, owner);
		sa.billSceneDemandActive = false;
		sa.billSceneDemandHost = nullptr;
		sa.billSceneDemandErasures = 0;
	}

	// Matches Bill's MAX_SHADER_CACHE_FILE_SIZE (256 MiB, LibplaceboVideoRenderer.cpp:649).
	constexpr size_t kMaxTestShaderCacheBytes = 256u * 1024u * 1024u;

	inline bool ResolveTestShaderCachePaths(std::wstring& rootDir, std::wstring& subDir, std::wstring& filePath)
	{
		if (!VpDiagnostics::TestFolderOverride(VpDiagnostics::TestFolder::ShaderCache, rootDir))
			return false;
		while (!rootDir.empty() && (rootDir.back() == L'\\' || rootDir.back() == L'/'))
			rootDir.pop_back();
		if (rootDir.empty())
			return false;
#if defined(VP_LIBPLACEBO_BETA)
		subDir = rootDir + L"\\vprenderer-beta";
#else
		subDir = rootDir + L"\\vprenderer";
#endif
		filePath = subDir + L"\\VideoProcessorShaderCache.bin";
		return true;
	}

	inline void EnsureDirectoryTreeW(const std::wstring& dir)
	{
		if (dir.empty())
			return;
		size_t pos = 0;
		if (dir.size() >= 2 && dir[1] == L':')
		{
			pos = 2;
			while (pos < dir.size() && (dir[pos] == L'\\' || dir[pos] == L'/'))
				++pos;
		}
		else if (dir.size() >= 2 && (dir[0] == L'\\' || dir[0] == L'/') && (dir[1] == L'\\' || dir[1] == L'/'))
		{
			// Skip UNC \\server\share prefix
			pos = 2;
			for (int part = 0; part < 2 && pos < dir.size(); ++part)
			{
				while (pos < dir.size() && dir[pos] != L'\\' && dir[pos] != L'/')
					++pos;
				while (pos < dir.size() && (dir[pos] == L'\\' || dir[pos] == L'/'))
					++pos;
			}
		}
		while (pos < dir.size())
		{
			const size_t sep = dir.find_first_of(L"\\/", pos);
			const std::wstring prefix = (sep == std::wstring::npos) ? dir : dir.substr(0, sep);
			if (!prefix.empty())
				CreateDirectoryW(prefix.c_str(), nullptr);
			if (sep == std::wstring::npos)
				break;
			pos = sep + 1;
			while (pos < dir.size() && (dir[pos] == L'\\' || dir[pos] == L'/'))
				++pos;
		}
	}

	// RC1: honour VP_TEST_SHADER_CACHE_DIR on VP-V pathway once Bill has created s.cache.
	// Resets Bill's exe-relative load first so test runs stay isolated to the override folder.
	inline void LoadTestShaderCacheOverrideOnce(VpvHostAccess::ImplState& s)
	{
		if (s.testShaderCacheLoaded || !s.shaderCacheEnabled || !s.cache)
			return;
		if (s.pipelineSlots.OriginalPathway() || s.unattachedOriginalLock.load(std::memory_order_acquire))
			return;
		if (s.shaderCompile.WindowOpen())
			return;
		std::wstring rootDir, subDir, cachePath;
		if (!ResolveTestShaderCachePaths(rootDir, subDir, cachePath))
			return;
		s.testShaderCacheLoaded = true;
		pl_cache_reset(s.cache);
		std::ifstream input(cachePath.c_str(), std::ios::binary | std::ios::ate);
		if (!input.is_open())
		{
			const DWORD openErr = GetLastError();
			if (GetFileAttributesW(cachePath.c_str()) != INVALID_FILE_ATTRIBUTES)
				DebugLog::Log("VP-V test shader cache ignored: cannot open existing file (%lu)", openErr);
			return;
		}
		const std::streamoff length = input.tellg();
		if (length <= 0 || static_cast<uint64_t>(length) > kMaxTestShaderCacheBytes)
		{
			DebugLog::Log("VP-V test shader cache ignored: invalid size %lld bytes", static_cast<long long>(length));
			return;
		}
		std::vector<uint8_t> data(static_cast<size_t>(length));
		input.seekg(0, std::ios::beg);
		if (!input.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size())))
		{
			DebugLog::Log("VP-V test shader cache ignored: read failed");
			return;
		}
		const int loaded = pl_cache_load(s.cache, data.data(), data.size());
		if (loaded < 0)
		{
			pl_cache_reset(s.cache);
			DebugLog::Log("VP-V test shader cache ignored: corrupt or incompatible file");
			return;
		}
		DebugLog::Log("VP-V test shader cache loaded: %d objects, %zu bytes", loaded, data.size());
	}

	inline void SaveTestShaderCacheOverride(VpvHostAccess::ImplState& s)
	{
		if (!s.shaderCacheEnabled || !s.cache)
			return;
		if (s.pipelineSlots.OriginalPathway() || s.unattachedOriginalLock.load(std::memory_order_acquire))
			return;
		std::wstring rootDir, subDir, cachePath;
		if (!ResolveTestShaderCachePaths(rootDir, subDir, cachePath))
			return;
		// Always clear s.cache before returning (even on error returns) so Bill's SaveShaderCache()
		// immediately afterward sees 0 objects and never overwrites the non-test exe-relative cache.
		struct CacheResetGuard
		{
			pl_cache cache;
			~CacheResetGuard() { if (cache) pl_cache_reset(cache); }
		} resetGuard{ s.cache };
		if (pl_cache_objects(s.cache) <= 0)
			return;
		const size_t required = pl_cache_save(s.cache, nullptr, 0);
		if (required == 0 || required > kMaxTestShaderCacheBytes)
		{
			DebugLog::Log("VP-V test shader cache not saved: invalid size %zu bytes", required);
			return;
		}
		std::vector<uint8_t> data(required);
		const size_t written = pl_cache_save(s.cache, data.data(), data.size());
		if (written != required)
		{
			DebugLog::Log("VP-V test shader cache not saved: serialization failed (%zu of %zu bytes)", written, required);
			return;
		}
		EnsureDirectoryTreeW(subDir);
		static std::atomic<uint64_t> tmpSeq{ 0 };
		const std::wstring tmpPath = cachePath + L".tmp." +
			std::to_wstring(GetCurrentProcessId()) + L"." +
			std::to_wstring(GetCurrentThreadId()) + L"." +
			std::to_wstring(tmpSeq.fetch_add(1, std::memory_order_relaxed) + 1);
		{
			std::ofstream output(tmpPath.c_str(), std::ios::binary | std::ios::trunc);
			if (!output.is_open() ||
				!output.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size())))
			{
				const DWORD writeErr = GetLastError();
				output.close();
				DeleteFileW(tmpPath.c_str());
				DebugLog::Log("VP-V test shader cache not saved: temp file write failed (%lu)", writeErr);
				return;
			}
		}
		if (!MoveFileExW(tmpPath.c_str(), cachePath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		{
			const DWORD moveErr = GetLastError();
			DeleteFileW(tmpPath.c_str());
			DebugLog::Log("VP-V test shader cache not saved: atomic replace failed (%lu)", moveErr);
			return;
		}
		DebugLog::Log("VP-V test shader cache saved: %d objects, %zu bytes", pl_cache_objects(s.cache), data.size());
	}

	void ClearIngressClassifiedFlag(void* ptr) noexcept
	{
		if (ptr)
			static_cast<VpvHostAccess::RendererState*>(ptr)->m_ingressClassifiedBeforeRate = false;
	}
}

// ImplState member bodies (refactored off Bill's Impl onto VpvHostAccess::ImplState)
#include <VP-V/modules/motion/estimation/VectorEngineEstimate.inl>
#include <VP-V/modules/motion/consumers/DejudderPolicyRunner.inl>
#include <VP-V/modules/motion/consumers/PhaseTimeline.inl>
#include <VP-V/modules/input/capture/CaptureImpl.inl>
#include <VP-V/segments/CoreSegments.inl>
#include <VP-V/segments/EntranceHostMembers.inl>
#include <VP-V/segments/EntrancePlanner.inl>

// =========================================================================
// 2. ImplState Destructor & Subsystem Forwarding Methods
// =========================================================================

// ---- 2a. Destructor & frame-analysis preparation ------------------------

VpvHostAccess::ImplState::~ImplState()
{
	FlushDejudderHolds();
	EraseS3RenderParams(this);
}

VpvPreparedAnalysisFrame VpvHostAccess::ImplState::PrepareFrameAnalysis(
	const VideoFrame& frame,
	const VideoState& state,
	const std::shared_ptr<const ConvertedPayload>& converted,
	const std::shared_ptr<LibplaceboVideoRenderer::QueuedFrame::AnalysisPayload>& cache,
	AnalysisSourceProfile profile,
	uint64_t generation,
	bool rendererUsesNative,
	bool converted422,
	const char** failureReason)
{
	if (!cache || !state.displayMode)
		return {};
	std::shared_ptr<const void> nativeOwner;
	{
		std::lock_guard<std::mutex> guard(cache->mutex);
		if (!cache->nativeOwner && frame.GetData())
		{
			auto owner = std::shared_ptr<VideoFrame>(new VideoFrame(frame),
				[](VideoFrame* p) {
					p->SourceBufferRelease();
					delete p;
				});
			owner->SourceBufferAddRef();
			cache->nativeOwner = owner;
		}
		nativeOwner = cache->nativeOwner;
	}
	VpvAnalysisFrameInput input;
	input.nativeData = reinterpret_cast<const uint8_t*>(frame.GetData());
	input.nativeBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerFrame(state));
	input.nativeRowBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerRow(state));
	input.nativeOwner = nativeOwner;
	input.width = static_cast<int>(state.displayMode->FrameWidth());
	input.height = static_cast<int>(state.displayMode->FrameHeight());
	input.encoding = state.videoFrameEncoding;
	input.colorspace = state.colorspace;
	input.transferKey = static_cast<uint32_t>(state.eotf);
	input.sourceGeneration = generation;
	input.profile = profile;
	input.rendererUsesNative = rendererUsesNative;
	input.converted422 = converted422;
	input.dolbyVisionTunnel = state.dolbyVisionTunnel;
	input.tunnelSdrRgbRange = state.tunnelSdrRgbRange;
	input.vpLimitedDomain = VpFrameAnalysis::Host::LimitedDomain();
	if (converted)
	{
		input.convertedData = converted->pixels.data();
		input.convertedBytes = converted->pixels.size();
		input.convertedOwner = converted;
		input.convertedContract = converted->contract;
		input.dolby = converted->dolby;
		if (Vpv::Capture::DvTunnelRawOf(*converted))
		{
			input.dolbyTunnelPackedAlignment =
				Vpv::Capture::DvTunnelHighAlignedOf(*converted) ? 1u : 2u;
		}
	}
	return VpvPrepareAnalysisFrame(input, failureReason);
}

// ---- 2b. LED / ambient intent forwarding --------------------------------

void VpvHostAccess::ImplState::ConfigureIntentInterpreter()
{
	if (pipelineSlots.OriginalPathway())
		return;
	ConfigureIntentMotion();
	ConfigureIntentAmbient();
}

void VpvHostAccess::ImplState::ConfigureIntentAmbient()
{
	Vpv::LedIntent::ConfigureAmbient(
		vpv.led.intent,
		vpvSettings);
}

double VpvHostAccess::ImplState::IntentTargetBlackNits(uint64_t sourceSequence)
{
	return Vpv::LedIntent::TargetBlackNits(
		vpv.led.intent,
		vpv.motion.intent,
		sdrBlackNits,
		sourceSequence);
}

void VpvHostAccess::ImplState::EvaluateIntentBlackDisplay(
	const SceneDescriptor& scene,
	const DisplayProfile& display)
{
	Vpv::LedIntent::EvaluateBlackDisplay(
		vpv.led.intent,
		vpv.motion.intent,
		vpvSettings,
		sdrBlackNits,
		dynamicDrive,
		scene,
		display);
}

// ---- 2b'. P6-IDLE: the repair stack's idle texture release ---------------
// Called once per picture at the end of PlanEntrance, after the run flags are decided. A module is "active" while it runs this
// frame, or while its switch is on (its history/hold state must not be dropped under a feature that is on); only after a
// switch-off does the Releaser free the textures (deband auto sits at threshold 0 on clean content while on: still active).
// Release() gives every module the same
// state as after a GPU teardown, so its next run is a first frame (history restart) exactly as after a fresh start.
void VpvHostAccess::ImplState::NoteRepairTextureIdle(pl_gpu gpu)
{
	if (!vpvSettings.efficiencyFixes || !gpu)
		return;
	const double now = std::chrono::duration<double>(SteadyClock::now().time_since_epoch()).count();
	const bool debandOn = vpvSettings.debandVp != "off" && pipelineSlots.Runs(PipelineSlots::Id::RepairDeband);
	if (debanderIdle.Note(debandOn || debandThreshold > 0.0, debander.HoldsTextures(), now))
	{
		debander.Release(gpu);
		DebugLog::Log("VP deband: idle, textures released (%llu so far)", static_cast<unsigned long long>(debanderIdle.Releases()));
	}
	if (detailPulseIdle.Note(detailPulseRuns || vpvSettings.detailPulseStabilise, detailPulse.HoldsTextures(), now))
	{
		detailPulse.Release(gpu);
		DebugLog::Log("Detail pulse stabilise: idle, textures released (%llu so far)", static_cast<unsigned long long>(detailPulseIdle.Releases()));
	}
	if (textureRestoreIdle.Note(textureRestoreRuns || vpvSettings.textureRestore, textureRestore.HoldsTextures(), now))
	{
		textureRestore.Release(gpu);
		DebugLog::Log("Texture restore: idle, textures released (%llu so far)", static_cast<unsigned long long>(textureRestoreIdle.Releases()));
	}
}

// ---- 2b1. Wave B: live Fast Objects / Sports Ball tracker connection ----
// Once per picture at the top of PlanEntrance, BEFORE NoteTemporalDetailHost (so TD receives this frame's
// published fast-object protection mask) and BEFORE the Original gate (so a switch to Original or off releases
// VRAM, worker thread, demand, and fallbacks immediately). When fast_objects == off or Original pathway and
// inactive, returns immediately with 0 COM calls, 0 allocations, 0 VRAM, 0 threads, and 0 GPU dispatches.
void VpvHostAccess::ImplState::NoteFastObjectsHost(
	const pl_frame& renderImage,
	uint64_t sourceSequence,
	double captureRateHz,
	double nominalSourceRateHz,
	const VideoState& /*state*/)
{
	const bool originalPath = pipelineSlots.OriginalPathway();
	if (!fastObjectsHost.Active() && (originalPath || !vpvSettings.fastObjects))
		return;

	FastObjects::FastObjectHostConnection::Frame f;
	f.settings = &vpvSettings;
	f.originalPathway = originalPath;
	f.host = this;
	f.seq = sourceSequence;
	f.nextSeq = dejudderNextSourceSequence;
	f.cropWidth = static_cast<int>(std::lround(std::fabs(renderImage.crop.x1 - renderImage.crop.x0)));
	f.cropHeight = static_cast<int>(std::lround(std::fabs(renderImage.crop.y1 - renderImage.crop.y0)));
	if (renderImage.num_planes > 0 && renderImage.planes[0].texture)
	{
		f.sourceWidth = renderImage.planes[0].texture->params.w;
		f.sourceHeight = renderImage.planes[0].texture->params.h;
	}
	if (renderImage.repr.bits.color_depth >= 8 && renderImage.repr.bits.color_depth <= 16)
		f.sourceBits = renderImage.repr.bits.color_depth;
	else if (renderImage.repr.bits.sample_depth >= 8 && renderImage.repr.bits.sample_depth <= 16)
		f.sourceBits = renderImage.repr.bits.sample_depth;

	LARGE_INTEGER qpcFreq{};
	QueryPerformanceFrequency(&qpcFreq);
	const double invFreq = qpcFreq.QuadPart > 0 ? (1.0 / static_cast<double>(qpcFreq.QuadPart)) : 0.0;
	const int64_t qpcNow = currentCallbackQpc > 0 ? currentCallbackQpc : 0;
	if (qpcNow > 0 && invFreq > 0.0)
		f.timestampSec = static_cast<double>(qpcNow) * invFreq;

	// Measured inter-frame duration (M4: never invent 1/60s; 0 -> FastObjectTracker abstains visibly).
	double dtSec = 0.0;
	if (std::isfinite(captureRateHz) && captureRateHz > 0.0)
		dtSec = 1.0 / captureRateHz;
	else if (std::isfinite(nominalSourceRateHz) && nominalSourceRateHz > 0.0)
		dtSec = 1.0 / nominalSourceRateHz;
	else if (qpcNow > 0 && fastObjectsPrevQpc > 0 && qpcNow > fastObjectsPrevQpc && invFreq > 0.0 &&
		sourceSequence > fastObjectsPrevSeq && fastObjectsPrevSeq != 0u)
	{
		dtSec = static_cast<double>(qpcNow - fastObjectsPrevQpc) * invFreq /
			static_cast<double>(sourceSequence - fastObjectsPrevSeq);
	}
	f.dtFromPrevSec = (std::isfinite(dtSec) && dtSec > 0.0) ? dtSec : 0.0;

	if (sourceSequence != 0u && sourceSequence != fastObjectsPrevSeq)
	{
		fastObjectsPrevSeq = sourceSequence;
		fastObjectsPrevQpc = qpcNow;
	}

	f.resyncGeneration = motionValidity.Epoch();
	f.pairVectorsValid = (sourceSequence <= 1u) || motionValidity.PairValidAt(sourceSequence - 1u, sourceSequence);
	f.repeatOfPrevious = drawCadenceRepeat;

	ID3D11Device* const dev = (!originalPath && vpvSettings.fastObjects && d3d11) ? d3d11->device : nullptr;
	ID3D11DeviceContext* ctx = nullptr;
	if (dev)
		dev->GetImmediateContext(&ctx);
	f.device = dev;
	f.context = ctx;
	f.plLog = const_cast<void*>(static_cast<const void*>(log));
	f.plGpu = (!originalPath && vpvSettings.fastObjects && d3d11) ? const_cast<void*>(static_cast<const void*>(d3d11->gpu)) : nullptr;
	f.syncFallback = [this](const FallbackCatalog::Decision& d) { SyncFallback(d); };

	fastObjectsHost.OnFrame(f);

	if (ctx)
		ctx->Release();
}

// ---- 2b2. FP4: temporal detail's connection to the renderer (read path only; the picture pass is not connected) ----
// Once per picture at the top of PlanEntrance, BEFORE the Original gate, so a switch to Original or off withdraws the demand. With
// temporal_detail off (the default) or the Original pathway and nothing declared, TdHostConnection::OnFrame returns at its first statement.
void VpvHostAccess::ImplState::NoteTemporalDetailHost(const pl_frame& renderImage, uint64_t sourceSequence)
{
	TdV2::TdHostConnection::Frame f;
	f.settings = &vpvSettings;
	f.originalPathway = pipelineSlots.OriginalPathway();
	f.host = this;
	f.seq = sourceSequence;
	f.width = static_cast<int>(renderImage.crop.x1 - renderImage.crop.x0);
	f.height = static_cast<int>(renderImage.crop.y1 - renderImage.crop.y0);
	f.cropOriginX = std::isfinite(renderImage.crop.x0) ? (std::min)(renderImage.crop.x0, renderImage.crop.x1) : 0.0f;
	f.cropOriginY = std::isfinite(renderImage.crop.y0) ? (std::min)(renderImage.crop.y0, renderImage.crop.y1) : 0.0f;
	if (renderImage.num_planes > 0 && renderImage.planes[0].texture)
	{
		f.sourceWidth = renderImage.planes[0].texture->params.w;
		f.sourceHeight = renderImage.planes[0].texture->params.h;
	}
	if (f.originalPathway || vpvSettings.temporalDetail == "off")
	{
		tdHost.OnFrame(f);
		ReleaseFallback("product.temporal_detail");
		return;
	}
	// Wave B (T-A3 + T-A7): enforce LatencyMode priority (Competitive -> zero TD; Games -> optional backward-only)
	// and forward effective lookahead depth (4 or 6) + live QueueWindowBoard.
	TdV2::QueuePriorityInput qpi;
	qpi.tdEnabled = true;
	qpi.latencyMode = EffectiveLatencyMode();
	qpi.tdGamesMode = vpvSettings.tdGamesMode;
	qpi.queuedAheadFrames = queueAheadCapacity.load(std::memory_order_acquire);
	const TdV2::QueuePriorityDecision qp = TdV2::EvaluateQueuePriority(qpi);
	SyncFallback(qp.tdLatencyFallback);
	if (!qp.tdProductsAllowed)
	{
		tdHost.Release();
		return;
	}
	f.lookaheadFrames = qp.tdBackwardOnly ? 0 : EffectiveTdLookaheadFrames();
	f.backwardOnly = qp.tdBackwardOnly;
	if (Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand())
		f.windowBoard = demand->WindowBoardOf(this);
	FastObjects::FastObjectTrackSet foTracks;
	if (fastObjectsHost.Active() && fastObjectsHost.TrackSetForFrame(sourceSequence, foTracks))
		f.fastObjects = &foTracks;
	tdHost.OnFrame(f);
}

void VpvHostAccess::ImplState::ResetLowLatencyState(bool releaseFallbacks)
{
	lowLatencyScheduler.Reset();
	lastLowLatencyDecision = VpQueueTiming::LowLatency::ScheduleDecision{};
	lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
	lowLatencyDiscontinuityPending.store(false, std::memory_order_release);
	llHasPtsToQpcOffset = false;
	llPtsToQpcOffsetSec = 0.0;
	{
		std::lock_guard<std::mutex> guard(llPaceMutex);
		llPaceAnchor = LowLatencyPaceAnchor{};
	}
	if (ownerRenderer)
		if (RendererState* rs = VpvHostStore::FindRenderer(ownerRenderer))
			rs->m_pendingLowLatencyDrop.store(false, std::memory_order_release);
	{
		std::lock_guard<std::mutex> guard(lowLatencyStatusMutex);
		lowLatencyStatus.clear();
	}
	if (releaseFallbacks)
	{
		ReleaseFallback(VpQueueTiming::LowLatency::kModeFallbackId);
		ReleaseFallback(VpQueueTiming::LowLatency::kSlipFallbackId);
	}
}

void VpvHostAccess::ImplState::SyncGrainSeparationConfig(const RendererSettingsExtension& settings)
{
	grainSeparationHost.OnSettingsApplied(
		this,
		settings,
		settings.pipelineOriginalPathway,
		queueAheadCapacity.load(std::memory_order_acquire),
		EffectiveLowLatency(),
		[this](const FallbackCatalog::Decision& d) { SyncFallback(d); });
}

void VpvHostAccess::ImplState::OfferGrainSeparationFrame(
	const pl_frame& renderImage,
	uint64_t sourceSequence,
	double sourceRateHz,
	bool discontinuity)
{
	if (pipelineSlots.OriginalPathway() || !grainSeparationHost.Active())
		return;
	bool confirmedCut = false;
	(void)VpSkeleton::SceneRecordReader::CutOfForOwner(this, sourceSequence, confirmedCut);
	// P3FieldSet::field is forward (t -> t+1), NOT backward (t -> t-1) with trust in .z > 0.0.
	// Never pass forward flow as prevFlow (would warp in the opposite direction); pass nullptr
	// cleanly until a true backward (t -> t-1) flow texture with trust is available.
	grainSeparationHost.OfferFrame(
		this,
		renderImage,
		sourceSequence,
		sourceRateHz,
		static_cast<double>(GetTickCount64()),
		queueAheadCapacity.load(std::memory_order_acquire),
		EffectiveLowLatency(),
		discontinuity,
		confirmedCut,
		static_cast<int>(motionValidity.Epoch()),
		MotionVectorsRun(),
		false,
		nullptr);
}

void VpvHostAccess::ImplState::SyncGrainSeparationStatusAndFallbacks()
{
	grainSeparationHost.SyncStatusAndFallbacks(
		this,
		[this](const FallbackCatalog::Decision& d) { SyncFallback(d); });
}

void VpvHostAccess::ImplState::InvalidateOutputDepthCache()
{
	linkDepthQuery.Invalidate();
}

void VpvHostAccess::ImplState::ReleaseOutputDepthState()
{
	linkDepthQuery.Invalidate();
	lastOutputDepthDecision = OutputDepthPolicy::OutputDepthDecision{};
	resolvedOutputBitDepth.store(0, std::memory_order_release);
	ReleaseFallback("output_depth_mismatch");
	ReleaseFallback("output_depth_query");
	{
		std::lock_guard<std::mutex> guard(outputDepthStatusMutex);
		outputDepthStatus.clear();
	}
}

OutputDepthPolicy::OutputDepthDecision VpvHostAccess::ImplState::ResolveAndApplyOutputDepth(
	pl_frame& primaryTarget, pl_frame* secondaryTarget)
{
	if (pipelineSlots.OriginalPathway())
		return OutputDepthPolicy::OutputDepthDecision{};
	const OutputDepthPolicy::OutputDepthMode mode =
		OutputDepthPolicy::ParseMode(vpvSettings.outputDepth);
	const OutputDepthPolicy::LinkDepthResult linkResult =
		linkDepthQuery.QueryForWindow(videoHwnd);
	const bool isFloatSurface =
		(primaryTarget.num_planes > 0 && primaryTarget.planes[0].texture &&
		 primaryTarget.planes[0].texture->params.format &&
		 primaryTarget.planes[0].texture->params.format->type == PL_FMT_FLOAT) ||
		primaryTarget.repr.bits.sample_depth >= OutputDepthPolicy::kMinFloatSurfaceBits ||
		// PRECISION-OK T-B1-OUTDEPTH: read-only DXGI swapchain format query for HDMI output-depth auto-match (scRGB 16F)
		negotiatedSwapchainFormat == DXGI_FORMAT_R16G16B16A16_FLOAT;
	const OutputDepthPolicy::OutputDepthDecision decision = OutputDepthPolicy::Resolve(
		mode, linkResult, primaryTarget.repr.bits.sample_depth, isFloatSurface);
	Vpv::RenderParameters::ApplyResolvedOutputDepth(
		decision.effectiveColorDepth, primaryTarget.repr);
	if (secondaryTarget)
	{
		Vpv::RenderParameters::ApplyResolvedOutputDepth(
			decision.effectiveColorDepth, secondaryTarget->repr);
	}
	lastOutputDepthDecision = decision;
	resolvedOutputBitDepth.store(decision.effectiveColorDepth, std::memory_order_release);
	if (decision.hasMismatchNotice)
		EngageFallback("output_depth_mismatch", decision.mismatchNotice);
	else
		ReleaseFallback("output_depth_mismatch");
	if (decision.hasQueryNotice)
		EngageFallback("output_depth_query", decision.queryNotice);
	else
		ReleaseFallback("output_depth_query");
	{
		std::lock_guard<std::mutex> guard(outputDepthStatusMutex);
		outputDepthStatus = decision.statusLine;
	}
	return decision;
}

// ---- 2c. Presentation, render-ahead & repeat-reuse forwarding -----------

double VpvHostAccess::ImplState::RenderAheadNow()
{
	return Vpv::PresentationHost::RenderAheadNow();
}

void VpvHostAccess::ImplState::RenderAheadBreak()
{
	Vpv::PresentationHost::RenderAheadBreak(renderAheadPresenter);
}

void VpvHostAccess::ImplState::ResetRenderAheadGate(const char* why)
{
	Vpv::PresentationHost::ResetRenderAheadGate(renderAheadPresenter, why);
}

double VpvHostAccess::ImplState::OpenLoopGridVsync(
	double displayHz,
	double now,
	double qpcFrequency)
{
	return Vpv::PresentationHost::OpenLoopGridVsync(
		displayHz,
		now,
		qpcFrequency,
		&DwmCompositionTiming);
}

void VpvHostAccess::ImplState::ResolveRenderAheadTimers()
{
	Vpv::PresentationHost::ResolveRenderAheadTimers(
		renderAheadPresenter,
		renderAheadTimersReady,
		renderTimingContext.p,
		renderAheadExtraTimer,
		renderAheadEstimateTimer,
		dejudderExtras.dejudderExtraStats.ditherLastExternal);
}

int VpvHostAccess::ImplState::UpdateRenderAheadGate(
	double now,
	double sourcePeriod,
	double displayPeriod,
	bool late,
	int maxExtras)
{
	return Vpv::PresentationHost::UpdateRenderAheadGate(
		renderAheadPresenter,
		now,
		sourcePeriod,
		displayPeriod,
		late,
		maxExtras,
		vpvSettings.renderAheadUtilisation,
		vpOwnedSwapchain != nullptr,
		false,   // D11: the sigma-delta no longer searches for itself by choice (dither_vectors own was removed)
		dejudderExtras.dejudderExtraStats.ditherMsOwn,
		dejudderExtras.dejudderExtraStats.ditherMsExternal);
}

UINT VpvHostAccess::ImplState::DejudderExtrasBetween(UINT from, UINT to) const
{
	return Vpv::PresentationHost::DejudderExtrasBetween(dejudderExtras, from, to);
}

void VpvHostAccess::ImplState::AdjustSampleForDejudderExtras(
	AlphaDxgiPresentationSample& sample,
	IDXGISwapChain* native) const
{
	Vpv::PresentationHost::AdjustSampleForDejudderExtras(dejudderExtras, sample, native);
}

double VpvHostAccess::ImplState::RenderAheadChainRatio() const
{
	return Vpv::PresentationHost::RenderAheadChainRatio(
		dejudderSourceHz,
		renderLoadDisplayRefreshHz.load(std::memory_order_acquire));
}

uint64_t VpvHostAccess::ImplState::DisplayLutSignature() const
{
	return Vpv::PresentationHost::DisplayLutSignature(
		calibrationHost.Reload().ObservedBytes(),
		calibrationHost.Reload().ObservedWriteTime(),
		displayLutParsed,
		displayLut != nullptr);
}

OpenLoopDisplayRate::Choice VpvHostAccess::ImplState::SelectDejudderDisplayRate()
{
	Vpv::PresentationHost::DisplayRateHost h{
		RenderAheadActive(),
		vpvSettings.queueTimingFixes,
		dejudderExtras.dejudderHeldNoDisplayRate,
		videoHwnd,
		swapchain,
		presentationTelemetry,
		renderLoadDisplayRefreshHz,
		openLoopCandidatesTick,
		openLoopCadenceTick,
		openLoopDisplayConfigHz,
		openLoopModeIntegerHz,
		openLoopCadence,
		openLoopGridRate,
		openLoopGridRateLogged,
		dejudderDisplayRateLogged,
		&VpvLvrUtil::MonitorDisplayConfigHz,
		&MonitorRefreshHz,
		&DwmCompositionTiming,
		[this](const FallbackCatalog::Decision& d) { SyncFallback(d); }
	};
	return Vpv::PresentationHost::SelectDejudderDisplayRate(h);
}

void VpvHostAccess::ImplState::UpdateRenderAheadBudget(double captureRateHz)
{
	Vpv::PresentationHost::BudgetHost h{
		vpvSettings.renderAhead,
		vpvSettings.renderAheadQueueCredit,
		renderAheadBudgetVeto,
		renderAheadBudgetCredit,
		renderLoadDisplayRefreshHz,
		earlyUploadQueueTarget,
		presentationTelemetry,
		renderAheadPresenter,
		[this](const char* id, const std::string& reason) { EngageFallback(id, reason); },
		[this](const char* id) { ReleaseFallback(id); }
	};
	Vpv::PresentationHost::UpdateRenderAheadBudget(h, captureRateHz);
}

void VpvHostAccess::ImplState::CheckRenderAheadChainDepthLocked()
{
	Vpv::PresentationHost::ChainDepthHost h{
		vpvSettings.renderAhead,
		RenderAheadActive(),
		vpOwnedSwapchain != nullptr,
		swapchainBlit,
		swapchain != nullptr,
		lowLatencyQueueActive.load(std::memory_order_acquire),
		RenderAheadChainRatio(),
		renderAheadChainWantedSince,
		renderAheadPresenter,
		[this]() {
			return RecreateSwapchain(
				swapchainBlit,
				suppressLimitedNegotiation,
				"render-ahead chain depth");
		},
		[this]() { EnsureAutoLimitedFallback("render-ahead chain depth"); }
	};
	Vpv::PresentationHost::CheckRenderAheadChainDepthLocked(h);
}

VpRepeatReuse::VpContext VpvHostAccess::ImplState::RepeatReuseContext(
	const pl_frame& image,
	const pl_frame& target)
{
	Vpv::PresentationHost::RepeatReuseHost h{
		interpolating || VpvImpl::VpPhaseDrawn(*this, image),
		dejudderReason == DejudderPolicy::Reason::Active && dejudderExtrasAllowed,
		rebaseFade < 1.0,
		startupHoldBlack,
		temporalRenderer.Active(),
		smoothMotionEngine || temporalRenderer.Mixing(),
		frameHooks,
		dynamicDrive.MeasurementHookPointer(),
		&dejudderExtras.dejudderCache,
		d3d11 ? d3d11->gpu : nullptr,
		outputEncodingRepair.Get(),
		calibrationHost.Stage().Get(),
		extendedRangeHooks,
		adaptiveDownscale,
		entrance.PostScalingFactorY(),
		entrance.PostScalingFactorX(),
		sourceRebase.Kernel(),
		DisplayLutSignature(),
		fallbacks.Heading(),
		pipelineSlots,
		&outputFinish.RepairLatch()
	};
	return Vpv::PresentationHost::BuildRepeatReuseContext(h, image, target);
}

// ---- 2d. Motion estimation, de-judder & sigma-delta vector forwarding ---

bool VpvHostAccess::ImplState::MotionVectorsRun() const
{
	return Vpv::MotionHost::MotionVectorsRun(pipelineSlots);
}

bool VpvHostAccess::ImplState::DitherVectorsSupported() const
{
	return Vpv::MotionHost::DitherVectorsSupported(pipelineSlots);
}

bool VpvHostAccess::ImplState::SameGeometry(
	const DejudderRendered::Geometry& a,
	const DejudderRendered::Geometry& b)
{
	return Vpv::MotionHost::SameGeometry(a, b);
}

float VpvHostAccess::ImplState::AdaptiveFallbackFramePeriod() const
{
	return Vpv::MotionHost::AdaptiveFallbackFramePeriod(customHookRefreshHz);
}

Dejudder::Settings VpvHostAccess::ImplState::RenderedWarpSettings(int outputHeight) const
{
	return Vpv::MotionHost::RenderedWarpSettings(*dejudder, outputHeight);
}

double VpvHostAccess::ImplState::SourceRateHz(const VideoState& state) const
{
	const double modeHz = state.displayMode ? state.displayMode->RefreshRateHz() : 0.0;
	return Vpv::MotionHost::SourceRateHz(pulldownFilmHz, modeHz);
}

void VpvHostAccess::ImplState::RequestMotionInvalidate(MotionValidity::Cause cause)
{
	Vpv::MotionHost::RequestMotionInvalidate(motionValidity, frameAnalysis, cause);
}

void VpvHostAccess::ImplState::ApplyResyncLibplaceboFlush(uint64_t sourceSequence)
{
	Vpv::MotionHost::ApplyResyncLibplaceboFlush(
		resync,
		resyncDrive,
		renderer,
		vpvSettings.pipelineOriginalPathway,
		resyncLibplaceboFlushes,
		sourceSequence,
		[this]() { temporalRenderer.Clear(); });
}

VectorDemand::Input VpvHostAccess::ImplState::VectorDemandInput(bool interlaced) const
{
	Vpv::MotionHost::VectorDemandHost h{
		vpvSettings,
		pipelineSlots,
		EffectiveLowLatency(),
		queueAheadCapacity.load(std::memory_order_acquire),
		smoothMotionEngine,
		temporalRenderer.Active(),
		temporalRenderer.Mixing(),
		sigmaDeltaRanLast,
		DitherVectorsSupported(),
		adaptiveGrainMapWanted,
		EntranceOnce(),
		vpv.motion.intent.intentInterpreter && vpv.motion.intent.intentInterpreter->Active(),
		tdHost.WantsVectors(),
		EffectiveLatencyMode()
	};
	return Vpv::MotionHost::BuildVectorDemandInput(h, interlaced);
}

void VpvHostAccess::ImplState::ApplyMotionInvalidate()
{
	Vpv::MotionHost::MotionInvalidateHost h{
		pipelineSlots.OriginalPathway(),
		resync,
		vectorEngine,
		dejudder,
		dejudderAhead,
		dejudderExtras,
		dejudderEstimatedSequence,
		dejudderEstimatedEpoch,
		dejudderLiveFieldFrom,
		motionEngineWarmPending,
		adaptiveDownscale,
		debander,
		detailPulse,
		textureRestore,
		[this]() { vectorEstimate.EndSnapshotLease(pipelineSlots.OriginalPathway()); },
		[this]() { ReleaseDejudder(); },
		[this]() {
			dejudderAheadPayload.reset();
			dejudderAheadPayloadSequence = 0;
			if (!pipelineSlots.OriginalPathway())
				grainSeparationHost.ForgetHistory(this);
		}
	};
	Vpv::MotionHost::ApplyMotionInvalidate(h);
}

void VpvHostAccess::ImplState::UpdateDejudderEstimate(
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
	uint64_t nextSourceSequence)
{
	RunDejudderPolicy(DejudderEstimateCall{
		next,
		current,
		contract,
		width,
		height,
		rowBytes,
		chromaHeight,
		lossless422,
		flipped,
		sourceSequence,
		cadenceRepeat,
		nativeRgb,
		interlaced,
		sourceHz,
		nextSourceSequence
	});
}

void VpvHostAccess::ImplState::BuildSigmaDeltaVectorsWithoutExtras(
	uint64_t sourceSequence,
	uint64_t nextSourceSequence)
{
	Vpv::MotionHost::DitherVectorsHost h{
		this,
		log,
		d3d11,
		vpvSettings,
		pipelineSlots,
		customHooks,
		vectorDemand,
		vectorEngine,
		motionValidity,
		dejudderExtras,
		dejudder,
		dejudderEstimatedEpoch,
		interpolating,
		vpTimelineActive,
		[this](uint64_t seq) { return DejudderLiveFieldFor(seq); },
		[this](const FallbackCatalog::Decision& d) { SyncFallback(d); }
	};
	Vpv::MotionHost::BuildSigmaDeltaVectorsWithoutExtras(h, sourceSequence, nextSourceSequence);
}

// ---- 2e. Renderer hooks, calibration LUT, NLS, shader status & entrance bindings ----

void VpvHostAccess::ImplState::EnsureRebaseDispatch()
{
	Vpv::RendererHost::EnsureRebaseDispatch(rebaseDispatch, log, d3d11);
}

void VpvHostAccess::ImplState::TagSlotHooks(size_t start, PipelineSlots::Id slot)
{
	Vpv::RendererHost::TagSlotHooks(frameHooks, frameSlotHooks, start, slot);
}

void VpvHostAccess::ImplState::EngageFallback(const char* id, const std::string& reason)
{
	Vpv::RendererHost::EngageFallback(fallbacks, id, reason);
}

void VpvHostAccess::ImplState::ReleaseFallback(const char* id)
{
	Vpv::RendererHost::ReleaseFallback(fallbacks, id);
}

void VpvHostAccess::ImplState::SyncFallback(const FallbackCatalog::Decision& decision)
{
	Vpv::RendererHost::SyncFallback(fallbacks, decision);
}

void VpvHostAccess::ImplState::NoteDejudderPairUnpack(bool failed, const std::string& what)
{
	std::lock_guard<std::mutex> guard(dejudderPairFailuresMutex);
	SyncFallback(dejudderPairFailures.Note(failed, what));
}

CustomHookChain::Loader VpvHostAccess::ImplState::GlslHookLoader()
{
	return Vpv::RendererHost::BuildGlslHookLoader(d3d11, &ReadUserShader);
}

void VpvHostAccess::ImplState::MaybeReloadDisplayLut()
{
	Vpv::RendererHost::MaybeReloadDisplayLut(
		calibrationHost,
		displayLutPath,
		activeSettings.calibrationLutEnabled,
		[this]() {
			displayLutCache.Clear();
			LoadDisplayLut(activeSettings, true);
		});
}

bool VpvHostAccess::ImplState::PresentCalibrationPattern()
{
	return Vpv::RendererHost::PresentCalibrationPattern(
		calibrationHost,
		d3d11,
		vpOwnedSwapchain,
		swapchain,
		negotiatedSwapchainFormat,
		outputResourcesRetired,
		[this](
			ID3D11Texture2D* b,
			std::vector<uint32_t>& px,
			D3D11_TEXTURE2D_DESC& d,
			std::string& err) {
			return ReadR10Texture(b, px, d, err);
		},
		fallbacks);
}

bool VpvHostAccess::ImplState::IsSigmaDeltaRule(const ConfiguredShaderRule& rule)
{
	return Vpv::RendererHost::IsSigmaDeltaRule(rule);
}

std::vector<ConfiguredShaderRule> VpvHostAccess::ImplState::TemporalDitherSelection(
	const std::vector<ConfiguredShaderRule>& requested,
	const std::string& mode)
{
	return Vpv::RendererHost::TemporalDitherSelection(requested, mode);
}

NlsMaskMapping::Mapping VpvHostAccess::ImplState::KnownNlsMapping() const
{
	return Vpv::RendererHost::KnownNlsMapping(
		nlsRule,
		bill.FixedNlsParameters(nlsRule),
		nlsDecision.stretchRatio,
		nlsDecision.verticalWarp);
}

void VpvHostAccess::ImplState::SetNlsSampling(const struct pl_hook* hook, bool catmull)
{
	Vpv::RendererHost::SetNlsSampling(hook, catmull);
}

void VpvHostAccess::ImplState::PublishCustomShaderStatus()
{
	Vpv::RendererHost::CustomShaderStatusHost h{
		customHooks,
		lowLatencyQueueActive.load(std::memory_order_acquire),
		vpvSettings,
		adaptiveDownscale,
		adaptiveNoSsimLogged,
		bitrateWeightScale,
		adaptiveStage,
		vpv.sourceAnalysis.sourceMonitor,
		debandLogged,
		debander,
		debanderIdle,
		detailPulseRuns,
		detailPulseLogged,
		detailPulseIdle,
		textureRestoreRuns,
		textureRestoreLogged,
		textureRestoreIdle,
		textureRestore.LastP11EnergyFallback(),
		shaderStatusMutex,
		activeCustomShaders,
		pipelineSlots.OriginalPathway(),
		&detailPulse.LastP11CropNote(),
		&appliedTemporalDither
	};
	Vpv::RendererHost::PublishCustomShaderStatus(h);
	// Hooks that did not load or were disabled at runtime (the chain republishes on every change): shown, never log-only.
	SyncFallback(FallbackCatalog::CustomHooksNotLoaded(customHooks.LoadFailures()));
}

EntranceSegment::Bindings VpvHostAccess::ImplState::EntranceBindings()
{
	return EntranceSegment::Bindings{
		&sourceRebase,
		&debander,
		&detailPulse,
		&textureRestore,
		&pipelineSlots,
		&vpvSettings.pipelineEntranceOnce,
		&rebaseFactor,
		&rebaseFactorX,
		&rebaseFromFactor,
		&rebaseFromFactorX,
		&debandThreshold,
		&vpDebandParams,
		&detailPulseParams,
		&textureRestoreParams,
		&detailPulseRuns,
		&textureRestoreRuns,
		&detailPulseInactive,
		&textureRestoreInactive,
		&detailPulseAheadSequence
	};
}

// ---- 2f. Intent motion, SDR lift & motion-producer planning -------------

void VpvHostAccess::ImplState::ConfigureIntentMotion()
{
	Vpv::IntentMotion::Configure(
		vpv.motion.intent,
		vpvSettings,
		contentIntent.get());
}

double VpvHostAccess::ImplState::EaseBlackShare(double measured, bool haveMeasurement)
{
	return Vpv::IntentMotion::EaseBlackShare(
		vpv.motion.intent,
		vpvSettings.intentEaseSeconds,
		measured,
		haveMeasurement);
}

double VpvHostAccess::ImplState::LedDisplayGamma(enum pl_color_transfer transfer)
{
	return Vpv::LedSdrLift::DisplayGamma(transfer);
}

void VpvHostAccess::ImplState::PlanMotionProducer()
{
	VpMotion::VectorEngine::ProducerInputs pin;
	pin.lowLatency = &lowLatencyQueueActive;
	pin.queuedFutureFrames = &queuedFutureFrames;
	pin.opticalFlow = vpvSettings.opticalFlow;
	pin.motionAheadFrames = vpvSettings.motionAheadFrames;
	pin.generalRateFixes = vpvSettings.generalRateFixes;
	pin.sourceHz = dejudderSourceHz;
	pin.gpu = d3d11 ? d3d11->gpu : nullptr;
	pin.dejudderPresent = dejudder != nullptr;
	pin.vectorDemand = vpvSettings.vectorDemand;   // MOA-9
	pin.dejudderEstimating = dejudder &&
		(dejudderReason == DejudderPolicy::Reason::Active ||
		 dejudderReason == DejudderPolicy::Reason::NoNextFrame ||
		 dejudderReason == DejudderPolicy::Reason::NextFrameDiffers);
	pin.dejudderCanEngage = dejudder &&
		DejudderPolicy::CanEngageOrAcquiring(dejudderReason, pulldownAcquiring);
	vectorEngine.PlanProducer(pin);
}

// =========================================================================
// 3. Internal Host Helpers (VpvLvrHelpers)
// =========================================================================

namespace VpvLvrHelpers
{
	// The GPU RGB unpack's texture as libplacebo must read it: derived from what the kernel wrote (GpuRgbUnpack::Repr).
	inline void SetKernelRgbRepr(pl_frame& image, VideoFrameEncoding enc, GpuRgbUnpack::RangeOverride range)
	{
		const GpuRgbUnpack::TextureRepr repr = GpuRgbUnpack::Repr(enc, range);
		image.repr.sys = PL_COLOR_SYSTEM_RGB;
		image.repr.levels = repr.full ? PL_COLOR_LEVELS_FULL : PL_COLOR_LEVELS_LIMITED;
		image.repr.bits.sample_depth = 16;
		image.repr.bits.color_depth = repr.colorDepth;
		image.repr.bits.bit_shift = repr.bitShift;
	}

	inline bool UploadRgbCpuFallbackPlanes(VpvHostAccess::ImplState& s, const VideoState& state,
		int width, int height, pl_frame& image)
	{
		const size_t yStride = static_cast<size_t>(width) * 2;
		// PRECISION-OK 119#60: raw byte pointer to 16-bit UNORM plane (pixel_stride=2, component_size[0]=16)
		const uint8_t* const yPtr = s.rgbCpuPixels.data();
		struct pl_plane_data yData{};
		yData.type = PL_FMT_UNORM;
		yData.pixel_stride = 2;
		yData.row_stride = yStride;
		yData.width = width;
		yData.height = height;
		yData.pixels = yPtr;
		yData.component_size[0] = 16;
		yData.component_map[0] = PL_CHANNEL_Y;
		struct pl_plane_data uvData{};
		uvData.type = PL_FMT_UNORM;
		uvData.pixel_stride = 4;
		uvData.row_stride = yStride;
		uvData.width = width / 2;
		uvData.height = (height + 1) / 2;
		uvData.pixels = yPtr + yStride * static_cast<size_t>(height);
		uvData.component_size[0] = 16;
		uvData.component_size[1] = 16;
		uvData.component_map[0] = PL_CHANNEL_CB;
		uvData.component_map[1] = PL_CHANNEL_CR;
		if (!pl_upload_plane(s.d3d11->gpu, &image.planes[0], &s.textures[0], &yData) ||
			!pl_upload_plane(s.d3d11->gpu, &image.planes[1], &s.textures[1], &uvData))
			return false;
		image.num_planes = 2;
		for (int plane = 0; plane < 2; ++plane)
		{
			image.planes[plane].shift_x = 0.0f;
			image.planes[plane].shift_y = 0.0f;
			image.planes[plane].flipped = state.invertedVertical;
		}
		s.dejudderRgbLuma = nullptr;
		s.drawRgbCpuFallback = true;
		return true;
	}

	// IN-A-04. 1: uploaded P010 from Bill's CPU formatter. -1: ARGB / BGRA, Bill's native 8-bit upload takes the frame (return 0
	// to the caller). 0: nothing worked, the caller aborts the frame as before.
	inline int RgbCpuFallbackUpload(VpvHostAccess::ImplState& s, const VideoState& state,
		const VpvHostAccess::ImplState::ConvertedPayload& payload, int width, int height, pl_frame& image)
	{
		if (GpuRgbUnpack::Is8Bit(Vpv::Capture::RawEncodingOf(payload)))
			return -1;
		if (!s.UnpackRgbOnCpu(payload, state))
			return 0;
		return UploadRgbCpuFallbackPlanes(s, state, width, height, image) ? 1 : 0;
	}

	inline void ReleaseAdapter(void* ptr) noexcept
	{
		if (ptr)
			static_cast<IDXGIAdapter1*>(ptr)->Release();
	}

	inline bool RuleIsContentGated(const ConfigFile& config, const std::string& section)
	{
		std::string whenExpr;
		if (!config.TryGetString(section, "when", whenExpr) || whenExpr.empty())
			return false;
		const std::string lower = ConfigFile::NormalizeName(whenExpr);
		return lower.find("content") != std::string::npos;
	}

	inline void PruneFrameMetaBeforeLocked(
		std::unordered_map<uint64_t, VpvQueuedFrameMeta>& frameMeta,
		uint64_t minKeepSequence)
	{
		for (auto it = frameMeta.begin(); it != frameMeta.end();)
		{
			if (it->first < minKeepSequence)
				it = frameMeta.erase(it);
			else
				++it;
		}
	}

	// Original restores Bill's projected deband exactly (the snapshot), never the VP-V-graded grain.
	inline void ApplyVpvSettingsToImpl(
		VpvHostAccess::ImplState& s,
		const RendererSettingsExtension& nextVpv)
	{
		RendererSettingsExtension effectiveVpv = nextVpv;
		if (s.unattachedOriginalLock.load(std::memory_order_acquire))
		{
			effectiveVpv = RendererSettingsExtension{};
			effectiveVpv.pipelineOriginalPathway = true;
		}
		if (effectiveVpv.renderAhead && !s.vpvSettings.renderAhead)
			s.renderAheadEpoch.Invalidate();
		if (effectiveVpv.outputDepth != s.vpvSettings.outputDepth)
			s.InvalidateOutputDepthCache();
		const bool tdActiveForEpoch = !effectiveVpv.pipelineOriginalPathway &&
			effectiveVpv.temporalDetail != "off" &&
			effectiveVpv.latencyMode != VpSkeleton::Admission::LatencyMode::Competitive &&
			!(effectiveVpv.latencyMode == VpSkeleton::Admission::LatencyMode::Games && !effectiveVpv.tdGamesMode);
		const int tdAheadForEpoch = (!tdActiveForEpoch || VpQueueTiming::IsLowLatencyMode(effectiveVpv.latencyMode))
			? DelayBudget::kDesignDepth
			: TdV2::ClampLookaheadFrames(effectiveVpv.tdLookaheadFrames);
		const RenderAhead::TdEpochState td = RenderAhead::TdEpochStateFor(
			tdActiveForEpoch ? effectiveVpv.temporalDetail : std::string("off"),
			tdAheadForEpoch);
		if (s.renderAheadPresenter.SetTemporalDetail(td))
		{
			const std::string text = RenderAhead::TdEpochDecisionText(td);
			DiagnosticHistory::Global().RecordDecision("ra-epoch", text.c_str(), static_cast<int64_t>(td.Key()));
		}
		s.vpvSettings = effectiveVpv;
		++s.activeSettingsGeneration;
		s.UpdatePipelineSlots(s.vpvSettings);
		s.RefreshDebandYield(s.pipelineSlots.OriginalPathway());
		if (!s.pipelineSlots.OriginalPathway())
		{
			Vpv::RenderParameters::ApplySaturation(
				s.vpvSettings.saturation,
				s.colorAdjustment,
				s.renderParams);
			if (s.renderParams.deband_params)
			{
				if (s.renderParams.deband_params != &s.debandParams)
					s.debandParams = *s.renderParams.deband_params;
				if (s.vpvSettings.debandGrain)
				{
					if (s.hasBillDebandGrain)
						s.debandParams.grain = s.billDebandGrain;
				}
				else
				{
					s.debandParams.grain = 0.0f;
				}
				s.renderParams.deband_params = &s.debandParams;
			}
			s.ApplyYieldedDebandGrainPolicy();
		}
		s.vpv.calibration.calibrationStatusAvailable = false;
		s.edgeBlanking = s.vpvSettings.edgeBlanking;
		s.edgeBlankingLogged = false;
		s.CaptureApplySettings();
		if (s.vpvSettings.pipelineOriginalPathway)
			s.ResetEntrancePlan();
		{
			std::lock_guard<std::mutex> lock(s.publishedVpvMutex);
			s.publishedVpvSettings = s.vpvSettings;
			s.publishedVpvAvailable = true;
		}
	}

	inline void ConsumePendingVpvSettingsLocked(VpvHostAccess::ImplState& s)
	{
		RendererSettingsExtension pending;
		bool havePending = false;
		{
			std::lock_guard<std::mutex> lock(s.pendingVpvMutex);
			if (s.hasPendingVpvSettings)
			{
				pending = s.pendingVpvSettings;
				s.hasPendingVpvSettings = false;
				havePending = true;
			}
		}
		if (havePending)
			ApplyVpvSettingsToImpl(s, pending);
	}

	inline bool PresentDejudderExtrasImpl(
		VpvHostAccess::ImplState& i,
		const Vpv::Dejudder::ExtrasFrame& f)
	{
		struct Calls final : Vpv::Dejudder::ExtrasHostCalls
		{
			VpvHostAccess::ImplState& i;
			explicit Calls(VpvHostAccess::ImplState& impl) : i(impl) {}
			void DejudderHold(const char* why) override { i.DejudderHold(why); }
			void UpdateRenderAheadBudget(double captureRateHz) override
			{
				i.UpdateRenderAheadBudget(captureRateHz);
			}
			bool RenderAheadActive() const override { return i.RenderAheadActive(); }
			::Dejudder::Settings RenderedWarpSettings(int outputHeight) const override
			{
				return i.RenderedWarpSettings(outputHeight);
			}
			OpenLoopDisplayRate::Choice SelectDejudderDisplayRate() override
			{
				return i.SelectDejudderDisplayRate();
			}
			void ResolveRenderAheadTimers() override { i.ResolveRenderAheadTimers(); }
			void ResetRenderAheadGate(const char* why) override { i.ResetRenderAheadGate(why); }
			double OpenLoopGridVsync(
				double displayHz,
				double now,
				double qpcFrequency) const override
			{
				return VpvHostAccess::ImplState::OpenLoopGridVsync(displayHz, now, qpcFrequency);
			}
			int UpdateRenderAheadGate(
				double now,
				double sourcePeriod,
				double displayPeriod,
				bool late,
				int maxExtras) override
			{
				return i.UpdateRenderAheadGate(now, sourcePeriod, displayPeriod, late, maxExtras);
			}
			bool EntranceOnce() const override { return i.EntranceOnce(); }
			bool EntranceOnceExtra(
				const pl_frame& image,
				uint64_t sourceSequence,
				uint64_t nextSourceSequence,
				bool interpolating,
				const ::Dejudder::Planes& a,
				::Dejudder::Planes& processedA,
				::Dejudder::Planes& processedB,
				const pl_frame*& processedFrame) override
			{
				return VpvImpl::EntranceOnceExtra(
					i,
					image,
					sourceSequence,
					nextSourceSequence,
					interpolating,
					a,
					processedA,
					processedB,
					processedFrame);
			}
			void DrainEntranceBeforeRender() override { VpvImpl::DrainEntranceBeforeRender(i); }
			bool DitherVectorsSupported() const override { return i.DitherVectorsSupported(); }
			bool RenderCrossfadeMix(
				const pl_frame& from,
				const pl_frame& to,
				pl_frame& target,
				const pl_render_params& params,
				const pl_color_space* historyColor,
				double factor) override
			{
				return VpvImpl::RenderCrossfadeMix(
					i,
					from,
					to,
					target,
					params,
					historyColor,
					factor);
			}
			bool EstimateAhead(
				uint64_t sourceSequence,
				uint64_t nextSourceSequence,
				bool renderedPath,
				Vpv::Dejudder::FrameGpuTimingScope* timing) override
			{
				return VpvImpl::EstimateAhead(
					i,
					sourceSequence,
					nextSourceSequence,
					renderedPath,
					timing);
			}
			void SyncFallback(const FallbackCatalog::Decision& entry) override
			{
				i.SyncFallback(entry);
			}
			VpMotion::P3FieldSet LiveFieldSet() const override { return i.vectorEstimate.Live(); }
			void RefreshSnapshotFields(
				pl_tex& warpField,
				pl_tex& warpTrust,
				pl_tex& warpSub,
				pl_tex& warpCamera,
				pl_tex& warpMask,
				pl_tex& warpVectorOk) const override
			{
				const auto snapSet = i.vectorEstimate.Snapshot();
				warpField = snapSet.Field();
				warpTrust = i.vectorEstimate.LookAheadTrust();
				warpSub = snapSet.SubField();
				if (warpCamera)
					warpCamera = snapSet.Camera();
				if (warpMask)
					warpMask = snapSet.PixelMask();
				if (warpVectorOk)
					warpVectorOk = snapSet.VectorOk();
			}
			pl_tex Occlusion(int slot) const override { return i.vectorEstimate.Occlusion(slot); }
		} calls(i);

		Vpv::Dejudder::ExtrasHost host{
			&i,
			i.log,
			i.d3d11,
			i.renderer,
			i.swapchain,
			i.vpOwnedSwapchain.p,
			i.vpvSettings,
			i.actualOutput.presentationModel == LibplaceboOutput::PresentationModel::FLIP,
			i.textures,
			i.presentationTelemetry,
			i.gpuFrameTimer,
			i.passTimerHook,
			i.renderTimingContext.p,
			i.outputEncodingRepair,
			i.occlusionMaskHook,
			i.grainToleranceParamSet,
			i.dejudderMaskParamSet,
			i.temporalRenderer.Active(),
			i.outputMerger.get(),
			i.entrance,
			i.entranceOnceAheadNow,
			i.startupHoldBlack,
			i.rebaseFade,
			i.resync,
			i.resyncDrive,
			i.frameInterpolator,
			i.renderAheadExtraTimer,
			i.renderAheadEstimateTimer,
			i.renderAheadTimersReady,
			i.dejudderPolicy,
			i.renderAheadPresenter,
			i.motionValidity,
			i.dejudder,
			i.dejudderEstimatedSequence,
			i.dejudderEstimatedEpoch,
			i.dejudderLayout.valid,
			i.dejudderLayout.rgb,
			i.dejudderNextTextures,
			i.dejudderAhead,
			i.renderAheadBudgetCredit,
			&calls,
			&i.outputFinish.RepairLatch()
		};
		return Vpv::Dejudder::PresentExtras(host, i.dejudderExtras, f);
	}
}

// =========================================================================
// 4. S6: Settings Load & Display-Rule Tracking
// =========================================================================

void VpvHostAccess::OnProfileRuleApplied(
	const ConfigFile& config,
	const std::string& section,
	const std::string& ruleName)
{
	auto& staging = VpvHostStore::ThreadSettings();
	if (!staging.matchedRules.empty() && staging.matchedRules.back().config != &config)
		staging.matchedRules.clear();
	VpvHostStore::MatchedRule entry;
	entry.config = &config;
	entry.section = section;
	entry.name = ruleName;
	entry.contentGated = VpvLvrHelpers::RuleIsContentGated(config, section);
	staging.matchedRules.push_back(std::move(entry));
}

void VpvHostAccess::OnSettingsLoaded(
	const ConfigFile& config,
	bool& presentEveryVsync,
	std::string& chromaUpscaler,
	std::string& dithering)
{
	auto& staging = VpvHostStore::ThreadSettings();

	staging.preOverridePresentEveryVsync = presentEveryVsync;
	staging.preOverrideChromaUpscaler = chromaUpscaler;
	staging.preOverrideDithering = dithering;
	staging.hasPreOverrideBillSettings = true;

	const bool forceUnattachedOriginal =
		staging.unattachedOriginalLock ||
		VpvHostStore::IsUnattachedBuildConfig(&config) ||
		(!staging.allowSettingsLoadInTest && !Vpv::IsAttached());
	if (forceUnattachedOriginal)
	{
		staging.matchedRules.clear();
		RendererSettingsExtension ext{};
		ext.pipelineOriginalPathway = true;
		staging.lastLoaded = ext;
		staging.customShaderParams.reset();
		staging.hasLastLoaded = true;
		return;
	}

	// Clear stale process-wide invalid/retired choice notices on each settings load so fixed
	// values release their fallback notices instead of persisting for the lifetime of the process.
	InvalidChoice::ResetSession();
	RetiredChoice::ResetSession();

	ConfigFile vpvConfig;
	bool usedLegacyFallback = false;
	std::string sidecarErr;
	const bool sidecarOk = Vpv::SidecarConfig::LoadEffective(
		config, vpvConfig, &usedLegacyFallback, &sidecarErr);

	RendererSettingsExtension ext{};
	if (sidecarOk)
	{
		RendererSettingsHooks::ReadBase(vpvConfig, ext);
	}
	else
	{
		const std::string detail = sidecarErr.empty()
			? std::string("vpv.cfg: failed to load sidecar configuration")
			: sidecarErr;
		ext.pipelineOriginalPathway = true;
		ext.pipelineSettingsProblems += detail + "; ";
		// VPV-FALLBACK vpv-sidecar-load: existing vpv.cfg load/parse error fails closed onto Original pathway
		DebugLog::Log(
			"vpv.cfg: OnSettingsLoaded rejected sidecar config; failing closed onto Original pathway: %s",
			detail.c_str());
	}

	// OD-2 2026-12-05: which Bill keys are EXPLICIT in the host VideoProcessor.cfg (base or a matched rule
	// section). Scan the raw file at config.GetLoadedPath() so keys synthesized in memory by Bill's
	// QualityProfileMigration::Apply (such as [vprenderer.scaling.default] dithering: blue_noise) are
	// never mistaken for an explicit user choice.
	bool billChromaExplicit = false;
	bool billDitheringExplicit = false;
	{
		std::set<std::string> candidateSections;
		candidateSections.insert("vprenderer");
		candidateSections.insert("vpvr.display");
		candidateSections.insert("display");
		candidateSections.insert("libplacebo");
		for (const auto& rule : staging.matchedRules)
		{
			if (rule.config != &config)
				continue;
			const std::string normSec = ConfigFile::NormalizeName(rule.section);
			if (!normSec.empty())
			{
				candidateSections.insert(normSec);
				if (normSec.compare(0, 19, "vprenderer.scaling.") == 0)
					candidateSections.insert("vprenderer." + normSec.substr(19));
			}
		}
		const std::string hostPath = config.GetLoadedPath();
		std::ifstream rawFile;
		if (!hostPath.empty())
			rawFile.open(hostPath);
		if (rawFile.is_open())
		{
			auto stripComment = [](const std::string& value) -> std::string {
				for (size_t i = 0; i < value.size(); ++i)
				{
					const char c = value[i];
					if ((c == '#' || c == ';') &&
						(i == 0 || std::isspace(static_cast<unsigned char>(value[i - 1]))))
					{
						return value.substr(0, i);
					}
				}
				return value;
			};
			std::string line;
			std::string currentSection;
			bool firstLine = true;
			while (std::getline(rawFile, line))
			{
				if (firstLine)
				{
					firstLine = false;
					if (line.size() >= 3 &&
						static_cast<unsigned char>(line[0]) == 0xEF &&
						static_cast<unsigned char>(line[1]) == 0xBB &&
						static_cast<unsigned char>(line[2]) == 0xBF)
					{
						line.erase(0, 3);
					}
				}
				const std::string trimmed = ConfigFile::Trim(stripComment(line));
				if (trimmed.empty())
					continue;
				if (trimmed.front() == '[' && trimmed.back() == ']' && trimmed.size() > 2)
				{
					currentSection = ConfigFile::NormalizeName(trimmed.substr(1, trimmed.size() - 2));
					continue;
				}
				if (currentSection.empty() || candidateSections.find(currentSection) == candidateSections.end())
					continue;
				const size_t sep = trimmed.find_first_of(":=");
				if (sep == std::string::npos)
					continue;
				const std::string val = ConfigFile::Trim(trimmed.substr(sep + 1));
				if (val.empty())
					continue;
				const std::string key = ConfigFile::NormalizeName(trimmed.substr(0, sep));
				if (key == "chroma_upscaler")
					billChromaExplicit = true;
				else if (key == "dithering")
					billDitheringExplicit = true;
			}
		}
		else
		{
			if (!hostPath.empty())
			{
				DebugLog::Log(
					"vpv.cfg: unable to open host config '%s' to check explicit Bill overrides; falling back to in-memory config",
					hostPath.c_str());
			}
			std::string raw;
			if (RendererConfigView(config).TryGetDisplayString("chroma_upscaler", raw))
				billChromaExplicit = true;
			if (RendererConfigView(config).TryGetDisplayString("dithering", raw))
				billDitheringExplicit = true;
			for (const auto& rule : staging.matchedRules)
			{
				if (rule.config != &config)
					continue;
				if (config.TryGetString(rule.section, "chroma_upscaler", raw))
					billChromaExplicit = true;
				if (config.TryGetString(rule.section, "dithering", raw))
					billDitheringExplicit = true;
			}
		}
	}

	auto acceptVpvChroma = [](const std::string& raw, std::string& dst) -> bool {
		const std::string norm = ConfigFile::NormalizeName(raw);
		if (norm == "auto" || norm == "upscaler" || norm == "bilinear" ||
			norm == "bicubic" || norm == "catmull_rom" || norm == "lanczos" ||
			norm == "ewa_lanczos" || norm == "ewa_lanczossharp")
		{
			dst = norm;
			return true;
		}
		return false;
	};
	auto acceptVpvDithering = [](const std::string& raw, std::string& dst) -> bool {
		const std::string norm = ConfigFile::NormalizeName(raw);
		if (norm == "auto" || norm == "on" || norm == "true")
		{
			dst = "blue_noise";
			return true;
		}
		if (norm == "off" || norm == "false" || norm == "none")
		{
			dst = "off";
			return true;
		}
		if (norm == "blue_noise" ||
			norm == "ordered_lut" ||
			norm == "ordered_fixed" ||
			norm == "white_noise" ||
			norm == "error_diffusion_simple" ||
			norm == "error_diffusion_false_fs" ||
			norm == "error_diffusion_sierra_lite" ||
			norm == "error_diffusion_floyd_steinberg" ||
			norm == "error_diffusion_atkinson" ||
			norm == "error_diffusion_jarvis_judice_ninke" ||
			norm == "error_diffusion_stucki" ||
			norm == "error_diffusion_burkes" ||
			norm == "error_diffusion_sierra2" ||
			norm == "error_diffusion_sierra3")
		{
			dst = norm;
			return true;
		}
		return false;
	};

	// B2 single-authority: when sibling vpv.cfg exists (!usedLegacyFallback), NEVER seed
	// vpvChroma or vpvDithering from VideoProcessor.cfg base or profile rules. Start at
	// VP-V defaults ("auto" / "blue_noise") and apply ONLY vpv.cfg base + matched rules.
	// Legacy fallback (usedLegacyFallback == true, no vpv.cfg on disk) retains reading
	// VideoProcessor.cfg; Original pathway keeps Bill's untouched chromaUpscaler & dithering.
	std::string vpvChroma = "auto";
	std::string vpvDithering = usedLegacyFallback ? dithering : std::string("blue_noise");
	if (usedLegacyFallback)
	{
		std::string rawBillChroma;
		if (RendererConfigView(config).TryGetDisplayString("chroma_upscaler", rawBillChroma))
		{
			const std::string norm = ConfigFile::NormalizeName(rawBillChroma);
			if (OriginalPathway::IsBillChromaFilter(norm))
				vpvChroma = norm;
		}
		for (const auto& rule : staging.matchedRules)
		{
			if (rule.config != &config)
				continue;
			std::string ruleBillChroma;
			if (config.TryGetString(rule.section, "chroma_upscaler", ruleBillChroma))
			{
				const std::string norm = ConfigFile::NormalizeName(ruleBillChroma);
				if (OriginalPathway::IsBillChromaFilter(norm))
					vpvChroma = norm;
			}
		}
	}

	bool hasVpvDithering = false;
	if (sidecarOk)
	{
		std::string rawChroma;
		if (RendererConfigView(vpvConfig).TryGetDisplayString("chroma_upscaler", rawChroma))
			acceptVpvChroma(rawChroma, vpvChroma);
		std::string rawDither;
		if (RendererConfigView(vpvConfig).TryGetDisplayString("dithering", rawDither))
		{
			if (acceptVpvDithering(rawDither, vpvDithering))
				hasVpvDithering = true;
			else if (!usedLegacyFallback)
				DebugLog::Log("vpv.cfg: invalid dithering value '%s'; retaining base setting",
					rawDither.c_str());
		}
	}

	DisplayRuleExpression::ValueLookup baseRuleLookup = staging.activeRuleLookup;
	if (!baseRuleLookup)
		baseRuleLookup = VpvHostStore::LatestRuleLookup();
	const Vpv::ProfileRules::RuleVariables activeRuleVars = Vpv::ProfileRules::ActiveRuleVariables();
	const DisplayRuleExpression::ValueLookup effectiveRuleLookup =
		Vpv::ProfileRules::WrapLookup(baseRuleLookup, activeRuleVars);

	auto applySidecarSection = [&](const std::string& section, const std::string& name, bool contentGated) {
		std::string rawChroma;
		if (vpvConfig.TryGetString(section, "chroma_upscaler", rawChroma))
			acceptVpvChroma(rawChroma, vpvChroma);
		std::string rawDither;
		if (vpvConfig.TryGetString(section, "dithering", rawDither))
		{
			if (acceptVpvDithering(rawDither, vpvDithering))
				hasVpvDithering = true;
			else if (!usedLegacyFallback)
				DebugLog::Log("vpv.cfg [%s]: invalid dithering value '%s'; retaining base setting",
					section.c_str(), rawDither.c_str());
		}
		RendererSettingsHooks::ReadProfile(
			vpvConfig,
			section,
			name,
			contentGated,
			ext);
	};

	std::set<std::string> appliedSidecarSections;
	for (const auto& rule : staging.matchedRules)
	{
		if (rule.config != &config)
			continue;
		if (sidecarOk)
		{
			const std::string normSection = ConfigFile::NormalizeName(rule.section);
			if (!usedLegacyFallback && !ext.pipelineOriginalPathway)
			{
				std::string sidecarWhen;
				if (vpvConfig.TryGetString(rule.section, "when", sidecarWhen))
				{
					const std::string trimmedWhen = ConfigFile::Trim(sidecarWhen);
					if (!trimmedWhen.empty())
					{
						int spec = 0;
						std::string whenErr;
						if (!Vpv::RuleExpression::Matches(trimmedWhen, effectiveRuleLookup, spec, whenErr))
							continue;
					}
				}
			}
			applySidecarSection(rule.section, rule.name, rule.contentGated);
			appliedSidecarSections.insert(normSection);
		}
	}
	if (sidecarOk && !usedLegacyFallback && !ext.pipelineOriginalPathway)
	{
		std::vector<Vpv::ProfileRules::MatchedSection> sidecarMatched;
		std::string sidecarRuleErr;
		if (Vpv::ProfileRules::SelectSidecarRendererSections(
				vpvConfig, effectiveRuleLookup, sidecarMatched, &sidecarRuleErr))
		{
			for (const auto& m : sidecarMatched)
			{
				if (appliedSidecarSections.count(m.section) != 0)
					continue;
				applySidecarSection(m.section, m.name, m.contentGated);
				appliedSidecarSections.insert(m.section);
			}
		}
		else if (!sidecarRuleErr.empty())
		{
			DebugLog::Log("vpv.cfg: sidecar profile rule evaluation failed: %s", sidecarRuleErr.c_str());
		}
	}
	staging.matchedRules.clear();

	RendererExtension::SettingsLoadContext ctx;
	ctx.settings = &ext;
	if (sidecarOk)
	{
		ctx.phase = RendererExtension::SettingsPhase::ReadGlobal;
		ctx.config = &vpvConfig;
		RendererExtension::SettingsLoad(ctx);
	}

	// Pass Bill's untouched chromaUpscaler on Original pathway so OriginalPathway::ChromaOverride
	// preserves any explicit Bill filter in VideoProcessor.cfg rather than clobbering it with
	// a VP-V value from vpv.cfg.
	std::string billChromaForOriginal = chromaUpscaler;
	RendererExtension::SettingsOverrides overrides;
	ctx.phase = RendererExtension::SettingsPhase::PostLoad;
	ctx.flag = presentEveryVsync;
	ctx.other = ext.pipelineOriginalPathway ? &billChromaForOriginal : &vpvChroma;
	ctx.result = &overrides;
	RendererExtension::SettingsLoad(ctx);

	if (overrides.hasPresentEveryVsync)
		presentEveryVsync = overrides.presentEveryVsync;
	if (ext.pipelineOriginalPathway)
	{
		if (overrides.chromaUpscaler)
			chromaUpscaler = overrides.chromaUpscaler;
	}
	else
	{
		chromaUpscaler = overrides.chromaUpscaler
			? std::string(overrides.chromaUpscaler)
			: vpvChroma;
		const bool outputDitherOff = CalibrationLutHost::ContainsSlotToken(ext.pipelineSlotsOff, "output.dither");
		if (!outputDitherOff)
		{
			if (!usedLegacyFallback)
				dithering = vpvDithering;
			else if (hasVpvDithering)
				dithering = vpvDithering;
		}

		// OD-2: the winner is unchanged; an explicit Bill value that VP-V replaced is made visible.
		auto replaced = [&](bool explicitInBill, const std::string& billValue, const std::string& finalValue) {
			if (!explicitInBill ||
				ConfigFile::NormalizeName(billValue) == ConfigFile::NormalizeName(finalValue))
				return;
			if (!ext.billChoicesReplaced.empty())
				ext.billChoicesReplaced += "; ";
			ext.billChoicesReplaced += FallbackCatalog::BillChoiceReplacedText(billValue, finalValue);
		};
		replaced(billChromaExplicit, staging.preOverrideChromaUpscaler, chromaUpscaler);
		replaced(billDitheringExplicit, staging.preOverrideDithering, dithering);
	}

	auto customParams = std::make_shared<Vpv::TargetShaderPolicy::CustomShaderParamTable>();
	if (sidecarOk && !usedLegacyFallback)
		Vpv::TargetShaderPolicy::CollectCustomShaderParametersWithSidecar(config, vpvConfig, *customParams);
	else
		Vpv::TargetShaderPolicy::CollectCustomShaderParameters(config, *customParams);
	staging.customShaderParams = std::move(customParams);

	staging.lastLoaded = ext;
	staging.hasLastLoaded = true;
}

// =========================================================================
// 5. S7: GPU & Queue Lifecycle
// =========================================================================

VpvDeviceParamsGuard VpvHostAccess::PrepareGpuDevice(void* h, pl_d3d11_params& deviceParams)
{
	ImplState& s = VpvHostStore::ImplOf(h);
	auto& staging = VpvHostStore::ThreadSettings();
	const RendererState* ownerRs = s.ownerRenderer ? VpvHostStore::FindRenderer(s.ownerRenderer) : nullptr;
	const bool locked = s.unattachedOriginalLock.load(std::memory_order_acquire) ||
		staging.unattachedOriginalLock ||
		(ownerRs && ownerRs->m_unattachedOriginalLock.load(std::memory_order_acquire)) ||
		!Vpv::IsAttached();
	s.unattachedOriginalLock.store(locked, std::memory_order_release);
	if (locked)
	{
		staging.hasLastLoaded = false;
		staging.customShaderParams.reset();
		if (staging.hasPreOverrideBillSettings)
		{
			// Mixed-process safety: if the DLL became attached after this unattached renderer
			// was constructed, restore Bill's exact pre-override settings on m_renderThread.
			s.activeSettings.presentEveryVsync = staging.preOverridePresentEveryVsync;
			s.activeSettings.chromaUpscaler = staging.preOverrideChromaUpscaler;
			s.activeSettings.dithering = staging.preOverrideDithering;
			s.lockedBillChromaUpscaler = staging.preOverrideChromaUpscaler;
			s.hasLockedBillChromaUpscaler = true;
			s.bill.PublishSettingsState();
		}
		std::atomic_store(&s.customShaderParams,
			std::shared_ptr<const Vpv::TargetShaderPolicy::CustomShaderParamTable>());
		VpvLvrHelpers::ApplyVpvSettingsToImpl(s, RendererSettingsExtension{});
	}
	else if (staging.hasLastLoaded)
	{
		s.hasLockedBillChromaUpscaler = false;
		std::atomic_store(&s.customShaderParams, staging.customShaderParams);
		VpvLvrHelpers::ApplyVpvSettingsToImpl(s, staging.lastLoaded);
		staging.hasLastLoaded = false;
		staging.customShaderParams.reset();
	}
	else
	{
		s.hasLockedBillChromaUpscaler = false;
		std::atomic_store(&s.customShaderParams,
			std::shared_ptr<const Vpv::TargetShaderPolicy::CustomShaderParamTable>());
		VpvLvrHelpers::ApplyVpvSettingsToImpl(s, RendererSettingsExtension{});
	}
	staging.hasPreOverrideBillSettings = false;

	IDXGIAdapter1* testAdapter = nullptr;
	VpDiagnostics::TestAdapterFromEnvironment(&testAdapter);
	if (testAdapter)
		deviceParams.adapter = testAdapter;
	if (VpDiagnostics::D3D11DebugFromEnvironment())
		deviceParams.debug = true;
	return VpvDeviceParamsGuard(testAdapter, &VpvLvrHelpers::ReleaseAdapter);
}

// VPV-GATED
void VpvHostAccess::OnGpuCreated(void* h, const void* gpu, ID3D11Device* device)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	ImplState& s = VpvHostStore::ImplOf(h);
	s.InvalidateOutputDepthCache();
	s.delaySwapchainFrames.store(
		static_cast<int>(s.bill.appliedPresentationDepth),
		std::memory_order_release);
	s.renderAheadTimersReady = s.renderTimingContext &&
		s.renderAheadExtraTimer.Initialize(device) &&
		s.renderAheadEstimateTimer.Initialize(device);
	if (!s.renderAheadTimersReady)
	{
		s.renderAheadExtraTimer.ReleaseResources();
		s.renderAheadEstimateTimer.ReleaseResources();
	}
	RendererExtension::NotifyLifecycle(
		RendererExtension::Lifecycle::GpuCreated,
		&s,
		static_cast<pl_gpu>(gpu),
		device);
}

void VpvHostAccess::OnRefreshSwitchDone(void* h, double inputHz, bool interlaced, bool switchWanted)
{
	if (OriginalPathwayOf(h))
		return;
	ImplState* s = VpvHostStore::FindImpl(h);
	if (!s || s->pipelineSlots.OriginalPathway())
		return;
	s->InvalidateOutputDepthCache();
	s->lowLatencyDiscontinuityPending.store(true, std::memory_order_release);
	s->lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
	{
		std::lock_guard<std::mutex> guard(s->llPaceMutex);
		s->llPaceAnchor = ImplState::LowLatencyPaceAnchor{};
	}
	const double contentHz = interlaced ? inputHz * 2.0 : inputHz;
	const MonitorRefreshReading kept = switchWanted ? MonitorExactRefreshHz(s->videoHwnd) : MonitorRefreshReading{};
	const bool mismatch = switchWanted && contentHz > 0.0 && kept.hz > 0.0 && !RefreshRateMatches(kept.hz, contentHz, kept.exact);
	s->SyncFallback(FallbackCatalog::RefreshRate(mismatch, contentHz, kept.hz, "the display did not take a matching mode"));
}

void VpvHostAccess::OnSubtitleWorkerWindow(void* h, uint64_t failed, uint64_t dropped, uint64_t expired)
{
	if (OriginalPathwayOf(h))
		return;
	ImplState* s = VpvHostStore::FindImpl(h);
	if (!s || s->pipelineSlots.OriginalPathway())
		return;
	const FallbackCatalog::SubtitleLoss loss = failed > 0 ? FallbackCatalog::SubtitleLoss::WorkerError :
		dropped > 0 ? FallbackCatalog::SubtitleLoss::JobsDropped :
		expired > 0 ? FallbackCatalog::SubtitleLoss::CueDropped : FallbackCatalog::SubtitleLoss::None;
	s->SyncFallback(FallbackCatalog::SubtitleDetection(loss));
}

// CF-C LUT: W6 called this at the top of ConfigureDisplayLutForTarget; REGRAFT-1 dropped it, so calibration_lut_stage
// vp/auto never took effect. The decision stays in CalibrationLutHost (FrameStageFacts, AutoKeepsVpStage, UseVpStage).
bool VpvHostAccess::TakeDisplayLut(void* h, pl_frame&)
{
	if (OriginalPathwayOf(h))
		return false;
	ImplState& s = VpvHostStore::ImplOf(h);
	const CalibrationLutHost::StageFacts facts = CalibrationLutHost::FrameStageFacts(
		s.vpvSettings.calibrationLutStageConfigured, s.vpvSettings.calibrationLutStage,
		s.pipelineSlots.OriginalPathway(), s.pipelineSlots.Runs(PipelineSlots::Id::OutputCalibrationLut));
	return static_cast<bool>(s.calibrationHost.TakeLut(
		s.displayLutParsed ? s.displayLut : nullptr, facts, s.displayLutPath, s.displayLutStatus));
}

// VPV-GATED
void VpvHostAccess::OnShaderSelection(void* h, const std::string& selector,
	const std::vector<ConfiguredShaderRule>& selection)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	ImplState* s = VpvHostStore::FindImpl(h);
	if (!s)
		return;
	Vpv::RendererHost::RecordShaderSelection(
		s->shaderSelection, selector, selection, s->pipelineSlots.OriginalPathway());
}

void VpvHostAccess::OnGpuReleased(void* h)
{
	const std::shared_ptr<ImplState> sHold = VpvHostStore::FindImplShared(h);
	ImplState* const s = sHold.get();
	if (!s)
		return;
	s->vpUploadedRepr = VpvUploadedRepr{};
	s->customHooks.Clear();
	s->dynamicDrive.Release();
	s->outputColour.ReleaseGpu();
	s->sdrToneShape.Clear();
	s->sdrToneShapeConfigured = false;
	s->dvStage.ReleaseHooks();
	s->dvStage.ResetHdr10PlusState();
	s->drawHasHdr10Plus = false;
	s->drawHdr10Plus = Hdr10PlusMetadata{};
	Vpv::RendererHost::ReleaseVpNlsHook(s->vpNlsHook, s->vpNlsHookKey, s->vpNlsMissingReason);
	s->ReleaseFallback("vp_nls_shader");
	s->ResetLowLatencyState(true);
	s->grainSeparationHost.Release(s, [s](const FallbackCatalog::Decision& d) { s->SyncFallback(d); });
	s->ReleaseOutputDepthState();
	s->linkDepthBackend.Shutdown();
	if (s->ownerRenderer)
		if (RendererState* rs = VpvHostStore::FindRenderer(s->ownerRenderer))
			rs->ClearPendingHdr10Plus();
	if (s->d3d11 && s->d3d11->gpu)
	{
		if (s->outputMerger)
		{
			s->outputMerger->Release();
			s->outputMerger.reset();
		}
		s->dejudderExtras.dejudderOutput.Release();
		s->dejudderExtras.dejudderOutputSwapchain = nullptr;
		s->dejudderExtras.dejudderExtraIds.clear();
		s->dejudderExtras.dejudderMainRefresh.clear();
		s->dejudderExtras.dejudderIdsSwapchain = nullptr;
		s->dejudderPredictedVsync = 0.0;
		if (s->dejudderReasonChangesNotLogged > 0)
		{
			DebugLog::Log(
				"De-judder: %s at teardown (%llu changes not logged)",
				DejudderPolicy::Name(s->dejudderReason),
				s->dejudderReasonChangesNotLogged);
			s->dejudderReasonChangesNotLogged = 0;
		}
	}
	s->renderAheadExtraTimer.ReleaseResources();
	s->renderAheadEstimateTimer.ReleaseResources();
	s->renderAheadTimersReady = false;
	s->tdHost.Release();   // FP4: withdraws the temporal-detail demand and the engine request
	s->fastObjectsHost.Release([s](const FallbackCatalog::Decision& d) { s->SyncFallback(d); });   // Wave B: SCO-S-3 safe teardown before device release
	RendererExtension::NotifyLifecycle(RendererExtension::Lifecycle::GpuReleased, s);
	SaveTestShaderCacheOverride(*s);
	s->FlushDejudderHolds();
	VpvHostStore::DestroyImpl(h);
}

// VPV-GATED: runs under Bill's m_queueMutex; the early return takes no lock and changes no locking.
void VpvHostAccess::OnQueueFlush(
	LibplaceboVideoRenderer& r,
	uint64_t generation,
	const char* /*reason*/)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState& rs = VpvHostStore::RendererOf(r);
	rs.m_ingressTimestampResetEpoch.fetch_add(1, std::memory_order_release);
	rs.m_frameMeta.clear();
	rs.m_hasPendingIngressMeta = false;
	rs.ClearPendingHdr10Plus();
	rs.m_pendingLowLatencyDrop.store(false, std::memory_order_release);
	rs.m_lastObservedCapacityDrops = r.m_queueCapacityDrops.load(std::memory_order_relaxed);
	rs.m_fileSlotGate.Notify();
	const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
	ImplState* const s = sHold.get();
	if (!s)
		return;
	s->lowLatencyDiscontinuityPending.store(true, std::memory_order_release);
	s->lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
	{
		std::lock_guard<std::mutex> guard(s->llPaceMutex);
		s->llPaceAnchor = ImplState::LowLatencyPaceAnchor{};
	}
	s->grainSeparationHost.ForgetHistory(s);
	s->hdr10PlusResetPending.store(true, std::memory_order_release);
	RendererExtension::NotifyQueue(
		RendererExtension::QueueEvent::Flush,
		s,
		static_cast<int64_t>(generation));
	{
		std::lock_guard<std::mutex> lock(s->ingressStatusMutex);
		s->sceneDescriptor = {};
		s->sceneDescriptorObserved = false;
	}
	s->startupHoldRequests.fetch_add(1, std::memory_order_release);
}

bool VpvHostAccess::ConsumeSceneDetectorSentinel(void* h) noexcept
{
	ImplState* s = VpvHostStore::FindImpl(h);
	if (s)
	{
		try
		{
			ClearSceneSeamDemand(s->vpv.sourceAnalysis, s);
		}
		catch (...)
		{
		}
	}
	if (s && s->vpv.sourceAnalysis.sceneDetectorSentinelArmed)
	{
		s->vpv.sourceAnalysis.sceneDetectorSentinelArmed = false;
		return true;
	}
	return false;
}

namespace
{
	std::map<const void*, std::unique_ptr<VpvSceneTestHost>>& SceneTestHosts()
	{
		static std::map<const void*, std::unique_ptr<VpvSceneTestHost>> hosts;
		return hosts;
	}
}

bool VpvHostAccess::RegisterSceneTestHost(const void* h, double sourceRateHz) noexcept
{
	try
	{
		if (!h)
			return false;
		std::unique_ptr<VpvSceneTestHost> dummies(new VpvSceneTestHost());
		std::shared_ptr<ImplState> impl(new ImplState(dummies->Bridge()));
		impl->pulldownFilmHz = sourceRateHz;
		{
			std::lock_guard<std::mutex> lock(VpvHostStore::StoreMutex());
			if (VpvHostStore::ImplMap().find(h) != VpvHostStore::ImplMap().end() ||
				SceneTestHosts().find(h) != SceneTestHosts().end())
				return false;
			const auto inserted = SceneTestHosts().emplace(h, std::move(dummies));
			try
			{
				VpvHostStore::ImplMap()[h] = std::move(impl);
			}
			catch (...)
			{
				dummies = std::move(inserted.first->second);
				SceneTestHosts().erase(inserted.first);
				throw;
			}
		}
		return true;
	}
	catch (...)
	{
		return false;
	}
}

bool VpvHostAccess::ReadSceneTestHost(const void* h, uint64_t& billSceneAnalyses, bool& u7UnknownFallbackEngaged) noexcept
{
	ImplState* s = VpvHostStore::FindImpl(h);
	if (!s)
		return false;
	billSceneAnalyses = s->vpv.sourceAnalysis.sceneDetector12.AnalysisCount();
	u7UnknownFallbackEngaged = s->fallbacks.Engaged("input.scene_cut_u7_unknown");
	return true;
}

const void* VpvHostAccess::PrepareSceneLiveHost(const void* h) noexcept
{
	ImplState* s = VpvHostStore::FindImpl(h);
	if (!s)
		return nullptr;
	try
	{
		s->frameAnalysis.Owner(s).Configure(false);
	}
	catch (...)
	{
		return nullptr;
	}
	return s;
}

bool VpvHostAccess::HasRendererStateForTest(const LibplaceboVideoRenderer& r) noexcept
{
	return VpvHostStore::HasRendererState(&r);
}

void VpvHostAccess::UnregisterSceneTestHost(const void* h) noexcept
{
	try
	{
		if (ImplState* s = VpvHostStore::FindImpl(h))
			ClearSceneSeamDemand(s->vpv.sourceAnalysis, s);
	}
	catch (...)
	{
	}
	VpvHostStore::DestroyImpl(h);
	std::unique_ptr<VpvSceneTestHost> doomedHost;
	try
	{
		std::lock_guard<std::mutex> lock(VpvHostStore::StoreMutex());
		const auto it = SceneTestHosts().find(h);
		if (it != SceneTestHosts().end())
		{
			doomedHost = std::move(it->second);
			SceneTestHosts().erase(it);
		}
	}
	catch (...)
	{
	}
	doomedHost.reset();
}

// VPV-GATED
void VpvHostAccess::OnBacklogDrop(LibplaceboVideoRenderer& r, size_t droppedFrames)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState* rs = VpvHostStore::FindRenderer(&r);
	const std::shared_ptr<ImplState> sHold = rs ? rs->FindImplShared() : std::shared_ptr<ImplState>();
	ImplState* const s = sHold.get();
	if (!s)
		return;
	uint64_t nextSeq = 0;
	{
		std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
		if (r.m_frameQueue.empty())
		{
			rs->m_frameMeta.clear();
		}
		else
		{
			nextSeq = r.m_frameQueue.front().sourceSequence;
			VpvLvrHelpers::PruneFrameMetaBeforeLocked(rs->m_frameMeta, nextSeq);
		}
	}
	RendererExtension::NotifyQueue(
		RendererExtension::QueueEvent::Drop,
		s,
		static_cast<int64_t>(nextSeq),
		0,
		static_cast<uint32_t>(droppedFrames),
		1);
	RendererExtension::NotifyQueue(RendererExtension::QueueEvent::BacklogFlush, s);
	if (s->RenderAheadActive())
		s->dejudderExtras.renderAheadFlushReanchor.store(true, std::memory_order_release);
}

// VPV-GATED
void VpvHostAccess::OnStateAccepted(
	LibplaceboVideoRenderer& r,
	bool materialSourceTransition)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState& rs = VpvHostStore::RendererOf(r);
	const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
	ImplState* const s = sHold.get();
	if (!s)
		return;
	{
		std::lock_guard<std::mutex> lock(s->ingressStatusMutex);
		s->sceneDescriptor = {};
		s->sceneDescriptorObserved = false;
	}
	if (materialSourceTransition)
	{
		rs.m_ingressTimestampResetEpoch.fetch_add(1, std::memory_order_release);
		rs.ClearPendingHdr10Plus();
		rs.m_pendingLowLatencyDrop.store(false, std::memory_order_release);
		s->lowLatencyDiscontinuityPending.store(true, std::memory_order_release);
		s->lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
		{
			std::lock_guard<std::mutex> guard(s->llPaceMutex);
			s->llPaceAnchor = ImplState::LowLatencyPaceAnchor{};
		}
		s->hdr10PlusResetPending.store(true, std::memory_order_release);
		s->grainSeparationHost.ForgetHistory(s);
		RendererExtension::NotifyLifecycle(
			RendererExtension::Lifecycle::StateAccepted,
			s,
			nullptr,
			nullptr,
			r.m_videoState.p);
	}
}

// =========================================================================
// 6. S1: Ingress & Frame Conversion
// =========================================================================

// VPV-GATED
bool VpvHostAccess::DecideIngress(
	LibplaceboVideoRenderer& r,
	VideoFrame& videoFrame,
	const void* frameStatePtr)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return true;
	const auto& frameState = *static_cast<const VideoStateComPtr*>(frameStatePtr);
	RendererState& rs = VpvHostStore::RendererOf(r);
	const bool alreadyClassified = rs.m_ingressClassifiedBeforeRate;
	rs.m_ingressClassifiedBeforeRate = false;
	if (CalibrationLutHost::IsTakingOver(rs.m_calibrationPatternActive))
		return false;
	rs.IngressHardwareArrival(videoFrame);
	uint64_t generation = 0;
	{
		std::lock_guard<std::mutex> guard(r.m_queueMutex);
		generation = r.m_queueGeneration;
	}
	if (!alreadyClassified)
	{
		rs.IngressCountersBefore();
		rs.IngressClassifyTimestamp(videoFrame, generation, false);
	}
	const int64_t callbackQpc = PerformanceCounterNow();
	rs.IngressAfterRate(callbackQpc);

	RendererExtension::IngressContext ic;
	ic.host = &r;
	ic.frame = &videoFrame;
	ic.state = &frameState;
	ic.gapBefore = rs.m_ingressGapBefore;
	ic.gapCause = rs.m_ingressGapCause;
	ic.gapFrames = rs.m_ingressGapFrames;
	ic.arrivalQpc = rs.m_ingressArrivalQpc;
	if (RendererExtension::DecideIngress(ic) && ic.drop)
		return false;

	VpvQueuedFrameMeta meta;
	meta.arrivalQpc = ic.arrivalQpc;
	meta.arrivalIsFrameStart = ic.arrivalQpc != 0 && rs.m_enqueueArrivalIsFrameStart;
	meta.gapBefore = ic.gapBefore;
	meta.gapCause = ic.gapCause;
	meta.gapFrames = ic.gapFrames;
	meta.filmHz = ic.filmHz;
	meta.filmUpdate = ic.filmUpdate;
	meta.cadenceFacts = Vpv::Ingress::Take(rs.m_pulldownFrameFacts);
	// D2 #2 / HIGH-3: synchronize pending ingress metadata under r.m_queueMutex with OnQueueFlush
	// and OnFrameEnqueued; if the previous frame passed DecideIngress in this generation but was
	// dropped before OnFrameEnqueued (e.g., repeat-preserving drop or identity rejection), accumulate
	// its gap non-destructively into this frame rather than overwriting it.
	{
		std::lock_guard<std::mutex> guard(r.m_queueMutex);
		if (r.m_queueGeneration == generation)
		{
			if (rs.m_hasPendingIngressMeta && rs.m_pendingIngressGeneration == generation)
			{
				const bool mergeDroppedGap = rs.m_queueTimingFixes.load(std::memory_order_relaxed);
				const VpvQueuedFrameMeta& dropped = rs.m_pendingIngressMeta;
				const VpQueueRules::GapState prevGap{ dropped.gapBefore, dropped.gapFrames };
				const VpQueueRules::GapState nextGap{ meta.gapBefore, meta.gapFrames };
				const VpQueueRules::GapState merged = VpQueueRules::MergeDroppedGap(prevGap, nextGap, mergeDroppedGap);
				const bool droppedNoFill = dropped.gapBefore && dropped.gapFrames == 0;
				const bool nextNoFill = meta.gapBefore && meta.gapFrames == 0;
				if (!meta.gapBefore || (mergeDroppedGap && droppedNoFill && !nextNoFill))
				{
					meta.gapCause = (mergeDroppedGap && dropped.gapBefore && dropped.gapCause)
						? dropped.gapCause
						: "repeat-preserving queue drop";
				}
				meta.gapBefore = merged.gapBefore;
				meta.gapFrames = merged.gapFrames;
			}
			rs.m_pendingIngressMeta = meta;
			rs.m_pendingIngressGeneration = generation;
			rs.m_hasPendingIngressMeta = true;
		}
	}
	return true;
}

// VPV-GATED
void VpvHostAccess::OnFrameEnqueued(LibplaceboVideoRenderer& r, void* queuedFramePtr)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	auto& queued = *static_cast<LibplaceboVideoRenderer::QueuedFrame*>(queuedFramePtr);
	RendererState& rs = VpvHostStore::RendererOf(r);
	// Wave B (T-A3): if a Competitive 0-frame immediate drop slip fired while the queue was momentarily empty,
	// drop this newly arrived frame cleanly before it enters rendering (zero tearing, no Present(0)).
	if (rs.m_pendingLowLatencyDrop.exchange(false, std::memory_order_acq_rel))
	{
		const std::shared_ptr<ImplState> sDrop = rs.FindImplShared();
		if (sDrop && !sDrop->pipelineSlots.OriginalPathway() &&
			VpQueueTiming::IsLowLatencyMode(sDrop->EffectiveLatencyMode()) &&
			!r.m_frameQueue.empty() &&
			r.m_frameQueue.back().sourceSequence == queued.sourceSequence)
		{
			auto dropped = std::move(r.m_frameQueue.back());
			r.m_frameQueue.pop_back();
			r.m_activePictureTimeline.MarkDiscarded(
				dropped.activePictureIdentity,
				dropped.frame.GetCounter(),
				ActivePictureDiscardReason::BacklogRecovery);
			dropped.frame.SourceBufferRelease();
			r.m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
			rs.m_hasPendingIngressMeta = false;
			Hdr10PlusMetadata discardedHdr;
			(void)rs.ConsumePendingHdr10Plus(discardedHdr);
			return;
		}
	}
	VpvQueuedFrameMeta meta;
	if (rs.m_hasPendingIngressMeta)
	{
		if (rs.m_pendingIngressGeneration == queued.generation)
			meta = rs.m_pendingIngressMeta;
		rs.m_hasPendingIngressMeta = false;
	}
	meta.callbackQpc = queued.callbackQpc;
	meta.hasHdr10Plus = rs.ConsumePendingHdr10Plus(meta.hdr10Plus);

	// D2 #2: detect any frames Bill's overflow loop evicted from r.m_frameQueue under m_queueMutex
	// between DecideIngress and OnFrameEnqueued, merge each evicted frame's gap metadata into its
	// surviving successor via VpQueueRules::MergeDroppedGap, and propagate ic.overflowSuccessor.
	uint64_t overflowSuccessorSeq = 0;
	const uint64_t capDrops = r.m_queueCapacityDrops.load(std::memory_order_relaxed);
	if (capDrops != rs.m_lastObservedCapacityDrops)
	{
		rs.m_lastObservedCapacityDrops = capDrops;
		const bool mergeDroppedGap = rs.m_queueTimingFixes.load(std::memory_order_relaxed);
		std::vector<std::pair<uint64_t, VpvQueuedFrameMeta>> evicted;
		for (auto it = rs.m_frameMeta.begin(); it != rs.m_frameMeta.end(); )
		{
			const uint64_t seq = it->first;
			bool stillQueued = false;
			for (const auto& qf : r.m_frameQueue)
			{
				if (qf.cadenceRepeat)
					continue;
				if (qf.sourceSequence == seq)
				{
					stillQueued = true;
					break;
				}
			}
			if (!stillQueued)
			{
				evicted.emplace_back(seq, it->second);
				it = rs.m_frameMeta.erase(it);
			}
			else
			{
				++it;
			}
		}
		std::sort(evicted.begin(), evicted.end(),
			[](const std::pair<uint64_t, VpvQueuedFrameMeta>& a,
			   const std::pair<uint64_t, VpvQueuedFrameMeta>& b)
			{ return a.first < b.first; });
		for (const auto& droppedEntry : evicted)
		{
			const uint64_t droppedSeq = droppedEntry.first;
			const VpvQueuedFrameMeta& droppedMeta = droppedEntry.second;
			uint64_t succSeq = queued.sourceSequence;
			for (const auto& qf : r.m_frameQueue)
			{
				if (qf.cadenceRepeat)
					continue;
				if (qf.sourceSequence > droppedSeq && qf.sourceSequence < succSeq)
					succSeq = qf.sourceSequence;
			}
			const VpQueueRules::GapState droppedGap{ droppedMeta.gapBefore, droppedMeta.gapFrames };
			const bool droppedNoFill = droppedMeta.gapBefore && droppedMeta.gapFrames == 0;
			if (succSeq != queued.sourceSequence)
			{
				VpvQueuedFrameMeta& succMeta = rs.m_frameMeta[succSeq];
				const VpQueueRules::GapState succGap{ succMeta.gapBefore, succMeta.gapFrames };
				const bool succNoFill = succMeta.gapBefore && succMeta.gapFrames == 0;
				const VpQueueRules::GapState merged =
					VpQueueRules::MergeDroppedGap(droppedGap, succGap, mergeDroppedGap);
				if (!succMeta.gapBefore || (mergeDroppedGap && droppedNoFill && !succNoFill))
				{
					succMeta.gapCause = (mergeDroppedGap && droppedMeta.gapBefore && droppedMeta.gapCause)
						? droppedMeta.gapCause
						: "queue overflow drop";
				}
				succMeta.gapBefore = merged.gapBefore;
				succMeta.gapFrames = merged.gapFrames;
				overflowSuccessorSeq = succSeq;
			}
			else
			{
				const VpQueueRules::GapState nextGap{ meta.gapBefore, meta.gapFrames };
				const bool nextNoFill = meta.gapBefore && meta.gapFrames == 0;
				const VpQueueRules::GapState merged =
					VpQueueRules::MergeDroppedGap(droppedGap, nextGap, mergeDroppedGap);
				if (!meta.gapBefore || (mergeDroppedGap && droppedNoFill && !nextNoFill))
				{
					meta.gapCause = (mergeDroppedGap && droppedMeta.gapBefore && droppedMeta.gapCause)
						? droppedMeta.gapCause
						: "queue overflow drop";
				}
				meta.gapBefore = merged.gapBefore;
				meta.gapFrames = merged.gapFrames;
			}
		}
	}

	rs.m_frameMeta[queued.sourceSequence] = meta;
	const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
	ImplState* const s = sHold.get();
	if (!s)
		return;

	// Native RGB formats (R10b / R10l / ARGB_8BIT / BGRA_8BIT) bypass Bill's conversion thread
	// because IsNativeRgbUpload is true. When VP-V native_rgb_ingest is enabled, attach a RawRgb
	// payload here (under m_queueMutex) so render and de-judder unpack them on the GPU through
	// the same GpuRgbUnpack route as R12B / R12L / r210 without modifying Bill's renderer.
	if (!queued.converted && queued.state && !queued.state->dolbyVisionTunnel &&
		queued.frame.GetData() &&
		IsNativeRgbUpload(queued.state->videoFrameEncoding, r.m_videoConversionOverride, queued.state->dolbyVisionTunnel) &&
		GpuRgbUnpack::Supports(queued.state->videoFrameEncoding) &&
		s->rgbGpuWanted.load(std::memory_order_acquire) &&
		!s->rgbGpuFailed.load(std::memory_order_acquire))
	{
		auto raw = std::make_shared<LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>();
		auto capture = std::make_shared<Vpv::Capture::PayloadExtension>();
		queued.frame.SourceBufferAddRef();
		const int held = ++*s->rawBuffersHeld;
		int peak = s->rawBuffersPeak.load(std::memory_order_relaxed);
		while (held > peak && !s->rawBuffersPeak.compare_exchange_weak(peak, held))
		{
		}
		std::shared_ptr<std::atomic<int>> heldCounter = s->rawBuffersHeld;
		capture->rawFrame = std::shared_ptr<VideoFrame>(
			new VideoFrame(queued.frame),
			[heldCounter](VideoFrame* f)
			{
				f->SourceBufferRelease();
				delete f;
				--*heldCounter;
			});
		capture->rawRowBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerRow(*queued.state));
		capture->rawBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerFrame(*queued.state));
		capture->rawEncoding = queued.state->videoFrameEncoding;
		capture->captureEncoding = queued.state->videoFrameEncoding;
		raw->contract = GpuRgbUnpack::Contract(queued.state->videoFrameEncoding);
		const int rangeOverride =
			s->vpv.capture.sourceRangeOverride.load(std::memory_order_acquire);
		capture->rawFullRange = Vpv::Capture::ResolveRawFullRange(
			raw->contract.sampleRange == VideoFrameSampleRange::FULL,
			rangeOverride);
		capture->rawBt2020 = queued.state->colorspace == ColorSpace::BT_2020;
		raw->extension = std::move(capture);
		queued.converted = std::move(raw);
	}

	RendererExtension::IngressContext ic;
	ic.host = s;
	ic.seq = static_cast<int64_t>(queued.sourceSequence);
	ic.queueGeneration = static_cast<int64_t>(queued.generation);
	ic.stateKey = reinterpret_cast<uintptr_t>(queued.state.p);
	ic.formatKey = queued.activePictureIdentity.sourceFormatGeneration;
	ic.frameCounter = static_cast<int64_t>(queued.frame.GetCounter());
	ic.timestamp = static_cast<int64_t>(queued.frame.GetTimingTimestamp());
	ic.ticksPerSecond = r.m_timingClock ?
		static_cast<int64_t>(r.m_timingClock->TimingClockTicksPerSecond()) : 0;
	ic.gapBefore = meta.gapBefore;
	ic.gapFrames = meta.gapFrames;
	ic.gapCause = meta.gapCause;
	ic.discontinuity = queued.frame.IsSourceDiscontinuity();
	ic.fromFile = false;
	ic.measuredRateHz = r.m_measuredFrameRate.load(std::memory_order_relaxed);
	ic.overflowSuccessor = static_cast<int64_t>(overflowSuccessorSeq);
	RendererExtension::Ingress(ic);
}

// VPV-GATED
bool VpvHostAccess::ConvertFrame(
	LibplaceboVideoRenderer& r,
	const VideoFrame& frame,
	const void* statePtr,
	void* convertedPtr,
	std::string& error)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return false;
	const std::shared_ptr<ImplState> sHold = VpvHostStore::FindImplShared(r.m_impl.get());
	ImplState* const s = sHold.get();
	if (!s)
		return false;
	RendererExtension::ConvertContext cc;
	cc.frame = &frame;
	cc.state = statePtr;
	cc.payload = convertedPtr;
	cc.hostObject = &r;
	cc.error = &error;
	const bool handled = RendererExtension::OnConvertedFrame(s, cc);
	if (handled && !error.empty())
		throw std::runtime_error(error);
	return handled;
}

// VPV-GATED
void VpvHostAccess::OnConvertedPublished(
	LibplaceboVideoRenderer& r,
	bool ok,
	const VideoFrame& frame,
	const void* statePtr,
	uint64_t sequence)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState* rs = VpvHostStore::FindRenderer(&r);
	const std::shared_ptr<ImplState> sHold = rs ? rs->FindImplShared() : std::shared_ptr<ImplState>();
	ImplState* const s = sHold.get();
	if (!s)
		return;

	std::shared_ptr<void> publishedExtension;
	LibplaceboVideoRenderer::QueuedFrame analysed;
	VpvQueuedFrameMeta analysedMeta;
	bool analyse = false;
	if (ok)
	{
		std::lock_guard<std::mutex> guard(r.m_queueMutex);
		for (auto& entry : r.m_frameQueue)
		{
			if (entry.sourceSequence != sequence)
				continue;
			if (entry.converted && Vpv::Capture::EarlyUploadDue(entry.converted->extension))
				publishedExtension = entry.converted->extension;
			if (s->frameAnalysis.Enabled() && entry.state)
			{
				analysed = entry;
				analysed.frame.SourceBufferAddRef();
				const auto it = rs->m_frameMeta.find(sequence);
				if (it != rs->m_frameMeta.end())
					analysedMeta = it->second;
				analyse = true;
			}
			break;
		}
	}

	if (ok && publishedExtension)
	{
		RendererExtension::PublishView pv;
		pv.frame = &frame;
		pv.state = statePtr;
		pv.extension = std::move(publishedExtension);
		RendererExtension::AfterPublish(s, pv);
	}

	if (!analyse)
		return;

	std::string prepareErr;
	try
	{
		const VideoState& analysedState = *analysed.state;
		if (analysedState.displayMode)
		{
			const auto prepared = VpvHostAccess::ImplState::PrepareFrameAnalysis(
				analysed.frame,
				analysedState,
				analysed.converted,
				analysed.analysis,
				AnalysisSourceProfile::QueuedCapture,
				analysed.activePictureIdentity.sourceFormatGeneration,
				false,
				analysedState.dolbyVisionTunnel);
			if (!s->pipelineSlots.OriginalPathway())
			{
				const FrameAnalysis::Cadence cadenceRecord =
					Vpv::Ingress::ToRecord(analysedMeta.cadenceFacts);
				s->frameAnalysis.OnArrival(
					analysed.sourceSequence,
					prepared.source,
					FrameAnalysis::Rect{},
					analysedMeta.arrivalQpc,
					analysed.cadenceRepeat,
					analysedMeta.cadenceFacts.valid ? &cadenceRecord : nullptr);
			}
		}
	}
	catch (const std::exception& e)
	{
		prepareErr = std::string("frame skipped: ") + e.what();
		// VPV-FALLBACK frame_analysis: reported via s->EngageFallback(FrameAnalysis::kFallbackId, prepareErr) below
		DebugLog::Log(
			"Frame analysis: frame %llu skipped: %s",
			static_cast<unsigned long long>(sequence),
			e.what());
	}
	analysed.frame.SourceBufferRelease();
	std::string behind;
	if (!prepareErr.empty())
		s->EngageFallback(FrameAnalysis::kFallbackId, prepareErr);
	else if (s->frameAnalysis.FallbackReason(behind))
		s->EngageFallback(FrameAnalysis::kFallbackId, behind);
	else
		s->ReleaseFallback(FrameAnalysis::kFallbackId);
}

// =========================================================================
// 7. S2: RenderLoop Lookahead, Dequeue, Output Planning & Queue Target
// =========================================================================

// VPV-GATED
void VpvHostAccess::CollectPreviewAhead(LibplaceboVideoRenderer& r)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState& rs = VpvHostStore::RendererOf(r);
	ImplState* s = rs.FindImpl();
	if (!s)
		return;
	const size_t futureCount = r.m_frameQueue.size() > 1 ? r.m_frameQueue.size() - 1 : 0;
	s->queuedFutureFrames.store(futureCount, std::memory_order_release);
	const size_t target = r.PrefillTargetLocked();
	s->queueAheadCapacity.store(
		static_cast<int>(target > 1 ? target - 1 : 0),
		std::memory_order_release);
	s->queuedAheadCounts[(std::min)(futureCount, size_t{ 9 })].fetch_add(
		1,
		std::memory_order_relaxed);

	MotionAhead::CollectQueueAhead(s, r.m_frameQueue, rs.m_motionAheadFrames);
	if (r.m_frameQueue.size() >= 2)
	{
		const auto producer = std::atomic_load(&s->vectorEngine.motionProducer);
		if (producer && producer->Running())
		{
			struct OnDemandIdentity
			{
				uint64_t sourceFormatGeneration = 0;
			};
			struct OnDemandSlot
			{
				bool cadenceRepeat = false;
				bool state = false;
				bool fileMotionOff = false;
				bool filmUpdate = false;
				bool gapBefore = false;
				uint64_t generation = 0;
				uint64_t sourceSequence = 0;
				double filmHz = 0.0;
				OnDemandIdentity activePictureIdentity;
				decltype(r.m_frameQueue.front().analysis) analysis;
			};
			struct OnDemandHead
			{
				using value_type = OnDemandSlot;
				std::array<OnDemandSlot, static_cast<size_t>(MotionAhead::kOnDemandMaxLookAhead) + 1> slots;
				size_t count = 0;
				size_t size() const { return count; }
				const OnDemandSlot& operator[](size_t index) const { return slots[index]; }
			} onDemandHead;
			const size_t limit = (std::min)(r.m_frameQueue.size(), onDemandHead.slots.size());
			for (size_t index = 0; index < limit; ++index)
			{
				const auto& q = r.m_frameQueue[index];
				auto& slot = onDemandHead.slots[index];
				slot.cadenceRepeat = q.cadenceRepeat;
				slot.state = (q.state != nullptr);
				slot.generation = q.generation;
				slot.sourceSequence = q.sourceSequence;
				slot.activePictureIdentity.sourceFormatGeneration = q.activePictureIdentity.sourceFormatGeneration;
				slot.analysis = q.analysis;
				const auto metaIt = rs.m_frameMeta.find(q.sourceSequence);
				if (metaIt != rs.m_frameMeta.end())
				{
					slot.fileMotionOff = metaIt->second.fileMotionOff;
					slot.filmUpdate = metaIt->second.filmUpdate;
					slot.gapBefore = metaIt->second.gapBefore;
					slot.filmHz = metaIt->second.filmHz;
				}
			}
			onDemandHead.count = limit;
			MotionAhead::StageOnDemandAtWalk(s, onDemandHead);
		}
	}
	for (auto& ahead : rs.m_motionAheadFrames)
	{
		const auto metaIt = rs.m_frameMeta.find(ahead.sourceSequence);
		if (metaIt != rs.m_frameMeta.end())
		{
			ahead.filmHz = metaIt->second.filmHz;
			ahead.arrivalQpc = metaIt->second.arrivalQpc;
			ahead.gapBefore = metaIt->second.gapBefore;
			ahead.filmUpdate = metaIt->second.filmUpdate;
		}
		VideoFrameEncoding enc = ahead.converted
			? Vpv::Capture::CaptureEncodingOf(*ahead.converted)
			: VideoFrameEncoding::UNKNOWN;
		if (enc == VideoFrameEncoding::UNKNOWN && ahead.state)
			enc = ahead.state->videoFrameEncoding;
		ahead.payloadCaptureEncoding = enc;
	}
	if (s->sourceAutoActive.load(std::memory_order_acquire))
	{
		for (size_t index = 1;
			index < r.m_frameQueue.size() && rs.m_sourceAheadFrames.size() < 4;
			++index)
		{
			if (r.m_frameQueue[index].cadenceRepeat || !r.m_frameQueue[index].state)
				continue;
			rs.m_sourceAheadFrames.push_back(r.m_frameQueue[index]);
			rs.m_sourceAheadFrames.back().frame.SourceBufferAddRef();
		}
	}
}

// VPV-GATED
void VpvHostAccess::RunPreviewAheadWalks(LibplaceboVideoRenderer& r)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState* rs = VpvHostStore::FindRenderer(&r);
	ImplState* s = rs ? rs->FindImpl() : nullptr;
	if (!s)
		return;

	if (!rs->m_motionAheadFrames.empty())
	{
		const auto handoffStarted = SteadyClock::now();
		MotionAhead::AheadView<
			ImplState,
			RendererState::VpvMotionAheadFrame,
			ITimingClock> aheadView{
			*s,
			rs->m_motionAheadFrames,
			r.m_timingClock,
			r.m_measuredFrameRate
		};
		MotionAhead::RunQueueWalk(aheadView);
		for (auto& ahead : rs->m_motionAheadFrames)
			ahead.frame.SourceBufferRelease();
		rs->m_motionAheadFrames.clear();
		const double handoffMs =
			std::chrono::duration<double, std::milli>(SteadyClock::now() - handoffStarted).count();
		s->motionHandoffMaxMs = (std::max)(
			s->motionHandoffMaxMs.load(std::memory_order_relaxed),
			handoffMs);
		s->motionHandoffTotalMs =
			s->motionHandoffTotalMs.load(std::memory_order_relaxed) + handoffMs;
		s->motionHandoffCount.fetch_add(1, std::memory_order_relaxed);
	}

	if (!rs->m_sourceAheadFrames.empty())
	{
		SourceResolution::SourceAheadView<
			ImplState,
			LibplaceboVideoRenderer::QueuedFrame> sourceView{
			*s,
			rs->m_sourceAheadFrames
		};
		SourceResolution::RunAheadWalk(sourceView);
		if (!s->sourceAheadLogged)
		{
			s->sourceAheadLogged = true;
			DebugLog::Log(
				"Source resolution look-ahead: watching %zu queued frame(s) ahead",
				rs->m_sourceAheadFrames.size());
		}
		for (auto& ahead : rs->m_sourceAheadFrames)
			ahead.frame.SourceBufferRelease();
		rs->m_sourceAheadFrames.clear();
	}
	s->shaderCompile.Mark(s->cache, "preview ahead walks");   // L2 stage A gap mark
}

// VPV-GATED
void VpvHostAccess::OnFrameDequeued(
	LibplaceboVideoRenderer& r,
	const void* statePtr,
	const VideoFrame& frame,
	uint64_t sourceSequence,
	uint64_t frameGeneration)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	const auto& state = *static_cast<const VideoStateComPtr*>(statePtr);
	const bool discontinuity = frame.IsSourceDiscontinuity();
	RendererState& rs = VpvHostStore::RendererOf(r);
	rs.m_fileSlotGate.Notify();
	const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
	ImplState* const s = sHold.get();
	if (!s)
		return;
	s->ownerRenderer = &r;
	const uint64_t prevSourceSequence = s->currentSourceSequence;
	s->currentSourceSequence = sourceSequence;
	s->currentFrameGeneration = frameGeneration;

	VpvQueuedFrameMeta dequeuedMeta;
	{
		std::lock_guard<std::mutex> queueGuard(r.m_queueMutex);
		const auto it = rs.m_frameMeta.find(sourceSequence);
		if (it != rs.m_frameMeta.end())
		{
			dequeuedMeta = it->second;
			rs.m_frameMeta.erase(it);
			s->drawFileNominalRange = dequeuedMeta.fileFrame
				? dequeuedMeta.fileNominalRange
				: FileFrameTiming::kNominalRangeUnknown;
		}
		else if (sourceSequence != prevSourceSequence)
		{
			s->drawFileNominalRange = FileFrameTiming::kNominalRangeUnknown;
		}
		VpvLvrHelpers::PruneFrameMetaBeforeLocked(rs.m_frameMeta, sourceSequence);
		// Inspect next/ahead queued frames for de-judder B and C pairs.
		s->repeatNextQueued = !r.m_frameQueue.empty() &&
			r.m_frameQueue.front().cadenceRepeat &&
			r.m_frameQueue.front().sourceSequence == sourceSequence;
		s->dejudderNextConvertedPayload.reset();
		s->dejudderNextSourceSequence = 0;
		s->dejudderNextPts = 0.0;
		s->dejudderAheadPayload.reset();
		s->dejudderAheadPayloadSequence = 0;
		s->vpFillNextSequence = 0;
		s->vpFillGapFrames = 0;
		s->vpGapFillStandalone = false;

		auto metaOf = [&rs](uint64_t seq) -> const VpvQueuedFrameMeta* {
			const auto found = rs.m_frameMeta.find(seq);
			return found != rs.m_frameMeta.end() ? &found->second : nullptr;
		};
		if (!r.m_frameQueue.empty() && !dequeuedMeta.fileMotionOff)
		{
			const VpvQueuedFrameMeta* const frontMeta = metaOf(r.m_frameQueue.front().sourceSequence);
			const bool frontMotionOff = frontMeta && frontMeta->fileMotionOff;
			if (!frontMotionOff)
			{
				LARGE_INTEGER qpcFrequencyPair{};
				const bool qpcKnown =
					QueryPerformanceFrequency(&qpcFrequencyPair) && qpcFrequencyPair.QuadPart > 0;
				const double measuredHz = r.m_measuredFrameRate.load(std::memory_order_relaxed);
				const double pairRateHz = dequeuedMeta.filmHz > 0.0 ? dequeuedMeta.filmHz :
					measuredHz > 0.0 ? measuredHz :
					(state && state->displayMode ? state->displayMode->RefreshRateHz() : 0.0);
				auto frameTime = [&](uint64_t seq, double filmHz, bool isFileFrame,
					int64_t arrival, const VideoFrame& f) -> double {
					if ((filmHz > 0.0 || isFileFrame) && arrival > 0 && qpcKnown)
						return static_cast<double>(arrival) / static_cast<double>(qpcFrequencyPair.QuadPart);
					if (r.m_timingClock && r.m_timingClock->TimingClockTicksPerSecond() > 0)
					{
						return static_cast<double>(f.GetTimingTimestamp()) /
							static_cast<double>(r.m_timingClock->TimingClockTicksPerSecond());
					}
					return pairRateHz > 0.0 ? static_cast<double>(seq) / pairRateHz : 0.0;
				};
				const bool interpolatingNow = s->interpolating;
				const bool frontFilmUpdate = frontMeta && frontMeta->filmUpdate;
				const bool frontGapBefore = frontMeta && frontMeta->gapBefore;
				const VpvQueuedFrameMeta* const secondMeta =
					r.m_frameQueue.size() >= 2 ? metaOf(r.m_frameQueue[1].sourceSequence) : nullptr;
				const bool secondFilmUpdate = secondMeta && secondMeta->filmUpdate;
				const bool skipUpdate = interpolatingNow && frontFilmUpdate &&
					r.m_frameQueue.size() >= 2 && !frontGapBefore && !secondFilmUpdate;
				const auto& next = skipUpdate ? r.m_frameQueue[1] : r.m_frameQueue.front();
				const VpvQueuedFrameMeta* const nextMeta = skipUpdate ? secondMeta : frontMeta;
				const double nextFilmHz = nextMeta ? nextMeta->filmHz : 0.0;
				const int64_t nextArrivalQpc = nextMeta ? nextMeta->arrivalQpc : 0;
				const bool nextFileFrame = nextMeta && nextMeta->fileFrame;
				const bool nextGapBefore = nextMeta && nextMeta->gapBefore;
				const uint32_t nextGapFrames = nextMeta ? nextMeta->gapFrames : 0;
				const bool nextFilmUpdate = nextMeta && nextMeta->filmUpdate;
				const bool nextFileMotionOff = nextMeta && nextMeta->fileMotionOff;

				const double timeA = frameTime(
					sourceSequence, dequeuedMeta.filmHz, dequeuedMeta.fileFrame,
					dequeuedMeta.arrivalQpc, frame);
				const double timeB = frameTime(
					next.sourceSequence, nextFilmHz, nextFileFrame, nextArrivalQpc, next.frame);
				const int maxSpan = InterpolationTimeline::MaxPairSpanFrames(
					pairRateHz, s->TimelineDisplayHz(), s->vpvSettings.generalRateFixes);
				const bool spanOk = pairRateHz > 0.0 && timeA > 0.0 && timeB > timeA &&
					timeB - timeA <= (maxSpan + 0.25) / pairRateHz;
				const bool fillGap = InterpolationTimeline::GapFillPair(
					nextGapBefore, s->vpvSettings.interpolationFillGaps, nextGapFrames, spanOk,
					s->lowLatencyQueueActive.load(std::memory_order_acquire), maxSpan);
				const bool gapFillStandalone =
					InterpolationTimeline::GapFillStandalone(fillGap, interpolatingNow);
				const bool timeAFromQpc = (dequeuedMeta.filmHz > 0.0 || dequeuedMeta.fileFrame) &&
					dequeuedMeta.arrivalQpc > 0 && qpcKnown;
				const bool timeBFromQpc = (nextFilmHz > 0.0 || nextFileFrame) &&
					nextArrivalQpc > 0 && qpcKnown;
				const bool adjacentOk = fillGap || !s->vpvSettings.timingContinuityFixes ||
					CaptureTimestampGap::AdjacentPairTimes(
						timeA, timeAFromQpc, timeB, timeBFromQpc, pairRateHz);

				if (!nextFileMotionOff &&
					next.generation == frameGeneration && !next.cadenceRepeat &&
					(!nextGapBefore || fillGap) && !nextFilmUpdate &&
					(!skipUpdate || spanOk) && adjacentOk &&
					next.sourceSequence != sourceSequence && next.converted &&
					VpvLvrUtil::SameDejudderVideoState(state, next.state))
				{
					s->dejudderNextConvertedPayload = next.converted;
					s->dejudderNextSourceSequence = next.sourceSequence;
					s->dejudderNextPts = timeB;
					s->vpFillNextSequence = (fillGap || skipUpdate) ? next.sourceSequence : 0;
					s->vpFillMaxSpan = maxSpan;
					s->vpFillGapFrames = fillGap ? nextGapFrames : 0;
					s->vpGapFillStandalone = gapFillStandalone;
					if (fillGap && ++s->vpGapPairs <= 20)
					{
						DebugLog::Log(
							"Interpolation: gap pair across %u missed frame(s) (interpolation_fill_gaps)",
							static_cast<unsigned>(nextGapFrames));
					}
				}
				else if (nextGapBefore && s->vpvSettings.interpolationFillGaps &&
					++s->vpGapPairsRefused <= 20)
				{
					DebugLog::Log(
						"Interpolation: gap not paired (%u missed, span ok %d (%.1f ms at %.3f Hz), fill %d, "
						"generation %d, repeat %d, update %d, adjacent %d, converted %d, same state %d, low latency %d)",
						static_cast<unsigned>(nextGapFrames), spanOk ? 1 : 0, (timeB - timeA) * 1000.0, pairRateHz,
						fillGap ? 1 : 0, next.generation == frameGeneration ? 1 : 0, next.cadenceRepeat ? 1 : 0,
						nextFilmUpdate ? 1 : 0, adjacentOk ? 1 : 0, next.converted ? 1 : 0,
						VpvLvrUtil::SameDejudderVideoState(state, next.state) ? 1 : 0,
						s->lowLatencyQueueActive.load(std::memory_order_acquire) ? 1 : 0);
				}
			}
		}

		if (s->dejudderNextConvertedPayload && r.m_frameQueue.size() >= 2)
		{
			const auto& after = r.m_frameQueue[1];
			const VpvQueuedFrameMeta* const afterMeta = metaOf(after.sourceSequence);
			const bool afterGapBefore = afterMeta && afterMeta->gapBefore;
			const bool afterFilmUpdate = afterMeta && afterMeta->filmUpdate;
			const bool afterFileMotionOff = afterMeta && afterMeta->fileMotionOff;
			const bool historyFixes = s->vpvSettings.motionHistoryFixes;
			bool afterAdjacent = true;
			if (historyFixes && after.converted && s->dejudderNextConvertedPayload)
			{
				LARGE_INTEGER qpcFrequencyAfter{};
				const bool qpcKnownAfter =
					QueryPerformanceFrequency(&qpcFrequencyAfter) && qpcFrequencyAfter.QuadPart > 0;
				auto queuedTime = [&](
					const LibplaceboVideoRenderer::QueuedFrame& q,
					const VpvQueuedFrameMeta* m,
					double fallbackRateHz) -> double {
					if (m && (m->filmHz > 0.0 || m->fileFrame) && m->arrivalQpc > 0 && qpcKnownAfter)
						return static_cast<double>(m->arrivalQpc) / static_cast<double>(qpcFrequencyAfter.QuadPart);
					if (r.m_timingClock && r.m_timingClock->TimingClockTicksPerSecond() > 0)
					{
						return static_cast<double>(q.frame.GetTimingTimestamp()) /
							static_cast<double>(r.m_timingClock->TimingClockTicksPerSecond());
					}
					return fallbackRateHz > 0.0 ? static_cast<double>(q.sourceSequence) / fallbackRateHz : 0.0;
				};
				const LibplaceboVideoRenderer::QueuedFrame* nextQueued = nullptr;
				const VpvQueuedFrameMeta* nextQueuedMeta = nullptr;
				for (size_t i = 0; i < r.m_frameQueue.size() && i < 2; ++i)
				{
					if (r.m_frameQueue[i].sourceSequence == s->dejudderNextSourceSequence)
					{
						nextQueued = &r.m_frameQueue[i];
						nextQueuedMeta = metaOf(r.m_frameQueue[i].sourceSequence);
					}
				}
				if (nextQueued && s->vpvSettings.timingContinuityFixes)
				{
					const double afterFilmHz = afterMeta ? afterMeta->filmHz : 0.0;
					const double measuredHz = r.m_measuredFrameRate.load(std::memory_order_relaxed);
					const double afterRateHz = afterFilmHz > 0.0 ? afterFilmHz :
						measuredHz > 0.0 ? measuredHz :
						(state && state->displayMode ? state->displayMode->RefreshRateHz() : 0.0);
					const bool nextFromQpc = nextQueuedMeta &&
						(nextQueuedMeta->filmHz > 0.0 || nextQueuedMeta->fileFrame) &&
						nextQueuedMeta->arrivalQpc > 0 && qpcKnownAfter;
					const bool afterFromQpc = afterMeta &&
						(afterFilmHz > 0.0 || afterMeta->fileFrame) &&
						afterMeta->arrivalQpc > 0 && qpcKnownAfter;
					afterAdjacent = CaptureTimestampGap::AdjacentPairTimes(
						queuedTime(*nextQueued, nextQueuedMeta, afterRateHz),
						nextFromQpc,
						queuedTime(after, afterMeta, afterRateHz),
						afterFromQpc,
						afterRateHz);
				}
				auto classifyDv = [&](const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload& p) {
					const VideoFrameEncoding capEnc = Vpv::Capture::CaptureEncodingOf(p);
					const VideoFrameEncoding enc = capEnc != VideoFrameEncoding::UNKNOWN
						? capEnc
						: (state ? state->videoFrameEncoding : VideoFrameEncoding::UNKNOWN);
					const bool sdrFallbackRenders =
						enc == VideoFrameEncoding::R210 ||
						(s->vpvSettings.dvTunnelFixes &&
							(enc == VideoFrameEncoding::R10b || enc == VideoFrameEncoding::R10l));
					return DejudderPolicy::ClassifyDolbyVisionFrame(
						p.dolby.valid,
						p.dolby.requiresBlackFrame,
						p.dolby.allowSdrFallback,
						p.dolby.rgbBitAlignment == 1 || p.dolby.rgbBitAlignment == 2,
						sdrFallbackRenders);
				};
				afterAdjacent = afterAdjacent && DejudderPolicy::DolbyVisionPairTrusted(
					state && state->dolbyVisionTunnel,
					classifyDv(*s->dejudderNextConvertedPayload),
					classifyDv(*after.converted),
					DejudderPolicy::DolbyVisionMatricesOf(s->dejudderNextConvertedPayload->dolby),
					DejudderPolicy::DolbyVisionMatricesOf(after.converted->dolby),
					true);
			}
			if (!afterFileMotionOff &&
				after.generation == frameGeneration && !after.cadenceRepeat &&
				!afterGapBefore && !afterFilmUpdate &&
				after.sourceSequence != s->dejudderNextSourceSequence &&
				after.sourceSequence != sourceSequence &&
				after.converted && VpvLvrUtil::SameDejudderVideoState(state, after.state) &&
				afterAdjacent)
			{
				s->dejudderAheadPayload = after.converted;
				s->dejudderAheadPayloadSequence = after.sourceSequence;
			}
		}
	}
	rs.m_currentFrameMeta = dequeuedMeta;
	s->currentCallbackQpc = dequeuedMeta.callbackQpc;
	s->dejudderArrivalQpc = dequeuedMeta.arrivalQpc;
	s->dejudderArrivalIsFrameStart = dequeuedMeta.arrivalIsFrameStart;
	s->pulldownFilmHz = dequeuedMeta.filmHz;
	s->fileFrameSource = dequeuedMeta.fileFrame;

	// Fix soak-shader: finished warm-up blobs enter the shared cache BETWEEN windows, on the VP-V pathway only (this spot also runs on
	// the Original pathway; the blob stays published until the first VP-V frame after a return).
	const bool originalOnDequeue = s->pipelineSlots.OriginalPathway();
	// L2-A-M1: attach compile attribution to PassTimerHook on the VP-V pathway only so Original does zero extra pl_cache reads.
	s->passTimerHook.AttachCompileCounter(originalOnDequeue ? nullptr : &s->shaderCompile, originalOnDequeue ? nullptr : s->cache);
	if (!originalOnDequeue)
	{
		LoadTestShaderCacheOverrideOnce(*s);
		// Close any leaked open window BEFORE adopting worker warm-up blobs so adopted worker shaders can never
		// be billed to the leaked window as render compiles.
		ShaderCompileCounter::FrameResult leakedCompile = s->shaderCompile.CloseLeakedWindow(s->cache);
		s->rebaseWarmup.Adopt(s->shaderCompile, s->cache);
		s->motionWarmup.Adopt(s->shaderCompile, s->cache);
		s->contrastRecoveryWarmup.Adopt(s->shaderCompile, s->cache);
		// fix soak-shader: frame window opens. L2 stage A: growth since the previous frame end (the extras, the idle keeper) is named too.
		ShaderCompileCounter::FrameResult beginLeaked;
		const ShaderCompileCounter::FrameResult gapCompile = s->shaderCompile.FrameBegin(s->cache, &beginLeaked, sourceSequence);
		if (!leakedCompile.grew && beginLeaked.grew)
			leakedCompile = beginLeaked;
		if (leakedCompile.logLine)
			DebugLog::Log("%s", ShaderCompileCounter::FormatCompileLine(
				leakedCompile.added, static_cast<unsigned long long>(leakedCompile.sequence), leakedCompile.stages).c_str());
		if (leakedCompile.summaryLine)
			DebugLog::Log("Shader compile while playing: further events are counted, not logged (%llu so far)",
				static_cast<unsigned long long>(s->shaderCompile.Snapshot().renderCompiles));
		if (gapCompile.logLine)
			DebugLog::Log("%s", ShaderCompileCounter::FormatGapLine(gapCompile.added, sourceSequence, gapCompile.stages).c_str());
		if (gapCompile.summaryLine)
			DebugLog::Log("Shader compile while playing: further events are counted, not logged (%llu so far)",
				static_cast<unsigned long long>(s->shaderCompile.Snapshot().renderCompiles));
	}
	const int frameW = (state && state->displayMode) ? static_cast<int>(state->displayMode->FrameWidth()) : 0;
	const int frameH = (state && state->displayMode) ? static_cast<int>(state->displayMode->FrameHeight()) : 0;
	// On capture_path: gpu (fast queue pop racing OnConvertedPublished) and NativeRgb GPU ingest (which bypasses
	// ConversionLoop), OnConvertedPublished can miss delivering the CPU SourceFrameView before Begin/AnalyzeScene.
	// Deliver from the dequeued host-RAM VideoFrame synchronously only when the analysis lane is expected,
	// the tap wants frames, and seq is not yet present.
	if (!originalOnDequeue && sourceSequence > 0 && state && state->displayMode && !state->dolbyVisionTunnel &&
		frame.GetData() && VpFrameAnalysis::SourceFrameTap::Wants(s))
	{
		Vpv::Skeleton::IExternalDemand* const tapDemand = Vpv::Skeleton::Demand();
		if (tapDemand && tapDemand->LaneExpected(s) && !tapDemand->HasSourceFrame(s, sourceSequence))
		{
			try
			{
				const auto tmpCache = std::make_shared<LibplaceboVideoRenderer::QueuedFrame::AnalysisPayload>();
				VpvPreparedAnalysisFrame prepared = VpvHostAccess::ImplState::PrepareFrameAnalysis(
					frame,
					*state,
					nullptr,
					tmpCache,
					AnalysisSourceProfile::QueuedCapture,
					frameGeneration,
					false,
					false);
				if (prepared.source.IsValid())
				{
					prepared.source.limitedDomain = s->vpvSettings.sourceCodingFixes;
					prepared.source.fullRangeYuv = prepared.source.limitedDomain &&
						prepared.source.range == AnalysisLumaRange::Full &&
						prepared.source.format != AnalysisLumaFormat::NativeRgb &&
						prepared.source.format != AnalysisLumaFormat::SdrTunnelRgb;
					VpSkeleton::SourceFrameView view;
					if (VpFrameAnalysis::SourceViewOf(prepared.source, view))
					{
						view.seq = sourceSequence;
						VpFrameAnalysis::SourceFrameTap::Deliver(s, view);
					}
					else
					{
						VpFrameAnalysis::SourceFrameTap::NoteSkipped(s);
					}
				}
			}
			catch (...)
			{
				VpFrameAnalysis::SourceFrameTap::NoteSkipped(s);
			}
		}
	}
	RendererExtension::NotifyFrame(
		RendererExtension::FramePhase::Begin,
		s,
		static_cast<int64_t>(sourceSequence),
		0,
		frameW,
		frameH);
	if (dequeuedMeta.gapBefore)
	{
		RendererExtension::NotifyQueue(
			RendererExtension::QueueEvent::Gap,
			s,
			-1,
			0,
			0,
			0,
			dequeuedMeta.gapCause);
	}
	if (dequeuedMeta.fileDiscontinuity || discontinuity)
	{
		RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Discontinuity, s);
		s->vpv.sourceAnalysis.sourceMonitor.Discontinuity(
			dequeuedMeta.fileDiscontinuity ?
				"file discontinuity (seek, step or rate change)" :
				"source discontinuity");
	}
	if (s->motionLastStateReset.exchange(false, std::memory_order_acq_rel))
		rs.m_motionLastState = nullptr;
	if (rs.m_motionLastState && state &&
		rs.m_motionLastState->valid && state->valid &&
		!VpvLvrUtil::SameDejudderVideoState(rs.m_motionLastState, state))
	{
		RendererExtension::NotifyQueue(RendererExtension::QueueEvent::FormatChange, s);
	}
	if (state)
		rs.m_motionLastState = state;
}

// VPV-GATED
MotionConfig::Settings VpvHostAccess::ResolveMotionEngine(
	LibplaceboVideoRenderer& r,
	const MotionConfig::Settings& billMotion)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return billMotion;
	RendererState& rs = VpvHostStore::RendererOf(r);
	ImplState* s = rs.FindImpl();
	if (!s)
		return billMotion;
	s->ownerRenderer = &r;
	s->hasResolvedMotionSettings = false;
	VpvLvrHelpers::ConsumePendingVpvSettingsLocked(*s);
	if (s->pipelineSlots.OriginalPathway())
		return billMotion;
	s->resolvedMotionSettings = s->ResolveMotionEngine(rs.m_currentFrameMeta.fileMotionOff);
	s->hasResolvedMotionSettings = true;
	return s->resolvedMotionSettings;
}

// VPV-GATED
bool VpvHostAccess::TryResolvedMotionSettings(
	const LibplaceboVideoRenderer& r,
	MotionConfig::Settings& out)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return false;
	const ImplState* s = VpvHostStore::FindImpl(r.m_impl.get());
	if (!s || !s->hasResolvedMotionSettings)
		return false;
	out = s->resolvedMotionSettings;
	return true;
}

// VPV-GATED
void VpvHostAccess::PlanOutputs(
	LibplaceboVideoRenderer& r,
	uint64_t sourceSequence,
	uint64_t frameGeneration,
	double captureRateHz,
	const void* statePtr,
	const VideoFrame& frame,
	const void* convertedPayloadPtr,
	size_t queueDepthAfterDequeue,
	size_t desiredQueueDepth)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	const auto& state = *static_cast<const VideoStateComPtr*>(statePtr);
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	RendererState& rs = VpvHostStore::RendererOf(r);
	ImplState* s = rs.FindImpl();
	if (!s)
		return;
	s->ownerRenderer = &r;
	s->currentSourceSequence = sourceSequence;
	s->currentFrameGeneration = frameGeneration;
	VpvLvrHelpers::ConsumePendingVpvSettingsLocked(*s);
	if (s->pipelineSlots.OriginalPathway())
		return;

	s->ReleaseFallback("display repeat");
	s->CheckRenderAheadChainDepthLocked();
	if (s->hdr10PlusResetPending.exchange(false, std::memory_order_acq_rel))
	{
		s->dvStage.ResetHdr10PlusState();
		s->drawHasHdr10Plus = false;
		s->drawHdr10Plus = Hdr10PlusMetadata{};
	}
	s->drawHasHdr10Plus = rs.m_currentFrameMeta.hasHdr10Plus;
	s->drawHdr10Plus = rs.m_currentFrameMeta.hasHdr10Plus ? rs.m_currentFrameMeta.hdr10Plus : Hdr10PlusMetadata{};
	const double signalHz = state && state->displayMode ? state->displayMode->RefreshRateHz() : 0.0;
	const double contentHz = rs.m_currentFrameMeta.filmHz > 0.0 ?
		rs.m_currentFrameMeta.filmHz : (captureRateHz > 0.0 ? captureRateHz : signalHz);
	rs.UpdateQueueDelayHold(contentHz, signalHz > 0.0 ? signalHz : contentHz);
	s->ApplyResyncLibplaceboFlush(sourceSequence);
	s->currentFrameCounter = frame.GetCounter();
	s->dejudderExtras.vpPlanInterlaced =
		state && state->displayMode && state->displayMode->IsInterlaced();
	const bool rawRgb = state && !state->dolbyVisionTunnel &&
		s->vpvSettings.nativeRgbIngest &&
		convertedPayload &&
		Vpv::Capture::IsRaw(*convertedPayload) &&
		GpuRgbUnpack::Supports(Vpv::Capture::RawEncodingOf(*convertedPayload));
	const bool billNativeRgb = state && !state->dolbyVisionTunnel &&
		r.m_videoConversionOverride == VideoConversionOverride::VIDEOCONVERSION_NONE &&
		AlphaCanUseNativeRgbUpload(state->videoFrameEncoding);
	const bool dvSdrFallback = state && state->dolbyVisionTunnel && convertedPayload &&
		(DolbyVisionTunnelSdrPassthrough(state->videoFrameEncoding, convertedPayload->dolby) ||
		 (s->vpvSettings.dvTunnelFixes &&
		  DolbyVisionTunnelR10SdrPassthrough(state->videoFrameEncoding, convertedPayload->dolby)));
	s->dejudderExtras.vpPlanNativeRgb = rawRgb || billNativeRgb || dvSdrFallback;
	// The one owner of the DV metadata rows: decided before Bill's black branch so a black tunnel picture is listed.
	const bool dvTunnelActive = state && state->dolbyVisionTunnel && !dvSdrFallback;
	const VpvDolbyVisionMetadata dvPlanMeta = convertedPayload ?
		Vpv::Capture::DvMetadataOf(*convertedPayload) : VpvDolbyVisionMetadata{};
	const bool dv12BitContainer = state && (state->videoFrameEncoding == VideoFrameEncoding::R12B ||
		state->videoFrameEncoding == VideoFrameEncoding::R12L);
	s->dvStage.OnTunnelState(dvTunnelActive, convertedPayload ? &dvPlanMeta : nullptr, dv12BitContainer);

	double rawPts = 0.0;
	LARGE_INTEGER qpcFreqFile{};
	if (rs.m_currentFrameMeta.fileFrame && rs.m_currentFrameMeta.arrivalQpc > 0 &&
		QueryPerformanceFrequency(&qpcFreqFile) && qpcFreqFile.QuadPart > 0)
	{
		rawPts = static_cast<double>(rs.m_currentFrameMeta.arrivalQpc) /
			static_cast<double>(qpcFreqFile.QuadPart);
	}
	else if (r.m_timingClock && r.m_timingClock->TimingClockTicksPerSecond() > 0)
	{
		rawPts = static_cast<double>(frame.GetTimingTimestamp()) /
			static_cast<double>(r.m_timingClock->TimingClockTicksPerSecond());
	}
	else if (captureRateHz > 0.0)
	{
		rawPts = static_cast<double>(sourceSequence) / captureRateHz;
	}

	std::vector<double> plannedOutputs = s->temporalRenderer.outputs;
	std::vector<double> plannedPhases;
	RendererExtension::OutputPlan plan;
	plan.seq = static_cast<int64_t>(sourceSequence);
	plan.nextSeq = static_cast<int64_t>(s->dejudderNextSourceSequence);
	plan.generation = static_cast<int64_t>(frameGeneration);
	plan.ptsA = rawPts;
	plan.ptsB = s->dejudderNextPts;
	plan.filmHz = rs.m_currentFrameMeta.filmHz;
	plan.captureHz = captureRateHz;
	plan.arrivalQpc = rs.m_currentFrameMeta.arrivalQpc;
	plan.discontinuity = frame.IsSourceDiscontinuity();
	plan.fileFrame = rs.m_currentFrameMeta.fileFrame;
	plan.queueDepthAfterDequeue = queueDepthAfterDequeue;
	plan.desiredDepth = desiredQueueDepth;
	plan.holdFraction = rs.CurrentQueueHoldFraction();
	plan.queueTimingFixes = rs.m_queueTimingFixes.load(std::memory_order_relaxed);
	plan.outputs = &plannedOutputs;
	plan.phases = &plannedPhases;
	const bool planned = RendererExtension::PlanOutputs(s, plan);
	s->NoteTimelinePlanned(planned);
	if (s->vpTimelineActive)
		s->temporalRenderer.outputs = std::move(plannedOutputs);
	s->vpPlannedPhases = std::move(plannedPhases);
	s->vpPlannedDrawIndex = 0;
	s->vpOutputPhase = (s->vpTimelineActive && !s->vpPlannedPhases.empty())
		? s->vpPlannedPhases.front()
		: 0.0;
	// Wave B (T-A3): low-latency vsync scheduler & immediate counted slip strictly in Games / Competitive on VP-V
	// (Standard, AvrSafe, and Original pathways stay 100% untouched).
	const VpSkeleton::Admission::LatencyMode latencyMode = s->EffectiveLatencyMode();
	if (VpQueueTiming::IsLowLatencyMode(latencyMode))
	{
		const bool disc = s->lowLatencyDiscontinuityPending.exchange(false, std::memory_order_acq_rel) ||
			frame.IsSourceDiscontinuity() || rs.m_currentFrameMeta.fileDiscontinuity;
		if (disc)
		{
			s->lowLatencyScheduler.OnDiscontinuity();
			s->llHasPtsToQpcOffset = false;
			s->llPtsToQpcOffsetSec = 0.0;
			rs.m_pendingLowLatencyDrop.store(false, std::memory_order_release);
		}
		VpQueueTiming::LowLatency::FrameInput llin;
		LARGE_INTEGER llFreq{};
		const bool hasQpcFreq = QueryPerformanceFrequency(&llFreq) && llFreq.QuadPart > 0;
		const double qpcFreq = hasQpcFreq ? static_cast<double>(llFreq.QuadPart) : 0.0;
		const int64_t arrivalQpc = rs.m_currentFrameMeta.arrivalQpc;
		const bool hasArrivalQpc = hasQpcFreq && arrivalQpc > 0;
		const double arrivalSec = hasArrivalQpc ? (static_cast<double>(arrivalQpc) / qpcFreq) : 0.0;
		// Put sourceTimeSeconds and arrivalTimeSeconds strictly on the SAME monotonic QPC epoch:
		// for capture hardware PTS, capture the fixed (arrival0 - rawPts0) offset once per anchor so
		// sourceTimeSeconds(k) - sourceTimeSeconds(0) == rawPts(k) - rawPts(0) (zero arrival jitter
		// in vsync assignment) while targetVsyncTimeSeconds - arrivalTimeSeconds stays well-defined.
		if (rs.m_currentFrameMeta.fileFrame)
		{
			llin.sourceTimeSeconds = rawPts;
			llin.hasArrivalTime = hasArrivalQpc;
			llin.arrivalTimeSeconds = arrivalSec;
		}
		else if (hasArrivalQpc)
		{
			if (!s->llHasPtsToQpcOffset)
			{
				s->llPtsToQpcOffsetSec = arrivalSec - rawPts;
				s->llHasPtsToQpcOffset = true;
			}
			llin.sourceTimeSeconds = rawPts + s->llPtsToQpcOffsetSec;
			llin.hasArrivalTime = true;
			llin.arrivalTimeSeconds = arrivalSec;
		}
		else
		{
			llin.sourceTimeSeconds = rawPts;
			llin.hasArrivalTime = false;
		}
		llin.sourceRateHz = contentHz;
		llin.displayRateHz = s->TimelineDisplayHz();
		llin.mode = latencyMode;
		llin.currentQueueDepth = queueDepthAfterDequeue;
		const VpQueueTiming::LowLatency::ScheduleDecision dec = s->lowLatencyScheduler.ScheduleFrame(llin);
		s->lastLowLatencyDecision = dec;
		// Publish anchored QPC grid for frame-K-specific bounded dequeue pacing in QueueDelayHold.inl.
		{
			ImplState::LowLatencyPaceAnchor nextAnchor;
			const double ticksPerSec = (r.m_timingClock && r.m_timingClock->TimingClockTicksPerSecond() > 0)
				? static_cast<double>(r.m_timingClock->TimingClockTicksPerSecond())
				: 0.0;
			if (dec.valid && hasArrivalQpc && ticksPerSec > 0.0 && !rs.m_currentFrameMeta.fileFrame && s->llHasPtsToQpcOffset)
			{
				nextAnchor.valid = true;
				nextAnchor.anchorSourceQpcSec = llin.sourceTimeSeconds;
				nextAnchor.anchorVsyncQpcSec = dec.targetVsyncTimeSeconds;
				nextAnchor.ptsToQpcOffsetSec = s->llPtsToQpcOffsetSec;
				nextAnchor.hasPtsOffset = true;
				nextAnchor.maxHoldBoundSec = dec.maxHoldBoundSeconds;
				nextAnchor.ticksPerSec = ticksPerSec;
			}
			std::lock_guard<std::mutex> guard(s->llPaceMutex);
			s->llPaceAnchor = nextAnchor;
		}
		// Wire repeatPriorVsyncs -> DXGI Present(1 + repeatPriorVsyncs) without tearing; NEVER Present(0).
		s->lastLowLatencyRepeatVsyncs.store(
			(dec.valid && !dec.dropFrame) ? dec.repeatPriorVsyncs : 0u,
			std::memory_order_release);
		// Wire immediate drop slip: drop 1 waiting source frame from m_frameQueue (or next enqueued frame in 0-depth Competitive).
		if (dec.valid && dec.dropFrame && !rs.m_currentFrameMeta.fileFrame)
		{
			bool droppedNow = false;
			{
				std::lock_guard<std::mutex> queueLock(r.m_queueMutex);
				if (!r.m_frameQueue.empty())
				{
					auto dropped = std::move(r.m_frameQueue.front());
					r.m_frameQueue.pop_front();
					rs.m_frameMeta.erase(dropped.sourceSequence);
					r.m_activePictureTimeline.MarkDiscarded(
						dropped.activePictureIdentity,
						dropped.frame.GetCounter(),
						ActivePictureDiscardReason::BacklogRecovery);
					dropped.frame.SourceBufferRelease();
					r.m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
					droppedNow = true;
				}
			}
			if (droppedNow)
				rs.m_fileSlotGate.Notify();
			else
				rs.m_pendingLowLatencyDrop.store(true, std::memory_order_release);
		}
		const bool hiccupDisabled = s->vpvSettings.interpolationFillGaps;
		const bool tdDisabled = (latencyMode == VpSkeleton::Admission::LatencyMode::Competitive) ||
			!s->vpvSettings.tdGamesMode;
		const bool motionDisabled = (latencyMode == VpSkeleton::Admission::LatencyMode::Competitive);
		s->SyncFallback(VpQueueTiming::LowLatency::ModeFallbackDecision(
			latencyMode, hiccupDisabled, tdDisabled, motionDisabled));
		s->SyncFallback(s->lowLatencyScheduler.SlipFallback());
		const std::string ctrlLine = s->lowLatencyScheduler.CtrlILine(latencyMode);
		{
			std::lock_guard<std::mutex> guard(s->lowLatencyStatusMutex);
			s->lowLatencyStatus = ctrlLine;
		}
	}
}

// VPV-GATED
bool VpvHostAccess::KeepsDisplayRepeat(LibplaceboVideoRenderer& r, bool presentEveryVsync, bool mixing)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return true;
	// No side effects while Bill's rule rejects the repeat cadence anyway: the "display repeat" notice must not engage.
	if (!PresentationConfig::UseRepeatCadence(presentEveryVsync, mixing))
		return true;
	return !VpSchedulesRefreshes(r);
}

// VPV-GATED
bool VpvHostAccess::VpSchedulesRefreshes(LibplaceboVideoRenderer& r)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return false;
	ImplState* s = VpvHostStore::FindImpl(r.m_impl.get());
	if (!s)
		return false;
	const bool schedules = s->vpTimelineActive ||
		(s->dejudderReason == DejudderPolicy::Reason::Active && s->dejudderExtrasAllowed);
	if (schedules)
	{
		s->EngageFallback(
			"display repeat",
			"present_every_vsync paused: VP's per-refresh timeline / de-judder extras schedule the refreshes");
	}
	else
	{
		s->ReleaseFallback("display repeat");
	}
	return schedules;
}

// VPV-GATED
bool VpvHostAccess::TryPresentCalibrationPattern(LibplaceboVideoRenderer& r)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return false;
	RendererState* rs = VpvHostStore::FindRenderer(&r);
	ImplState* s = rs ? rs->FindImpl() : nullptr;
	if (!s || !CalibrationLutHost::IsTakingOver(rs->m_calibrationPatternActive))
		return false;
	const auto takeOver = CalibrationLutHost::TakeOverPresentation(
		rs->m_calibrationPatternActive,
		{ r.m_queueMutex, r.m_stopRequested, r.m_queueChanged, s->renderMutex,
		  [s]() { return s->PresentCalibrationPattern(); } });
	return takeOver != CalibrationLutHost::TakeOver::NotTaking;
}

// VPV-GATED
bool VpvHostAccess::WaitForDequeueLocked(
	LibplaceboVideoRenderer& r,
	std::unique_lock<std::mutex>& lock,
	bool alreadyReady,
	bool wakeOnCalibrationPattern)
{
	const bool originalPathway = OriginalPathwayOf(r);
	// Bill's own wait statements follow this call at both sites (the Original pathway runs exactly those).
	// A false return on the VP-V pathway leaves m_stopRequested || CanDequeueLocked() true under the same lock
	// (the checks at the end of this function), so Bill's wait predicate is already satisfied and never blocks.
	if (originalPathway)
		return false;
	RendererState& rs = VpvHostStore::RendererOf(r);
	static_cast<void>(alreadyReady);
	// RC4: honour HoldTicksUntilDueLocked() / FileHeadTicksUntilDueLocked() on both the preview
	// site (even when alreadyReady == true) and the dequeue site so delay-budget holds apply cleanly.
	rs.WaitForDequeueLocked(lock, wakeOnCalibrationPattern);
	if (r.m_stopRequested)
	{
		r.m_previewWaiting = false;
		return false;
	}
	if ((wakeOnCalibrationPattern &&
			CalibrationLutHost::IsTakingOver(rs.m_calibrationPatternActive)) ||
		!r.CanDequeueLocked())
	{
		r.m_previewWaiting = false;
		return true;
	}
	return false;
}

// VPV-GATED
bool VpvHostAccess::TryResolveQueueTarget(
	const LibplaceboVideoRenderer& r,
	size_t& out)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return false;
	// Re-entry guard: the nested PrefillTargetLocked() below returns Bill's own expression.
	thread_local bool resolving = false;
	if (resolving)
		return false;
	struct ResolvingScope
	{
		ResolvingScope() { resolving = true; }
		~ResolvingScope() { resolving = false; }
	};
	size_t billTarget = 0;
	{
		const ResolvingScope scope;
		billTarget = r.PrefillTargetLocked();
	}
	RendererExtension::QueueTargetContext qc;
	qc.desired = r.m_frameQueueDesiredDepth;
	qc.capacity = r.m_frameQueueMaxSize;
	out = RendererExtension::ResolveQueueTarget(&r, qc, billTarget);
	return true;
}

// =========================================================================
// 8. S3 / S4 / S5: RenderLocked Upload, Scene Analysis, Entrance, Draw & Present
// =========================================================================

// VPV-GATED
bool VpvHostAccess::PrepareRawPayload(
	void* h,
	const VideoState& state,
	const void* convertedPayloadPtr,
	VideoFrameFormatterOutputContract& formattedContract)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return false;
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	if (!convertedPayload || !Vpv::Capture::IsRaw(*convertedPayload))
		return false;
	formattedContract = convertedPayload->contract;
	if (!state.dolbyVisionTunnel)
	{
		const ImplState* s = VpvHostStore::FindImpl(h);
		if (s && !s->pipelineSlots.OriginalPathway() && s->vpvSettings.sourceRange != "auto")
		{
			formattedContract.sampleRange = s->vpvSettings.sourceRange == "full"
				? VideoFrameSampleRange::FULL
				: VideoFrameSampleRange::LIMITED;
		}
	}
	return true;
}

namespace
{
	constexpr uint16_t kSceneSeamConsumerId = 0x5343u;   // "SC": unique consumer id for the scene seam's U7 demand (0x444E dither, 0x0600 LED)

	// P6-CUTLAW (prod): on default config (analysis_lane off) U7 has no lane, so the seam raises one (never changes the configuration).
	void EnsureSceneSeamDemand(Vpv::SourceAnalysisState& sa, const void* host, const void* owner)
	{
		Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand();
		if (!host || !demand)
			return;
		const uint64_t erasures = demand->ExternalErasures(host);
		if (sa.billSceneDemandActive && sa.billSceneDemandHost == host && sa.billSceneDemandErasures == erasures)
			return;
		if (sa.billSceneDemandActive && sa.billSceneDemandHost != nullptr && sa.billSceneDemandHost != host)
			demand->ClearExternalDemand(sa.billSceneDemandHost, owner);
		VpSkeleton::ConsumerDecl c;
		c.id = kSceneSeamConsumerId;
		c.name = "input.scene (scene cuts for Bill resets)";
		VpSkeleton::AddConsume(c, VpSkeleton::kP4SourceStats, 0);
		VpSkeleton::AddConsume(c, VpSkeleton::kP4SourceStats, 1);
		const uint64_t before = demand->ExternalErasures(host);
		demand->SetRaisingExternalDemand(host, owner, std::vector<VpSkeleton::ConsumerDecl>(1, c),
			std::vector<VpSkeleton::ProductId>(), std::string("scene cuts (Bill resets)"));
		sa.billSceneDemandActive = true;
		sa.billSceneDemandHost = host;
		sa.billSceneDemandErasures = before;
	}

	SceneDetectorResult ReleaseSceneSeamDemandOnOriginal(const void* h)
	{
		if (VpvHostAccess::ImplState* os = VpvHostStore::FindImpl(h))
			ClearSceneSeamDemand(os->vpv.sourceAnalysis, os);
		return SceneDetectorResult();
	}
}

// VPV-GATED
SceneDetectorResult VpvHostAccess::AnalyzeScene(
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
	bool enabled)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return ReleaseSceneSeamDemandOnOriginal(h);
	ImplState* s = VpvHostStore::FindImpl(h);
	if (!s)
		return SceneDetectorResult{};
	s->drawWidth = width;
	s->drawHeight = height;
	s->drawRowBytes = p010RowBytes;
	s->drawSourceSequence = sourceSequence;
	s->drawCadenceRepeat = cadenceRepeat;
	s->drawUploadAttempted = false;
	s->drawUploadReused = false;
	s->drawUploadedRgbRaw = false;
	s->drawRgbCpuFallback = false;
	s->drawNativeRgbUpload = false;
	const auto& analysisSource = *static_cast<const AnalysisLumaSource*>(analysisSourcePtr);
	s->drawAnalysisValid = analysisSource.IsValid();

	auto& sa = s->vpv.sourceAnalysis;
	// P6-CUTLAW (owner D1): on the VP-V pathway Bill's scene consumers (NLS / crop / subtitle resets) follow U7's confirmed cut
	// (BillSceneFromU7); Bill's SceneDetector analysis is NOT run here (sa.sceneDetector12.AnalysisCount() stays 0) and there is no fallback to it.
	// The armed flag stays: ConsumeSceneDetectorSentinel resets Bill's own detector when the pathway returns to Original.
	static_cast<void>(yPixels);
	static_cast<void>(timingTimestamp);
	static_cast<void>(enabled);
	sa.sceneDetectorSentinelArmed = true;
	EnsureSceneSeamDemand(sa, s, s);   // the extension host key is the ImplState (NotifyLifecycle/NotifyFrame pass &s), not the Bill Impl h
	const bool resyncFull = sa.sceneDetector12.ApplyResyncMask(
		VpResync::TakeIfDriving(s->resync, s->resyncDrive, VpResync::Reader::SceneDetector),
		sceneDetectorGeneration);
	if (resyncFull || !sa.billSceneGenerationSet || sa.billSceneGeneration != sceneDetectorGeneration)
	{
		sa.billSceneGeneration = sceneDetectorGeneration;
		sa.billSceneGenerationSet = true;
		sa.billSceneU7.lastNearBlack = false;
		sa.billSceneU7.havePrevious = false;
		sa.billSceneU7.cooldownFrames = 0;
		sa.billSceneUnansweredRun = 0;
	}
	VpvAnalysisLumaSource vpvSource(analysisSource);
	vpvSource.limitedDomain = s->vpvSettings.sourceCodingFixes && !originalPathway;
	vpvSource.fullRangeYuv = vpvSource.limitedDomain &&
		analysisSource.range == AnalysisLumaRange::Full &&
		vpvSource.format != AnalysisLumaFormat::NativeRgb &&
		vpvSource.format != AnalysisLumaFormat::SdrTunnelRgb;
	if (cadenceRepeat || !vpvSource.IsValid())
		return SceneDetectorResult{};

	const double rateHz = s->SourceRateHz(state);
	uint64_t frameDuration100ns = 0;
	if (rateHz > 0.0)
	{
		frameDuration100ns = static_cast<uint64_t>(std::llround(1.0e7 / rateHz));
	}
	else if (state.displayMode->TimeScale() > 0)
	{
		frameDuration100ns = static_cast<uint64_t>(std::llround(
			1.0e7 * state.displayMode->FrameDuration() / state.displayMode->TimeScale()));
	}
	else
	{
		frameDuration100ns = static_cast<uint64_t>(state.displayMode->FrameDuration());
	}

	// U7's answer for this renderer (`s` is the extension host key) and the shared P4 record.
	Vpv::Skeleton::SceneAnswer answer;
	answer.why = "no skeleton module";
	if (Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand())
	{
		// Cover DV tunnel frames and first frames after raising-demand Reconcile (e.g. capture_path: gpu with
		// frame_analysis_store=off) where seq was not delivered before Begin, so P1/P4/U7 never starve on GPU capture.
		if (sourceSequence > 0 && demand->LaneExpected(s) && VpFrameAnalysis::SourceFrameTap::Wants(s) &&
			!demand->HasSourceFrame(s, sourceSequence))
		{
			try
			{
				::ComputeOnce::FrameScope tapScope(static_cast<int64_t>(sourceSequence), "frame-analysis", 0);
				VpSkeleton::SourceFrameView view;
				bool haveView = false;
				if (vpvSource.format == Vpv::AnalysisLuma::kPackedDolbyVision422)
				{
					haveView = VpFrameAnalysis::ShareViewOf12(sourceSequence, vpvSource, view, s);
					if (!haveView)
					{
						VpFrameAnalysis::DecodeSharedLuma(vpvSource);
						haveView = VpFrameAnalysis::SourceViewOf(vpvSource, view);
					}
				}
				else
				{
					VpFrameAnalysis::DecodeSharedLuma(vpvSource);
					haveView = VpFrameAnalysis::TapViewOf(vpvSource, view);
				}
				if (haveView)
				{
					view.seq = sourceSequence;
					VpFrameAnalysis::SourceFrameTap::Deliver(s, view);
				}
				else
				{
					VpFrameAnalysis::SourceFrameTap::NoteSkipped(s);
				}
			}
			catch (...)
			{
				VpFrameAnalysis::SourceFrameTap::NoteSkipped(s);
			}
		}
		answer = demand->SceneOf(s, sourceSequence);
	}
	VpUnit::SourceStats::Record stats;
	const bool haveStats = answer.known && VpSkeleton::SceneRecordReader::AcquireSourceStatsForOwner(s, sourceSequence, stats, nullptr);
	const bool darkFractionMet = haveStats && BillSceneDarkFractionMet(stats.hist, VpUnit::SourceStats::kHistBins, stats.pixelCount);
	const uint32_t mean12 = haveStats ? (stats.mean >> 4) : 0u;
	const SceneDetectorResult result = BillSceneFromU7(answer, haveStats, mean12, darkFractionMet, haveStats ? stats.pixelCount : 0u,
		frameDuration100ns, sourceSequence, sceneDetectorGeneration, sa.billSceneU7);

	// No silent fallback: unanswered frames are shown (status line) and, past 1 s of source time at the measured rate, a Fallbacks entry.
	sa.billSceneUnansweredRun = answer.known ? 0 : sa.billSceneUnansweredRun + 1;
	const double persistFrames = rateHz > 0.0 ? rateHz : 1.0e7 / static_cast<double>((std::max)(uint64_t{ 1 }, frameDuration100ns));
	const bool persistent = static_cast<double>(sa.billSceneUnansweredRun) > persistFrames;
	s->SyncFallback(FallbackCatalog::SceneCutU7Unknown(persistent, answer.why != nullptr ? answer.why : "scene unknown"));
	sa.statusU7Cuts.store(sa.billSceneU7.u7Cuts, std::memory_order_relaxed);
	sa.statusUnanswered.store(sa.billSceneU7.unknownFrames, std::memory_order_relaxed);
	sa.statusSeen.store(true, std::memory_order_relaxed);
	return result;
}

void VpvHostAccess::RestoreLockedBillChroma(void* h)
{
	ImplState* s = VpvHostStore::FindImpl(h);
	if (!s || !s->unattachedOriginalLock.load(std::memory_order_acquire) || !s->hasLockedBillChromaUpscaler)
		return;
	s->hasLockedBillChromaUpscaler = false;
	std::string err;
	if (!Vpv::RenderParameters::ApplyBillChromaUpscaler(
		s->lockedBillChromaUpscaler, s->renderParams, err))
	{
		throw std::runtime_error(
			"could not configure libplacebo render parameters: " + err);
	}
}

void VpvHostAccess::ImplState::RefreshDebandYield(bool originalPathway)
{
	if (!billDebandCaptured)
		return;
	// Original restores Bill's deband only to undo a VP-V yield; the snapshot is fresh then (last VP-V frame).
	if (originalPathway && !debandYieldedToVp)
		return;
	const bool yield = Vpv::DebandYield::Decide(
		billDeband, vpvSettings.debandVpExclusive, vpvSettings.debandVp,
		vpvSettings.debandVpGrainGuard, originalPathway);
	const bool wasYielded = debandYieldedToVp;
	Vpv::DebandYield::Apply(
		yield, billDeband, renderParams, debandParams,
		debandYieldedToVp, yieldedDebandOn, yieldedDebandParams);
	if (wasYielded != debandYieldedToVp)
	{
		DebugLog::Log(debandYieldedToVp
			? "libplacebo deband: yields to VP's debander (deband_vp_exclusive)"
			: "libplacebo deband: restored (VP's debander no longer replaces it)");
	}
}

void VpvHostAccess::ImplState::ApplyYieldedDebandGrainPolicy()
{
	if (yieldedDebandOn && hasBillDebandGrain)
		yieldedDebandParams.grain = vpvSettings.debandGrain ? billDebandGrain : 0.0f;
}

// VPV-GATED
void VpvHostAccess::CaptureBillDeband(void* h, const std::string& debandStrength, bool debandIsAuto)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	ImplState& s = VpvHostStore::ImplOf(h);
	s.billDeband = Vpv::DebandYield::Capture(debandStrength, debandIsAuto, s.renderParams);
	s.billDebandCaptured = true;
}

// VPV-GATED
void VpvHostAccess::ApplyRenderParameters(void* h, const std::string& chromaUpscaler)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return RestoreLockedBillChroma(h);
	ImplState& s = VpvHostStore::ImplOf(h);
	LoadTestShaderCacheOverrideOnce(s);
	s.RefreshDebandYield(false);
	// Bill's pristine projected debandParams.grain (from the snapshot, so a yield cannot lose it) BEFORE VP-V
	// modifies debandParams.grain, so live toggles of deband_grain off -> on restore Bill's exact grain value.
	s.billDebandGrain = s.billDeband.on ? s.billDeband.params.grain : 0.0f;
	s.hasBillDebandGrain = s.billDeband.on;
	Vpv::RenderParameters::Overrides ov{};
	ov.active = true;
	ov.originalPathway = false;
	ov.saturation = s.vpvSettings.saturation;
	ov.debandGrain = s.vpvSettings.debandGrain;
	ov.colorAdjustmentStorage = &s.colorAdjustment;
	std::string err;
	if (!Vpv::RenderParameters::ApplyPostBuild(
		chromaUpscaler, ov, s.renderParams, s.debandParams, err))
	{
		throw std::runtime_error(
			"could not configure libplacebo render parameters: " + err);
	}
	s.ApplyYieldedDebandGrainPolicy();
}

// VP-V-only encodings; Bill encodings fall through to Bill's lines (nullptr: Bill's own throw follows the call).
std::unique_ptr<IVideoFrameFormatter> VpvHostAccess::TryCreateAlphaFormatter(
	VideoFrameEncoding encoding,
	bool dolbyVisionTunnel)
{
	if (!dolbyVisionTunnel &&
		(encoding == Vpv::FileEncoding::kNv12 || encoding == Vpv::FileEncoding::kP016))
	{
		return std::unique_ptr<IVideoFrameFormatter>(new CTwoPlane420VideoFrameFormatter());
	}
	return nullptr;
}

// True (both sizes set) only for the VP-V two-plane file encodings; false leaves both untouched so
// Bill's own two lines run (Bill's VideoState::BytesPerRow throws for Nv12, hence the guard comes first).
bool VpvHostAccess::FillNativeAnalysisBytes(
	const VideoState& state,
	size_t& nativeBytes,
	size_t& nativeRowBytes)
{
	if (state.videoFrameEncoding != Vpv::FileEncoding::kNv12 &&
		state.videoFrameEncoding != Vpv::FileEncoding::kP016)
	{
		return false;
	}
	nativeBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerFrame(state));
	nativeRowBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerRow(state));
	return true;
}

// VPV-GATED
void VpvHostAccess::AppendProfileDeltaText(const void* h, std::string& changedFields)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	const ImplState* s = VpvHostStore::FindImpl(h);
	const auto& staging = VpvHostStore::ThreadSettings();
	if (!s || !staging.hasLastLoaded)
		return;
	RendererSettingsExtension published;
	{
		std::lock_guard<std::mutex> lock(s->publishedVpvMutex);
		if (!s->publishedVpvAvailable)
			return;
		published = s->publishedVpvSettings;
	}
	RendererSettingsHooks::AppendDeltaText(published, staging.lastLoaded, changedFields);
}

// VPV-GATED
bool VpvHostAccess::IsExtraTunnelRgbFallback(
	void* h,
	const VideoState& state,
	const void* convertedPayloadPtr)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return false;
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	const ImplState& s = VpvHostStore::ImplOf(h);
	return state.dolbyVisionTunnel &&
		convertedPayload &&
		s.vpvSettings.dvTunnelFixes &&
		DolbyVisionTunnelR10SdrPassthrough(state.videoFrameEncoding, convertedPayload->dolby);
}

// VPV-GATED
bool VpvHostAccess::IsRawRgbUpload(
	void* h,
	const VideoState& state,
	const void* convertedPayloadPtr,
	bool tunnelRgbFallback)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return false;
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	if (tunnelRgbFallback &&
		(state.videoFrameEncoding == VideoFrameEncoding::R210 ||
		 state.videoFrameEncoding == VideoFrameEncoding::R10b ||
		 state.videoFrameEncoding == VideoFrameEncoding::R10l))
	{
		return true;
	}
	return !state.dolbyVisionTunnel &&
		convertedPayload &&
		Vpv::Capture::IsRaw(*convertedPayload) &&
		GpuRgbUnpack::Supports(Vpv::Capture::RawEncodingOf(*convertedPayload));
}

// VPV-GATED
int VpvHostAccess::TryUploadRawOrDv(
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
	void (*setIngressStatusFn)(void*, const std::string&))
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return 0;
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	auto setIngressStatus = [statusCtx, setIngressStatusFn](const std::string& text) {
		if (setIngressStatusFn)
			setIngressStatusFn(statusCtx, text);
	};
	ImplState& s = VpvHostStore::ImplOf(h);
	s.drawUploadAttempted = true;
	s.drawUploadReused = false;
	s.drawUploadedRgbRaw = false;
	s.drawRgbCpuFallback = false;
	s.drawNativeRgbUpload = nativeRgbUpload;
	s.lastLossless422Upload = lossless422Upload;
	s.dejudderDolbyVisionTunnel = state.dolbyVisionTunnel;

	const VpvDolbyVisionMetadata dvMeta = convertedPayload ?
		Vpv::Capture::DvMetadataOf(*convertedPayload) : VpvDolbyVisionMetadata{};

	auto clearUploadedPlanes = [&s]() {
		s.vpUploadedSequence = 0;
		s.vpUploadedPlanes[0] = pl_plane{};
		s.vpUploadedPlanes[1] = pl_plane{};
		s.vpUploadedRepr = VpvUploadedRepr{};
	};

	// Tunnel SDR passthrough repack (r210/R10b/R10l -> BGRA8) so libplacebo never endian-swaps 10-bit words.
	const bool tunnelSdrRepack = tunnelRgbFallback &&
		(state.videoFrameEncoding == VideoFrameEncoding::R210 ||
		 state.videoFrameEncoding == VideoFrameEncoding::R10b ||
		 state.videoFrameEncoding == VideoFrameEncoding::R10l);
	if (tunnelSdrRepack)
	{
		const unsigned shift =
			convertedPayload && convertedPayload->dolby.rgbBitAlignment == 1 ? 2u : 0u;
		const VideoFrameEncoding enc = state.videoFrameEncoding;
		const uint8_t* src = static_cast<const uint8_t*>(videoFrame.GetData());
		const size_t srcStride = state.BytesPerRow();
		if (src && width > 0 && height > 0)
		{
			s.tunnelSdrBgra.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
			for (int y = 0; y < height; ++y)
			{
				const uint8_t* row = src + static_cast<size_t>(y) * srcStride;
				uint32_t* out = s.tunnelSdrBgra.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
				for (int x = 0; x < width; ++x)
				{
					const uint8_t* b = row + static_cast<size_t>(x) * 4;
					const uint32_t w = enc == VideoFrameEncoding::R10l ?
						(uint32_t(b[0]) | (uint32_t(b[1]) << 8) | (uint32_t(b[2]) << 16) | (uint32_t(b[3]) << 24)) :
						((uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | uint32_t(b[3]));
					const uint32_t r10 = enc == VideoFrameEncoding::R210 ? ((w >> 20) & 0x3FFu) : ((w >> 22) & 0x3FFu);
					const uint32_t g10 = enc == VideoFrameEncoding::R210 ? ((w >> 10) & 0x3FFu) : ((w >> 12) & 0x3FFu);
					const uint32_t b10 = enc == VideoFrameEncoding::R210 ? (w & 0x3FFu) : ((w >> 2) & 0x3FFu);
					const uint32_t r8 = (r10 >> shift) & 0xFFu;
					const uint32_t g8 = (g10 >> shift) & 0xFFu;
					const uint32_t b8 = (b10 >> shift) & 0xFFu;
					out[x] = b8 | (g8 << 8) | (r8 << 16) | 0xFF000000u;
				}
			}
			struct pl_plane_data plane{};
			plane.type = PL_FMT_UNORM;
			plane.pixel_stride = 4;
			plane.row_stride = static_cast<size_t>(width) * 4;
			plane.width = width;
			plane.height = height;
			plane.pixels = s.tunnelSdrBgra.data();
			plane.component_size[0] = 8;
			plane.component_size[1] = 8;
			plane.component_size[2] = 8;
			plane.component_map[0] = PL_CHANNEL_B;
			plane.component_map[1] = PL_CHANNEL_G;
			plane.component_map[2] = PL_CHANNEL_R;
			if (pl_upload_plane(s.d3d11->gpu, &image.planes[0], &s.textures[0], &plane))
			{
				image.num_planes = 1;
				image.planes[0].shift_x = 0.0f;
				image.planes[0].shift_y = 0.0f;
				image.planes[0].flipped = state.invertedVertical;
				s.dejudderRgbLuma = nullptr;
				setIngressStatus("Dolby Vision RGB tunnel (SDR passthrough, repacked BGRA8)");
				return 1;
			}
			DebugLog::Log("VP-V tunnel SDR BGRA8 repack upload failed; aborting frame upload");
			clearUploadedPlanes();
			image.num_planes = 0;
			return -1;
		}
		DebugLog::Log("VP-V tunnel SDR BGRA8 repack missing source frame; aborting frame upload");
		clearUploadedPlanes();
		image.num_planes = 0;
		return -1;
	}
	if (tunnelRgbFallback)
	{
		clearUploadedPlanes();
		return 0;
	}

	const bool payloadRaw = convertedPayload && Vpv::Capture::IsRaw(*convertedPayload);
	const bool payloadDvRaw = convertedPayload && Vpv::Capture::DvTunnelRawOf(*convertedPayload);
	if (payloadRaw && s.drawAnalysisValid && s.rawAnalysisLoggedGeneration != s.currentFrameGeneration)
	{
		s.rawAnalysisLoggedGeneration = s.currentFrameGeneration;
		DebugLog::Log(
			"Alpha raw-frame analysis: the CPU reads the captured frame (generation=%llu encoding=%d %dx%d)",
			static_cast<unsigned long long>(s.currentFrameGeneration),
			static_cast<int>(state.videoFrameEncoding),
			width,
			height);
	}

	auto reportYcbcrIngress = [&]() {
		if (lossless422Upload)
		{
			switch (state.videoFrameEncoding)
			{
			case VideoFrameEncoding::ARGB_8BIT:
			case VideoFrameEncoding::BGRA_8BIT:
			case VideoFrameEncoding::R210:
			case VideoFrameEncoding::R10b:
			case VideoFrameEncoding::R10l:
				setIngressStatus(
					std::string(payloadDvRaw
						? "Dolby Vision RGB tunnel (12-bit 4:2:2) [GPU unpack]"
						: "Dolby Vision RGB tunnel (12-bit 4:2:2)") +
					s.dvStage.IngressSuffix(dvMeta));
				break;
			case VideoFrameEncoding::P210:
				setIngressStatus("P210 (native capture; no CPU repack)");
				break;
			case VideoFrameEncoding::V210:
				setIngressStatus(payloadRaw ? "P210 (lossless v210 4:2:2, GPU unpack)" : "P210 (lossless v210 4:2:2)");
				break;
			case VideoFrameEncoding::HDYC:
				setIngressStatus(payloadRaw ? "P210 (lossless HDYC 4:2:2, GPU unpack)" : "P210 (lossless HDYC 4:2:2)");
				break;
			default:
				setIngressStatus(payloadRaw ? "P210 (lossless UYVY 4:2:2, GPU unpack)" : "P210 (lossless UYVY 4:2:2)");
				break;
			}
		}
		else if (state.videoFrameEncoding == VideoFrameEncoding::P010 && !s.fileFrameSource)
		{
			setIngressStatus("P010 (card capture; 10-bit 4:2:0; no CPU repack)");
		}
		else if (state.videoFrameEncoding == Vpv::FileEncoding::kNv12)
		{
			setIngressStatus("File NV12 (4:2:0 8-bit)");
		}
		else if (state.videoFrameEncoding == VideoFrameEncoding::P010)
		{
			setIngressStatus("File P010 (4:2:0 10-bit)");
		}
		else if (state.videoFrameEncoding == Vpv::FileEncoding::kP016)
		{
			setIngressStatus("File P016 (4:2:0 16-bit)");
		}
		else
		{
			setIngressStatus("P010 (source fallback)");
		}
	};

	// Two-plane YCbCr / DV reuse (runs BEFORE Bill's P010/P210/converted and raw GPU unpack paths):
	// 1. Stage B repeat / skipped-output reuse (vpUploadedPlanes);
	// 2. efficiency_fixes next-frame plane handoff (TakeNextPlanes).
	if (!nativeRgbUpload)
	{
		const bool reuseUpload = s.vpTimelineActive &&
			s.drawSourceSequence != 0 &&
			s.textures[0] && s.textures[1] &&
			s.vpUploadedPlanes[0].texture == s.textures[0] &&
			s.vpUploadedPlanes[1].texture == s.textures[1] &&
			((s.drawCadenceRepeat &&
			  s.vpUploadedSequence == s.drawSourceSequence &&
			  s.vpUploadedGeneration == s.currentFrameGeneration) ||
			 s.vpSkipOutput);
		if (reuseUpload)
		{
			image.planes[0] = s.vpUploadedPlanes[0];
			image.planes[1] = s.vpUploadedPlanes[1];
			image.num_planes = 2;
			++s.vpUploadsSaved;
			s.drawUploadReused = true;
			s.drawRgbCpuFallback = s.vpUploadedRgbCpuFallback;
			s.dejudderRgbLuma = nullptr;
			reportYcbcrIngress();
			return 1;
		}
		const int chromaHeight = lossless422Upload ? height : (height + 1) / 2;
		const size_t p010RowBytes = static_cast<size_t>(width) * sizeof(uint16_t);
		if (s.TakeNextPlanes(
			convertedPayload,
			s.drawSourceSequence,
			width,
			height,
			chromaHeight,
			p010RowBytes,
			state.invertedVertical,
			image.planes))
		{
			image.num_planes = 2;
			s.dejudderRgbLuma = nullptr;
			reportYcbcrIngress();
			return 1;
		}
	}

	if (!payloadRaw)
	{
		// R10b / R10l with native_rgb_ingest off (or after GPU unpack failure): Bill's native RGB
		// path skips the conversion thread and D3D11 cannot upload packed 10-bit R10b/R10l directly
		// via pl_upload_plane; convert to 2-plane P010 on the CPU instead.
		if (nativeRgbUpload && !state.dolbyVisionTunnel &&
			videoFrame.GetData() &&
			!GpuRgbUnpack::Is8Bit(state.videoFrameEncoding) &&
			GpuRgbUnpack::Supports(state.videoFrameEncoding))
		{
			if (s.UnpackRgbFrameOnCpu(videoFrame, state.videoFrameEncoding, state) &&
				VpvLvrHelpers::UploadRgbCpuFallbackPlanes(s, state, width, height, image))
			{
				setIngressStatus("P010 (CPU conversion)");
				return 1;
			}
			clearUploadedPlanes();
			image.num_planes = 0;
			return -1;
		}
		clearUploadedPlanes();
		return 0;
	}

	// Native RGB raw GPU unpack (R12B / R12L / r210 / R10b / R10l / ARGB / BGRA)
	const bool rgbRawFrame = !state.dolbyVisionTunnel &&
		GpuRgbUnpack::Supports(Vpv::Capture::RawEncodingOf(*convertedPayload));
	if (rgbRawFrame)
	{
		if (!s.UnpackRgbPayload(
			*convertedPayload,
			width,
			height,
			state.colorspace == ColorSpace::BT_2020,
			s.textures[0],
			s.rgbIngestLuma))
		{
			// A frame queued as raw RGB before the GPU unpack failed: the session's CPU route for it, not a dropped frame.
			const int fallback = VpvLvrHelpers::RgbCpuFallbackUpload(s, state, *convertedPayload, width, height, image);
			if (fallback != 0)
			{
				if (fallback > 0)
					setIngressStatus("P010 (CPU fallback after GPU unpack failure)");
				else
					clearUploadedPlanes();
				return fallback > 0 ? 1 : 0;
			}
			DebugLog::Log("VP-V native RGB raw GPU unpack failed; aborting frame upload");
			clearUploadedPlanes();
			image.num_planes = 0;
			return -1;
		}
		image.planes[0] = pl_plane{};
		image.planes[0].texture = s.textures[0];
		image.planes[0].components = 3;
		image.planes[0].component_mapping[0] = PL_CHANNEL_R;
		image.planes[0].component_mapping[1] = PL_CHANNEL_G;
		image.planes[0].component_mapping[2] = PL_CHANNEL_B;
		image.planes[0].flipped = state.invertedVertical;
		image.num_planes = 1;
		const VideoFrameEncoding enc = Vpv::Capture::RawEncodingOf(*convertedPayload);
		VpvLvrHelpers::SetKernelRgbRepr(image, enc, s.drawRgbRange);
		s.drawUploadedRgbRaw = true;
		s.dejudderRgbLuma = s.rgbIngestLuma;
		s.dejudderRgbBt2020 = state.colorspace == ColorSpace::BT_2020;
		setIngressStatus("native RGB 4:4:4 (GPU unpack)");
		return 1;
	}
	if (nativeRgbUpload)
	{
		clearUploadedPlanes();
		return 0;
	}

	// Raw YCbCr (v210/UYVY/HDYC) or Dolby Vision tunnel GPU unpack
	pl_tex planes[2] = { s.textures[0], s.textures[1] };
	const bool unpacked = payloadDvRaw ?
		VpvImpl::UnpackDolbyVisionPayload(s, *convertedPayload, width, height, planes, true) :
		s.UnpackRawPayload(*convertedPayload, width, height, planes, true);
	if (unpacked)
	{
		s.textures[0] = planes[0];
		s.textures[1] = planes[1];
		image.planes[0] = pl_plane{};
		image.planes[0].texture = planes[0];
		image.planes[0].components = 1;
		image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
		image.planes[0].flipped = state.invertedVertical;
		image.planes[1] = pl_plane{};
		image.planes[1].texture = planes[1];
		image.planes[1].components = 2;
		image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
		image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
		image.planes[1].flipped = state.invertedVertical;
		image.num_planes = 2;
		s.dejudderRgbLuma = nullptr;
		if (payloadDvRaw)
		{
			setIngressStatus(
				std::string("Dolby Vision RGB tunnel (12-bit 4:2:2) [GPU unpack]") +
				s.dvStage.IngressSuffix(dvMeta));
		}
		else
		{
			setIngressStatus("P210 (4:2:2, GPU unpack)");
		}
		return 1;
	}

	// DV tunnel CPU fallback when GPU unpack failed on an already-raw DV payload.
	if (payloadDvRaw &&
		s.UnpackDolbyVisionOnCpu(*convertedPayload, width, height, s.dvFallbackPixels))
	{
		const size_t yStride = static_cast<size_t>(width) * 2;
		// PRECISION-OK 119#1: byte pointer to 16-bit UNORM planar buffer (pixel_stride=2, component_size=16)
		const uint8_t* yPtr = s.dvFallbackPixels.data();
		const uint8_t* uvPtr = yPtr + yStride * static_cast<size_t>(height);
		struct pl_plane_data yData{};
		yData.type = PL_FMT_UNORM;
		yData.pixel_stride = 2;
		yData.row_stride = yStride;
		yData.width = width;
		yData.height = height;
		yData.pixels = yPtr;
		yData.component_size[0] = 16;
		yData.component_map[0] = PL_CHANNEL_Y;
		struct pl_plane_data uvData{};
		uvData.type = PL_FMT_UNORM;
		uvData.pixel_stride = 4;
		uvData.row_stride = yStride;
		uvData.width = width / 2;
		uvData.height = height;
		uvData.pixels = uvPtr;
		uvData.component_size[0] = 16;
		uvData.component_size[1] = 16;
		uvData.component_map[0] = PL_CHANNEL_CB;
		uvData.component_map[1] = PL_CHANNEL_CR;
		if (pl_upload_plane(s.d3d11->gpu, &image.planes[0], &s.textures[0], &yData) &&
			pl_upload_plane(s.d3d11->gpu, &image.planes[1], &s.textures[1], &uvData))
		{
			image.num_planes = 2;
			image.planes[0].shift_x = 0.0f;
			image.planes[0].shift_y = 0.0f;
			image.planes[0].flipped = state.invertedVertical;
			image.planes[1].shift_x = 0.0f;
			image.planes[1].shift_y = 0.0f;
			image.planes[1].flipped = state.invertedVertical;
			s.dejudderRgbLuma = nullptr;
			setIngressStatus(
				std::string("Dolby Vision RGB tunnel (12-bit 4:2:2) [CPU unpack fallback]") +
				s.dvStage.IngressSuffix(dvMeta));
			return 1;
		}
	}
	DebugLog::Log("VP-V raw/DV GPU unpack failed; aborting frame upload");
	clearUploadedPlanes();
	image.num_planes = 0;
	return -1;
}

namespace
{
	void ForgetUploadedReprOnOriginal(const void* h)
	{
		if (VpvHostAccess::ImplState* s = VpvHostStore::FindImpl(h))
			s->vpUploadedRepr = VpvUploadedRepr{};
	}
}

// VPV-GATED
void VpvHostAccess::FinishUploadedImageRepr(
	void* h,
	const VideoState& state,
	const void* convertedPayloadPtr,
	bool tunnelRgbFallback,
	pl_frame& image)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return ForgetUploadedReprOnOriginal(h);
	ImplState* s = VpvHostStore::FindImpl(h);
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	// A-1: Bill's batch restored the planes of an earlier upload (no VP-V upload attempt this draw). The record says what
	// that texture is; a match re-applies its repr exactly as the upload frame did, anything else keeps Bill's repr.
	const VpvUploadedRepr* const rec = s && !s->drawUploadAttempted && s->vpUploadedRepr.valid &&
		image.num_planes == s->vpUploadedRepr.planes && image.planes[0].texture == s->vpUploadedRepr.tex0
		? &s->vpUploadedRepr : nullptr;
	bool rangeNotApplied = false;
	const VideoFrameSampleRange preOverrideSampleRange =
		image.repr.levels == PL_COLOR_LEVELS_FULL
			? VideoFrameSampleRange::FULL
			: VideoFrameSampleRange::LIMITED;
	if (tunnelRgbFallback &&
		(state.videoFrameEncoding == VideoFrameEncoding::R210 ||
		 state.videoFrameEncoding == VideoFrameEncoding::R10b ||
		 state.videoFrameEncoding == VideoFrameEncoding::R10l))
	{
		image.repr.bits.sample_depth = 8;
		image.repr.bits.color_depth = 8;
		image.repr.bits.bit_shift = 0;
	}
	else
	{
		// "GPU-unpacked RGB" is what the kernel produced this draw (drawUploadedRgbRaw), not that the payload is raw: a raw
		// frame queued before a GPU failure is the CPU fallback's P010 or Bill's native upload, with their own repr.
		const bool rgbRawUpload = !state.dolbyVisionTunnel && s && (rec ? rec->rgbRaw :
			(s->drawUploadAttempted && s->drawUploadedRgbRaw &&
			convertedPayload && Vpv::Capture::IsRaw(*convertedPayload) &&
			GpuRgbUnpack::Supports(Vpv::Capture::RawEncodingOf(*convertedPayload))));
		const bool cpuFallbackRepr = s && (rec ? rec->cpuFallback : (s->drawUploadAttempted && s->drawRgbCpuFallback));
		if (rgbRawUpload)
		{
			// The kernel's texture carries the override in its repr (levels, depth and shift together).
			const VideoFrameEncoding enc = rec ? rec->rgbEncoding : Vpv::Capture::RawEncodingOf(*convertedPayload);
			VpvLvrHelpers::SetKernelRgbRepr(image, enc, rec ? rec->rgbRange : s->drawRgbRange);
		}
		else if (cpuFallbackRepr)
		{
			// The in-flight frame's P010 from Bill's formatter: its own levels and bits; when Bill's
			// nativeRgbUpload path had tagged repr.sys as RGB (R10b / R10l), restore the YCbCr matrix
			// matching state.colorspace for the 2-plane P010 upload.
			if (image.num_planes == 2 && image.repr.sys == PL_COLOR_SYSTEM_RGB)
			{
				switch (state.colorspace)
				{
				case ColorSpace::REC_601_525:
				case ColorSpace::REC_601_576:
				case ColorSpace::REC_601_625:
					image.repr.sys = PL_COLOR_SYSTEM_BT_601;
					break;
				case ColorSpace::BT_2020:
					image.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
					break;
				default:
					image.repr.sys = PL_COLOR_SYSTEM_BT_709;
					break;
				}
			}
			const VideoFrameFormatterOutputContract& cc = rec ? rec->cpuContract : s->drawRgbCpuContract;
			image.repr.levels = cc.sampleRange == VideoFrameSampleRange::FULL
				? PL_COLOR_LEVELS_FULL
				: PL_COLOR_LEVELS_LIMITED;
			image.repr.bits.sample_depth = 16;
			image.repr.bits.color_depth = cc.colorDepth;
			image.repr.bits.bit_shift = cc.bitShift;
		}
		// Compute AFTER cpuFallbackRepr restores image.repr.sys so R10b/R10l CPU P010 fallback is
		// never misclassified as Bill's native RGB upload when applying source_range.
		const bool nativeRgbUploaded = !state.dolbyVisionTunnel && !cpuFallbackRepr &&
			image.repr.sys == PL_COLOR_SYSTEM_RGB;
		// DirectShow file nominal range (DXVA2_NominalRange_0_255 / 16_235) applies when source_range
		// is auto; explicit user source_range overrides below still take precedence.
		if (!state.dolbyVisionTunnel && s && !s->pipelineSlots.OriginalPathway() &&
			s->vpvSettings.sourceRange == "auto" &&
			s->drawFileNominalRange != FileFrameTiming::kNominalRangeUnknown &&
			!rgbRawUpload && !cpuFallbackRepr)
		{
			if (s->drawFileNominalRange == FileFrameTiming::kNominalRangeFull)
				image.repr.levels = PL_COLOR_LEVELS_FULL;
			else if (s->drawFileNominalRange == FileFrameTiming::kNominalRangeLimited)
				image.repr.levels = PL_COLOR_LEVELS_LIMITED;
		}
		// source_range full / limited: honor the captured codes' range across all non-DV-tunnel
		// formats whose uploaded picture still carries them (P010, P210, V210, UYVY, HDYC,
		// native-RGB, and GPU-RGB-unpack). RGB converted on the CPU to 4:2:0 was converted with
		// the format's range: leave untouched and log once.
		if (!state.dolbyVisionTunnel && s && !s->pipelineSlots.OriginalPathway() &&
			s->vpvSettings.sourceRange != "auto")
		{
			const bool cpuRgb = !nativeRgbUploaded && !rgbRawUpload &&
				GpuRgbUnpack::Supports(state.videoFrameEncoding);
			if (!cpuRgb && !rgbRawUpload)
			{
				image.repr.levels = s->vpvSettings.sourceRange == "full"
					? PL_COLOR_LEVELS_FULL
					: PL_COLOR_LEVELS_LIMITED;
			}
			else if (cpuRgb)
			{
				rangeNotApplied = true;
			}
		}
	}
	// The row follows the state every frame it can change: engaged while the override is dropped, released on every other frame.
	if (s && (rangeNotApplied || s->sourceRangeRowEngaged))
	{
		s->SyncFallback(FallbackCatalog::SourceRangeOverride(
			rangeNotApplied, s->vpvSettings.sourceRange, state.videoFrameEncoding,
			s->vpvSettings.nativeRgbIngest, s->rgbGpuFailed.load(std::memory_order_acquire)));
		s->sourceRangeRowEngaged = rangeNotApplied;
	}

	if (!s || s->pipelineSlots.OriginalPathway() || !s->drawUploadAttempted)
		return;
	// Recorded at every VP-V upload attempt (overwritten each time); Bill's restore of these planes re-reads it above.
	s->vpUploadedRepr = VpvUploadedRepr{ true, image.planes[0].texture, image.num_planes, s->drawUploadedRgbRaw,
		s->drawUploadedRgbRaw && convertedPayload ? Vpv::Capture::RawEncodingOf(*convertedPayload) : VideoFrameEncoding::UNKNOWN,
		s->drawRgbRange, s->drawRgbCpuFallback, s->drawRgbCpuContract };
	if (!s->drawUploadReused && !s->drawNativeRgbUpload && !s->drawUploadedRgbRaw &&
		image.num_planes == 2)
	{
		s->vpUploadedPlanes[0] = image.planes[0];
		s->vpUploadedPlanes[1] = image.planes[1];
		s->vpUploadedSequence = s->drawSourceSequence;
		s->vpUploadedGeneration = s->currentFrameGeneration;
		s->vpUploadedRgbCpuFallback = s->drawRgbCpuFallback;
	}
	const bool interlaced = state.displayMode && state.displayMode->IsInterlaced();
	const double sourceHz = s->SourceRateHz(state);
	if (s->drawUploadedRgbRaw && convertedPayload)
	{
		s->dejudderRgbLuma = s->rgbIngestLuma;
		s->dejudderRgbBt2020 = state.colorspace == ColorSpace::BT_2020;
		s->UpdateDejudderEstimate(
			s->dejudderNextConvertedPayload, convertedPayload, convertedPayload->contract,
			s->drawWidth, s->drawHeight, 0, 0, false, state.invertedVertical,
			s->drawSourceSequence, s->drawCadenceRepeat, !s->vpvSettings.dejudderWarpRendered,
			interlaced, sourceHz, s->dejudderNextSourceSequence);
	}
	else if (s->drawNativeRgbUpload)
	{
		s->dejudderRgbLuma = nullptr;
		s->UpdateDejudderEstimate(
			nullptr, nullptr, VideoFrameFormatterOutputContract{},
			s->drawWidth, s->drawHeight, 0, 0, false, state.invertedVertical,
			s->drawSourceSequence, s->drawCadenceRepeat, true,
			interlaced, sourceHz, s->dejudderNextSourceSequence);
	}
	else
	{
		s->dejudderRgbLuma = nullptr;
		VideoFrameFormatterOutputContract contract{};
		if (convertedPayload)
		{
			contract = convertedPayload->contract;
		}
		else
		{
			contract.sampleRange = preOverrideSampleRange;
			contract.colorDepth = static_cast<uint8_t>(image.repr.bits.color_depth);
			contract.bitShift = static_cast<uint8_t>(image.repr.bits.bit_shift);
		}
		const int chromaHeight = s->lastLossless422Upload
			? s->drawHeight
			: (s->drawHeight + 1) / 2;
		s->UpdateDejudderEstimate(
			s->dejudderNextConvertedPayload, convertedPayload, contract,
			s->drawWidth, s->drawHeight, s->drawRowBytes, chromaHeight,
			s->lastLossless422Upload, state.invertedVertical,
			s->drawSourceSequence, s->drawCadenceRepeat, false,
			interlaced, sourceHz, s->dejudderNextSourceSequence);
	}
}

// VPV-GATED
bool VpvHostAccess::StageVpPhaseFrame(
	void* h,
	uint64_t sourceSequence,
	const pl_frame& image,
	bool nativeRgbUpload,
	bool lossless422Upload)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return false;
	ImplState& s = VpvHostStore::ImplOf(h);
	if (s.vpTimelineActive)
	{
		s.vpOutputPhase = s.vpPlannedDrawIndex < s.vpPlannedPhases.size()
			? s.vpPlannedPhases[s.vpPlannedDrawIndex]
			: 0.0;
		++s.vpPlannedDrawIndex;
	}
	return s.VpStageBFrame(
		sourceSequence,
		s.dejudderNextSourceSequence,
		!nativeRgbUpload && !s.drawUploadedRgbRaw,
		lossless422Upload,
		image.repr.levels == PL_COLOR_LEVELS_FULL);
}

// VPV-GATED
void VpvHostAccess::AdjustPresentSample(
	void* h,
	AlphaDxgiPresentationSample& sample,
	IDXGISwapChain* nativeSwapchain)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	if (!sample.available)
		return;
	const ImplState* s = VpvHostStore::FindImpl(h);
	if (s)
		s->AdjustSampleForDejudderExtras(sample, nativeSwapchain);
}

// VPV-GATED
void VpvHostAccess::OnEntrance(
	void* h,
	pl_frame& renderImage,
	pl_frame& target,
	const pl_frame& image,
	uint64_t sourceSequence,
	double captureRateHz,
	const VideoState& state,
	const void* convertedPayloadPtr,
	const VideoFrame& videoFrame,
	VideoConversionOverride videoConversionOverride)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	const auto& convertedPayload =
		*static_cast<const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>*>(
			convertedPayloadPtr);
	ImplState& s = VpvHostStore::ImplOf(h);
	VpvLvrHelpers::ConsumePendingVpvSettingsLocked(s);
	s.ResolveAndApplyOutputDepth(target, nullptr);

	// L2 stage A mark: everything since the dequeue (scene analysis, the raw / DV upload, the settings) is charged here.
	s.shaderCompile.Mark(s.cache, "before entrance (dequeue, upload, scene analysis)");
	s.entranceStartQpc = PerformanceCounterNow();
	s.currentFrameCounter = videoFrame.GetCounter();
	s.passTimerHook.BeginFrame();
	s.passTimerHook.CpuBegin();
	s.MaybeReloadDisplayLut();

	// Retires A3-R5 cleanly: refresh per-frame VP-V facts under renderMutex.
	s.contentIntent->Configure(
		s.vpvSettings.intentContent,
		s.vpvSettings.intentContentHoldSeconds);
	s.ConfigureIntentInterpreter();
	if (s.ownerRenderer)
	{
		RendererState* rs = VpvHostStore::FindRenderer(s.ownerRenderer);
		if (rs)
		{
			s.pulldownFilmHz = rs->m_currentFrameMeta.filmHz;
			s.fileFrameSource = rs->m_currentFrameMeta.fileFrame;
			s.pulldownCadence = rs->m_pulldownCadence.load(std::memory_order_relaxed);
			s.pulldownAcquiring = rs->m_pulldownAcquiring.load(std::memory_order_relaxed);
			s.pulldownSkipped = rs->m_pulldownSkipped.load(std::memory_order_relaxed);
		}
	}
	s.dejudderExtras.vpPlanInterlaced =
		state.displayMode && state.displayMode->IsInterlaced();
	const bool rawRgb = !state.dolbyVisionTunnel &&
		s.vpvSettings.nativeRgbIngest &&
		convertedPayload &&
		Vpv::Capture::IsRaw(*convertedPayload) &&
		GpuRgbUnpack::Supports(Vpv::Capture::RawEncodingOf(*convertedPayload));
	const bool billNativeRgb = !state.dolbyVisionTunnel &&
		videoConversionOverride == VideoConversionOverride::VIDEOCONVERSION_NONE &&
		AlphaCanUseNativeRgbUpload(state.videoFrameEncoding);
	const bool dvSdrFallback = state.dolbyVisionTunnel && convertedPayload &&
		(DolbyVisionTunnelSdrPassthrough(state.videoFrameEncoding, convertedPayload->dolby) ||
		 (s.vpvSettings.dvTunnelFixes &&
		  DolbyVisionTunnelR10SdrPassthrough(state.videoFrameEncoding, convertedPayload->dolby)));
	s.dejudderExtras.vpPlanNativeRgb = rawRgb || billNativeRgb || dvSdrFallback;

	const int width = static_cast<int>(renderImage.crop.x1 - renderImage.crop.x0);
	const int height = static_cast<int>(renderImage.crop.y1 - renderImage.crop.y0);
	const double nominalSourceRateHz = s.SourceRateHz(state);
	if (s.grainSeparationHost.Active())
	{
		s.OfferGrainSeparationFrame(
			renderImage,
			sourceSequence,
			nominalSourceRateHz > 0.0 ? nominalSourceRateHz : captureRateHz,
			videoFrame.IsSourceDiscontinuity());
	}
	RendererExtension::NotifyEntrance(
		&s,
		static_cast<int64_t>(sourceSequence),
		static_cast<int64_t>(s.dejudderNextSourceSequence),
		static_cast<int64_t>(s.lastRenderLockedGeneration),
		&renderImage,
		&target,
		width,
		height,
		false,
		captureRateHz);
	s.PlanEntrance(
		renderImage,
		target,
		image,
		sourceSequence,
		captureRateHz,
		nominalSourceRateHz,
		state);
	s.shaderCompile.Mark(s.cache, "entrance planner (analysis lane, source analysis, entrance params)");   // L2 stage A mark
}

bool VpvHostAccess::IsOriginalPathway(const void* h) noexcept
{
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(h);
	return !s || s->unattachedOriginalLock.load(std::memory_order_acquire) || s->pipelineSlots.OriginalPathway();
}

// VPV-GATED
void VpvHostAccess::AfterRender(
	void* h,
	uint64_t sourceSequence,
	uint64_t frameGeneration,
	bool rendered,
	bool retried,
	uint32_t errors)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	ImplState& s = VpvHostStore::ImplOf(h);
	LARGE_INTEGER renderQpcFreq{};
	if (s.entranceStartQpc > 0 && QueryPerformanceFrequency(&renderQpcFreq) && renderQpcFreq.QuadPart > 0)
	{
		s.lastRenderMs = static_cast<double>(PerformanceCounterNow() - s.entranceStartQpc) * 1000.0 /
			static_cast<double>(renderQpcFreq.QuadPart);
	}
	s.lastRenderLockedGeneration = frameGeneration;
	if (retried)
	{
		s.dejudderExtras.dejudderCache.Invalidate();
		s.dejudderExtras.dejudderGeometryValid = false;
		s.dejudderExtras.dejudderGeometry.numHolds = 0;
		s.dejudderExtras.dejudderNlsRetrySequence = sourceSequence;
	}
	s.ReportRenderErrors();
	s.dynamicDrive.CollectMeasurements();
	// Fix soak-shader / L2: AfterPresent always runs (even when !rendered) and is the single authoritative FrameEnd site,
	// so Frame 1's deferred FrameQuiet work is billed to Frame 1 and failed !rendered frames never double-close the window.
	RendererExtension::NotifyAfterRender(
		&s,
		static_cast<int64_t>(sourceSequence),
		static_cast<int64_t>(frameGeneration),
		static_cast<int>(errors),
		retried ? 1 : 0,
		rendered);
}

unsigned int VpvHostAccess::PlanPresentInterval(void* h)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return 1u;
	ImplState& s = VpvHostStore::ImplOf(h);
	if (VpQueueTiming::IsLowLatencyMode(s.EffectiveLatencyMode()))
	{
		// NEVER return 0u (Present(0) tears); hold prior frame on repeat slip via valid DXGI interval [1..4].
		const uint32_t repeatExtra = s.lastLowLatencyRepeatVsyncs.exchange(0u, std::memory_order_acq_rel);
		return static_cast<unsigned int>(1u + (std::min)(repeatExtra, 3u));
	}
	RendererExtension::PresentPlan plan;
	plan.presenter = &s.renderAheadPresenter;
	RendererExtension::PlanPresent(&s, plan);
	return plan.interval;
}

// VPV-GATED
void VpvHostAccess::AfterPresent(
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
	double captureRateHz)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	ImplState& s = VpvHostStore::ImplOf(h);
	// CF-C LUT: Bill's flag (set just before this seam from target.lut) is false while the VP stage applies the LUT
	// (target.lut stays empty), so Ctrl+I, ActiveProfileStatus and Config read the LUT as not attached. Add the VP stage.
	if (bool* attached = s.bill.bridge.calibrationLutAttached)
		*attached = *attached || s.calibrationHost.LutAttached(rendered, false);
	s.dejudderExtrasSpentTime = false;
	s.shaderCompile.Mark(s.cache, "post-render before after_present");   // L2 stage A gap mark

	LARGE_INTEGER qpcFreq{};
	QueryPerformanceFrequency(&qpcFreq);
	const double workMs = (qpcFreq.QuadPart > 0 && s.entranceStartQpc > 0) ?
		static_cast<double>(swapEndQpc - s.entranceStartQpc) * 1000.0 /
			static_cast<double>(qpcFreq.QuadPart) :
		0.0;

	if (rendered && submitted &&
		s.dejudderReason == DejudderPolicy::Reason::Active &&
		s.dejudderExtrasAllowed)
	{
		LibplaceboVideoRenderer* owner = s.ownerRenderer;
		std::function<bool()> nextFrameArrived = [owner, frameGeneration]() -> bool {
			if (!owner)
				return true;
			std::lock_guard<std::mutex> queueGuard(owner->m_queueMutex);
			RendererState* rs = VpvHostStore::FindRenderer(owner);
			if (rs && !owner->m_frameQueue.empty())
			{
				const auto it = rs->m_frameMeta.find(owner->m_frameQueue.front().sourceSequence);
				if (it != rs->m_frameMeta.end() && it->second.fileFrame)
				{
					return owner->m_stopRequested ||
						owner->m_frameQueue.front().generation != frameGeneration ||
						rs->FileHeadTicksUntilDueLocked() <= 0;
				}
			}
			return owner->m_stopRequested ||
				owner->m_frameQueue.size() >= owner->PrefillTargetLocked() ||
				(!owner->m_frameQueue.empty() &&
				 owner->m_frameQueue.front().generation != frameGeneration);
		};
		Vpv::Dejudder::ExtrasFrame extrasFrame;
		extrasFrame.image = &renderImage;
		extrasFrame.target = &target;
		extrasFrame.params = &frameParams;
		extrasFrame.ledMeasurementHook = s.dynamicDrive.MeasurementHookPointer();
		extrasFrame.lossless422 = s.lastLossless422Upload;
		extrasFrame.cadenceRepeat = cadenceRepeat;
		extrasFrame.frameGeneration = frameGeneration;
		extrasFrame.sourceSequence = sourceSequence;
		extrasFrame.nextSourceSequence = s.dejudderNextSourceSequence;
		extrasFrame.callbackQpc = s.dejudderArrivalQpc > 0 ?
			s.dejudderArrivalQpc : s.currentCallbackQpc;
		extrasFrame.mainCallQpc = swapEndQpc;
		extrasFrame.captureRateHz = captureRateHz;
		extrasFrame.renderMs = s.lastRenderMs;
		extrasFrame.workMs = workMs;
		extrasFrame.nextFrameArrived = &nextFrameArrived;
		extrasFrame.swapEndQpc = swapEndQpc;
		FastObjects::FastObjectTrackSet extrasFastObjects;
		if (s.fastObjectsHost.Active() && s.fastObjectsHost.TrackSetForFrame(sourceSequence, extrasFastObjects))
			extrasFrame.fastObjects = &extrasFastObjects;
		s.diagExtrasCounter = s.currentFrameCounter;
		s.diagExtrasSequence = sourceSequence;
		s.dejudderExtrasSpentTime = VpvLvrHelpers::PresentDejudderExtrasImpl(s, extrasFrame);
	}
	else
	{
		s.dejudderPredictedVsync = 0.0;
		if (rendered && submitted && s.vectorDemand.mode != VectorDemand::Mode::Off)
		{
			s.BuildSigmaDeltaVectorsWithoutExtras(
				sourceSequence,
				s.dejudderNextSourceSequence);
		}
	}
	s.shaderCompile.Mark(s.cache, "after_present extras/vectors");   // L2 stage A gap mark

	const auto kind = !(rendered && submitted) ?
		RendererExtension::AfterPresentKind::Plain :
		(s.dejudderReason == DejudderPolicy::Reason::Active && s.dejudderExtrasAllowed) ?
			RendererExtension::AfterPresentKind::AfterLastExtra :
			RendererExtension::AfterPresentKind::NoExtras;
	if (kind == RendererExtension::AfterPresentKind::NoExtras)
		s.UpdateRenderAheadBudget(captureRateHz);

	presentationTargetLeadMs = Vpv::PresentationHost::DispatchAfterPresentWithSwapchain(
		&s,
		false,
		sourceSequence,
		frameGeneration,
		kind,
		s.renderAheadPresenter,
		s.swapchain,
		s.RenderAheadActive(),
		captureRateHz > 0.0 ? captureRateHz : s.dejudderSourceHz,
		s.renderLoadDisplayRefreshHz.load(std::memory_order_acquire),
		s.presentationTelemetry.Snapshot().measuredDisplayHz,
		rendered,
		submitted,
		cadenceRepeat,
		s.dejudderExtrasSpentTime,
		swapEndQpc,
		targetTimingKnown,
		presentationTargetLeadMs,
		s.lastRenderMs,
		captureRateHz);
	s.shaderCompile.Mark(s.cache, "after_present presenter");   // L2 stage A gap mark
	const ShaderCompileCounter::FrameResult compiled = s.shaderCompile.FrameEnd(s.cache, sourceSequence, rendered);
	if (compiled.logLine)
		DebugLog::Log("%s", ShaderCompileCounter::FormatCompileLine(compiled.added, sourceSequence, compiled.stages).c_str());
	if (compiled.summaryLine)
		DebugLog::Log("Shader compile while playing: further events are counted, not logged (%llu so far)",
			static_cast<unsigned long long>(s.shaderCompile.Snapshot().renderCompiles));
}

// =========================================================================
// 9. Cross-TU Hooks Called from Vpv::Renderer (VpvRenderer.cpp)
// =========================================================================

Vpv::Ingress::CallbackGate& VpvHostAccess::IngressGate(LibplaceboVideoRenderer& r)
{
	return VpvHostStore::RendererOf(r).m_ingressGate;
}

void VpvHostAccess::SetUnattachedOriginalLock(LibplaceboVideoRenderer& r, bool locked)
{
	RendererState& rs = VpvHostStore::RendererOf(r);
	rs.m_unattachedOriginalLock.store(locked, std::memory_order_release);
	if (const std::shared_ptr<ImplState> s = rs.FindImplShared())
		s->unattachedOriginalLock.store(locked, std::memory_order_release);
}

void VpvHostAccess::BeginThreadUnattachedLock(const LibplaceboVideoRenderer& r) noexcept
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	VpvHostStore::ThreadSettings().unattachedOriginalLock =
		rs && rs->m_unattachedOriginalLock.load(std::memory_order_acquire);
}

void VpvHostAccess::BeginThreadRuleContext(LibplaceboVideoRenderer& r, VideoState* videoState) noexcept
{
	try
	{
		DisplayRuleExpression::ValueLookup lookup;
		if (videoState)
		{
			VideoStateComPtr stateRef(videoState);
			lookup = StateVariables::VideoStateLookup(stateRef);
		}
		if (RendererState* rs = VpvHostStore::FindRenderer(&r))
		{
			std::lock_guard<std::mutex> lock(rs->m_ruleContextMutex);
			if (lookup)
				rs->m_lastRuleLookup = lookup;
			else
				lookup = rs->m_lastRuleLookup;
		}
		if (lookup)
			VpvHostStore::SetLatestRuleLookup(lookup);
		VpvHostStore::ThreadSettings().activeRuleLookup = std::move(lookup);
	}
	catch (...)
	{
	}
}

void VpvHostAccess::BeginThreadRuleContext(
	LibplaceboVideoRenderer& r,
	const UnifiedProfileRuntime::Snapshot& snapshot) noexcept
{
	try
	{
		auto ownedVars = std::make_shared<StateVariables::Snapshot>(snapshot.variables);
		DisplayRuleExpression::ValueLookup lookup =
			[ownedVars](const std::string& name, std::string& value) {
				return ownedVars->Lookup(name, value);
			};
		if (RendererState* rs = VpvHostStore::FindRenderer(&r))
		{
			std::lock_guard<std::mutex> lock(rs->m_ruleContextMutex);
			rs->m_lastRuleLookup = lookup;
		}
		VpvHostStore::SetLatestRuleLookup(lookup);
		VpvHostStore::ThreadSettings().activeRuleLookup = std::move(lookup);
	}
	catch (...)
	{
	}
}

void VpvHostAccess::ClearThreadStagedSettings() noexcept
{
	auto& staging = VpvHostStore::ThreadSettings();
	staging.hasLastLoaded = false;
	staging.customShaderParams.reset();
	staging.activeRuleLookup = DisplayRuleExpression::ValueLookup();
	staging.matchedRules.clear();
	staging.unattachedOriginalLock = false;
	staging.hasPreOverrideBillSettings = false;
	staging.preOverridePresentEveryVsync = false;
	staging.preOverrideChromaUpscaler.clear();
	staging.preOverrideDithering.clear();
}

void VpvHostAccess::BeforeBuild(LibplaceboVideoRenderer& r)
{
	RendererState& rs = VpvHostStore::RendererOf(r);
	{
		VideoStateComPtr state;
		{
			std::lock_guard<std::mutex> guard(r.m_stateMutex);
			state = r.m_videoState;
		}
		DisplayRuleExpression::ValueLookup lookup = state ? StateVariables::VideoStateLookup(state) : DisplayRuleExpression::ValueLookup();
		{
			std::lock_guard<std::mutex> lock(rs.m_ruleContextMutex);
			if (lookup)
				rs.m_lastRuleLookup = lookup;
			else
				lookup = rs.m_lastRuleLookup;
		}
		if (lookup)
			VpvHostStore::SetLatestRuleLookup(lookup);
	}
	rs.m_ingressTimestampResetEpoch.fetch_add(1, std::memory_order_release);
	VpvHostStore::UnregisterUnattachedBuildConfig(rs.m_unattachedBuildConfig);
	rs.m_unattachedBuildConfig = nullptr;
	const bool locked = rs.m_unattachedOriginalLock.load(std::memory_order_acquire);
	VpvHostStore::ThreadSettings().unattachedOriginalLock = locked;
	if (locked)
	{
		std::lock_guard<std::mutex> guard(r.m_stateMutex);
		auto uniqueBuildConfig = r.m_rendererConfiguration
			? std::make_shared<ConfigFile>(*r.m_rendererConfiguration)
			: std::make_shared<ConfigFile>();
		if (!r.m_rendererConfiguration)
			uniqueBuildConfig->Load(ConfigFile::RENDERER_FILENAME);
		r.m_rendererConfiguration = uniqueBuildConfig;
		VpvHostStore::RegisterUnattachedBuildConfig(uniqueBuildConfig.get());
		rs.m_unattachedBuildConfig = uniqueBuildConfig.get();
	}
	if (rs.m_boundImpl)
	{
		if (rs.m_boundImpl == r.m_impl.get())
			VpvHostAccess::OnGpuReleased(static_cast<void*>(rs.m_boundImpl));
		else
			VpvHostStore::DestroyImpl(rs.m_boundImpl);
		rs.m_boundImpl = nullptr;
	}
	if (r.m_impl)
		VpvHostAccess::OnGpuReleased(static_cast<void*>(r.m_impl.get()));
}

void VpvHostAccess::AfterBuild(LibplaceboVideoRenderer& r)
{
	VpvHostStore::ThreadSettings().unattachedOriginalLock = false;
	RendererState& rs = VpvHostStore::RendererOf(r);
	const bool locked = rs.m_unattachedOriginalLock.load(std::memory_order_acquire);
	if (!r.m_impl)
		return;
	rs.m_boundImpl = r.m_impl.get();
	ImplState& s = VpvHostStore::ImplOf(r.m_impl.get());
	s.ownerRenderer = &r;
	s.unattachedOriginalLock.store(locked, std::memory_order_release);
	if (locked)
	{
		s.pipelineSlots.ApplyOriginalPathway();
	}
	else if (r.m_buildConfiguration)
	{
		// Pre-seed Original pathway on pipelineSlots before RenderLoop runs PrepareGpuDevice
		// so immediate post-Build calls (e.g. SetPostStallResetTelemetrySuppressedUntil) honour
		// [vpv] pipeline_original_pathway: on and fail closed on corrupt vpv.cfg.
		ConfigFile vpvCfg;
		const bool sidecarOk = Vpv::SidecarConfig::LoadEffective(*r.m_buildConfiguration, vpvCfg);
		const bool buildOriginal = !sidecarOk || OriginalPathwayForConfig(
			[&vpvCfg](const char* section, const char* key, std::string& out) {
				return vpvCfg.TryGetString(section, key, out);
			});
		if (buildOriginal)
			s.pipelineSlots.ApplyOriginalPathway();
	}
	s.diagRendererGeneration = r.m_callbackGeneration;
	s.queueProfileLowLatency.store(rs.m_lowLatencyQueue, std::memory_order_release);
	s.SyncEffectiveLowLatency();
	DiagnosticHistory::Global().RecordDecision(
		"renderer-build",
		"renderer constructed",
		static_cast<int64_t>(r.m_callbackGeneration));
	if (!locked)
		rs.m_dynamicDrive.Attach(rs.DynamicDriveContext());
}

// VPV-GATED: runs before Bill's OnVideoFrame / UpdateFrameRateAndPPM on VP-V pathway only.
// Returns a scope guard that unconditionally clears m_ingressClassifiedBeforeRate when OnVideoFrame exits.
VpvS3FrameGuard VpvHostAccess::BeforeVideoFrame(LibplaceboVideoRenderer& r, VideoFrame& videoFrame)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return VpvS3FrameGuard{};
	if (r.m_state.load(std::memory_order_acquire) != ::RendererState::RENDERSTATE_RENDERING)
		return VpvS3FrameGuard{};
	uint64_t enqueueGeneration = 0;
	{
		std::lock_guard<std::mutex> guard(r.m_queueMutex);
		if (r.m_stopRequested)
			return VpvS3FrameGuard{};
		enqueueGeneration = r.m_queueGeneration;
	}
	RendererState& rs = VpvHostStore::RendererOf(r);
	rs.IngressCountersBefore();
	rs.IngressClassifyTimestamp(videoFrame, enqueueGeneration, true);
	rs.m_ingressClassifiedBeforeRate = true;
	return VpvS3FrameGuard(&rs, &ClearIngressClassifiedFlag);
}

void VpvHostAccess::BeforeStop(LibplaceboVideoRenderer& r) noexcept
{
	try
	{
		if (RendererState* rs = VpvHostStore::FindRenderer(&r))
			rs->m_fileSlotGate.Cancel();
		VpvHostStore::WithImplLocked(r.m_impl.get(), [](ImplState& s) {
			s.rebaseWarmup.Cancel();
			s.motionWarmup.Cancel();
			s.contrastRecoveryWarmup.Cancel();
			HdrInference::SyncSceneDemand(&s, false);
		});
	}
	catch (...)
	{
	}
}

void VpvHostAccess::AfterRetire(LibplaceboVideoRenderer& r) noexcept
{
	try
	{
		RendererState* rs = VpvHostStore::FindRenderer(&r);
		if (rs && !r.m_impl && rs->m_boundImpl)
		{
			VpvHostStore::DestroyImpl(rs->m_boundImpl);
			rs->m_boundImpl = nullptr;
		}
	}
	catch (...)
	{
	}
}

void VpvHostAccess::BeforeRendererDestroying(LibplaceboVideoRenderer& r) noexcept
{
	try
	{
		BeforeStop(r);
		if (r.m_stopWorker.joinable())
			r.m_stopWorker.join();
		{
			std::lock_guard<std::mutex> guard(r.m_queueMutex);
			r.m_stopRequested = true;
		}
		r.m_queueChanged.notify_all();
		if (r.m_renderThread.joinable())
			r.m_renderThread.join();
		if (r.m_conversionThread.joinable())
			r.m_conversionThread.join();

		RendererState* rs = VpvHostStore::FindRenderer(&r);
		if (rs)
		{
			VpvHostStore::UnregisterUnattachedBuildConfig(rs->m_unattachedBuildConfig);
			rs->m_unattachedBuildConfig = nullptr;
			rs->m_dynamicDrive.ParkForHoldover(rs->DynamicDriveContext());
			if (rs->m_boundImpl)
			{
				if (rs->m_boundImpl == r.m_impl.get())
				{
					// Derived ~Vpv::Renderer runs BEFORE base ~LibplaceboVideoRenderer::RetireOutput():
					// release all VP-V GPU resources and fire GpuReleased while m_impl and d3d11->gpu are
					// still live (render/conversion threads already joined above), so SkeletonModule never
					// retains a stale pl_gpu pointer across ImplState address reuse and ComputeOnce logs
					// its shutdown summary cleanly. Base RetireOutput()'s OnGpuReleased is then an idempotent no-op.
					if (ImplState* bound = VpvHostStore::FindImpl(static_cast<void*>(rs->m_boundImpl)))
						ClearSceneSeamDemand(bound->vpv.sourceAnalysis, bound);
					VpvHostAccess::OnGpuReleased(static_cast<void*>(rs->m_boundImpl));
				}
				else
				{
					VpvHostStore::DestroyImpl(rs->m_boundImpl);
				}
				rs->m_boundImpl = nullptr;
			}
		}
		if (r.m_impl)
			VpvHostAccess::OnGpuReleased(static_cast<void*>(r.m_impl.get()));
		VpvHostStore::DestroyRenderer(&r);
	}
	catch (...)
	{
	}
}

// VPV-GATED
void VpvHostAccess::BeforeReset(LibplaceboVideoRenderer& r)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState& rs = VpvHostStore::RendererOf(r);
	rs.m_ingressTimestampResetEpoch.fetch_add(1, std::memory_order_release);
	rs.ClearPendingHdr10Plus();
	rs.m_pendingLowLatencyDrop.store(false, std::memory_order_release);
	if (const std::shared_ptr<ImplState> s = rs.FindImplShared())
	{
		RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Reset, s.get());
		s->motionLastStateReset.store(true, std::memory_order_release);
		s->lowLatencyDiscontinuityPending.store(true, std::memory_order_release);
		s->lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
		{
			std::lock_guard<std::mutex> guard(s->llPaceMutex);
			s->llPaceAnchor = ImplState::LowLatencyPaceAnchor{};
		}
		s->hdr10PlusResetPending.store(true, std::memory_order_release);
		s->grainSeparationHost.ForgetHistory(s.get());
		s->vpv.sourceAnalysis.sourceMonitor.PostDiscontinuity("resync or source change");   // SR-6: Reset runs off the render thread
	}
	rs.m_pulldownResetRequested.store(true, std::memory_order_release);
}

// VPV-GATED
void VpvHostAccess::BeforeResetLiveQueue(LibplaceboVideoRenderer& r)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway)
		return;
	RendererState& rs = VpvHostStore::RendererOf(r);
	rs.m_ingressTimestampResetEpoch.fetch_add(1, std::memory_order_release);
	rs.ClearPendingHdr10Plus();
	rs.m_pendingLowLatencyDrop.store(false, std::memory_order_release);
	if (const std::shared_ptr<ImplState> s = rs.FindImplShared())
	{
		RendererExtension::NotifyQueue(RendererExtension::QueueEvent::LiveQueueReset, s.get());
		s->lowLatencyDiscontinuityPending.store(true, std::memory_order_release);
		s->lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
		{
			std::lock_guard<std::mutex> guard(s->llPaceMutex);
			s->llPaceAnchor = ImplState::LowLatencyPaceAnchor{};
		}
		s->hdr10PlusResetPending.store(true, std::memory_order_release);
		s->grainSeparationHost.ForgetHistory(s.get());
		s->vpv.sourceAnalysis.sourceMonitor.PostDiscontinuity(
			"live queue reset (seek or skip)");   // SR-6: ResetLiveQueue runs off the render thread
	}
	rs.m_pulldownResetRequested.store(true, std::memory_order_release);
}

void VpvHostAccess::BeforeDisplayChange(LibplaceboVideoRenderer& r)
{
	if (const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get()))
	{
		s->InvalidateOutputDepthCache();
		s->lowLatencyDiscontinuityPending.store(true, std::memory_order_release);
		s->lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
		{
			std::lock_guard<std::mutex> guard(s->llPaceMutex);
			s->llPaceAnchor = ImplState::LowLatencyPaceAnchor{};
		}
		RendererExtension::NotifyLifecycle(RendererExtension::Lifecycle::DisplayChange, s.get());
	}
}

bool VpvHostAccess::IsRebaseWarmupPending(const LibplaceboVideoRenderer& r)
{
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	return s && (s->rebaseWarmup.Pending() || s->motionWarmup.Pending() || s->contrastRecoveryWarmup.Pending());
}

bool VpvHostAccess::SetActivityToastOverlay(
	LibplaceboVideoRenderer& r,
	const uint32_t* bgraPixels,
	int width,
	int height,
	int strideBytes,
	int corner)
{
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	return s && Vpv::Diagnostics::ActivityToastGpu::SetOverlay(s.get(), bgraPixels, width, height, strideBytes, corner);
}

bool VpvHostAccess::GetActivityToastSnapshot(
	const LibplaceboVideoRenderer& r,
	VpvActivityToast::LiveActivitySnapshot& snapshot)
{
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	return s && Vpv::Diagnostics::ActivityToastGpu::GetSnapshot(s.get(), snapshot);
}

void VpvHostAccess::SyncHdrVetoSceneDemand(LibplaceboVideoRenderer& r, bool running)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	const bool rsOriginal = !rs || rs->m_unattachedOriginalLock.load(std::memory_order_acquire);
	VpvHostStore::WithImplLocked(r.m_impl.get(), [running, rsOriginal](ImplState& s) {
		const bool active = running && !rsOriginal &&
			!s.unattachedOriginalLock.load(std::memory_order_acquire) &&
			!s.pipelineSlots.OriginalPathway();
		HdrInference::SyncSceneDemand(&s, active);
	});
}

bool VpvHostAccess::ResolveHdrVetoCaptureSequence(
	const LibplaceboVideoRenderer& r,
	uint64_t captureCounter,
	int64_t timestampTicks,
	uint64_t& sourceSeqOut)
{
	sourceSeqOut = 0;
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs || rs->m_unattachedOriginalLock.load(std::memory_order_acquire))
		return false;
	bool ok = false;
	VpvHostStore::WithImplLocked(r.m_impl.get(), [&](ImplState& s) {
		if (s.unattachedOriginalLock.load(std::memory_order_acquire) || s.pipelineSlots.OriginalPathway())
			return;
		ok = VpSkeleton::SceneRecordReader::ResolveCaptureSequenceForOwner(
			&s, captureCounter, timestampTicks, sourceSeqOut);
	});
	return ok;
}

bool VpvHostAccess::PeekHdrVetoSceneCut(
	const LibplaceboVideoRenderer& r,
	uint64_t sequence,
	bool& cutOut)
{
	cutOut = false;
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs || rs->m_unattachedOriginalLock.load(std::memory_order_acquire))
		return false;
	bool ok = false;
	VpvHostStore::WithImplLocked(r.m_impl.get(), [&](ImplState& s) {
		if (s.unattachedOriginalLock.load(std::memory_order_acquire) || s.pipelineSlots.OriginalPathway())
			return;
		ok = VpSkeleton::SceneRecordReader::CutOfForOwner(&s, sequence, cutOut);
	});
	return ok;
}

uint64_t VpvHostAccess::LatestSealedHdrVetoSceneSequence(
	const LibplaceboVideoRenderer& r,
	uint64_t* storeDepthOut)
{
	if (storeDepthOut)
		*storeDepthOut = 0;
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs || rs->m_unattachedOriginalLock.load(std::memory_order_acquire))
		return 0;
	uint64_t latest = 0;
	VpvHostStore::WithImplLocked(r.m_impl.get(), [&](ImplState& s) {
		if (s.unattachedOriginalLock.load(std::memory_order_acquire) || s.pipelineSlots.OriginalPathway())
			return;
		latest = VpSkeleton::SceneRecordReader::LatestSealedSceneSequenceForOwner(&s, storeDepthOut);
	});
	return latest;
}

namespace
{
	// The renderer pathway predicate over an explicit Impl key (the renderer's own m_impl in production).
	bool RendererOriginalPathwayOver(const LibplaceboVideoRenderer& r, const void* implKey) noexcept
	{
		const VpvHostAccess::RendererState* rs = VpvHostStore::FindRenderer(&r);
		// CORE-9: only Vpv::Renderer owns a RendererState (created eagerly in its constructor). A plain LibplaceboVideoRenderer has
		// none and runs Bill's Original pathway, so every gated hook returns before it could create one by address.
		if (!rs)
			return true;
		if (rs->m_unattachedOriginalLock.load(std::memory_order_acquire))
			return true;
		const std::shared_ptr<VpvHostAccess::ImplState> s = VpvHostStore::FindImplShared(implKey);
		return !s || s->unattachedOriginalLock.load(std::memory_order_acquire) || s->pipelineSlots.OriginalPathway();
	}
}

bool VpvHostAccess::IsRendererOriginalPathway(const LibplaceboVideoRenderer& r) noexcept
{
	return RendererOriginalPathwayOver(r, r.m_impl.get());
}

bool VpvHostAccess::IsRendererOriginalPathwayForTest(const LibplaceboVideoRenderer& r, const void* implKey) noexcept
{
	return RendererOriginalPathwayOver(r, implKey);
}

bool VpvHostAccess::OnVideoStateCheckRebuild(LibplaceboVideoRenderer& r)
{
	auto& staging = VpvHostStore::ThreadSettings();
	const bool haveLoaded = staging.hasLastLoaded;
	const RendererSettingsExtension candidate = staging.lastLoaded;
	const auto stagedCustomParams = staging.customShaderParams;
	staging.hasLastLoaded = false;
	staging.customShaderParams.reset();
	if (!haveLoaded)
		return true;
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs || rs->m_unattachedOriginalLock.load(std::memory_order_acquire))
		return true;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	if (!s || s->unattachedOriginalLock.load(std::memory_order_acquire))
		return true;
	if (s->pipelineSlots.OriginalPathway())
	{
		// Transitioning from Original -> VP-V requires a rebuild; staying on Original does not.
		return candidate.pipelineOriginalPathway;
	}
	RendererSettingsExtension published;
	{
		std::lock_guard<std::mutex> lock(s->publishedVpvMutex);
		if (!s->publishedVpvAvailable)
		{
			std::atomic_store(&s->customShaderParams, stagedCustomParams);
			return true;
		}
		published = s->publishedVpvSettings;
	}
	RendererSettingsExtension currentTransport = published;
	RendererSettingsHooks::CopyLive(currentTransport, candidate);
	if (RendererSettingsHooks::Fingerprint(currentTransport, false) !=
		RendererSettingsHooks::Fingerprint(candidate, false))
	{
		return false;
	}
	std::atomic_store(&s->customShaderParams, stagedCustomParams);
	if (RendererSettingsHooks::Fingerprint(published, true) !=
		RendererSettingsHooks::Fingerprint(candidate, true))
	{
		std::lock_guard<std::mutex> lock(s->pendingVpvMutex);
		s->pendingVpvSettings = candidate;
		s->hasPendingVpvSettings = true;
	}
	return true;
}

void VpvHostAccess::AppendActiveCustomShaders(
	const LibplaceboVideoRenderer& r,
	std::vector<CString>& shaders)
{
	if (IsRendererOriginalPathway(r))
		return;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	if (!s)
		return;
	std::lock_guard<std::mutex> guard(s->shaderStatusMutex);
	for (const std::string& custom : s->activeCustomShaders)
		shaders.push_back(CString(custom.c_str()));
}

void VpvHostAccess::AppendPresentationTimingStatus(
	const LibplaceboVideoRenderer& r,
	CString& status)
{
	if (IsRendererOriginalPathway(r))
		return;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	if (!s)
		return;
	const double estimatedLeadMs =
		s->renderAheadPresenter.estimatedLeadMs.load(std::memory_order_relaxed);
	if (estimatedLeadMs > 0.0)
	{
		CStringA estimate;
		estimate.Format("; render-ahead lead %.1f ms (estimated, open loop)", estimatedLeadMs);
		status += CString(estimate);
	}
}

void VpvHostAccess::OnQueueFramePolicyUpdated(LibplaceboVideoRenderer& r)
{
	if (const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get()))
	{
		s->earlyUploadQueueTarget.store(
			r.m_frameQueueDesiredDepth,
			std::memory_order_release);
	}
}

void VpvHostAccess::OnFrameQueueMaxSizeUpdated(LibplaceboVideoRenderer& r)
{
	if (RendererState* rs = VpvHostStore::FindRenderer(&r))
		rs->m_fileSlotGate.Notify();
}

void VpvHostAccess::OnApplyApplicationState(
	LibplaceboVideoRenderer& r,
	const UnifiedProfileRuntime::Snapshot& snapshot,
	bool accepted,
	bool& rendererRestartRequired,
	bool& /*liveResetRequired*/)
{
	auto& staging = VpvHostStore::ThreadSettings();
	const bool hadStaging = staging.hasLastLoaded;
	const RendererSettingsExtension stagedSettings = staging.lastLoaded;
	const auto stagedCustomParams = staging.customShaderParams;
	staging.hasLastLoaded = false;
	staging.customShaderParams.reset();
	if (!accepted)
		return;
	RendererState& rs = VpvHostStore::RendererOf(r);

	const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
	ImplState* const s = sHold.get();
	const bool implReady = s != nullptr && r.m_implInitialized.load(std::memory_order_acquire);
	bool hasVideoState = false;
	std::shared_ptr<const ConfigFile> candidateConfig;
	{
		std::lock_guard<std::mutex> guard(r.m_stateMutex);
		hasVideoState = r.m_videoState != nullptr;
		candidateConfig = r.m_rendererConfiguration;
	}

	const bool unattachedLocked = rs.m_unattachedOriginalLock.load(std::memory_order_acquire);
	const std::shared_ptr<const ConfigFile> sourceHostConfig =
		snapshot.configuration ? snapshot.configuration : candidateConfig;
	std::shared_ptr<const ConfigFile> effectiveSourceConfig;
	bool sourceSidecarFailed = false;
	std::string sourceSidecarErr;
	std::shared_ptr<const ConfigFile> effectiveCandidateConfig;
	bool candidateSidecarFailed = false;
	if (!unattachedLocked)
	{
		if (sourceHostConfig)
		{
			auto vpvCfg = std::make_shared<ConfigFile>();
			bool usedLegacy = false;
			if (Vpv::SidecarConfig::LoadEffective(*sourceHostConfig, *vpvCfg, &usedLegacy, &sourceSidecarErr))
			{
				effectiveSourceConfig = std::move(vpvCfg);
			}
			else
			{
				sourceSidecarFailed = true;
				// VPV-FALLBACK vpv-sidecar-load: existing vpv.cfg load/parse error fails closed (no VideoProcessor.cfg fallback)
				DebugLog::Log("vpv.cfg: OnApplyApplicationState rejected sidecar config (fail-closed): %s",
					sourceSidecarErr.empty() ? "failed to load vpv.cfg" : sourceSidecarErr.c_str());
			}
		}
		if (candidateConfig)
		{
			if (candidateConfig.get() == sourceHostConfig.get())
			{
				effectiveCandidateConfig = effectiveSourceConfig;
				candidateSidecarFailed = sourceSidecarFailed;
			}
			else
			{
				auto vpvCfg = std::make_shared<ConfigFile>();
				bool usedLegacy = false;
				std::string err;
				if (Vpv::SidecarConfig::LoadEffective(*candidateConfig, *vpvCfg, &usedLegacy, &err))
				{
					effectiveCandidateConfig = std::move(vpvCfg);
				}
				else
				{
					candidateSidecarFailed = true;
					// VPV-FALLBACK vpv-sidecar-load: existing vpv.cfg load/parse error fails closed (no VideoProcessor.cfg fallback)
					DebugLog::Log("vpv.cfg: OnApplyApplicationState rejected candidate sidecar config (fail-closed): %s",
						err.empty() ? "failed to load vpv.cfg" : err.c_str());
				}
			}
		}
	}

	Vpv::ProfileRules::RuleVariables activeRuleVars = Vpv::ProfileRules::ActiveRuleVariables();
	{
		std::lock_guard<std::mutex> lock(rs.m_ruleContextMutex);
		if (!rs.m_ruleVariables.source.empty()) activeRuleVars.source = rs.m_ruleVariables.source;
		if (!rs.m_ruleVariables.ambient.empty()) activeRuleVars.ambient = rs.m_ruleVariables.ambient;
		if (!rs.m_ruleVariables.content.empty()) activeRuleVars.content = rs.m_ruleVariables.content;
		if (rs.m_ruleVariables.hasHdrInferred)
		{
			activeRuleVars.hasHdrInferred = true;
			activeRuleVars.hdrInferred = rs.m_ruleVariables.hdrInferred;
		}
		if (!rs.m_ruleVariables.renderer.empty()) activeRuleVars.renderer = rs.m_ruleVariables.renderer;
		if (rs.m_ruleVariables.actualRefreshHz > 0.0) activeRuleVars.actualRefreshHz = rs.m_ruleVariables.actualRefreshHz;
	}
	const DisplayRuleExpression::ValueLookup effectiveRuleLookup =
		Vpv::ProfileRules::WrapLookup(snapshot.variables.ExpressionLookup(), activeRuleVars);

	RendererSettingsExtension candidateVpv{};
	bool hasExplicitPathway = false;
	if (unattachedLocked)
	{
		candidateVpv = RendererSettingsExtension{};
		candidateVpv.pipelineOriginalPathway = true;
		hasExplicitPathway = true;
	}
	else if (hasVideoState && hadStaging)
	{
		candidateVpv = stagedSettings;
		hasExplicitPathway = !sourceSidecarFailed;
	}
	else if (effectiveSourceConfig)
	{
		RendererSettingsHooks::ReadBase(*effectiveSourceConfig, candidateVpv);
		if (!candidateVpv.pipelineOriginalPathway)
		{
			std::vector<Vpv::ProfileRules::MatchedSection> sidecarMatched;
			if (Vpv::ProfileRules::SelectSidecarRendererSections(
					*effectiveSourceConfig, effectiveRuleLookup, sidecarMatched))
			{
				for (const auto& m : sidecarMatched)
				{
					RendererSettingsHooks::ReadProfile(
						*effectiveSourceConfig, m.section, m.name, m.contentGated, candidateVpv);
				}
			}
		}
		RendererExtension::SettingsLoadContext c;
		c.phase = RendererExtension::SettingsPhase::ReadGlobal;
		c.config = effectiveSourceConfig.get();
		c.settings = &candidateVpv;
		RendererExtension::SettingsLoad(c);
		RendererExtension::SettingsOverrides overrides;
		c.phase = RendererExtension::SettingsPhase::PostLoad;
		c.flag = false;
		c.other = nullptr;
		c.result = &overrides;
		RendererExtension::SettingsLoad(c);
		hasExplicitPathway = true;
	}
	else if (sourceSidecarFailed && !sourceSidecarErr.empty())
	{
		candidateVpv.pipelineSettingsProblems += sourceSidecarErr + "; ";
	}

	if (s && implReady && hasVideoState && hadStaging)
	{
		RendererSettingsExtension published;
		bool havePublished = false;
		{
			std::lock_guard<std::mutex> lock(s->publishedVpvMutex);
			havePublished = s->publishedVpvAvailable;
			if (havePublished)
				published = s->publishedVpvSettings;
		}
		if (havePublished)
		{
			RendererSettingsExtension currentTransport = published;
			RendererSettingsHooks::CopyLive(currentTransport, candidateVpv);
			const bool vpvRestart =
				RendererSettingsHooks::Fingerprint(currentTransport, false) !=
				RendererSettingsHooks::Fingerprint(candidateVpv, false);
			if (vpvRestart)
			{
				rendererRestartRequired = true;
			}
			else if (RendererSettingsHooks::Fingerprint(published, true) !=
				RendererSettingsHooks::Fingerprint(candidateVpv, true))
			{
				std::lock_guard<std::mutex> lock(s->pendingVpvMutex);
				s->pendingVpvSettings = candidateVpv;
				s->hasPendingVpvSettings = true;
			}
		}
	}

	if (s && !unattachedLocked && !rendererRestartRequired)
	{
		if (hadStaging)
		{
			std::atomic_store(&s->customShaderParams, stagedCustomParams);
		}
		else if (sourceHostConfig)
		{
			auto customParams = std::make_shared<Vpv::TargetShaderPolicy::CustomShaderParamTable>();
			if (effectiveSourceConfig && effectiveSourceConfig.get() != sourceHostConfig.get())
				Vpv::TargetShaderPolicy::CollectCustomShaderParametersWithSidecar(*sourceHostConfig, *effectiveSourceConfig, *customParams);
			else
				Vpv::TargetShaderPolicy::CollectCustomShaderParameters(*sourceHostConfig, *customParams);
			std::atomic_store(&s->customShaderParams,
				std::shared_ptr<const Vpv::TargetShaderPolicy::CustomShaderParamTable>(std::move(customParams)));
		}
	}

	// Defer Dynamic Drive and lowLatencyQueue side effects whenever a live renderer requires a
	// restart (D6 #1): mutating them while the running Impl stays on published settings causes
	// live restart-key split-brain (the rebuilt renderer applies them cleanly once restarted).
	if (!(rendererRestartRequired && implReady))
	{
		// Retires A3-R4 cleanly: Dynamic Drive learns every accepted snapshot (including Original
		// to close the port, and build-in-progress / no-renderer cases). Pass effective sidecar
		// vpv.cfg (never stale VideoProcessor.cfg once vpv.cfg exists; fail-closed on sidecar error).
		std::string sourceKind;
		if (snapshot.configuration && !snapshot.LookupVariable("source", sourceKind))
			sourceKind.clear();
		if (sourceKind.empty())
			sourceKind = activeRuleVars.source;
		const bool projectorRuns = !unattachedLocked && !sourceSidecarFailed && (!hasExplicitPathway ||
			OutputSegments::BuildPipelineSlotsPlan(candidateVpv).next.Runs(
				PipelineSlots::Id::DriveProjectorControl));
		const std::shared_ptr<const ConfigFile> effectiveDriveSnapshot =
			(!unattachedLocked && snapshot.configuration)
				? (sourceSidecarFailed ? snapshot.configuration : effectiveSourceConfig)
				: std::shared_ptr<const ConfigFile>();
		const ConfigFile* effectiveDriveCandidate =
			unattachedLocked
				? nullptr
				: (candidateConfig
					? (candidateSidecarFailed ? candidateConfig.get() : effectiveCandidateConfig.get())
					: (sourceSidecarFailed ? sourceHostConfig.get() : effectiveSourceConfig.get()));
		rs.m_dynamicDrive.ApplyAcceptedSnapshot(
			&r,
			effectiveDriveCandidate,
			hasExplicitPathway,
			candidateVpv.pipelineOriginalPathway,
			effectiveDriveSnapshot,
			sourceKind,
			rs.DynamicDriveContext(),
			rendererRestartRequired,
			implReady,
			projectorRuns);

		rs.m_lowLatencyQueue = !unattachedLocked &&
			!sourceSidecarFailed &&
			!candidateVpv.pipelineOriginalPathway &&
			Vpv::ProfileQueueAdvice::ForSnapshot(snapshot, &activeRuleVars).queue.lowLatencyPath;
		if (s)
		{
			s->queueProfileLowLatency.store(rs.m_lowLatencyQueue, std::memory_order_release);
			s->SyncEffectiveLowLatency();
		}
	}
}

// =========================================================================
// 10. Static LVR Hook Registration & Test Settings-Dump Helpers
// =========================================================================

void VpvHostAccess::RegisterLvrStaticHooks(const Vpv::LvrStaticHooks& hooks) noexcept
{
	VpvHostBridgeStore::LvrHooks() = hooks;
}

bool VpvHostAccess::BeginTestSettingsLoad() noexcept
{
	auto& staging = VpvHostStore::ThreadSettings();
	const bool previous = staging.allowSettingsLoadInTest;
	staging.allowSettingsLoadInTest = true;
	return previous;
}

void VpvHostAccess::EndTestSettingsLoad(bool previous) noexcept
{
	auto& staging = VpvHostStore::ThreadSettings();
	staging.allowSettingsLoadInTest = previous;
	staging.hasLastLoaded = false;
	staging.customShaderParams.reset();
	staging.hasPreOverrideBillSettings = false;
}

std::string VpvHostAccess::GetStagedVpvFingerprint(bool includeLive)
{
	const auto& staging = VpvHostStore::ThreadSettings();
	return RendererSettingsHooks::Fingerprint(staging.lastLoaded, includeLive);
}

void VpvHostAccess::AppendStagedVpvSettingsDump(std::ostream& o)
{
	VpvDumpExtensionSettings(VpvHostStore::ThreadSettings().lastLoaded, o);
}

std::string VpvHostAccess::DescribeStagedVpvSettings(
	const std::string& motionFingerprint,
	const std::string& rule)
{
	const RendererSettingsExtension& ext = VpvHostStore::ThreadSettings().lastLoaded;
	const Dejudder::Settings m =
		MatcherSettingsFromProfile::MatcherSettings(ext, Dejudder::Settings());
	return VpvRendererSettings::Describe(ext, motionFingerprint, m, rule);
}

// =========================================================================
// 11. Refactored RendererState .inl Imports
// =========================================================================

// RendererState member bodies (refactored off Bill's LibplaceboVideoRenderer)
#include <VP-V/modules/input/queue_timing/IngressPolicy.inl>
#include <VP-V/modules/input/queue_timing/TimedFileFrames.inl>
#include <VP-V/modules/input/queue_timing/QueueDelayHold.inl>
#include <VP-V/modules/input/queue_timing/QueueTarget.inl>
#include <VP-V/modules/control/diagnostics/StatusMethods.inl>
