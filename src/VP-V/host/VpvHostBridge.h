// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Lightweight plain-C++14 bridge between Bill's LibplaceboVideoRenderer::Impl
// (inside LibplaceboVideoRenderer.cpp) and VP-V's compiled host state (inside
// src/VP-V/host/VpvHostImpl.cpp). Includes ONLY Bill/DXGI/libplacebo/STL headers
// already included by LibplaceboVideoRenderer.cpp — ZERO VP-V module headers —
// so LibplaceboVideoRenderer.cpp's translation unit stays tiny (COR-01).

#include <MotionConfig.h>
#include <NlsGeometryPolicy.h>
#include <SceneDetector.h>
#include <SubtitleBoxDetector.h>
#include <ToneMappingTuning.h>
#include <VideoState.h>
#include <microsoft_directshow/MadVRShaderLoader.h>
#include <video_frame_formatter/IVideoFrameFormatter.h>
#include <vprenderer/AlphaD3D11FrameGpuTimer.h>
#include <vprenderer/AlphaPresentationTelemetry.h>
#include <vprenderer/LibplaceboDisplayLut.h>
#include <vprenderer/LibplaceboOutputPolicy.h>
#include <vprenderer/TemporalRenderer.h>

#include <atlbase.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#pragma warning(push)
#pragma warning(disable : 4201 4244 4324)
#include <libplacebo/cache.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/renderer.h>
#include <libplacebo/swapchain.h>
#pragma warning(pop)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Vpv
{
	struct BillActiveSettingsPtrs
	{
		bool* calibrationLutEnabled = nullptr;
		std::string* displayBitDepth = nullptr;
		MotionConfig::Settings* motion = nullptr;
		SubtitleBoxPadding* subtitleBoxPadding = nullptr;
		std::string* toneMapping = nullptr;
		double* sdrTargetNits = nullptr;
		double* sdrBlackNits = nullptr;
		std::string* downscaler = nullptr;
		std::string* quality = nullptr;
		std::string* hdrToneMapTargetGamma = nullptr;
		ToneMappingTuning::Overrides* toneTuning = nullptr;
		std::string* sdrInputTransfer = nullptr;
		std::string* outputGamma = nullptr;
		bool* hasContrastRecovery = nullptr;
		float* contrastRecovery = nullptr;
		bool* scaleOsd = nullptr;
		bool* presentEveryVsync = nullptr;
		std::string* chromaUpscaler = nullptr;
		std::string* dithering = nullptr;
		std::string* debandStrength = nullptr;
		int* subtitleHoldMs = nullptr;
		int* subtitleNearBarDistance = nullptr;
	};

	struct BillSubtitleSourcePrepPtrs
	{
		bool* valid = nullptr;
		uint64_t* generation = nullptr;
		uint64_t* sequence = nullptr;
		SubtitleBoxPadding* padding = nullptr;
	};

	struct HostBridge
	{
		void* impl = nullptr;

		SceneDetector* sceneDetector = nullptr;
		AlphaPresentationTelemetry* presentationTelemetry = nullptr;
		pl_log* log = nullptr;
		pl_d3d11* d3d11 = nullptr;
		pl_cache* cache = nullptr;
		pl_swapchain* swapchain = nullptr;
		CComPtr<IDXGISwapChain1>* vpOwnedSwapchain = nullptr;
		DXGI_FORMAT* negotiatedSwapchainFormat = nullptr;
		pl_renderer* renderer = nullptr;
		std::atomic<ULONGLONG>* libplaceboRenderStartedTick = nullptr;
		pl_tex (*textures)[2] = nullptr;
		AlphaD3D11FrameGpuTimer* gpuFrameTimer = nullptr;
		CComPtr<ID3D11DeviceContext>* renderTimingContext = nullptr;
		TemporalRenderer* temporalRenderer = nullptr;
		pl_custom_lut** displayLut = nullptr;
		LibplaceboDisplayLut::AppliedCache* displayLutCache = nullptr;
		bool* displayLutParsed = nullptr;
		bool* calibrationLutAttached = nullptr;   // CF-C LUT: Bill's per-frame "attached" flag; AfterPresent ORs in the VP stage
		std::string* displayLutPath = nullptr;
		std::string* displayLutStatus = nullptr;
		std::unique_ptr<IVideoFrameFormatter>* formatter = nullptr;
		std::mutex* formatterMutex = nullptr;
		VideoStateComPtr* formatterState = nullptr;
		LibplaceboOutput::Actual* actualOutput = nullptr;
		bool* outputResourcesRetired = nullptr;
		bool* swapchainBlit = nullptr;
		bool* suppressLimitedNegotiation = nullptr;
		HWND* videoHwnd = nullptr;
		std::atomic<double>* renderLoadDisplayRefreshHz = nullptr;
		std::mutex* renderMutex = nullptr;
		std::mutex* shaderStatusMutex = nullptr;
		std::mutex* ingressStatusMutex = nullptr;
		ConfiguredShaderRule* nlsRule = nullptr;
		NlsMappingDecision* nlsDecision = nullptr;
		double* sdrTargetNits = nullptr;
		double* sdrBlackNits = nullptr;
		bool* shaderCacheEnabled = nullptr;
		bool* nlsPreparationNoCompute = nullptr;
		std::atomic<bool>* nlsPreparationFailed = nullptr;
		uint64_t* nlsPreparationRevision = nullptr;
		std::string* nlsShaderSource = nullptr;   // the NLS user shader text (parameters applied): the motion warm-up's NLS twin
		uint64_t* pictureProcessingEpoch = nullptr;
		struct pl_render_params* renderParams = nullptr;
		struct pl_deband_params* debandParams = nullptr;
		struct pl_color_map_params* colorMapParams = nullptr;
		SubtitleBoxResult* subtitleBoxResult = nullptr;
		UINT* appliedPresentationDepth = nullptr;
		bool* configuredScreenTarget = nullptr;
		bool* automaticSourceCrop = nullptr;
		bool* fixedCropAspectConfigured = nullptr;
		double* configuredScreenAspect = nullptr;
		double* anamorphicScale = nullptr;
		std::string* verticalAlignment = nullptr;
		int* screenEdgePadding = nullptr;

		BillActiveSettingsPtrs activeSettings;
		BillSubtitleSourcePrepPtrs subtitleSourcePreparation;

		bool (*recreateSwapchain)(
			void* impl,
			bool blit,
			bool suppressLimited,
			const char* reason) = nullptr;
		void (*ensureAutoLimitedFallback)(void* impl, const char* trigger) = nullptr;
		void (*loadDisplayLutFromActive)(void* impl, bool forceReload) = nullptr;
		bool (*readR10Texture)(
			void* impl,
			ID3D11Texture2D* backbuffer,
			std::vector<uint32_t>& pixels,
			D3D11_TEXTURE2D_DESC& desc,
			std::string& err) = nullptr;
		void (*publishActiveSettingsState)(void* impl) = nullptr;
		bool (*targetIsBt2020)(const void* impl) = nullptr;
		bool (*activeDebandIsAuto)(const void* impl) = nullptr;
		void (*captureRenderedOutputIfRequested)(
			void* impl,
			ID3D11Texture2D* authoritativeBackbuffer,
			const char* presentOwner,
			uint64_t frameGeneration,
			uint64_t sourceSequence,
			const struct pl_frame& sourceImage) = nullptr;
	};

	// One-time static hook table registered at module load by LvrHostThunk.inl
	// (inside LibplaceboVideoRenderer.cpp) so VpvHostImpl.cpp can construct
	// HostBridge instances and invoke Bill's anonymous-namespace utilities
	// without pulling any VP-V state into LibplaceboVideoRenderer.cpp.
	struct LvrStaticHooks
	{
		HostBridge (*buildHostBridge)(void* impl) = nullptr;
		uint64_t (*alphaSourceFormatKey)(const VideoState& state) = nullptr;
		bool (*readUserShader)(
			const std::string& filename,
			std::string& source,
			std::string& resolvedPath,
			std::string& reason) = nullptr;
		double (*monitorDisplayConfigHz)(HWND window) = nullptr;
		std::map<std::string, std::string> (*fixedNlsParameters)(
			const ConfiguredShaderRule& rule) = nullptr;
		enum pl_color_levels (*encodingLevels)(
			LibplaceboOutput::DxgiEncoding encoding) = nullptr;
	};
}
