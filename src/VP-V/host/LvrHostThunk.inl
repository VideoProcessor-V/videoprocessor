// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Lightweight bottom-of-TU thunk included ONCE at the bottom of
// src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp (COR-01).
// Includes ONLY VpvHostBridge.h (zero heavy VP-V module headers). All heavy
// VP-V state and .inl bodies compile inside src/VP-V/host/VpvHostImpl.cpp.

#include <VP-V/host/VpvHostBridge.h>
#include <VP-V/host/VpvAnalyzeScene.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>

#include <locale>
#include <ostream>
#include <sstream>
#include <string>
#include <type_traits>

double ExtractDisplayConfigRefreshHz(
	const DISPLAYCONFIG_PATH_INFO&,
	const DISPLAYCONFIG_MODE_INFO*,
	UINT32);

namespace
{
	inline bool OriginalPathwayOf(const LibplaceboVideoRenderer& r) noexcept
	{
		return VpvHostAccess::IsRendererOriginalPathway(r);
	}

	double MonitorDisplayConfigHzFromLvr(HWND window)
	{
		const std::wstring device = DisplayDeviceNameForWindow(window);
		if (device.empty())
			return 0.0;
		std::vector<DISPLAYCONFIG_PATH_INFO> paths;
		std::vector<DISPLAYCONFIG_MODE_INFO> modes;
		UINT32 pathCount = 0;
		UINT32 modeCount = 0;
		size_t match = 0;
		if (!QueryDisplayPath(device, paths, modes, pathCount, modeCount, match) ||
			match >= pathCount)
		{
			return 0.0;
		}
		return ExtractDisplayConfigRefreshHz(paths[match], modes.data(), modeCount);
	}

	struct VpvTestSettingsLoadScope
	{
		bool previous = VpvHostAccess::BeginTestSettingsLoad();
		VpvTestSettingsLoadScope() noexcept = default;
		~VpvTestSettingsLoadScope() noexcept { VpvHostAccess::EndTestSettingsLoad(previous); }
		VpvTestSettingsLoadScope(const VpvTestSettingsLoadScope&) = delete;
		VpvTestSettingsLoadScope& operator=(const VpvTestSettingsLoadScope&) = delete;
	};

	template <class Fn>
	bool WithLoadedTestSettings(const char* configPath, ConfigFile::ReadPolicy policy, Fn&& fn)
	{
		if (!configPath)
			return false;
		const Vpv::SidecarConfig::ScopedActiveHostConfigPath activeHostScope(configPath);
		ConfigFile config;
		if (!config.Load(configPath, policy))
			return false;
		const VpvTestSettingsLoadScope allowLoad;
		VideoState state;
		std::string rule;
		fn(LoadRendererSettings(config, state, rule), rule);
		return true;
	}

	inline void PutBillPlain(std::ostream& o, bool v) { o << (v ? 1 : 0); }
	template <class T> inline void PutBillPlain(std::ostream& o, const T& v) { o << v; }
	template <class T> inline void PutBillValue(std::ostream& o, const T& v, std::true_type) { o << static_cast<long long>(v); }
	template <class T> inline void PutBillValue(std::ostream& o, const T& v, std::false_type) { PutBillPlain(o, v); }
	template <class T> inline void PutBill(std::ostream& o, const char* name, const T& v)
	{
		o << name << '=';
		PutBillValue(o, v, std::is_enum<T>());
		o << '\n';
	}

