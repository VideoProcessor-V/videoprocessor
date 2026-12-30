// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Renderer-host shader, fallback, NLS, display-LUT reload, calibration-pattern present, and
// entrance-wiring helpers moved out of LibplaceboVideoRenderer.cpp::Impl and
// CalibrationPresentMethods.inl into a compiled VP-V unit.

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/vprenderer/FeatureTextureIdle.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutHost.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleStage.h>
#include <VP-V/segments/EntranceSegment.h>
#include <microsoft_directshow/MadVRShaderLoader.h>
#include <VP-V/modules/scaling/output/NlsMaskMapping.h>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace Vpv
{
	namespace RendererHost
	{
		void EnsureRebaseDispatch(pl_dispatch& rebaseDispatch, pl_log log, pl_d3d11 d3d11);

		void TagSlotHooks(const std::vector<const pl_hook*>& frameHooks,
			std::vector<std::pair<const pl_hook*, PipelineSlots::Id>>& frameSlotHooks,
			size_t start, PipelineSlots::Id slot);

		void EngageFallback(FallbackStatus::Registry& fallbacks, const char* id, const std::string& reason);

		void ReleaseFallback(FallbackStatus::Registry& fallbacks, const char* id);

		void SyncFallback(FallbackStatus::Registry& fallbacks, const FallbackCatalog::Decision& decision);

		CustomHookChain::Loader BuildGlslHookLoader(
			const pl_d3d11& d3d11,
			bool (*readUserShader)(const std::string&, std::string&, std::string&, std::string&));

		void MaybeReloadDisplayLut(CalibrationLutHost::Adapter& calibrationHost,
			const std::string& displayLutPath, bool calibrationLutEnabled,
			const std::function<void()>& reloadDisplayLut);

		bool PresentCalibrationPattern(CalibrationLutHost::Adapter& calibrationHost,
			pl_d3d11 d3d11, IDXGISwapChain1* vpOwnedSwapchain, pl_swapchain swapchain,
			DXGI_FORMAT negotiatedSwapchainFormat, bool outputResourcesRetired,
			const std::function<bool(ID3D11Texture2D*, std::vector<uint32_t>&, D3D11_TEXTURE2D_DESC&, std::string&)>& readR10,
			FallbackStatus::Registry& fallbacks);

		bool IsSigmaDeltaRule(const ConfiguredShaderRule& rule);

		std::vector<ConfiguredShaderRule> TemporalDitherSelection(
			const std::vector<ConfiguredShaderRule>& requested, const std::string& mode);

		struct CustomShaderStatusHost
		{
			CustomHookChain::Chain& customHooks;
			bool lowLatency = false;
			const VpvRenderer::Fields& activeSettings;
			const AdaptiveDownscale::Module& adaptiveDownscale;
			bool adaptiveNoSsimLogged = false;
			double bitrateWeightScale = 1.0;
			const AdaptiveDownscaleStage::Stage& adaptiveStage;
			const SourceResolutionMonitor::Monitor& sourceMonitor;
			const std::string& debandLogged;
			const VpDebander::Module& debander;
			const FeatureTextureIdle::Releaser& debanderIdle;
			bool detailPulseRuns = false;
			const std::string& detailPulseLogged;
			const FeatureTextureIdle::Releaser& detailPulseIdle;
			bool textureRestoreRuns = false;
			const std::string& textureRestoreLogged;
			const FeatureTextureIdle::Releaser& textureRestoreIdle;
			const std::string& textureRestoreFallback;
			std::mutex& shaderStatusMutex;
			std::vector<std::string>& activeCustomShaders;
			bool originalPathway = false;
			const std::string* detailPulseCropNote = nullptr;   // the detail pulse's crop product success line (status line only)
			const std::string* effectiveTemporalDither = nullptr;   // resolved temporal_dither mode (e.g. "off" when auto + dithering: off)
			bool debandSlotRuns = true;
		};

		void PublishCustomShaderStatus(CustomShaderStatusHost& h);

		NlsMaskMapping::Mapping KnownNlsMapping(const ConfiguredShaderRule& nlsRule,
			const std::map<std::string, std::string>& fixedParams,
			double stretchRatio, bool verticalWarp);

		void SetNlsSampling(const struct pl_hook* hook, bool catmull);

		void ComputeNlsActiveRange(bool trustedAvailable,
			int left, int top, int right, int bottom,
			int rasterW, int rasterH, bool verticalWarp,
			float cropX0, float cropY0, float cropX1, float cropY1,
			float& activeLo, float& activeHi);

		void ComputeNlsActiveRange(bool trustedAvailable,
			int left, int top, int right, int bottom,
			int rasterW, int rasterH, bool verticalWarp,
			float& activeLo, float& activeHi);

		void SetNlsActiveRange(const struct pl_hook* hook, float activeLo, float activeHi);
		void SetNlsActiveRange(const struct pl_hook* hook, float activeLo, float activeHi,
			float activeLoCross, float activeHiCross);

		bool IsNlsHook(const std::string& filename);
		bool IsNlsHook(const ConfiguredShaderRule& rule);

		std::string VpNlsSubstituteFilename(const std::string& filename);

		void CopyNlsDynamicParams(const struct pl_hook* source, const struct pl_hook* dest);

		const struct pl_hook* ResolveVpNlsHook(
			const struct pl_hook* submittedNls,
			const ConfiguredShaderRule& nlsRule,
			const std::map<std::string, std::string>& fixedParams,
			const CustomHookChain::TemplateValues& templates,
			pl_d3d11 d3d11,
			bool (*readUserShader)(const std::string&, std::string&, std::string&, std::string&),
			const struct pl_hook*& cachedHook,
			std::string& cachedKey,
			std::string& missingReason);

		// M10 runtime seam: single routing gate deciding whether the NLS hook passes through
		// untouched (Original pathway) or resolves VP-V's active-range substitute (VP-V pathway).
		template <typename ResolveFn>
		const struct pl_hook* RouteNlsHookForPathway(
			bool originalPathway,
			const struct pl_hook* submittedNls,
			ResolveFn&& resolveVpNls)
		{
			if (originalPathway || submittedNls == nullptr)
				return submittedNls;
			return resolveVpNls();
		}

		void ReleaseVpNlsHook(const struct pl_hook*& cachedHook, std::string& cachedKey, std::string& missingReason);

		// F-03: per-host VP-V NLS safe-fit latch, failed-signature reset, and PrepareNlsPipeline warm-up staging.
		void RecordVpNlsSafeFitRetry(const void* hostKey, const struct pl_hook* vpNlsHook);
		bool IsVpNlsSafeFitLatched(const void* hostKey);
		bool HasFailedVpNlsSignature(const void* hostKey);
		void ClearVpNlsSafeFit(const void* hostKey, pl_renderer renderer, pl_renderer processingRenderer);
		void ForgetVpNlsHost(const void* hostKey) noexcept;
		void StageVpNlsShaderSourceForWarmup(
			const void* hostKey,
			std::string& billNlsShaderSource,
			const ConfiguredShaderRule& nlsRule,
			const std::map<std::string, std::string>& fixedParams,
			const CustomHookChain::TemplateValues& templates,
			bool (*readUserShader)(const std::string&, std::string&, std::string&, std::string&));
		void RestoreBillNlsShaderSource(const void* hostKey, std::string& billNlsShaderSource);
		void ForgetVpNlsHostState(const void* hostKey) noexcept;
	}
}
