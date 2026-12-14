// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P6-CUTLAW test seam: a stand-alone Vpv::HostBridge whose every pointer refers to an object this struct owns, so a VP-V
// ImplState (VpvHostAccess::ImplState binds references to every bridge field) can be registered under a fake host key and
// VpvHostAccess::AnalyzeScene run against it from the renderer-DLL test export (VpvRenderer.cpp). Test use only: none of the
// bridge callbacks are set, so nothing here reaches Bill's Impl. Header only; included by LvrHostAccess.inl.

#include <memory>

#include <VP-V/host/VpvHostBridge.h>

struct VpvSceneTestHost
{
	SceneDetector sceneDetector;
	AlphaPresentationTelemetry presentationTelemetry;
	pl_log log = nullptr;
	pl_d3d11 d3d11 = nullptr;
	pl_cache cache = nullptr;
	pl_swapchain swapchain = nullptr;
	CComPtr<IDXGISwapChain1> vpOwnedSwapchain;
	DXGI_FORMAT negotiatedSwapchainFormat = DXGI_FORMAT_UNKNOWN;
	pl_renderer renderer = nullptr;
	std::atomic<ULONGLONG> libplaceboRenderStartedTick{ 0 };
	pl_tex textures[2] = {};
	AlphaD3D11FrameGpuTimer gpuFrameTimer;
	CComPtr<ID3D11DeviceContext> renderTimingContext;
	TemporalRenderer temporalRenderer;
	pl_custom_lut* displayLut = nullptr;
	LibplaceboDisplayLut::AppliedCache displayLutCache;
	bool displayLutParsed = false;
	std::string displayLutPath;
	std::string displayLutStatus;
	std::unique_ptr<IVideoFrameFormatter> formatter;
	std::mutex formatterMutex;
	VideoStateComPtr formatterState;
	LibplaceboOutput::Actual actualOutput;
	bool outputResourcesRetired = false;
	bool swapchainBlit = false;
	bool suppressLimitedNegotiation = false;
	HWND videoHwnd = nullptr;
	std::atomic<double> renderLoadDisplayRefreshHz{ 0.0 };
	std::mutex renderMutex;
	std::mutex shaderStatusMutex;
	std::mutex ingressStatusMutex;
	ConfiguredShaderRule nlsRule;
	NlsMappingDecision nlsDecision;
	double sdrTargetNits = 0.0;
	double sdrBlackNits = 0.0;
	bool shaderCacheEnabled = false;
	bool nlsPreparationNoCompute = false;
	std::atomic<bool> nlsPreparationFailed{ false };
	uint64_t nlsPreparationRevision = 0;
	std::string nlsShaderSource;
	uint64_t pictureProcessingEpoch = 0;
	struct pl_render_params renderParams = {};
	struct pl_deband_params debandParams = {};
	struct pl_color_map_params colorMapParams = {};
	SubtitleBoxResult subtitleBoxResult;
	UINT appliedPresentationDepth = 0;
	bool configuredScreenTarget = false;
	double configuredScreenAspect = 0.0;
	double anamorphicScale = 1.0;
	std::string verticalAlignment;
	int screenEdgePadding = 0;

	bool calibrationLutEnabled = false;
	std::string displayBitDepth;
	MotionConfig::Settings motion;
	SubtitleBoxPadding subtitleBoxPadding;
	std::string toneMapping;
	std::string downscaler;
	std::string quality;
	std::string hdrToneMapTargetGamma;
	ToneMappingTuning::Overrides toneTuning;
	std::string sdrInputTransfer;
	std::string outputGamma;
	bool hasContrastRecovery = false;
	float contrastRecovery = 0.0f;
	bool scaleOsd = false;
	bool presentEveryVsync = false;
	std::string chromaUpscaler;
	std::string dithering;
	std::string debandStrength;
	int subtitleHoldMs = 0;
	int subtitleNearBarDistance = 0;

	bool subtitleValid = false;
	uint64_t subtitleGeneration = 0;
	uint64_t subtitleSequence = 0;
	SubtitleBoxPadding subtitlePadding;