	// Byte-identical to Bill's half of VpvSettingsDump.h (lines 36-160).
	inline void DumpBillRendererSettings(const RendererSettings& s, std::ostream& o)
	{
		PutBill(o, "sdrTargetNits", s.sdrTargetNits);
		PutBill(o, "sdrBlackNits", s.sdrBlackNits);
		PutBill(o, "profileUpdateMode", s.profileUpdateMode);
		PutBill(o, "switchRefreshRate", s.switchRefreshRate);
		PutBill(o, "presentEveryVsync", s.presentEveryVsync);
		PutBill(o, "presentationQueueDepth", s.presentationQueueDepth);
		PutBill(o, "refreshRateSwitchMode", s.refreshRateSwitchMode);
		PutBill(o, "outputDisplayAdvanced", s.outputDisplayAdvanced);
		PutBill(o, "restorePreviousDisplayMode", s.restorePreviousDisplayMode);
		o << "allowedDisplayModes=";
		for (const DisplayOutputMode& m : s.allowedDisplayModes)
			o << m.width << 'x' << m.height << 'p' << m.refreshRate.numerator << '/' << m.refreshRate.denominator << ',';
		o << "\n";
		PutBill(o, "outputDisplayProfile", s.outputDisplayProfile);
		PutBill(o, "outputDisplayMonitor", s.outputDisplayMonitor);
		PutBill(o, "scaleOsd", s.scaleOsd);
		PutBill(o, "statsOsdSizePercent", s.statsOsdSizePercent);
		PutBill(o, "quality", s.quality);
		PutBill(o, "toneMapping", s.toneMapping);
		PutBill(o, "gamutMapping", s.gamutMapping);
		PutBill(o, "peakDetection", s.peakDetection);
		o << "toneTuning=" << ToneMappingTuning::Fingerprint(s.toneTuning) << "\n";
		PutBill(o, "dynamicTarget", s.dynamicTarget);
		PutBill(o, "customToneMapping", s.customToneMapping);
		PutBill(o, "hasContrastRecovery", s.hasContrastRecovery);
		PutBill(o, "contrastRecovery", s.contrastRecovery);
		PutBill(o, "upscaler", s.upscaler);
		PutBill(o, "chromaUpscaler", s.chromaUpscaler);
		PutBill(o, "downscaler", s.downscaler);
		o << "motion=" << s.motion.Fingerprint() << "\n";
		PutBill(o, "debandStrength", s.debandStrength);
		PutBill(o, "deband", s.deband);
		PutBill(o, "sigmoid", s.sigmoid);
		PutBill(o, "dithering", s.dithering);
		PutBill(o, "displayBitDepth", s.displayBitDepth);
		PutBill(o, "outputPresentation", s.outputPresentation);
		PutBill(o, "outputRange", s.outputRange);
		PutBill(o, "outputTransportGamma", s.outputTransportGamma);
		PutBill(o, "outputGamma", s.outputGamma);
		PutBill(o, "calibrationLutInputGamma", s.calibrationLutInputGamma);
		PutBill(o, "calibrationLutInputTransfer", s.calibrationLutInputTransfer);
		PutBill(o, "hdrToneMapTargetGamma", s.hdrToneMapTargetGamma);
		PutBill(o, "sdrLutInputGamma", s.sdrLutInputGamma);
		PutBill(o, "configurationIdentity", s.configurationIdentity);
		PutBill(o, "placementConfigurationContract", s.placementConfigurationContract);
		PutBill(o, "configurationPath", s.configurationPath);
		PutBill(o, "sdrTargetPrimaries", s.sdrTargetPrimaries);
		PutBill(o, "reportBt2020ToDisplay", s.reportBt2020ToDisplay);
		PutBill(o, "assumeP3Mastering", s.assumeP3Mastering);
		PutBill(o, "sdrInputTransfer", s.sdrInputTransfer);
		PutBill(o, "sdrAdjustGamma", s.sdrAdjustGamma);
		PutBill(o, "outputDiagnostics", s.outputDiagnostics);
		PutBill(o, "diagnosticDisableShaderCache", s.diagnosticDisableShaderCache);
		PutBill(o, "subtitleBoxTest", s.subtitleBoxTest);
		PutBill(o, "subtitleCutPasteTest", s.subtitleCutPasteTest);
		o << "subtitleBoxPadding=" << s.subtitleBoxPadding.sides << ',' << s.subtitleBoxPadding.top << ',' << s.subtitleBoxPadding.bottom << "\n";
		o << "subtitlePaddingPolicy=" << s.subtitlePaddingPolicy.glyphRelative << ',' << s.subtitlePaddingPolicy.sidesPercent << ','
			<< s.subtitlePaddingPolicy.topPercent <<
			',' << s.subtitlePaddingPolicy.bottomPercent << ',' << s.subtitlePaddingPolicy.minimumHeadroomPixels << "\n";
		PutBill(o, "subtitleMoveInset", s.subtitleMoveInset);
		PutBill(o, "subtitleTextReductionPercent", s.subtitleTextReductionPercent);
		PutBill(o, "subtitleRoundedCorners", s.subtitleRoundedCorners);
		PutBill(o, "subtitleFloatBackground", s.subtitleFloatBackground);
		o << "subtitleBackgroundGuard=" << s.subtitleBackgroundGuard.enabled << "\n";
		PutBill(o, "subtitleTemporalFill", s.subtitleTemporalFill);
		PutBill(o, "subtitleSpatialFill", s.subtitleSpatialFill);
		PutBill(o, "subtitleMode", s.subtitleMode);
		o << "subtitleProfileSettings=";
		for (const auto& kv : s.subtitleProfileSettings) o << kv.first << '=' << kv.second << ';';
		o << "\n";
		PutBill(o, "subtitleProfileSelected", s.subtitleProfileSelected);
		PutBill(o, "subtitleHoldMs", s.subtitleHoldMs);
		PutBill(o, "subtitleNearBarDistance", s.subtitleNearBarDistance);
		PutBill(o, "subtitleDetectionOptimization", s.subtitleDetectionOptimization);
		PutBill(o, "subtitleScriptHint", s.subtitleScriptHint);
		PutBill(o, "subtitleCutPasteBackground", s.subtitleCutPasteBackground);
		{
			const auto& g = s.subtitleGeneratedGray;
			o << "subtitleGeneratedGray=" << g.color[0] << ',' << g.color[1] << ',' << g.color[2] << '|'
				<< g.textColor[0] << ',' << g.textColor[1] << ',' << g.textColor[2] <<
				'|' << g.opacity << ',' << g.blurPixels << ',' << g.maxLuminance << '|' << g.borderColor[0] << ',' << g.borderColor[1] << ',' << g.borderColor[2] << '|' <<
				g.borderOpacity << ',' << g.borderWidth << "\n";
		}
		PutBill(o, "diagnosticDisableCompute", s.diagnosticDisableCompute);
		PutBill(o, "diagnosticForce8BitSdrSwapchain", s.diagnosticForce8BitSdrSwapchain);
		PutBill(o, "diagnosticAllowLimitedG22", s.diagnosticAllowLimitedG22);
		PutBill(o, "diagnosticAllowFullG22", s.diagnosticAllowFullG22);
		PutBill(o, "diagnosticVpOwnedDxgiPresenter", s.diagnosticVpOwnedDxgiPresenter);
		PutBill(o, "configuredScreenAspect", s.configuredScreenAspect);
		PutBill(o, "configuredScreenTarget", s.configuredScreenTarget);
		PutBill(o, "verticalAlignment", s.verticalAlignment);
		PutBill(o, "screenEdgePadding", s.screenEdgePadding);
		PutBill(o, "autoPictureAlignment", s.autoPictureAlignment);
		PutBill(o, "anamorphicScale", s.anamorphicScale);
		PutBill(o, "automaticSourceCrop", s.automaticSourceCrop);
		PutBill(o, "automaticSourceCropRequested", s.automaticSourceCropRequested);
		PutBill(o, "arOscillationProtectionMs", s.arOscillationProtectionMs);
		PutBill(o, "cropNarrowerContentToFillScreen", s.cropNarrowerContentToFillScreen);
		PutBill(o, "cropNarrowerContentAspectLimitConfigured", s.cropNarrowerContentAspectLimitConfigured);
		PutBill(o, "cropNarrowerContentAspectLimit", s.cropNarrowerContentAspectLimit);
		PutBill(o, "cropWiderContentToFillScreen", s.cropWiderContentToFillScreen);
		PutBill(o, "cropWiderContentAspectLimitConfigured", s.cropWiderContentAspectLimitConfigured);
		PutBill(o, "cropWiderContentAspectLimit", s.cropWiderContentAspectLimit);
		PutBill(o, "fixedCropAspectConfigured", s.fixedCropAspectConfigured);
		PutBill(o, "fixedCropAspect", s.fixedCropAspect);
		PutBill(o, "scopeSubtitleFit", s.scopeSubtitleFit);
		PutBill(o, "subtitleInPictureAspectMax", s.subtitleInPictureAspectMax);
		PutBill(o, "hdrPeakAnalysisPictureOnly", s.hdrPeakAnalysisPictureOnly);
		PutBill(o, "hdrPeakAnalysisMotionCompensation", s.hdrPeakAnalysisMotionCompensation);
		PutBill(o, "hdrPeakAnalysisHeightPercent", s.hdrPeakAnalysisHeightPercent);
		PutBill(o, "hdrPeakAnalysisPosition", s.hdrPeakAnalysisPosition);
		PutBill(o, "scopeSubtitleHoldMs", s.scopeSubtitleHoldMs);
		PutBill(o, "scopeSubtitleEngageDriftMs", s.scopeSubtitleEngageDriftMs);
		PutBill(o, "scopeSubtitleReleaseDriftMs", s.scopeSubtitleReleaseDriftMs);
		PutBill(o, "scopeSubtitlePaddingPixels", s.scopeSubtitlePaddingPixels);
		PutBill(o, "scopeSubtitleTargetBufferPixels", s.scopeSubtitleTargetBufferPixels);
		PutBill(o, "refreshRateCommandDelayMs", s.refreshRateCommandDelayMs);
		o << "refreshRateCommandRules=";
		for (const RefreshRateCommandRule& r : s.refreshRateCommandRules)
			o << r.minimumRate << '-' << r.maximumRate << '=' << r.commandLine << ';';
		o << "\n";
		PutBill(o, "calibrationLutEnabled", s.calibrationLutEnabled);
		PutBill(o, "calibrationLutBt709Path", s.calibrationLutBt709Path);
		PutBill(o, "calibrationLutP3D65Path", s.calibrationLutP3D65Path);
		PutBill(o, "calibrationLutBt2020Path", s.calibrationLutBt2020Path);
		PutBill(o, "calibrationLutBt709PathRejected", s.calibrationLutBt709PathRejected);
		PutBill(o, "calibrationLutP3D65PathRejected", s.calibrationLutP3D65PathRejected);
		PutBill(o, "calibrationLutBt2020PathRejected", s.calibrationLutBt2020PathRejected);
		PutBill(o, "calibrationLutConstrainedBaseDirectory", s.calibrationLutConstrainedBaseDirectory);
	}
}

