// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "RendererHostHelpers.h"

#include <DebugLog.h>
#include <VP-V/core/GpuAttributionPl.h>
#include <VP-V/modules/output/dither/TemporalDitherDefault.h>
#include <VP-V/modules/output/presentation/RepeatReuseGlue.h>
#include <vprenderer/NlsHookRecovery.h>
#include <unordered_map>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace Vpv
{
	namespace RendererHost
	{
		void EnsureRebaseDispatch(pl_dispatch& rebaseDispatch, pl_log log, pl_d3d11 d3d11)
		{
			if (!rebaseDispatch && d3d11 && d3d11->gpu)
			{
				rebaseDispatch = pl_dispatch_create(log, d3d11->gpu);
				if (rebaseDispatch)
					GpuAttribution::Watch(rebaseDispatch, "rebase");
			}
		}

		void TagSlotHooks(const std::vector<const pl_hook*>& frameHooks,
			std::vector<std::pair<const pl_hook*, PipelineSlots::Id>>& frameSlotHooks,
			size_t start, PipelineSlots::Id slot)
		{
			for (size_t i = start; i < frameHooks.size(); ++i)
				frameSlotHooks.emplace_back(frameHooks[i], slot);
		}

		void EngageFallback(FallbackStatus::Registry& fallbacks, const char* id, const std::string& reason)
		{
			if (fallbacks.Engage(id, reason))
				DebugLog::Log("%s", fallbacks.Heading().c_str());
		}

		void ReleaseFallback(FallbackStatus::Registry& fallbacks, const char* id)
		{
			if (fallbacks.Release(id))
				DebugLog::Log("%s", fallbacks.Heading().c_str());
		}

		void SyncFallback(FallbackStatus::Registry& fallbacks, const FallbackCatalog::Decision& decision)
		{
			if (FallbackCatalog::Sync(fallbacks, decision))
				DebugLog::Log("%s", fallbacks.Heading().c_str());
		}

		CustomHookChain::Loader BuildGlslHookLoader(
			const pl_d3d11& d3d11,
			bool (*readUserShader)(const std::string&, std::string&, std::string&, std::string&))
		{
			return {
				[readUserShader](const std::string& filename, std::string& source, std::string& reason)
				{
					std::string resolvedPath;
					return readUserShader ? readUserShader(filename, source, resolvedPath, reason) : false;
				},
				[&d3d11](const std::string& source) -> const pl_hook*
				{
					const pl_hook* hook = (d3d11 && d3d11->gpu) ? pl_mpv_user_shader_parse(d3d11->gpu, source.data(), source.size()) : nullptr;
					if (hook != nullptr)
						VpRepeatReuse::TemporalShaderRegistry::Global().Note(hook, source.data(), source.size());   // WP-24 M2
					return hook;
				},
				[](const pl_hook*& hook) {
					if (hook)
						VpRepeatReuse::TemporalShaderRegistry::Global().Forget(hook);
					pl_mpv_user_shader_destroy(&hook);
				} };
		}

		void MaybeReloadDisplayLut(CalibrationLutHost::Adapter& calibrationHost,
			const std::string& displayLutPath, bool calibrationLutEnabled,
			const std::function<void()>& reloadDisplayLut)
		{
			if (calibrationHost.LutReloadDue(displayLutPath, calibrationLutEnabled, GetTickCount64()) && reloadDisplayLut)
				reloadDisplayLut();
		}

		bool PresentCalibrationPattern(CalibrationLutHost::Adapter& calibrationHost,
			pl_d3d11 d3d11, IDXGISwapChain1* vpOwnedSwapchain, pl_swapchain swapchain,
			DXGI_FORMAT negotiatedSwapchainFormat, bool outputResourcesRetired,
			const std::function<bool(ID3D11Texture2D*, std::vector<uint32_t>&, D3D11_TEXTURE2D_DESC&, std::string&)>& readR10,
			FallbackStatus::Registry& fallbacks)
		{
			if (!d3d11 || !d3d11->gpu || !swapchain || outputResourcesRetired)
				return false;
			const CalibrationLutHost::PresentResult presented = calibrationHost.Present({ d3d11->gpu, vpOwnedSwapchain,
				swapchain, negotiatedSwapchainFormat, readR10 });
			if (presented.patchWindow.engaged)
				EngageFallback(fallbacks, presented.patchWindow.id.c_str(), presented.patchWindow.reason);
			return presented.presented;
		}

		bool IsSigmaDeltaRule(const ConfiguredShaderRule& rule)
		{
			std::string f = rule.filename;
			std::transform(f.begin(), f.end(), f.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return f.find("sigma-delta") != std::string::npos || f.find("sigma_delta") != std::string::npos;
		}

		std::vector<ConfiguredShaderRule> TemporalDitherSelection(
			const std::vector<ConfiguredShaderRule>& requested, const std::string& mode)
		{
			std::vector<ConfiguredShaderRule> out;
			bool have = false;
			for (const ConfiguredShaderRule& rule : requested)
			{
				if (IsSigmaDeltaRule(rule))
				{
					if (mode == "off" || mode == "libplacebo") continue;
					have = true;
				}
				out.push_back(rule);
			}
			if (TemporalDitherDefault::LoadsSigmaDelta(mode) && !have)
			{
				ConfiguredShaderRule rule;
				rule.name = "vp.temporal_dither";
				rule.label = "Temporal sigma-delta (VP)";
				rule.filename = "Temporal sigma-delta.glsl";
				rule.stageOrder = 90;
				out.push_back(rule);
			}
			return out;
		}

		void PublishCustomShaderStatus(CustomShaderStatusHost& h)
		{
			if (h.originalPathway)
			{
				std::lock_guard<std::mutex> guard(h.shaderStatusMutex);
				h.activeCustomShaders.clear();
				return;
			}
			auto descriptions = h.customHooks.ActiveDescriptions(h.lowLatency);
			// Owner 2026-12-05: the dither is always stated (the Original pathway keeps libplacebo's, no line).
			{
				const std::string& ditherMode =
					(h.effectiveTemporalDither && !h.effectiveTemporalDither->empty())
						? *h.effectiveTemporalDither
						: h.activeSettings.temporalDither;
				descriptions.push_back(TemporalDitherDefault::StatusLine(
					ditherMode, h.customHooks.QuantizerLoaded()));
			}
			// Stage 8-2: the blend's own line (what it is doing on this disc).
			if (h.activeSettings.adaptiveDownscale)
			{
				char line[160];
				const AdaptiveDownscale::Stats st = h.adaptiveDownscale.LastStats();
				if (h.adaptiveNoSsimLogged)
					std::snprintf(line, sizeof(line), "Adaptive downscale: needs SSimDownscaler");
				else if (!h.adaptiveDownscale.Active())
					std::snprintf(line, sizeof(line), "Adaptive downscale: idle (not downscaling)");
				else if (!st.valid)
					std::snprintf(line, sizeof(line), "Adaptive downscale: measuring");
				else
					std::snprintf(line, sizeof(line), "Adaptive downscale: grain %.2f, w %.2f%s%s", st.grainScale, st.meanW,
						h.adaptiveDownscale.LastMapState() == AdaptiveDownscale::MapState::Used ? ", grain map" :
						h.activeSettings.adaptive.grainMap ? ", no vectors (per-frame grain)" : "",
						h.bitrateWeightScale < 1.0 ? (", low bitrate x" + std::to_string(h.bitrateWeightScale).substr(0, 4)).c_str() : "");
				descriptions.push_back(line);
			}
			// Stage 8b's form and the motion-adapted blend (VP-V scaling.output: its own lines).
			for (const std::string& stageLine : h.adaptiveStage.StatusLines())
				descriptions.push_back(stageLine);
			// Stage 12: the source's effective resolution, bitrate quality and bit depth.
			descriptions.push_back(SourceResolutionMonitor::Describe(h.sourceMonitor.Read(), h.sourceMonitor.AutoRatio(),
				h.activeSettings.sourceResolution == "auto"));
			if (h.activeSettings.debandVp != "off" && h.debandSlotRuns && !h.debandLogged.empty())
			{
				std::string line = h.debandLogged;
				if (h.debander.HeldFrames() > 0)
					line += "; held along the vectors (" + std::to_string(h.debander.HeldFrames()) + " frames)";
				if (h.debanderIdle.Releases() > 0)
					line += "; textures released when idle " + std::to_string(h.debanderIdle.Releases()) + "x";
				if (!h.debander.LastRgbLumaNote().empty())
					line += "; RGB picture measured on its " + h.debander.LastRgbLumaNote();
				if (!h.debander.LastCropProductNote().empty())
					line += "; reads the shared crop products of the active picture: " + h.debander.LastCropProductNote();
				descriptions.push_back(line);
			}
			// detail_pulse_stabilise / texture_restore: one line each while they run.
			if (h.detailPulseRuns && !h.detailPulseLogged.empty())
				descriptions.push_back(h.detailPulseLogged + (h.detailPulseIdle.Releases() > 0
					? "; textures released when idle " + std::to_string(h.detailPulseIdle.Releases()) + "x" : std::string())
					+ (h.detailPulseCropNote != nullptr && !h.detailPulseCropNote->empty()
						? "; reads the shared crop products of the active picture: " + *h.detailPulseCropNote : std::string()));
			if (h.textureRestoreRuns && !h.textureRestoreLogged.empty())
				descriptions.push_back((h.textureRestoreFallback.empty()
					? h.textureRestoreLogged
					: ("Texture restore: inactive (neutral gain; shared P11 unavailable: " + h.textureRestoreFallback + ")"))
					+ (h.textureRestoreIdle.Releases() > 0
						? "; textures released when idle " + std::to_string(h.textureRestoreIdle.Releases()) + "x" : std::string()));
			std::lock_guard<std::mutex> guard(h.shaderStatusMutex);
			// F54/S5: preserve any live "HDR deband: ..." status line published by CoreSegments.
			for (const std::string& existing : h.activeCustomShaders)
			{
				if (existing.compare(0, 12, "HDR deband: ") == 0)
					descriptions.push_back(existing);
			}
			h.activeCustomShaders = descriptions;
		}

		NlsMaskMapping::Mapping KnownNlsMapping(const ConfiguredShaderRule& nlsRule,
			const std::map<std::string, std::string>& fixedParams,
			double stretchRatio, bool verticalWarp)
		{
			const std::string file = nlsRule.filename;
			const size_t slash = file.find_last_of("\\/");
			const std::string name = slash == std::string::npos ? file : file.substr(slash + 1);
			const bool plus = _stricmp(name.c_str(), "NLSPlus.glsl") == 0 ||
				_stricmp(name.c_str(), "vp_NLSPlus.glsl") == 0;
			if (!plus &&
				_stricmp(name.c_str(), "NLS.glsl") != 0 &&
				_stricmp(name.c_str(), "vp_NLS.glsl") != 0)
				return NlsMaskMapping::Mapping();
			return NlsMaskMapping::FromParameters(fixedParams, stretchRatio, verticalWarp, plus);
		}

		void SetNlsSampling(const struct pl_hook* hook, bool catmull)
		{
			for (int index = 0; hook && index < hook->num_parameters; ++index)
			{
				const struct pl_hook_par& parameter = hook->parameters[index];
				if (parameter.name && parameter.data && parameter.type == PL_VAR_FLOAT &&
					std::strcmp(parameter.name, "sampling") == 0)
					parameter.data->f = catmull ? 1.0f : 0.0f;
			}
		}

		void ComputeNlsActiveRange(bool trustedAvailable,
			int left, int top, int right, int bottom,
			int rasterW, int rasterH, bool verticalWarp,
			float cropX0, float cropY0, float cropX1, float cropY1,
			float& activeLo, float& activeHi)
		{
			activeLo = 0.0f;
			activeHi = 1.0f;
			if (!trustedAvailable || rasterW <= 0 || rasterH <= 0)
				return;
			const int start = verticalWarp ? top : left;
			const int end = verticalWarp ? bottom : right;
			const int size = verticalWarp ? rasterH : rasterW;
			const double clampedStart = static_cast<double>((std::max)(0, (std::min)(start, size)));
			const double clampedEnd = static_cast<double>((std::max)(0, (std::min)(end, size)));
			if (!(clampedEnd > clampedStart))
				return;
			// libplacebo crops renderImage.crop before //!HOOK MAIN runs, so HOOKED_size
			// spans [cropStart, cropEnd] in source-raster pixels. Fall back to the full
			// raster axis only when the crop is empty, non-finite, or degenerate.
			const double rawCropStart = verticalWarp ? static_cast<double>(cropY0) : static_cast<double>(cropX0);
			const double rawCropEnd = verticalWarp ? static_cast<double>(cropY1) : static_cast<double>(cropX1);
			const bool validCrop = std::isfinite(rawCropStart) && std::isfinite(rawCropEnd) && rawCropEnd > rawCropStart;
			const double cropStart = validCrop ? rawCropStart : 0.0;
			const double cropEnd = validCrop ? rawCropEnd : static_cast<double>(size);
			const double interStart = (std::max)(clampedStart, cropStart);
			const double interEnd = (std::min)(clampedEnd, cropEnd);
			if (!(interEnd > interStart))
				return;
			const double cropSpan = cropEnd - cropStart;
			const float lo = static_cast<float>((std::max)(0.0, (std::min)(1.0, (interStart - cropStart) / cropSpan)));
			const float hi = static_cast<float>((std::max)(0.0, (std::min)(1.0, (interEnd - cropStart) / cropSpan)));
			if (!(hi > lo))
				return;
			activeLo = lo;
			activeHi = hi;
		}

		void ComputeNlsActiveRange(bool trustedAvailable,
			int left, int top, int right, int bottom,
			int rasterW, int rasterH, bool verticalWarp,
			float& activeLo, float& activeHi)
		{
			ComputeNlsActiveRange(trustedAvailable,
				left, top, right, bottom,
				rasterW, rasterH, verticalWarp,
				0.0f, 0.0f,
				static_cast<float>(rasterW), static_cast<float>(rasterH),
				activeLo, activeHi);
		}

		void SetNlsActiveRange(const struct pl_hook* hook, float activeLo, float activeHi)
		{
			if (!hook || !hook->parameters)
				return;
			const bool valid = std::isfinite(activeLo) && std::isfinite(activeHi);
			float lo = valid ? (std::max)(0.0f, (std::min)(1.0f, activeLo)) : 0.0f;
			float hi = valid ? (std::max)(0.0f, (std::min)(1.0f, activeHi)) : 1.0f;
			if (!(hi > lo))
			{
				lo = 0.0f;
				hi = 1.0f;
			}
			for (int index = 0; index < hook->num_parameters; ++index)
			{
				const struct pl_hook_par& parameter = hook->parameters[index];
				if (!parameter.name || !parameter.data || parameter.type != PL_VAR_FLOAT)
					continue;
				if (std::strcmp(parameter.name, "active_lo") == 0)
					parameter.data->f = lo;
				else if (std::strcmp(parameter.name, "active_hi") == 0)
					parameter.data->f = hi;
			}
		}

		void SetNlsActiveRange(const struct pl_hook* hook, float activeLo, float activeHi,
			float activeLoCross, float activeHiCross)
		{
			SetNlsActiveRange(hook, activeLo, activeHi);
			if (!hook || !hook->parameters)
				return;
			const bool validCross = std::isfinite(activeLoCross) && std::isfinite(activeHiCross);
			float loCross = validCross ? (std::max)(0.0f, (std::min)(1.0f, activeLoCross)) : 0.0f;
			float hiCross = validCross ? (std::max)(0.0f, (std::min)(1.0f, activeHiCross)) : 1.0f;
			if (!(hiCross > loCross))
			{
				loCross = 0.0f;
				hiCross = 1.0f;
			}
			for (int index = 0; index < hook->num_parameters; ++index)
			{
				const struct pl_hook_par& parameter = hook->parameters[index];
				if (!parameter.name || !parameter.data || parameter.type != PL_VAR_FLOAT)
					continue;
				if (std::strcmp(parameter.name, "active_lo_cross") == 0)
					parameter.data->f = loCross;
				else if (std::strcmp(parameter.name, "active_hi_cross") == 0)
					parameter.data->f = hiCross;
			}
		}

		bool IsNlsHook(const std::string& filename)
		{
			const size_t slash = filename.find_last_of("\\/");
			const std::string name = slash == std::string::npos ? filename : filename.substr(slash + 1);
			return _stricmp(name.c_str(), "NLS.glsl") == 0 ||
				_stricmp(name.c_str(), "vp_NLS.glsl") == 0 ||
				_stricmp(name.c_str(), "NLSPlus.glsl") == 0 ||
				_stricmp(name.c_str(), "vp_NLSPlus.glsl") == 0;
		}

		bool IsNlsHook(const ConfiguredShaderRule& rule)
		{
			return IsNlsHook(rule.filename);
		}

		std::string VpNlsSubstituteFilename(const std::string& filename)
		{
			const size_t slash = filename.find_last_of("\\/");
			const std::string prefix = slash == std::string::npos ? std::string() : filename.substr(0, slash + 1);
			const std::string name = slash == std::string::npos ? filename : filename.substr(slash + 1);
			if (_stricmp(name.c_str(), "NLS.glsl") == 0)
				return prefix + "vp_NLS.glsl";
			if (_stricmp(name.c_str(), "NLSPlus.glsl") == 0)
				return prefix + "vp_NLSPlus.glsl";
			return std::string();
		}

		void CopyNlsDynamicParams(const struct pl_hook* source, const struct pl_hook* dest)
		{
			if (!source || !dest || !source->parameters || !dest->parameters || source == dest)
				return;
			for (int i = 0; i < source->num_parameters; ++i)
			{
				const struct pl_hook_par& sp = source->parameters[i];
				if (!sp.name || !sp.data || sp.type != PL_VAR_FLOAT)
					continue;
				if (std::strcmp(sp.name, "active_lo") == 0 ||
					std::strcmp(sp.name, "active_hi") == 0 ||
					std::strcmp(sp.name, "active_lo_cross") == 0 ||
					std::strcmp(sp.name, "active_hi_cross") == 0 ||
					std::strcmp(sp.name, "sampling") == 0)
					continue;
				for (int j = 0; j < dest->num_parameters; ++j)
				{
					const struct pl_hook_par& dp = dest->parameters[j];
					if (dp.name && dp.data && dp.type == PL_VAR_FLOAT && std::strcmp(sp.name, dp.name) == 0)
					{
						dp.data->f = sp.data->f;
						break;
					}
				}
			}
		}

		const struct pl_hook* ResolveVpNlsHook(
			const struct pl_hook* submittedNls,
			const ConfiguredShaderRule& nlsRule,
			const std::map<std::string, std::string>& fixedParams,
			const CustomHookChain::TemplateValues& templates,
			pl_d3d11 d3d11,
			bool (*readUserShader)(const std::string&, std::string&, std::string&, std::string&),
			const struct pl_hook*& cachedHook,
			std::string& cachedKey,
			std::string& missingReason)
		{
			if (!submittedNls || !d3d11 || !d3d11->gpu || !readUserShader)
			{
				missingReason.clear();
				return submittedNls;
			}
			const std::string subFile = VpNlsSubstituteFilename(nlsRule.filename);
			if (subFile.empty())
			{
				ReleaseVpNlsHook(cachedHook, cachedKey, missingReason);
				return submittedNls;
			}
			char tplBuf[128] = {};
			std::snprintf(tplBuf, sizeof(tplBuf), "%dx%d|%dx%d|%.6f|%.6f|%d|",
				templates.outputWidth, templates.outputHeight,
				templates.sourceWidth, templates.sourceHeight,
				templates.refreshHz, templates.sourceFps,
				templates.sigmaDeltaGrids ? 1 : 0);
			std::string key = subFile;
			key.push_back('|');
			key.append(tplBuf);
			for (const auto& kv : fixedParams)
			{
				key.append(kv.first);
				key.push_back('=');
				key.append(kv.second);
				key.push_back(';');
			}
			if (cachedKey != key)
			{
				if (cachedHook)
				{
					VpRepeatReuse::TemporalShaderRegistry::Global().Forget(cachedHook);
					pl_mpv_user_shader_destroy(&cachedHook);
				}
				cachedKey = key;
				missingReason.clear();
				std::string source;
				std::string resolvedPath;
				std::string reason;
				if (!readUserShader(subFile, source, resolvedPath, reason))
				{
					missingReason = subFile + " unavailable (" + (reason.empty() ? "not found" : reason) + ")";
				}
				else if (!CustomHookChain::ApplyTemplates(source, templates, fixedParams, reason))
				{
					missingReason = subFile + " template expansion failed (" + (reason.empty() ? "unresolved token" : reason) + ")";
				}
				else
				{
					const pl_hook* parsed = pl_mpv_user_shader_parse(d3d11->gpu, source.data(), source.size());
					if (!parsed)
					{
						missingReason = subFile + " failed to parse";
					}
					else
					{
						VpRepeatReuse::TemporalShaderRegistry::Global().Note(parsed, source.data(), source.size());
						cachedHook = parsed;
					}
				}
			}
			if (cachedHook)
			{
				CopyNlsDynamicParams(submittedNls, cachedHook);
				return cachedHook;
			}
			return submittedNls;
		}

		void ReleaseVpNlsHook(const struct pl_hook*& cachedHook, std::string& cachedKey, std::string& missingReason)
		{
			if (cachedHook)
			{
				VpRepeatReuse::TemporalShaderRegistry::Global().Forget(cachedHook);
				pl_mpv_user_shader_destroy(&cachedHook);
			}
			cachedKey.clear();
			missingReason.clear();
		}

		namespace
		{
			struct VpNlsHostState
			{
				uint64_t failedSignature = 0;
				bool safeFitLatched = false;
				bool sourceStaged = false;
				std::string stagedKey;
				std::string stagedSource;
				std::string lastAppliedSource;
				std::string savedBillSource;
			};

			std::mutex& VpNlsHostMutex()
			{
				static std::mutex m;
				return m;
			}

			std::unordered_map<const void*, VpNlsHostState>& VpNlsHostTable()
			{
				static std::unordered_map<const void*, VpNlsHostState> table;
				return table;
			}

			std::string BuildVpNlsWarmupKey(
				const std::string& subFile,
				const CustomHookChain::TemplateValues& templates,
				const std::map<std::string, std::string>& fixedParams)
			{
				char tplBuf[128] = {};
				std::snprintf(tplBuf, sizeof(tplBuf), "%dx%d|%dx%d|%.6f|%.6f|%d|",
					templates.outputWidth, templates.outputHeight,
					templates.sourceWidth, templates.sourceHeight,
					templates.refreshHz, templates.sourceFps,
					templates.sigmaDeltaGrids ? 1 : 0);
				std::string key = subFile;
				key.push_back('|');
				key.append(tplBuf);
				for (const auto& kv : fixedParams)
				{
					key.append(kv.first);
					key.push_back('=');
					key.append(kv.second);
					key.push_back(';');
				}
				return key;
			}
		}

		void RecordVpNlsSafeFitRetry(const void* hostKey, const struct pl_hook* vpNlsHook)
		{
			if (!hostKey || !vpNlsHook)
				return;
			std::lock_guard<std::mutex> lock(VpNlsHostMutex());
			VpNlsHostState& st = VpNlsHostTable()[hostKey];
			st.failedSignature = vpNlsHook->signature;
			st.safeFitLatched = true;
		}

		bool IsVpNlsSafeFitLatched(const void* hostKey)
		{
			if (!hostKey)
				return false;
			std::lock_guard<std::mutex> lock(VpNlsHostMutex());
			const auto it = VpNlsHostTable().find(hostKey);
			return it != VpNlsHostTable().end() && it->second.safeFitLatched;
		}

		bool HasFailedVpNlsSignature(const void* hostKey)
		{
			if (!hostKey)
				return false;
			std::lock_guard<std::mutex> lock(VpNlsHostMutex());
			const auto it = VpNlsHostTable().find(hostKey);
			return it != VpNlsHostTable().end() && it->second.failedSignature != 0;
		}

		void ClearVpNlsSafeFit(const void* hostKey, pl_renderer renderer, pl_renderer processingRenderer)
		{
			if (!hostKey)
				return;
			uint64_t sig = 0;
			{
				std::lock_guard<std::mutex> lock(VpNlsHostMutex());
				auto it = VpNlsHostTable().find(hostKey);
				if (it != VpNlsHostTable().end())
				{
					sig = it->second.failedSignature;
					it->second.failedSignature = 0;
					it->second.safeFitLatched = false;
				}
			}
			if (sig != 0)
			{
				NlsHookRecovery::ResetFailedHook(renderer, sig);
				if (processingRenderer && processingRenderer != renderer)
					NlsHookRecovery::ResetFailedHook(processingRenderer, sig);
			}
		}

		void StageVpNlsShaderSourceForWarmup(
			const void* hostKey,
			std::string& billNlsShaderSource,
			const ConfiguredShaderRule& nlsRule,
			const std::map<std::string, std::string>& fixedParams,
			const CustomHookChain::TemplateValues& templates,
			bool (*readUserShader)(const std::string&, std::string&, std::string&, std::string&))
		{
			if (!hostKey || !readUserShader)
				return;
			const std::string subFile = VpNlsSubstituteFilename(nlsRule.filename);
			if (subFile.empty())
			{
				RestoreBillNlsShaderSource(hostKey, billNlsShaderSource);
				return;
			}
			const std::string key = BuildVpNlsWarmupKey(subFile, templates, fixedParams);
			std::string expanded;
			{
				std::lock_guard<std::mutex> lock(VpNlsHostMutex());
				const auto it = VpNlsHostTable().find(hostKey);
				if (it != VpNlsHostTable().end() && it->second.stagedKey == key)
				{
					if (it->second.stagedSource.empty())
						return;
					expanded = it->second.stagedSource;
				}
			}
			if (expanded.empty())
			{
				std::string source;
				std::string resolvedPath;
				std::string reason;
				if (!readUserShader(subFile, source, resolvedPath, reason) ||
					!CustomHookChain::ApplyTemplates(source, templates, fixedParams, reason))
				{
					std::lock_guard<std::mutex> lock(VpNlsHostMutex());
					VpNlsHostState& st = VpNlsHostTable()[hostKey];
					st.stagedKey = key;
					st.stagedSource.clear();
					return;
				}
				expanded = std::move(source);
			}
			std::lock_guard<std::mutex> lock(VpNlsHostMutex());
			VpNlsHostState& st = VpNlsHostTable()[hostKey];
			st.stagedKey = key;
			st.stagedSource = expanded;
			if (!st.sourceStaged || billNlsShaderSource != st.lastAppliedSource)
				st.savedBillSource = billNlsShaderSource;
			if (billNlsShaderSource != st.stagedSource)
				billNlsShaderSource = st.stagedSource;
			st.lastAppliedSource = st.stagedSource;
			st.sourceStaged = true;
		}

		void RestoreBillNlsShaderSource(const void* hostKey, std::string& billNlsShaderSource)
		{
			if (!hostKey)
				return;
			std::lock_guard<std::mutex> lock(VpNlsHostMutex());
			auto it = VpNlsHostTable().find(hostKey);
			if (it == VpNlsHostTable().end())
				return;
			VpNlsHostState& st = it->second;
			if (st.sourceStaged)
			{
				if (billNlsShaderSource == st.lastAppliedSource)
					billNlsShaderSource = st.savedBillSource;
				st.sourceStaged = false;
				st.lastAppliedSource.clear();
				st.savedBillSource.clear();
			}
			st.stagedKey.clear();
			st.stagedSource.clear();
		}

		void ForgetVpNlsHostState(const void* hostKey) noexcept
		{
			if (!hostKey)
				return;
			try
			{
				std::lock_guard<std::mutex> lock(VpNlsHostMutex());
				VpNlsHostTable().erase(hostKey);
			}
			catch (...)
			{
			}
		}

		void ForgetVpNlsHost(const void* hostKey) noexcept
		{
			ForgetVpNlsHostState(hostKey);
		}
	}
}