	Vpv::HostBridge Bridge()
	{
		Vpv::HostBridge b{};
		b.impl = this;
		b.sceneDetector = &sceneDetector;
		b.presentationTelemetry = &presentationTelemetry;
		b.log = &log;
		b.d3d11 = &d3d11;
		b.cache = &cache;
		b.swapchain = &swapchain;
		b.vpOwnedSwapchain = std::addressof(vpOwnedSwapchain);
		b.negotiatedSwapchainFormat = &negotiatedSwapchainFormat;
		b.renderer = &renderer;
		b.libplaceboRenderStartedTick = &libplaceboRenderStartedTick;
		b.textures = &textures;
		b.gpuFrameTimer = &gpuFrameTimer;
		b.renderTimingContext = std::addressof(renderTimingContext);
		b.temporalRenderer = &temporalRenderer;
		b.displayLut = &displayLut;
		b.displayLutCache = &displayLutCache;
		b.displayLutParsed = &displayLutParsed;
		b.displayLutPath = &displayLutPath;
		b.displayLutStatus = &displayLutStatus;
		b.formatter = &formatter;
		b.formatterMutex = &formatterMutex;
		b.formatterState = std::addressof(formatterState);
		b.actualOutput = &actualOutput;
		b.outputResourcesRetired = &outputResourcesRetired;
		b.swapchainBlit = &swapchainBlit;
		b.suppressLimitedNegotiation = &suppressLimitedNegotiation;
		b.videoHwnd = &videoHwnd;
		b.renderLoadDisplayRefreshHz = &renderLoadDisplayRefreshHz;
		b.renderMutex = &renderMutex;
		b.shaderStatusMutex = &shaderStatusMutex;
		b.ingressStatusMutex = &ingressStatusMutex;
		b.nlsRule = &nlsRule;
		b.nlsDecision = &nlsDecision;
		b.sdrTargetNits = &sdrTargetNits;
		b.sdrBlackNits = &sdrBlackNits;
		b.shaderCacheEnabled = &shaderCacheEnabled;
		b.nlsPreparationNoCompute = &nlsPreparationNoCompute;
		b.nlsPreparationFailed = &nlsPreparationFailed;
		b.nlsPreparationRevision = &nlsPreparationRevision;
		b.nlsShaderSource = &nlsShaderSource;
		b.pictureProcessingEpoch = &pictureProcessingEpoch;
		b.renderParams = &renderParams;
		b.debandParams = &debandParams;
		b.colorMapParams = &colorMapParams;
		b.subtitleBoxResult = &subtitleBoxResult;
		b.appliedPresentationDepth = &appliedPresentationDepth;
		b.configuredScreenTarget = &configuredScreenTarget;
		b.configuredScreenAspect = &configuredScreenAspect;
		b.anamorphicScale = &anamorphicScale;
		b.verticalAlignment = &verticalAlignment;
		b.screenEdgePadding = &screenEdgePadding;
		b.activeSettings.calibrationLutEnabled = &calibrationLutEnabled;
		b.activeSettings.displayBitDepth = &displayBitDepth;
		b.activeSettings.motion = &motion;
		b.activeSettings.subtitleBoxPadding = &subtitleBoxPadding;
		b.activeSettings.toneMapping = &toneMapping;
		b.activeSettings.sdrTargetNits = &sdrTargetNits;
		b.activeSettings.sdrBlackNits = &sdrBlackNits;
		b.activeSettings.downscaler = &downscaler;
		b.activeSettings.quality = &quality;
		b.activeSettings.hdrToneMapTargetGamma = &hdrToneMapTargetGamma;
		b.activeSettings.toneTuning = &toneTuning;
		b.activeSettings.sdrInputTransfer = &sdrInputTransfer;
		b.activeSettings.outputGamma = &outputGamma;
		b.activeSettings.hasContrastRecovery = &hasContrastRecovery;
		b.activeSettings.contrastRecovery = &contrastRecovery;
		b.activeSettings.scaleOsd = &scaleOsd;
		b.activeSettings.presentEveryVsync = &presentEveryVsync;
		b.activeSettings.chromaUpscaler = &chromaUpscaler;
		b.activeSettings.dithering = &dithering;
		b.activeSettings.debandStrength = &debandStrength;
		b.activeSettings.subtitleHoldMs = &subtitleHoldMs;
		b.activeSettings.subtitleNearBarDistance = &subtitleNearBarDistance;
		b.subtitleSourcePreparation.valid = &subtitleValid;
		b.subtitleSourcePreparation.generation = &subtitleGeneration;
		b.subtitleSourcePreparation.sequence = &subtitleSequence;
		b.subtitleSourcePreparation.padding = &subtitlePadding;
		return b;
	}
};