// =========================================================================
// Bridge builder & static hook registration (inside friend struct VpvHostAccess)
// =========================================================================

Vpv::HostBridge VpvHostAccess::BuildHostBridge(void* rawImpl)
{
	using Impl = LibplaceboVideoRenderer::Impl;
	Impl& h = *static_cast<Impl*>(rawImpl);

	Vpv::HostBridge b{};
	b.impl = rawImpl;
	b.sceneDetector = &h.sceneDetector;
	b.presentationTelemetry = &h.presentationTelemetry;
	b.log = &h.log;
	b.d3d11 = &h.d3d11;
	b.cache = &h.cache;
	b.swapchain = &h.swapchain;
	b.vpOwnedSwapchain = std::addressof(h.vpOwnedSwapchain);
	b.negotiatedSwapchainFormat = &h.negotiatedSwapchainFormat;
	b.renderer = &h.renderer;
	b.libplaceboRenderStartedTick = &h.libplaceboRenderStartedTick;
	b.textures = &h.textures;
	b.gpuFrameTimer = &h.gpuFrameTimer;
	b.renderTimingContext = std::addressof(h.renderTimingContext);
	b.temporalRenderer = &h.temporalRenderer;
	b.displayLut = &h.displayLut;
	b.displayLutCache = &h.displayLutCache;
	b.displayLutParsed = &h.displayLutParsed;
	b.calibrationLutAttached = &h.calibrationLutAttached;
	b.displayLutPath = &h.displayLutPath;
	b.displayLutStatus = &h.displayLutStatus;
	b.formatter = &h.formatter;
	b.formatterMutex = &h.formatterMutex;
	b.formatterState = std::addressof(h.formatterState);
	b.actualOutput = &h.actualOutput;
	b.outputResourcesRetired = &h.outputResourcesRetired;
	b.swapchainBlit = &h.swapchainBlit;
	b.suppressLimitedNegotiation = &h.suppressLimitedNegotiation;
	b.videoHwnd = &h.videoHwnd;
	b.renderLoadDisplayRefreshHz = &h.renderLoadDisplayRefreshHz;
	b.renderMutex = &h.renderMutex;
	b.shaderStatusMutex = &h.shaderStatusMutex;
	b.ingressStatusMutex = &h.ingressStatusMutex;
	b.nlsRule = &h.nlsRule;
	b.nlsDecision = &h.nlsDecision;
	b.sdrTargetNits = &h.sdrTargetNits;
	b.sdrBlackNits = &h.sdrBlackNits;
	b.shaderCacheEnabled = &h.shaderCacheEnabled;
	b.nlsPreparationNoCompute = &h.nlsPreparationNoCompute;
	b.nlsPreparationFailed = &h.nlsPreparationFailed;
	b.nlsPreparationRevision = &h.nlsPreparationRevision;
	b.nlsShaderSource = &h.nlsShaderSource;
	b.pictureProcessingEpoch = &h.pictureProcessingEpoch;
	b.renderParams = &h.renderParams;
	b.debandParams = &h.debandParams;
	b.colorMapParams = &h.colorMapParams;
	b.subtitleBoxResult = &h.subtitleBoxResult;
	b.appliedPresentationDepth = &h.appliedPresentationDepth;
	b.configuredScreenTarget = &h.configuredScreenTarget;
	b.automaticSourceCrop = &h.automaticSourceCrop;
	b.fixedCropAspectConfigured = &h.fixedCropAspectConfigured;
	b.configuredScreenAspect = &h.configuredScreenAspect;
	b.anamorphicScale = &h.anamorphicScale;
	b.verticalAlignment = &h.verticalAlignment;
	b.screenEdgePadding = &h.screenEdgePadding;

	b.activeSettings.calibrationLutEnabled = &h.activeSettings.calibrationLutEnabled;
	b.activeSettings.displayBitDepth = &h.activeSettings.displayBitDepth;
	b.activeSettings.motion = &h.activeSettings.motion;
	b.activeSettings.subtitleBoxPadding = &h.activeSettings.subtitleBoxPadding;
	b.activeSettings.toneMapping = &h.activeSettings.toneMapping;
	b.activeSettings.sdrTargetNits = &h.activeSettings.sdrTargetNits;
	b.activeSettings.sdrBlackNits = &h.activeSettings.sdrBlackNits;
	b.activeSettings.downscaler = &h.activeSettings.downscaler;
	b.activeSettings.quality = &h.activeSettings.quality;
	b.activeSettings.hdrToneMapTargetGamma = &h.activeSettings.hdrToneMapTargetGamma;
	b.activeSettings.toneTuning = &h.activeSettings.toneTuning;
	b.activeSettings.sdrInputTransfer = &h.activeSettings.sdrInputTransfer;
	b.activeSettings.outputGamma = &h.activeSettings.outputGamma;
	b.activeSettings.hasContrastRecovery = &h.activeSettings.hasContrastRecovery;
	b.activeSettings.contrastRecovery = &h.activeSettings.contrastRecovery;
	b.activeSettings.scaleOsd = &h.activeSettings.scaleOsd;
	b.activeSettings.presentEveryVsync = &h.activeSettings.presentEveryVsync;
	b.activeSettings.chromaUpscaler = &h.activeSettings.chromaUpscaler;
	b.activeSettings.dithering = &h.activeSettings.dithering;
	b.activeSettings.debandStrength = &h.activeSettings.debandStrength;
	b.activeSettings.subtitleHoldMs = &h.activeSettings.subtitleHoldMs;
	b.activeSettings.subtitleNearBarDistance = &h.activeSettings.subtitleNearBarDistance;

	b.subtitleSourcePreparation.valid = &h.subtitleSourcePreparation.valid;
	b.subtitleSourcePreparation.generation = &h.subtitleSourcePreparation.generation;
	b.subtitleSourcePreparation.sequence = &h.subtitleSourcePreparation.sequence;
	b.subtitleSourcePreparation.padding = &h.subtitleSourcePreparation.padding;

	b.recreateSwapchain = [](void* ptr, bool blit, bool suppressLimited, const char* reason) {
		return static_cast<Impl*>(ptr)->RecreateSwapchain(blit, suppressLimited, reason);
	};
	b.ensureAutoLimitedFallback = [](void* ptr, const char* trigger) {
		static_cast<Impl*>(ptr)->EnsureAutoLimitedFallback(trigger);
	};
	b.loadDisplayLutFromActive = [](void* ptr, bool forceReload) {
		Impl* self = static_cast<Impl*>(ptr);
		self->LoadDisplayLut(self->activeSettings, forceReload);
	};
	b.readR10Texture = [](
		void* ptr,
		ID3D11Texture2D* backbuffer,
		std::vector<uint32_t>& pixels,
		D3D11_TEXTURE2D_DESC& desc,
		std::string& err) {
		return static_cast<Impl*>(ptr)->ReadR10Texture(backbuffer, pixels, desc, err);
	};
	b.publishActiveSettingsState = [](void* ptr) {
		Impl* self = static_cast<Impl*>(ptr);
		self->PublishSettingsState(self->activeSettings);
	};
	b.targetIsBt2020 = [](const void* ptr) {
		return static_cast<const Impl*>(ptr)->TargetIsBt2020();
	};
	b.activeDebandIsAuto = [](const void* ptr) {
		return static_cast<const Impl*>(ptr)->activeSettings.deband == AutoToggle::AUTO;
	};
	b.captureRenderedOutputIfRequested = [](
		void* ptr,
		ID3D11Texture2D* authoritativeBackbuffer,
		const char* presentOwner,
		uint64_t frameGeneration,
		uint64_t sourceSequence,
		const struct pl_frame& sourceImage) {
		Impl* self = static_cast<Impl*>(ptr);
		if (self->renderedOutputCaptureRequested.exchange(false, std::memory_order_acq_rel))
		{
			self->CaptureRenderedOutput(
				authoritativeBackbuffer,
				presentOwner,
				frameGeneration,
				sourceSequence,
				sourceImage,
				DolbyVisionLuminanceStatus{});
		}
	};
	return b;
}

void VpvHostAccess::RegisterStaticHooksFromLvr() noexcept
{
	Vpv::LvrStaticHooks hooks{};
	hooks.buildHostBridge = &VpvHostAccess::BuildHostBridge;
	hooks.alphaSourceFormatKey = &AlphaSourceFormatKey;
	hooks.readUserShader = &ReadUserShader;
	hooks.monitorDisplayConfigHz = &MonitorDisplayConfigHzFromLvr;
	hooks.fixedNlsParameters = &LibplaceboVideoRenderer::Impl::FixedNlsParameters;
	hooks.encodingLevels = &LibplaceboVideoRenderer::Impl::EncodingLevels;
	RegisterLvrStaticHooks(hooks);
}

namespace
{
	struct VpvLvrStaticHookRegistrar
	{
		VpvLvrStaticHookRegistrar() noexcept
		{
			VpvHostAccess::RegisterStaticHooksFromLvr();
		}
	};
	const VpvLvrStaticHookRegistrar g_vpvLvrStaticHookRegistrar{};
}

// =========================================================================
// Thin template thunks forwarding into compiled VpvHostImpl.cpp
// =========================================================================

template<class SettingsT>
void VpvHostAccess::OnSettingsLoaded(const ConfigFile& config, SettingsT& settings)
{
	OnSettingsLoaded(config, settings.presentEveryVsync, settings.chromaUpscaler, settings.dithering,
		settings.subtitleHoldMs, settings.subtitleNearBarDistance);
}

template<class HostImpl, class DeviceParamsT>
VpvDeviceParamsGuard VpvHostAccess::PrepareGpuDevice(HostImpl& h, DeviceParamsT& deviceParams)
{
	return PrepareGpuDevice(static_cast<void*>(&h), deviceParams);
}

// VPV-GATED
template<class HostImpl, class GpuT>
void VpvHostAccess::OnGpuCreated(HostImpl& h, GpuT gpu, ID3D11Device* device)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway) return;
	OnGpuCreated(static_cast<void*>(&h), static_cast<const void*>(gpu), device);
}

template<class HostImpl>
void VpvHostAccess::OnGpuReleased(HostImpl& h)
{
	OnGpuReleased(static_cast<void*>(&h));
}

// VPV-GATED
template<class HostImpl, class StateT>
void VpvHostAccess::OnRefreshSwitchDone(HostImpl& h, const StateT& state, bool switchWanted)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway) return;
	const bool haveMode = static_cast<bool>(state.displayMode);
	const double inputHz = haveMode ? state.displayMode->RefreshRateHz() : 0.0;
	const bool interlaced = haveMode && state.displayMode->IsInterlaced();
	OnRefreshSwitchDone(static_cast<void*>(&h), inputHz, interlaced, switchWanted);
}

// VPV-GATED
template<class HostImpl>
void VpvHostAccess::OnShaderSelection(HostImpl& h, const std::string& selector,
	const std::vector<ConfiguredShaderRule>& selection)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return StageShaderSelectionOnOriginal(static_cast<void*>(&h), selector, selection);
	OnShaderSelection(static_cast<void*>(&h), selector, selection);
}

// VPV-GATED
template<class HostImpl>
void VpvHostAccess::OnSubtitleWorkerWindow(HostImpl& h, uint64_t failed, uint64_t dropped, uint64_t expired)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway) return;
	OnSubtitleWorkerWindow(static_cast<void*>(&h), failed, dropped, expired);
}

// VPV-GATED
template<class HostImpl>
bool VpvHostAccess::TakeDisplayLut(HostImpl& h, pl_frame& target)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway) return false;
	return TakeDisplayLut(static_cast<void*>(&h), target);
}

// VPV-GATED
template<class VideoStatePtrT>
bool VpvHostAccess::DecideIngress(LibplaceboVideoRenderer& r, VideoFrame& videoFrame, const VideoStatePtrT& frameState)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway) return true;
	return DecideIngress(r, videoFrame, static_cast<const void*>(&frameState));
}

// VPV-GATED
template<class QueuedFrameT>
void VpvHostAccess::OnFrameEnqueued(LibplaceboVideoRenderer& r, QueuedFrameT& queued)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway) return;
	OnFrameEnqueued(r, static_cast<void*>(&queued));
}

// VPV-GATED
template<class VideoStatePtrT, class ConvertedPtrT>
bool VpvHostAccess::ConvertFrame(
	LibplaceboVideoRenderer& r, const VideoFrame& frame, const VideoStatePtrT& state, ConvertedPtrT& converted, std::string& error)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway) return false;
	return ConvertFrame(r, frame, static_cast<const void*>(&state), static_cast<void*>(&converted), error);
}

// VPV-GATED
template<class VideoStatePtrT>
void VpvHostAccess::OnConvertedPublished(
	LibplaceboVideoRenderer& r, bool ok, const VideoFrame& frame, const VideoStatePtrT& state, uint64_t sequence)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway) return;
	OnConvertedPublished(r, ok, frame, static_cast<const void*>(&state), sequence);
}

// VPV-GATED
template<class VideoStatePtrT>
void VpvHostAccess::OnFrameDequeued(
	LibplaceboVideoRenderer& r, const VideoStatePtrT& state, const VideoFrame& frame, uint64_t sourceSequence, uint64_t frameGeneration)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway) return;
	OnFrameDequeued(r, static_cast<const void*>(&state), frame, sourceSequence, frameGeneration);
}

// Pins Bill's TemporalRenderer::Begin signature: BeginResolvedMotion below mirrors Bill's call argument for argument.
static_assert(std::is_same<decltype(&TemporalRenderer::Begin),
	void (TemporalRenderer::*)(const MotionConfig::Settings&, double, double, bool, int,
		uint64_t, uint64_t, double, bool, bool, bool)>::value,
	"Bill changed TemporalRenderer::Begin: re-check VPV BeginResolvedMotion");

// VPV-GATED
template<class VideoStatePtrT>
bool VpvHostAccess::BeginResolvedMotion(LibplaceboVideoRenderer& r, double captureRateHz, const VideoStatePtrT& state,
	uint64_t epoch, uint64_t sequence, double pts, bool discontinuity, bool subtitleComposition, bool cadenceRepeat)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway) return false;
	MotionConfig::Settings resolved;
	if (!TryResolvedMotionSettings(r, resolved)) return false;
	const bool interlaced = state && state->displayMode && state->displayMode->IsInterlaced();
	const int order = state && state->displayMode ? static_cast<int>(state->displayMode->FirstFieldOrder()) : 0;
	if (captureRateHz <= 0.0 && state && state->displayMode)
		captureRateHz = state->displayMode->RefreshRateHz();
	captureRateHz = EffectiveCaptureRateHz(r.m_impl.get(), captureRateHz, captureRateHz);
	r.m_impl->temporalRenderer.Begin(resolved, captureRateHz,
		r.m_impl->renderLoadDisplayRefreshHz.load(std::memory_order_acquire),
		interlaced, order, epoch, sequence, pts, discontinuity, subtitleComposition, cadenceRepeat);
	return true;
}

// VPV-GATED
template<class VideoStatePtrT, class ConvertedPayloadPtrT>
void VpvHostAccess::PlanOutputs(LibplaceboVideoRenderer& r, uint64_t sourceSequence, uint64_t frameGeneration,
	double captureRateHz, const VideoStatePtrT& state, const VideoFrame& frame,
	const ConvertedPayloadPtrT& convertedPayload, size_t queueDepthAfterDequeue, size_t desiredQueueDepth)
{
	const bool originalPathway = OriginalPathwayOf(r);
	if (originalPathway) return;
	PlanOutputs(r, sourceSequence, frameGeneration, captureRateHz, static_cast<const void*>(&state), frame,
		static_cast<const void*>(&convertedPayload), queueDepthAfterDequeue, desiredQueueDepth);
}

// VPV-GATED
template<class HostImpl, class ConvertedPayloadPtr>
bool VpvHostAccess::PrepareRawPayload(
	HostImpl& h, const VideoState& state, const ConvertedPayloadPtr& convertedPayload, VideoFrameFormatterOutputContract& formattedContract)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway) return false;
	return PrepareRawPayload(static_cast<void*>(&h), state, static_cast<const void*>(&convertedPayload), formattedContract);
}

// VPV-GATED
template<class HostImpl, class SettingsT>
void VpvHostAccess::ApplyRenderParameters(HostImpl& h, const SettingsT& settings)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return RestoreLockedBillChroma(static_cast<void*>(&h));
	CaptureBillDeband(
		static_cast<void*>(&h), settings.debandStrength,
		settings.deband == decltype(settings.deband)::AUTO);
	ApplyRenderParameters(static_cast<void*>(&h), settings.chromaUpscaler);
}

template<class StateT, class InputT>
bool VpvHostAccess::FillNativeAnalysisBytes(const StateT& state, InputT& input)
{
	return FillNativeAnalysisBytes(state, input.nativeBytes, input.nativeRowBytes);
}

// VPV-GATED
template<class HostImpl>
void VpvHostAccess::AppendProfileDeltaText(const HostImpl& h, std::string& changedFields)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	AppendProfileDeltaText(static_cast<const void*>(&h), changedFields);
}

// VPV-GATED
template<class HostImpl, class ConvertedPayloadPtr>
bool VpvHostAccess::IsExtraTunnelRgbFallback(
	HostImpl& h,
	const VideoState& state,
	const ConvertedPayloadPtr& convertedPayload)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return false;
	return IsExtraTunnelRgbFallback(
		static_cast<void*>(&h), state, static_cast<const void*>(&convertedPayload));
}

// VPV-GATED
template<class HostImpl, class ConvertedPayloadPtr>
bool VpvHostAccess::IsRawRgbUpload(
	HostImpl& h,
	const VideoState& state,
	const ConvertedPayloadPtr& convertedPayload,
	bool tunnelRgbFallback)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return false;
	return IsRawRgbUpload(
		static_cast<void*>(&h), state, static_cast<const void*>(&convertedPayload), tunnelRgbFallback);
}

// VPV-GATED
template<class HostImpl, class ConvertedPayloadPtr, class SetStatusFn>
int VpvHostAccess::TryUploadRawOrDv(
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
	const SetStatusFn& setIngressStatus)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return 0;
	struct StatusThunk
	{
		static void Invoke(void* ctx, const std::string& text)
		{
			(*static_cast<const SetStatusFn*>(ctx))(text);
		}
	};
	return TryUploadRawOrDv(
		static_cast<void*>(&h), state, videoFrame, static_cast<const void*>(&convertedPayload),
		width, height, image, nativeRgbUpload, lossless422Upload, tunnelRgbFallback,
		const_cast<void*>(static_cast<const void*>(&setIngressStatus)),
		&StatusThunk::Invoke);
}

// VPV-GATED
template<class HostImpl, class ConvertedPayloadPtr>
void VpvHostAccess::FinishUploadedImageRepr(
	HostImpl& h,
	const VideoState& state,
	const ConvertedPayloadPtr& convertedPayload,
	bool tunnelRgbFallback,
	pl_frame& image)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	FinishUploadedImageRepr(
		static_cast<void*>(&h), state, static_cast<const void*>(&convertedPayload),
		tunnelRgbFallback, image);
}

// VPV-GATED
template<class HostImpl, class ConvertedPayloadPtr>
void VpvHostAccess::OnEntrance(
	HostImpl& h,
	pl_frame& renderImage,
	pl_frame& target,
	const pl_frame& image,
	uint64_t sourceSequence,
	double captureRateHz,
	const VideoState& state,
	const ConvertedPayloadPtr& convertedPayload,
	const VideoFrame& videoFrame,
	VideoConversionOverride videoConversionOverride)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return DrainOriginalPathwayRenderThreadIfPending(static_cast<void*>(&h));
	OnEntrance(
		static_cast<void*>(&h), renderImage, target, image, sourceSequence, captureRateHz,
		state, static_cast<const void*>(&convertedPayload), videoFrame, videoConversionOverride);
}

template<class HostImpl, class ConvertedPayloadPtr, class TrustedPicture, class RelocatedSub>
VpvS3FrameGuard VpvHostAccess::CollectFrameHooks(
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
	pl_render_params& frameParams)
{
	return CollectFrameHooks(
		static_cast<void*>(&h), baseTarget, renderImage, target, width, height, cadenceRepeat,
		frameGeneration, sourceSequence, captureRateHz, state, videoFrame,
		static_cast<const void*>(&convertedPayload),
		static_cast<void*>(&hdrTrustedPicture),
		static_cast<void*>(&relocatedSubtitle),
		subtitleCompositionSucceeded, submittedNls, frameParams);
}

template<class HostImpl>
bool VpvHostAccess::IsOriginalPathway(const HostImpl& h) noexcept
{
	return IsOriginalPathway(static_cast<const void*>(&h));
}

template<class HostImpl>
bool VpvHostAccess::DrawFrame(
	HostImpl& h,
	const pl_frame& source,
	const pl_frame& destination,
	pl_render_params& parameters,
	const pl_frame& image,
	uint64_t sourceSequence,
	bool cadenceRepeat)
{
	return DrawFrame(
		static_cast<void*>(&h), source, destination, parameters, image,
		sourceSequence, cadenceRepeat);
}

// VPV-GATED
template<class HostImpl>
void VpvHostAccess::AfterRender(
	HostImpl& h,
	uint64_t sourceSequence,
	uint64_t frameGeneration,
	bool rendered,
	bool retried,
	uint32_t errors)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return DrainOriginalPathwayRenderThreadIfPending(static_cast<void*>(&h));
	AfterRender(
		static_cast<void*>(&h), sourceSequence, frameGeneration, rendered, retried, errors);
}

template<class HostImpl>
unsigned int VpvHostAccess::PlanPresentInterval(HostImpl& h)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return 1u;
	return PlanPresentInterval(static_cast<void*>(&h));
}

// VPV-GATED
template<class HostImpl>
void VpvHostAccess::AfterPresent(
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
	double captureRateHz)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return;
	AfterPresent(
		static_cast<void*>(&h), renderImage, target, frameParams, sourceSequence,
		frameGeneration, rendered, submitted, cadenceRepeat, swapEndQpc,
		targetTimingKnown, presentationTargetLeadMs, captureRateHz);
}

// =========================================================================
// Test-only settings exports (called by VpvSettingsExports.cpp)
// =========================================================================

std::string LibplaceboRendererSettingsFingerprintForTest(const char* configPath)
{
	std::string result;
	WithLoadedTestSettings(configPath, ConfigFile::ReadPolicy::Fresh,
		[&](const RendererSettings& settings, const std::string&) {
			result = EffectiveSettingsFingerprint(settings) + VpvHostAccess::GetStagedVpvFingerprint(true);
		});
	return result;
}

std::string LibplaceboRendererSettingsDumpForTest(const char* configPath)
{
	std::ostringstream out;
	if (!WithLoadedTestSettings(configPath, ConfigFile::ReadPolicy::Fresh,
		[&](const RendererSettings& settings, const std::string& rule) {
			out.imbue(std::locale::classic());
			out.precision(17);
			out << "rule=" << rule << "\n";
			DumpBillRendererSettings(settings, out);
			VpvHostAccess::AppendStagedVpvSettingsDump(out);
			out << "@@fingerprint-live\n"
				<< EffectiveSettingsFingerprint(settings)
				<< VpvHostAccess::GetStagedVpvFingerprint(true) << "\n"
				<< "@@fingerprint-restart\n"
				<< EffectiveSettingsFingerprint(settings, false)
				<< VpvHostAccess::GetStagedVpvFingerprint(false) << "\n";
		}))
		return std::string();
	return out.str();
}

bool LibplaceboRendererDescribeSettingsForTest(const char* configPath, std::string& out)
{
	return WithLoadedTestSettings(configPath, ConfigFile::ReadPolicy::ReuseUnchanged,
		[&](const RendererSettings& s, const std::string& rule) {
			out = VpvHostAccess::DescribeStagedVpvSettings(s.motion.Fingerprint(), rule);
		});
}

// Test-only readback of post-stall telemetry suppression tick (M-2 CPU runtime proof).
uint64_t VpvHostAccess::GetPostStallResetTelemetrySuppressedUntilForTest(const LibplaceboVideoRenderer& r) noexcept
{
	return r.m_impl ? r.m_impl->postStallResetTelemetrySuppressUntilTick.load(std::memory_order_acquire) : 0ull;
}
