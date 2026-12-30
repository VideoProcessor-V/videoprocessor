// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// =========================================================================
// LvrHostSettingsAndPathway.cpp — Settings, Profile Rules & GPU Init Hooks
// =========================================================================
// Purpose:
//   Hosts VpvLvrHelpers::ApplyVpvSettingsToImpl / ConsumePendingVpvSettingsLocked,
//   S6 settings/sidecar load & rule tracking (OnProfileRuleApplied, OnSettingsLoaded),
//   GPU device creation & notification hooks (PrepareGpuDevice, OnGpuCreated,
//   OnRefreshSwitchDone, OnSubtitleWorkerWindow, TakeDisplayLut, OnShaderSelection),
//   and Vpv::Renderer settings/build/display hooks (IngressGate, unattached lock,
//   BeginThreadRuleContext, BeforeBuild/AfterBuild, BeforeDisplayChange,
//   OnVideoStateCheckRebuild, OnQueueFramePolicyUpdated, OnFrameQueueMaxSizeUpdated,
//   OnApplyApplicationState).
//
// Thread-Affinity Contract:
//   - UI / Config / VideoState thread (settings load, rule context, apply state)
//     and Render thread (PrepareGpuDevice, OnGpuCreated, ApplyVpvSettingsToImpl).
//
// TU Membership:
//   - Compiled STRICTLY into renderer DLLs (VPRenderer.dll / VPRendererBeta.dll)
//     via src/VP-V/build/VpvRendererCommon.items.props.
//   - NEVER compiled into VideoProcessor-Lib.lib.
// =========================================================================
#include <pch.h>

#include <VP-V/host/LvrHostInternal.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <VP-V/core/lib/RetiredChoiceNotice.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/modules/scaling/output/PicturePrecision.h>
#include <ProfileSectionIdentity.h>
#include <atomic>
#include <cctype>
#include <exception>
#include <iterator>
#include <map>
#include <sstream>
#include <vector>

namespace
{
	using VpvHostInternal::AlphaSourceFormatKey;
	using VpvHostInternal::ClearSceneSeamDemand;
	using VpvHostInternal::IsNativeRgbUpload;
	using VpvHostInternal::LoadTestShaderCacheOverrideOnce;
	using VpvHostInternal::OriginalPathwayOf;
	using VpvHostInternal::PerformanceCounterNow;
	using VpvHostInternal::ReadUserShader;
	using VpvHostInternal::ResolveVerticalPictureAlignment;
	using VpvHostInternal::SaveTestShaderCacheOverride;
	using VpvHostInternal::SteadyClock;

	// M3/F6/F71: Delegate accepted-config retention directly to the single shared
	// Vpv::SidecarConfig store so host, VpvProfileQueueAdvice, and DynamicDriveHost
	// never diverge across renderer rebuilds or live reloads.
	struct AcceptedVpvConfigEntry
	{
		std::shared_ptr<const ConfigFile> config;
		bool usedLegacyFallback = false;
	};

	std::string NormalizeVpvConfigStoreKey(const ConfigFile& hostConfig)
	{
		return hostConfig.GetLoadedPath();
	}

	AcceptedVpvConfigEntry LoadLastAcceptedVpvConfigEntry(const std::string& hostConfigPath)
	{
		if (hostConfigPath.empty())
			return AcceptedVpvConfigEntry{};
		ConfigFile loaded;
		bool usedLegacy = false;
		if (!Vpv::SidecarConfig::TryLoadAcceptedRuntimeConfig(hostConfigPath, loaded, &usedLegacy))
			return AcceptedVpvConfigEntry{};
		return AcceptedVpvConfigEntry{ std::make_shared<const ConfigFile>(std::move(loaded)), usedLegacy };
	}

	void StoreLastAcceptedVpvConfig(
		const std::string& hostConfigPath,
		const std::shared_ptr<const ConfigFile>& cfg,
		bool usedLegacyFallback)
	{
		if (hostConfigPath.empty() || !cfg)
			return;
		Vpv::SidecarConfig::StoreAcceptedRuntimeConfig(hostConfigPath, *cfg, usedLegacyFallback);
	}

	struct ReportedRuntimeIssue
	{
		Vpv::Schema::RuntimeConfigIssue issue;
		std::string rawValue;
	};

	void ReportRuntimeIssuesToChoices(const std::vector<ReportedRuntimeIssue>& entries)
	{
		for (size_t i = 0; i < entries.size(); ++i)
		{
			const Vpv::Schema::RuntimeConfigIssue& issue = entries[i].issue;
			const std::string& rawVal = entries[i].rawValue;
			if (issue.key.empty())
				continue;
			if (RetiredChoice::Find(issue.key, rawVal) != nullptr)
			{
				RetiredChoice::Report(issue.section, issue.key, rawVal);
				continue;
			}
			if (issue.isWarningOnly)
				continue;
			const std::string normKey = ConfigFile::NormalizeName(issue.key);
			const std::string fallbackUsed = (normKey == "active_picture_lookahead_frames")
				? std::string("auto")
				: std::string("default");
			InvalidChoice::Report(issue.section, issue.key, rawVal, fallbackUsed);
		}
	}

	// M2/F71: Validate vpv.cfg via ValidateAndCleanVpvConfigForRuntime.
	// - Startup (no prior accepted entry for this path): if syntax parses, keep cleanedVpvCfg
	//   (bad keys removed, rest active), store it as last accepted, and surface every dropped/unknown
	//   issue on screen. Unreadable syntax uses VP-V defaults.
	// - Live reload (prior accepted entry exists): any non-warning error refuses the whole
	//   changed file, retains the last accepted copy with its OWN pathway, and surfaces the reason.
	bool LoadAndValidateSidecar(
		const ConfigFile& hostConfig,
		ConfigFile& outVpvCfg,
		bool* usedLegacyOut,
		std::string* errOut,
		std::string* issueTextOut = nullptr,
		bool* retainedOnErrorOut = nullptr,
		std::vector<ReportedRuntimeIssue>* reportedIssuesOut = nullptr)
	{
		if (retainedOnErrorOut) *retainedOnErrorOut = false;
		if (issueTextOut) issueTextOut->clear();
		if (reportedIssuesOut) reportedIssuesOut->clear();
		const std::string cfgKey = NormalizeVpvConfigStoreKey(hostConfig);
		const AcceptedVpvConfigEntry existing = LoadLastAcceptedVpvConfigEntry(cfgKey);
		const bool isLiveReload = existing.config != nullptr;

		ConfigFile rawVpvCfg;
		bool usedLegacy = false;
		std::string err;
		if (!Vpv::SidecarConfig::LoadEffective(hostConfig, rawVpvCfg, &usedLegacy, &err))
		{
			if (isLiveReload)
			{
				outVpvCfg = *existing.config;
				if (usedLegacyOut) *usedLegacyOut = existing.usedLegacyFallback;
				if (errOut) *errOut = err.empty() ? std::string("vpv.cfg: failed to load sidecar configuration") : err;
				if (retainedOnErrorOut) *retainedOnErrorOut = true;
				return false;
			}
			if (usedLegacyOut) *usedLegacyOut = usedLegacy;
			if (errOut) *errOut = err.empty() ? std::string("vpv.cfg: failed to load sidecar configuration") : err;
			return false;
		}
		if (usedLegacy)
		{
			outVpvCfg = std::move(rawVpvCfg);
			if (usedLegacyOut) *usedLegacyOut = true;
			if (errOut) errOut->clear();
			return true;
		}
		ConfigFile cleanedVpvCfg;
		std::vector<Vpv::Schema::RuntimeConfigIssue> issues;
		const bool valid = Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(
			rawVpvCfg, cleanedVpvCfg, issues);
		if (reportedIssuesOut && !issues.empty())
		{
			reportedIssuesOut->reserve(issues.size());
			for (size_t i = 0; i < issues.size(); ++i)
			{
				std::string rawVal;
				if (!issues[i].section.empty() && !issues[i].key.empty())
					rawVpvCfg.TryGetString(issues[i].section, issues[i].key, rawVal);
				reportedIssuesOut->push_back(ReportedRuntimeIssue{ issues[i], std::move(rawVal) });
			}
		}
		const std::string formatted = issues.empty()
			? std::string()
			: Vpv::SidecarConfig::FormatRuntimeConfigIssues(issues);
		if (!valid && isLiveReload)
		{
			const std::string detail = formatted.empty()
				? std::string("vpv.cfg: invalid configuration value")
				: ("vpv.cfg: " + formatted);
			// VPV-FALLBACK vpv-sidecar-load: live reload validation error refuses whole file and retains last accepted config & pathway
			DebugLog::Log("vpv.cfg: live reload rejected; retaining last accepted config: %s", detail.c_str());
			outVpvCfg = *existing.config;
			if (usedLegacyOut) *usedLegacyOut = existing.usedLegacyFallback;
			if (errOut) *errOut = detail;
			if (issueTextOut) *issueTextOut = detail;
			if (retainedOnErrorOut) *retainedOnErrorOut = true;
			return false;
		}
		outVpvCfg = std::move(cleanedVpvCfg);
		if (!formatted.empty())
		{
			const std::string detail = "vpv.cfg: " + formatted;
			if (issueTextOut) *issueTextOut = detail;
			// VPV-FALLBACK vpv-sidecar-load: startup bad keys dropped individually (rest kept) or unknown-key warning surfaced
			DebugLog::Log(valid ? "vpv.cfg warning: %s" : "vpv.cfg startup cleaned invalid entries: %s", detail.c_str());
		}
		if (usedLegacyOut) *usedLegacyOut = false;
		if (errOut) errOut->clear();
		return true;
	}
}

namespace VpvLvrHelpers
{
	void RestoreBillParamsForOriginalPathway(VpvHostAccess::ImplState& s)
	{
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
		s.renderParams.output_fbo_float32 = false;
#endif
#if defined(PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH)
		s.bill.colorMapParams.vpv_identity_pq_passthrough = false;
#endif
#if defined(PL_VPV_LIMITED_RANGE_BTB_WTW_SWITCH)
		pl_vpv_set_limited_range_btb_wtw(false);
#endif
#if defined(PL_VPV_DARK_SCENE_PEAK_CLAMP_SWITCH)
		pl_vpv_set_dark_scene_peak_clamp(false);
#endif
		if (!s.debandYieldedToVp && s.billDebandCaptured && s.hasBillDebandGrain &&
			s.renderParams.deband_params == &s.debandParams)
		{
			s.debandParams.grain = s.billDebandGrain;
			s.hasBillDebandGrain = false;
		}
		if (s.vpvChromaOverrideApplied)
		{
			std::string err;
			if (Vpv::RenderParameters::ApplyBillChromaUpscaler(
				s.preOverrideBillChromaUpscaler, s.renderParams, err))
			{
				s.vpvChromaOverrideApplied = false;
				s.lastFailedChromaRestoreValue.clear();
				s.lastFailedChromaRestoreErr.clear();
			}
			else
			{
				++s.vpvChromaRestoreFailures;
				if (s.lastFailedChromaRestoreValue != s.preOverrideBillChromaUpscaler ||
					s.lastFailedChromaRestoreErr != err)
				{
					s.lastFailedChromaRestoreValue = s.preOverrideBillChromaUpscaler;
					s.lastFailedChromaRestoreErr = err;
					DebugLog::Log("VP-V: failed to restore Bill chroma upscaler '%s' (%s)",
						s.preOverrideBillChromaUpscaler.c_str(), err.c_str());
				}
			}
		}
		FrameQuiet::Deferred::ForThisThread().OriginalFrame(s.d3d11 ? s.d3d11->gpu : nullptr);
		s.SyncFallback(FallbackCatalog::NativeReadback(0, 0));
	}

	// Original restores Bill's projected deband exactly (the snapshot), never the VP-V-graded grain.
	void ApplyVpvSettingsToImpl(
		VpvHostAccess::ImplState& s,
		const RendererSettingsExtension& nextVpv)
	{
		const bool wasOriginal = s.pipelineSlots.OriginalPathway();
		RendererSettingsExtension effectiveVpv = nextVpv;
		if (s.unattachedOriginalLock.load(std::memory_order_acquire))
		{
			effectiveVpv = RendererSettingsExtension{};
			effectiveVpv.pipelineOriginalPathway = true;
			effectiveVpv.sceneCameraModel = false;
		}
		else
		{
			s.configuredVpvSettings = nextVpv;
			s.hasConfiguredVpvSettings = true;
		}
		if (effectiveVpv.renderAhead && !s.vpvSettings.renderAhead)
			s.renderAheadEpoch.Invalidate();
		if (effectiveVpv.outputDepth != s.vpvSettings.outputDepth)
			s.InvalidateOutputDepthCache();
		const VpSkeleton::Admission::LatencyMode effLatForEpoch =
			(!effectiveVpv.pipelineOriginalPathway &&
			 effectiveVpv.latencyMode == VpSkeleton::Admission::LatencyMode::Standard &&
			 s.EffectiveLowLatency())
			? ((s.queueAheadCapacity.load(std::memory_order_acquire) <= 0)
				? VpSkeleton::Admission::LatencyMode::Competitive
				: VpSkeleton::Admission::LatencyMode::Games)
			: effectiveVpv.latencyMode;
		const bool tdActiveForEpoch = !effectiveVpv.pipelineOriginalPathway &&
			effectiveVpv.temporalDetail != "off" &&
			!TdV2::TdHostConnection::HasTemporalDetailSlotOff(&effectiveVpv) &&
			effLatForEpoch != VpSkeleton::Admission::LatencyMode::Competitive &&
			!(effLatForEpoch == VpSkeleton::Admission::LatencyMode::Games && !effectiveVpv.tdGamesMode);
		const int tdAheadForEpoch = (!tdActiveForEpoch || VpQueueTiming::IsLowLatencyMode(effLatForEpoch))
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
		++s.pictureProcessingEpoch;
		s.UpdatePipelineSlots(s.vpvSettings);
		if (s.pipelineSlots.OriginalPathway() && s.ownerRenderer)
			if (auto* const rsCal = VpvHostStore::FindRenderer(s.ownerRenderer))
				rsCal->EndCalibrationPatternsForTeardown(&s);
		s.RefreshDebandYield(s.pipelineSlots.OriginalPathway());
		if (!s.pipelineSlots.OriginalPathway())
		{
			if (wasOriginal)
			{
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				s.renderParams.output_fbo_float32 = PicturePrecision::FboFloat32(s.vpvSettings.fboFloat32);
#endif
				if (!s.preOverrideBillChromaUpscaler.empty() &&
					s.activeSettings.chromaUpscaler != s.preOverrideBillChromaUpscaler)
				{
					std::string err;
					if (Vpv::RenderParameters::ApplyBillChromaUpscaler(
						s.activeSettings.chromaUpscaler, s.renderParams, err))
					{
						s.vpvChromaOverrideApplied = true;
						s.lastFailedChromaRestoreValue.clear();
						s.lastFailedChromaRestoreErr.clear();
					}
				}
			}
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
					if (s.hasBillDebandGrain && !s.debandYieldedToVp)
					{
						s.debandParams.grain = s.billDebandGrain;
						s.hasBillDebandGrain = false;
					}
				}
				else
				{
					if (!s.hasBillDebandGrain && !s.debandYieldedToVp)
					{
						s.billDebandGrain = s.debandParams.grain;
						s.hasBillDebandGrain = true;
					}
					s.debandParams.grain = 0.0f;
				}
				s.renderParams.deband_params = &s.debandParams;
			}
			s.ApplyYieldedDebandGrainPolicy();
		}
		else
		{
			if (s.renderParams.color_adjustment == &s.colorAdjustment)
				s.renderParams.color_adjustment = nullptr;
			RestoreBillParamsForOriginalPathway(s);
		}
		s.vpv.calibration.calibrationStatusAvailable = false;
		s.edgeBlanking = s.vpvSettings.edgeBlanking;
		s.edgeBlankingLogged = false;
		s.hasEdgeBlankedCrop = false;
		s.CaptureApplySettings();
		if (s.pipelineSlots.OriginalPathway())
			s.ResetEntrancePlan();
		const bool curBillDebandExplicit = s.billDebandExplicit.load(std::memory_order_acquire);
		{
			std::lock_guard<std::mutex> lock(s.publishedVpvMutex);
			s.publishedVpvSettings = s.vpvSettings;
			s.publishedOriginalPathway = s.pipelineSlots.OriginalPathway();
			s.publishedBillDebandExplicit = curBillDebandExplicit;
			s.publishedVpvAvailable = true;
		}
		{
			std::lock_guard<std::mutex> lock(s.pendingVpvMutex);
			if (!s.hasPendingBillDebandExplicit && !s.hasLatestBillDebandExplicit)
			{
				s.latestBillDebandExplicit = curBillDebandExplicit;
				s.hasLatestBillDebandExplicit = true;
			}
		}
	}

	void ConsumePendingVpvSettingsLocked(VpvHostAccess::ImplState& s)
	{
		RendererSettingsExtension pending;
		bool havePending = false;
		bool pendingBillDebandExplicit = true;
		bool havePendingBillDebandExplicit = false;
		{
			std::lock_guard<std::mutex> lock(s.pendingVpvMutex);
			if (s.hasPendingVpvSettings)
			{
				pending = s.pendingVpvSettings;
				s.hasPendingVpvSettings = false;
				havePending = true;
			}
			if (s.hasPendingBillDebandExplicit)
			{
				pendingBillDebandExplicit = s.pendingBillDebandExplicit;
				s.hasPendingBillDebandExplicit = false;
				s.latestBillDebandExplicit = pendingBillDebandExplicit;
				s.hasLatestBillDebandExplicit = true;
				havePendingBillDebandExplicit = true;
			}
		}
		if (havePendingBillDebandExplicit)
		{
			s.billDebandExplicit.store(pendingBillDebandExplicit, std::memory_order_release);
			s.RecomputeBillDebandEligibility();
		}
		if (havePending)
		{
			ApplyVpvSettingsToImpl(s, pending);
		}
		else if (havePendingBillDebandExplicit)
		{
			const bool orig = s.pipelineSlots.OriginalPathway();
			s.RefreshDebandYield(orig);
			if (!orig)
			{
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
			std::lock_guard<std::mutex> lock(s.publishedVpvMutex);
			s.publishedBillDebandExplicit = s.billDebandExplicit.load(std::memory_order_acquire);
		}
	}

	struct ExplicitBillOverrides
	{
		bool chromaExplicit = false;
		bool ditheringExplicit = false;
		bool debandExplicit = false;
		bool usedInMemoryFallback = false;
	};

	// OD-2 2026-12-05: determine which Bill keys are EXPLICIT in the host VideoProcessor.cfg (base or a
	// matched rule section). Scan the raw file at config.GetLoadedPath() so keys synthesized in memory by
	// Bill's QualityProfileMigration::Apply (such as [vprenderer.scaling.default] dithering: blue_noise or
	// deband_strength: default) are never mistaken for an explicit user choice.
	ExplicitBillOverrides ScanExplicitBillOverrides(
		const ConfigFile& config,
		const std::vector<std::string>& matchedSections)
	{
		enum class DebandTriState
		{
			Unset,
			Auto,
			Explicit
		};
		struct RawSectionKeys
		{
			std::string debandStrength;
			std::string deband;
			bool hasDebandStrength = false;
			bool hasDeband = false;
			bool hasChromaKey = false;
			bool chromaNonEmpty = false;
			bool hasDitheringKey = false;
			bool ditheringNonEmpty = false;
		};

		// Mirror QualityProfileMigration::Variants(order, "vprenderer"): a single
		// non-child variant label "vprenderer.<name>" (no extra '.', not a child namespace).
		auto isRenderingVariant = [](const std::string& normSec) -> bool {
			if (normSec.size() <= 11 || normSec.compare(0, 11, "vprenderer.") != 0)
				return false;
			const std::string rest = normSec.substr(11);
			return rest.find('.') == std::string::npos &&
				!RendererProfileConfig::IsRendererChildNamespace(rest);
		};
		auto isRenderingSection = [&](const std::string& normSec) -> bool {
			return normSec == "vprenderer" || isRenderingVariant(normSec);
		};
		auto isSingleLabelScalingSection = [](const std::string& normSec) -> bool {
			if (normSec == "vprenderer.scaling")
				return true;
			if (normSec.compare(0, 19, "vprenderer.scaling.") != 0)
				return false;
			const std::string suffix = normSec.substr(19);
			return !suffix.empty() && suffix.find('.') == std::string::npos;
		};
		auto debandStrengthTriStateOfValue = [](const std::string& normVal) -> DebandTriState {
			if (normVal == "auto")
				return DebandTriState::Auto;
			if (normVal == "off" || normVal == "light" || normVal == "default")
				return DebandTriState::Explicit;
			return DebandTriState::Unset;
		};
		auto debandLegacyTriStateOfValue = [](const std::string& normVal) -> DebandTriState {
			if (normVal == "auto")
				return DebandTriState::Auto;
			if (normVal == "1" || normVal == "0" || normVal == "true" || normVal == "false" ||
				normVal == "yes" || normVal == "no" || normVal == "on" || normVal == "off")
			{
				return DebandTriState::Explicit;
			}
			return DebandTriState::Unset;
		};

		ExplicitBillOverrides result{};
		// Mirror Bill's two independent fields (settings.debandStrength and settings.deband) per
		// LibplaceboVideoRenderer.cpp:2036-2042, 2470-2476 and LibplaceboRenderParameters.cpp:259-285:
		// runtime deband updates legacyState only, whereas runtime deband_strength updates both
		// states. Migrated rendering sections are materialized onto their target scaling section via
		// overlayMigratedRendering before calling applyRawSection once.
		DebandTriState strengthState = DebandTriState::Unset;
		DebandTriState legacyState = DebandTriState::Unset;
		auto overlayMigratedRendering = [](RawSectionKeys& effective, const RawSectionKeys& src) {
			// Mirror QualityProfileMigration::Build:268-282, 294-295, 313: deband is promoted
			// into deband_strength only when deband_strength is empty (bool tokens map to
			// default/off; auto, light, default, and invalid tokens pass through verbatim), then
			// overwrites effective.debandStrength without touching effective.deband.
			if (src.chromaNonEmpty)
				effective.chromaNonEmpty = true;
			if (src.ditheringNonEmpty)
				effective.ditheringNonEmpty = true;
			std::string srcStrength;
			if (!src.debandStrength.empty())
			{
				srcStrength = src.debandStrength;
			}
			else if (!src.deband.empty())
			{
				if (src.deband == "on" || src.deband == "true" || src.deband == "yes" || src.deband == "1")
					srcStrength = "default";
				else if (src.deband == "off" || src.deband == "false" || src.deband == "no" || src.deband == "0")
					srcStrength = "off";
				else
					srcStrength = src.deband;
			}
			if (!srcStrength.empty())
			{
				effective.debandStrength = srcStrength;
				effective.hasDebandStrength = true;
			}
		};
		auto applyRawSection = [&](const RawSectionKeys& sec) {
			if (sec.chromaNonEmpty)
				result.chromaExplicit = true;
			if (sec.ditheringNonEmpty)
				result.ditheringExplicit = true;
			const DebandTriState legacy = debandLegacyTriStateOfValue(sec.deband);
			if (legacy != DebandTriState::Unset)
				legacyState = legacy;
			const DebandTriState strength = debandStrengthTriStateOfValue(sec.debandStrength);
			if (strength != DebandTriState::Unset)
			{
				strengthState = strength;
				legacyState = strength;
			}
		};

		const std::string hostPath = config.GetLoadedPath();
		std::string rawBytes;
		bool haveRawStream = false;
#if defined(_WIN32)
		if (!hostPath.empty())
			haveRawStream = Vpv::SidecarConfig::ReadConfigRawBytesW(
				Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(hostPath), rawBytes);
#else
		std::ifstream rawFileIn;
		if (!hostPath.empty())
			rawFileIn.open(hostPath, std::ios::binary);
		if (rawFileIn.is_open())
		{
			rawBytes.assign((std::istreambuf_iterator<char>(rawFileIn)), std::istreambuf_iterator<char>());
			haveRawStream = true;
		}
#endif
		std::istringstream rawFile(rawBytes);
		if (haveRawStream)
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
			// Track last-write-wins values per raw section (blank erases the key, empty [] resets
			// currentSection, BOM/comments match ConfigFile::Load), then fold in Bill's effective
			// precedence order so a higher-precedence Auto clears a lower-precedence Explicit and
			// QualityProfileMigration::Build ownership transfers are mirrored verbatim.
			std::map<std::string, RawSectionKeys> rawSections;
			std::vector<std::string> rawSectionOrder;
			std::set<std::string> rawSectionsSeen;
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
				if (trimmed.front() == '[' && trimmed.back() == ']' && trimmed.size() >= 2)
				{
					currentSection = ConfigFile::NormalizeName(trimmed.substr(1, trimmed.size() - 2));
					if (!currentSection.empty() && rawSectionsSeen.insert(currentSection).second)
					{
						rawSectionOrder.push_back(currentSection);
						rawSections[currentSection];
					}
					continue;
				}
				if (currentSection.empty())
					continue;
				const size_t sep = trimmed.find_first_of(":=");
				if (sep == std::string::npos)
					continue;
				const std::string key = ConfigFile::NormalizeName(trimmed.substr(0, sep));
				const std::string val = ConfigFile::Trim(trimmed.substr(sep + 1));
				RawSectionKeys& secKeys = rawSections[currentSection];
				if (key == "deband_strength")
				{
					const std::string normVal = ConfigFile::NormalizeName(val);
					secKeys.hasDebandStrength = true;
					if (normVal.empty())
						secKeys.debandStrength.clear();
					else
						secKeys.debandStrength = normVal;
				}
				else if (key == "deband")
				{
					const std::string normVal = ConfigFile::NormalizeName(val);
					secKeys.hasDeband = true;
					if (normVal.empty())
						secKeys.deband.clear();
					else
						secKeys.deband = normVal;
				}
				else if (key == "chroma_upscaler")
				{
					secKeys.hasChromaKey = true;
					secKeys.chromaNonEmpty = !val.empty();
				}
				else if (key == "dithering")
				{
					secKeys.hasDitheringKey = true;
					secKeys.ditheringNonEmpty = !val.empty();
				}
			}

			// Mirror QualityProfileMigration::Build (lines 243-246): rendering[0] is literal
			// [vprenderer] if present in the raw file, else the first named [vprenderer.<first>]
			// variant in file order (excluding child namespaces and nested dotted names).
			const bool rawHasVprendererRoot = rawSectionsSeen.count("vprenderer") != 0;
			bool rawHasAnyScalingSection = false;
			for (const std::string& sec : rawSectionOrder)
			{
				if (isSingleLabelScalingSection(sec))
				{
					rawHasAnyScalingSection = true;
					break;
				}
			}
			std::string rawRenderingFirst;
			if (rawHasVprendererRoot)
			{
				rawRenderingFirst = "vprenderer";
			}
			else
			{
				for (const std::string& sec : rawSectionOrder)
				{
					if (isRenderingVariant(sec))
					{
						rawRenderingFirst = sec;
						break;
					}
				}
			}

			auto applyRawSectionByName = [&](const std::string& normSec) {
				const auto it = rawSections.find(normSec);
				if (it == rawSections.end())
					return;
				applyRawSection(it->second);
			};

			bool sawScalingSection = false;
			for (const std::string& section : matchedSections)
			{
				if (isSingleLabelScalingSection(ConfigFile::NormalizeName(section)))
				{
					sawScalingSection = true;
					break;
				}
			}

			// 1. Base sections in RendererConfigView::TryGetDisplayString precedence order.
			// When literal [vprenderer] exists, QualityProfileMigration::Build:291-322 moves its
			// processing keys to scaling sections and removes them from [vprenderer]; legacy
			// display bases are ignored by RendererConfigView. Because Build:320-321 erases those
			// keys from rawRenderingFirst (both literal [vprenderer] and [vprenderer.<first>]),
			// if no scaling section matched (and for [vprenderer.<first>], no legacy display base
			// exists), fold only deband from rawRenderingFirst as fail-safe for partial-snapshot
			// reloads so non-scaling overrides (e.g. color/output) still apply over it.
			const bool hasLegacyDisplayBase =
				rawSectionsSeen.count("vpvr.display") != 0 ||
				rawSectionsSeen.count("display") != 0 ||
				rawSectionsSeen.count("libplacebo") != 0;
			if (!rawHasVprendererRoot && hasLegacyDisplayBase)
			{
				if (rawSectionsSeen.count("vpvr.display") != 0)
				{
					applyRawSectionByName("vpvr.display");
				}
				else
				{
					// Merge [display] over [libplacebo] per key to mirror RendererConfigView::TryGetDisplayString
					// followed by ReadAutoToggle("deband") then ApplyDebandStrength("deband_strength").
					const auto dispIt = rawSections.find("display");
					const auto libIt = rawSections.find("libplacebo");
					if (dispIt != rawSections.end() || libIt != rawSections.end())
					{
						RawSectionKeys merged{};
						if (libIt != rawSections.end())
							merged = libIt->second;
						if (dispIt != rawSections.end())
						{
							if (dispIt->second.hasDeband)
							{
								merged.hasDeband = true;
								merged.deband = dispIt->second.deband;
							}
							if (dispIt->second.hasDebandStrength)
							{
								merged.hasDebandStrength = true;
								merged.debandStrength = dispIt->second.debandStrength;
							}
							if (dispIt->second.hasChromaKey)
							{
								merged.hasChromaKey = true;
								merged.chromaNonEmpty = dispIt->second.chromaNonEmpty;
							}
							if (dispIt->second.hasDitheringKey)
							{
								merged.hasDitheringKey = true;
								merged.ditheringNonEmpty = dispIt->second.ditheringNonEmpty;
							}
						}
						applyRawSection(merged);
					}
				}
			}
			else if (!sawScalingSection && !rawRenderingFirst.empty())
			{
				const auto renderIt = rawSections.find(rawRenderingFirst);
				if (renderIt != rawSections.end())
				{
					RawSectionKeys eff{};
					overlayMigratedRendering(eff, renderIt->second);
					// When no scaling section matched, Build:320-321 erased chroma_upscaler,
					// dithering, deband, and deband_strength from rawRenderingFirst (both literal
					// [vprenderer] and [vprenderer.<first>]), so Bill's LoadRendererSettings never
					// applies its migrated chroma/dithering keys. Fold only deband as fail-safe for
					// partial-snapshot reloads and clear chroma/dithering to avoid spurious
					// billChoicesReplaced notices for untouched Bill defaults.
					eff.chromaNonEmpty = false;
					eff.ditheringNonEmpty = false;
					applyRawSection(eff);
				}
			}

			// 2. Matched sections in application order, mirroring QualityProfileMigration::Build:286-322:
			//    - For [vprenderer.scaling] or [vprenderer.scaling.<suffix>] (single non-dotted label):
			//      raw scaling section < rendering[0] < [vprenderer.<suffix>] (when present and distinct).
			//      If any raw single-label scaling section existed (or for a non-default synthesized
			//      [vprenderer.scaling.<suffix>] from Build:309), Build did not copy rendering[0] into it
			//      and ApplyAutomaticProfiles skips baselineRule.
			//    - Rendering sections ([vprenderer] / [vprenderer.<name>]) have all four keys erased
			//      by Build:320-321, so they never supply them directly outside scaling migration.
			for (const std::string& section : matchedSections)
			{
				const std::string normSec = ConfigFile::NormalizeName(section);
				if (normSec.empty())
					continue;
				if (normSec == "vprenderer.scaling")
				{
					RawSectionKeys effective{};
					const auto baseIt = rawSections.find(normSec);
					if (baseIt != rawSections.end())
						effective = baseIt->second;
					if (!rawRenderingFirst.empty())
					{
						const auto renderIt = rawSections.find(rawRenderingFirst);
						if (renderIt != rawSections.end())
							overlayMigratedRendering(effective, renderIt->second);
					}
					applyRawSection(effective);
				}
				else if (normSec.compare(0, 19, "vprenderer.scaling.") == 0)
				{
					const std::string suffix = normSec.substr(19);
					RawSectionKeys effective{};
					const auto baseIt = rawSections.find(normSec);
					if (baseIt != rawSections.end())
						effective = baseIt->second;
					if (!suffix.empty() && suffix.find('.') == std::string::npos)
					{
						if (!rawRenderingFirst.empty() &&
							(rawSectionsSeen.count(normSec) != 0 ||
							 (!rawHasAnyScalingSection && normSec == "vprenderer.scaling.default")))
						{
							const auto renderIt = rawSections.find(rawRenderingFirst);
							if (renderIt != rawSections.end())
								overlayMigratedRendering(effective, renderIt->second);
						}
						if (!RendererProfileConfig::IsRendererChildNamespace(suffix))
						{
							const std::string aliasSec = "vprenderer." + suffix;
							if (aliasSec != rawRenderingFirst)
							{
								const auto aliasIt = rawSections.find(aliasSec);
								if (aliasIt != rawSections.end())
									overlayMigratedRendering(effective, aliasIt->second);
							}
						}
					}
					applyRawSection(effective);
				}
				else if (!isRenderingSection(normSec))
				{
					applyRawSectionByName(normSec);
				}
			}
		}
		else
		{
			result.usedInMemoryFallback = true;
			if (!hostPath.empty())
			{
				// VPV-FALLBACK vpv-sidecar-load: host config disk read unavailable; checking explicit Bill overrides from in-memory config
				DebugLog::Log(
					"vpv.cfg: unable to open host config '%s' to check explicit Bill overrides; falling back to in-memory config",
					hostPath.c_str());
			}
			else
			{
				// VPV-FALLBACK vpv-sidecar-load: host config has no loaded path; checking explicit Bill overrides from in-memory config
				DebugLog::Log(
					"vpv.cfg: host config has no loaded path to check explicit Bill overrides; falling back to in-memory config");
			}
			const RendererConfigView view(config);
			std::string raw;
			RawSectionKeys baseKeys{};
			if (view.TryGetDisplayString("chroma_upscaler", raw))
				baseKeys.chromaNonEmpty = !ConfigFile::Trim(raw).empty();
			if (view.TryGetDisplayString("dithering", raw))
				baseKeys.ditheringNonEmpty = !ConfigFile::Trim(raw).empty();
			if (view.TryGetDisplayString("deband", raw))
				baseKeys.deband = ConfigFile::NormalizeName(raw);
			if (view.TryGetDisplayString("deband_strength", raw))
				baseKeys.debandStrength = ConfigFile::NormalizeName(raw);
			applyRawSection(baseKeys);
			for (const std::string& section : matchedSections)
			{
				RawSectionKeys secKeys{};
				if (config.TryGetString(section, "chroma_upscaler", raw))
					secKeys.chromaNonEmpty = !ConfigFile::Trim(raw).empty();
				if (config.TryGetString(section, "dithering", raw))
					secKeys.ditheringNonEmpty = !ConfigFile::Trim(raw).empty();
				if (config.TryGetString(section, "deband", raw))
					secKeys.deband = ConfigFile::NormalizeName(raw);
				if (config.TryGetString(section, "deband_strength", raw))
					secKeys.debandStrength = ConfigFile::NormalizeName(raw);
				applyRawSection(secKeys);
			}
		}
		result.debandExplicit = (strengthState == DebandTriState::Explicit) ||
			(legacyState == DebandTriState::Explicit);
		return result;
	}

	// F15 / F109 / S8: shared ordering implementation lives in Vpv::ProfileRules::OrderSidecarSectionsForApply.
	using SidecarSectionApplyEntry = Vpv::ProfileRules::SidecarSectionApplyEntry;
	using Vpv::ProfileRules::OrderSidecarSectionsForApply;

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
	std::string& dithering,
	int& subtitleHoldMs,
	int& subtitleNearBarDistance)
{
	auto& staging = VpvHostStore::ThreadSettings();
	staging.billDebandExplicit = true;

	staging.preOverridePresentEveryVsync = presentEveryVsync;
	staging.preOverrideChromaUpscaler = chromaUpscaler;
	staging.preOverrideDithering = dithering;
	staging.preOverrideSubtitleHoldMs = subtitleHoldMs;
	staging.preOverrideSubtitleNearBarDistance = subtitleNearBarDistance;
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
		ext.sceneCameraModel = false;
		staging.lastLoaded = ext;
		staging.customShaderParams.reset();
		staging.hasLastLoaded = true;
		return;
	}

	// Rule 1 (A7): register the loaded host config path as active for unsplit mixed-config extraction.
	if (!config.GetLoadedPath().empty())
		Vpv::SidecarConfig::RegisterActiveHostConfigPath(config.GetLoadedPath());

	// Clear stale process-wide invalid/retired choice notices on each settings load so fixed
	// values release their fallback notices instead of persisting for the lifetime of the process.
	InvalidChoice::ResetSession();
	RetiredChoice::ResetSession();

	ConfigFile vpvConfig;
	bool usedLegacyFallback = false;
	std::string sidecarErr;
	std::string sidecarIssueText;
	bool usedRetainedOnError = false;
	std::vector<ReportedRuntimeIssue> sidecarReportedIssues;
	const std::string settingsCfgKey = NormalizeVpvConfigStoreKey(config);
	bool sidecarOk = LoadAndValidateSidecar(
		config, vpvConfig, &usedLegacyFallback, &sidecarErr, &sidecarIssueText, &usedRetainedOnError, &sidecarReportedIssues);
	if (!sidecarReportedIssues.empty())
		ReportRuntimeIssuesToChoices(sidecarReportedIssues);
	if (sidecarOk)
	{
		StoreLastAcceptedVpvConfig(
			settingsCfgKey, std::make_shared<const ConfigFile>(vpvConfig), usedLegacyFallback);
	}
	else if (usedRetainedOnError)
	{
		// Preserve the last-accepted copy (and its OWN pathway).
		sidecarOk = true;
	}

	RendererSettingsExtension ext{};
	if (!sidecarErr.empty())
	{
		ext.pipelineSettingsProblems += sidecarErr + "; ";
		// VPV-FALLBACK vpv-sidecar-load: existing vpv.cfg load/parse/value error keeps last accepted config & pathway (or VP-V defaults)
		DebugLog::Log(
			"vpv.cfg: OnSettingsLoaded rejected sidecar config; %s: %s",
			usedRetainedOnError ? "retaining last accepted config and its pathway" : "staying in VP-V with defaults",
			sidecarErr.c_str());
	}
	else if (!sidecarIssueText.empty())
	{
		ext.pipelineSettingsProblems += sidecarIssueText + "; ";
	}
	if (sidecarOk)
	{
		RendererSettingsHooks::ReadBase(vpvConfig, ext);
		// MUST-FIX #1: when retaining a last-accepted copy on live-reload error, keep THAT copy's own pathway.
		const size_t problemsBeforeEarlyGlobal = ext.pipelineSettingsProblems.size();
		RendererExtension::SettingsLoadContext earlyGlobalCtx;
		earlyGlobalCtx.settings = &ext;
		earlyGlobalCtx.phase = RendererExtension::SettingsPhase::ReadGlobal;
		earlyGlobalCtx.config = &vpvConfig;
		RendererExtension::SettingsLoad(earlyGlobalCtx);
		// Second ReadGlobal runs below after profile sections; drop problems appended here so each invalid key is reported once.
		ext.pipelineSettingsProblems.resize(problemsBeforeEarlyGlobal);
	}
	else
	{
		// F6 (Owner 2026-12-24): damaged vpv.cfg stays in VP-V with VP-V defaults (never drops to Original).
		// CAMERA-BUILD-SPEC-2 s2.4/s9.3: unreadable settings file explicitly sets camera_model off (never inherits default on).
		ext.pipelineOriginalPathway = false;
		ext.sceneCameraModel = false;
		if (sidecarErr.empty())
		{
			const std::string detail("vpv.cfg: failed to load sidecar configuration");
			ext.pipelineSettingsProblems += detail + "; ";
			// VPV-FALLBACK vpv-sidecar-load: existing vpv.cfg load/parse error keeps VP-V defaults and surfaces exact error
			DebugLog::Log(
				"vpv.cfg: OnSettingsLoaded rejected sidecar config; staying in VP-V with defaults: %s",
				detail.c_str());
		}
	}

	std::vector<std::string> matchedHostSections;
	matchedHostSections.reserve(staging.matchedRules.size());
	for (const auto& rule : staging.matchedRules)
	{
		if (rule.config == &config)
			matchedHostSections.push_back(rule.section);
	}
	const VpvLvrHelpers::ExplicitBillOverrides explicitBill =
		VpvLvrHelpers::ScanExplicitBillOverrides(config, matchedHostSections);
	const bool billChromaExplicit = explicitBill.chromaExplicit;
	const bool billDitheringExplicit = explicitBill.ditheringExplicit;
	const bool billDebandExplicit = explicitBill.debandExplicit;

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

	auto acceptBoundedInt = [](const std::string& raw, int minimum, int maximum, int& dst) -> bool {
		try
		{
			const std::string trimmed = ConfigFile::Trim(raw);
			if (trimmed.empty())
				return false;
			size_t consumed = 0;
			const long parsed = std::stol(trimmed, &consumed);
			if (consumed != trimmed.size() || parsed < minimum || parsed > maximum)
				return false;
			dst = static_cast<int>(parsed);
			return true;
		}
		catch (const std::exception&)
		{
			return false;
		}
	};

	bool hasVpvChroma = false;
	bool hasVpvDithering = false;
	int vpvSubtitleHoldMs = 0;
	bool hasVpvSubtitleHoldMs = false;
	int vpvSubtitleNearBarPx = 0;
	bool hasVpvSubtitleNearBarPx = false;
	if (sidecarOk)
	{
		std::string rawChroma;
		if (RendererConfigView(vpvConfig).TryGetDisplayString("chroma_upscaler", rawChroma))
		{
			if (acceptVpvChroma(rawChroma, vpvChroma))
				hasVpvChroma = true;
			else if (!usedLegacyFallback)
			{
				DebugLog::Log("vpv.cfg: invalid chroma_upscaler value '%s'; retaining %s",
					rawChroma.c_str(), vpvChroma.c_str());
				InvalidChoice::Report("vprenderer", "chroma_upscaler", rawChroma, vpvChroma);
			}
		}
		std::string rawDither;
		if (RendererConfigView(vpvConfig).TryGetDisplayString("dithering", rawDither))
		{
			if (acceptVpvDithering(rawDither, vpvDithering))
				hasVpvDithering = true;
			else if (!usedLegacyFallback)
			{
				DebugLog::Log("vpv.cfg: invalid dithering value '%s'; retaining base setting",
					rawDither.c_str());
				InvalidChoice::Report("vprenderer", "dithering", rawDither, vpvDithering);
			}
		}
		if (!usedLegacyFallback)
		{
			std::string rawSubHold;
			if (RendererConfigView(vpvConfig).TryGetDisplayString("subtitle_hold_ms", rawSubHold))
			{
				if (acceptBoundedInt(rawSubHold, 0, 1000, vpvSubtitleHoldMs))
					hasVpvSubtitleHoldMs = true;
				else
				{
					DebugLog::Log("vpv.cfg: invalid subtitle_hold_ms value '%s'; retaining base setting",
						rawSubHold.c_str());
					InvalidChoice::Report("vprenderer", "subtitle_hold_ms", rawSubHold, std::to_string(subtitleHoldMs));
				}
			}
			std::string rawSubNear;
			if (RendererConfigView(vpvConfig).TryGetDisplayString("subtitle_near_bar_px", rawSubNear))
			{
				if (acceptBoundedInt(rawSubNear, 0, 200, vpvSubtitleNearBarPx))
					hasVpvSubtitleNearBarPx = true;
				else
				{
					DebugLog::Log("vpv.cfg: invalid subtitle_near_bar_px value '%s'; retaining base setting",
						rawSubNear.c_str());
					InvalidChoice::Report("vprenderer", "subtitle_near_bar_px", rawSubNear, std::to_string(subtitleNearBarDistance));
				}
			}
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
		{
			if (acceptVpvChroma(rawChroma, vpvChroma))
				hasVpvChroma = true;
			else if (!usedLegacyFallback)
			{
				DebugLog::Log("vpv.cfg [%s]: invalid chroma_upscaler value '%s'; retaining %s",
					section.c_str(), rawChroma.c_str(), vpvChroma.c_str());
				InvalidChoice::Report(section, "chroma_upscaler", rawChroma, vpvChroma);
			}
		}
		std::string rawDither;
		if (vpvConfig.TryGetString(section, "dithering", rawDither))
		{
			if (acceptVpvDithering(rawDither, vpvDithering))
				hasVpvDithering = true;
			else if (!usedLegacyFallback)
			{
				DebugLog::Log("vpv.cfg [%s]: invalid dithering value '%s'; retaining base setting",
					section.c_str(), rawDither.c_str());
				InvalidChoice::Report(section, "dithering", rawDither, vpvDithering);
			}
		}
		if (!usedLegacyFallback)
		{
			std::string rawSubHold;
			if (vpvConfig.TryGetString(section, "subtitle_hold_ms", rawSubHold))
			{
				if (acceptBoundedInt(rawSubHold, 0, 1000, vpvSubtitleHoldMs))
					hasVpvSubtitleHoldMs = true;
				else
				{
					DebugLog::Log("vpv.cfg [%s]: invalid subtitle_hold_ms value '%s'; retaining base setting",
						section.c_str(), rawSubHold.c_str());
					InvalidChoice::Report(section, "subtitle_hold_ms", rawSubHold,
						std::to_string(hasVpvSubtitleHoldMs ? vpvSubtitleHoldMs : subtitleHoldMs));
				}
			}
			std::string rawSubNear;
			if (vpvConfig.TryGetString(section, "subtitle_near_bar_px", rawSubNear))
			{
				if (acceptBoundedInt(rawSubNear, 0, 200, vpvSubtitleNearBarPx))
					hasVpvSubtitleNearBarPx = true;
				else
				{
					DebugLog::Log("vpv.cfg [%s]: invalid subtitle_near_bar_px value '%s'; retaining base setting",
						section.c_str(), rawSubNear.c_str());
					InvalidChoice::Report(section, "subtitle_near_bar_px", rawSubNear,
						std::to_string(hasVpvSubtitleNearBarPx ? vpvSubtitleNearBarPx : subtitleNearBarDistance));
				}
			}
		}
		RendererSettingsHooks::ReadProfile(
			vpvConfig,
			section,
			name,
			contentGated,
			ext);
	};

	std::set<std::string> appliedHostSections;
	std::vector<VpvLvrHelpers::SidecarSectionApplyEntry> hostSelectedSections;
	hostSelectedSections.reserve(staging.matchedRules.size());
	for (const auto& rule : staging.matchedRules)
	{
		if (rule.config != &config)
			continue;
		appliedHostSections.insert(ConfigFile::NormalizeName(rule.section));
		hostSelectedSections.push_back({ rule.section, rule.name, rule.contentGated, false });
	}
	if (sidecarOk)
	{
		const bool evaluateSidecarRules = !usedLegacyFallback && !ext.pipelineOriginalPathway;
		std::string sidecarRuleErr;
		const std::vector<VpvLvrHelpers::SidecarSectionApplyEntry> orderedSections =
			VpvLvrHelpers::OrderSidecarSectionsForApply(
				vpvConfig,
				effectiveRuleLookup,
				hostSelectedSections,
				evaluateSidecarRules,
				&sidecarRuleErr);
		if (evaluateSidecarRules && !sidecarRuleErr.empty())
		{
			ext.pipelineSettingsProblems += "vpv.cfg: sidecar profile rule evaluation failed: " + sidecarRuleErr + "; ";
			// VPV-FALLBACK vpv-sidecar-load: sidecar rule error surfaced in pipelineSettingsProblems and logged
			DebugLog::Log("vpv.cfg: sidecar profile rule evaluation failed: %s", sidecarRuleErr.c_str());
		}
		for (const auto& sec : orderedSections)
			applySidecarSection(sec.section, sec.name, sec.contentGated);
	}
	// CT-32: check Bill's host config (including legacy fallback) for an unapplied [vprenderer.Default].
	if (!ext.pipelineOriginalPathway)
	{
		const std::string defWarn =
			::RendererProfileConfig::DefaultSectionNotAppliedWarning(config, appliedHostSections);
		if (!defWarn.empty())
			DebugLog::Log("VideoProcessor.cfg: %s", defWarn.c_str());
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
		// F106 (Owner 12-05): on VP-V, override Bill-inherited lanczos -> auto,
		// while preserving an explicit user choice in vpv.cfg.
		const bool explicitVpvChroma = hasVpvChroma && !usedLegacyFallback;
		if (!explicitVpvChroma && ConfigFile::NormalizeName(chromaUpscaler) == "lanczos")
		{
			// VPV-FALLBACK bill-choices-replaced: inherited lanczos overridden to auto on VP-V; recorded in billChoicesReplaced
			DebugLog::Log("VP-V override (F106): inherited chroma_upscale 'lanczos' -> 'auto'");
			chromaUpscaler = "auto";
		}
		const bool outputDitherOff = CalibrationLutHost::ContainsSlotToken(ext.pipelineSlotsOff, "output.dither");
		if (!outputDitherOff)
		{
			if (!usedLegacyFallback)
				dithering = vpvDithering;
			else if (hasVpvDithering)
				dithering = vpvDithering;
		}
		// F106 (Owner 12-05): on VP-V, override Bill-inherited white_noise -> blue_noise,
		// while preserving an explicit user choice in vpv.cfg.
		const bool explicitVpvDithering = hasVpvDithering && !usedLegacyFallback;
		if (!outputDitherOff && !explicitVpvDithering &&
			ConfigFile::NormalizeName(dithering) == "white_noise")
		{
			// VPV-FALLBACK bill-choices-replaced: inherited white_noise overridden to blue_noise on VP-V; recorded in billChoicesReplaced
			DebugLog::Log("VP-V override (F106): inherited dithering 'white_noise' -> 'blue_noise'");
			dithering = "blue_noise";
		}
		if (hasVpvSubtitleHoldMs)
			subtitleHoldMs = vpvSubtitleHoldMs;
		if (hasVpvSubtitleNearBarPx)
			subtitleNearBarDistance = vpvSubtitleNearBarPx;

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

	if (sidecarOk && !ext.pipelineOriginalPathway)
	{
		std::string hostQueueProfile;
		if (effectiveRuleLookup)
			effectiveRuleLookup("profile.queue", hostQueueProfile);
		Vpv::ProfileQueueAdvice::ValidateLoadedSidecarQueue(
			vpvConfig, config, usedLegacyFallback, hostQueueProfile, effectiveRuleLookup);
	}
	else if (sidecarOk && ext.pipelineOriginalPathway)
	{
		InvalidChoice::ResetSession();
		RetiredChoice::ResetSession();
	}

	auto customParams = std::make_shared<Vpv::TargetShaderPolicy::CustomShaderParamTable>();
	if (sidecarOk && !usedLegacyFallback && !ext.pipelineOriginalPathway)
		Vpv::TargetShaderPolicy::CollectCustomShaderParametersWithSidecar(config, vpvConfig, *customParams);
	else
		Vpv::TargetShaderPolicy::CollectCustomShaderParameters(config, *customParams);
	staging.customShaderParams = std::move(customParams);

	staging.lastLoaded = ext;
	staging.billDebandExplicit = billDebandExplicit;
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
	auto initBillDebandExplicit = [&s](bool explicitFlag) {
		s.billDebandExplicit.store(explicitFlag, std::memory_order_release);
		std::lock_guard<std::mutex> lock(s.pendingVpvMutex);
		s.hasPendingBillDebandExplicit = false;
		s.latestBillDebandExplicit = explicitFlag;
		s.hasLatestBillDebandExplicit = true;
	};
	if (locked)
	{
		staging.hasLastLoaded = false;
		staging.billDebandExplicit = true;
		staging.customShaderParams.reset();
		if (staging.hasPreOverrideBillSettings)
		{
			// Mixed-process safety: if the DLL became attached after this unattached renderer
			// was constructed, restore Bill's exact pre-override settings on m_renderThread.
			s.activeSettings.presentEveryVsync = staging.preOverridePresentEveryVsync;
			s.activeSettings.chromaUpscaler = staging.preOverrideChromaUpscaler;
			s.activeSettings.dithering = staging.preOverrideDithering;
			s.activeSettings.subtitleHoldMs = staging.preOverrideSubtitleHoldMs;
			s.activeSettings.subtitleNearBarDistance = staging.preOverrideSubtitleNearBarDistance;
			s.lockedBillChromaUpscaler = staging.preOverrideChromaUpscaler;
			s.hasLockedBillChromaUpscaler = true;
			s.bill.PublishSettingsState();
		}
		initBillDebandExplicit(true);
		std::atomic_store(&s.customShaderParams,
			std::shared_ptr<const Vpv::TargetShaderPolicy::CustomShaderParamTable>());
		RendererSettingsExtension lockedExt{};
		lockedExt.pipelineOriginalPathway = true;
		lockedExt.sceneCameraModel = false;
		VpvLvrHelpers::ApplyVpvSettingsToImpl(s, lockedExt);
	}
	else if (staging.hasLastLoaded)
	{
		s.hasLockedBillChromaUpscaler = false;
		if (staging.hasPreOverrideBillSettings)
		{
			s.preOverrideBillChromaUpscaler = staging.preOverrideChromaUpscaler;
			s.vpvChromaOverrideApplied = !staging.lastLoaded.pipelineOriginalPathway &&
				s.activeSettings.chromaUpscaler != staging.preOverrideChromaUpscaler;
		}
		initBillDebandExplicit(staging.billDebandExplicit);
		std::atomic_store(&s.customShaderParams, staging.customShaderParams);
		VpvLvrHelpers::ApplyVpvSettingsToImpl(s, staging.lastLoaded);
		staging.hasLastLoaded = false;
		staging.billDebandExplicit = true;
		staging.customShaderParams.reset();
	}
	else
	{
		s.hasLockedBillChromaUpscaler = false;
		initBillDebandExplicit(true);
		std::atomic_store(&s.customShaderParams,
			std::shared_ptr<const Vpv::TargetShaderPolicy::CustomShaderParamTable>());
		RendererSettingsExtension unloadedExt{};
		unloadedExt.sceneCameraModel = false;
		VpvLvrHelpers::ApplyVpvSettingsToImpl(s, unloadedExt);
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
	if (s.gpuCreatedNotified)
		return;   // Opus A-M4: prevent double GpuCreated delivery if UpdatePipelineSlots replayed it first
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
	s.gpuCreatedNotified = true;
}

void VpvHostAccess::OnRefreshSwitchDone(void* h, double inputHz, bool interlaced, bool switchWanted)
{
	if (OriginalPathwayOf(h))
		return;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(h);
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
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(h);
	if (!s || s->pipelineSlots.OriginalPathway())
		return;
	const FallbackCatalog::SubtitleLoss loss = failed > 0 ? FallbackCatalog::SubtitleLoss::WorkerError :
		dropped > 0 ? FallbackCatalog::SubtitleLoss::JobsDropped :
		expired > 0 ? FallbackCatalog::SubtitleLoss::CueDropped : FallbackCatalog::SubtitleLoss::None;
	s->SyncFallback(FallbackCatalog::SubtitleDetection(loss));
}

// CF-C LUT: W6 called this at the top of ConfigureDisplayLutForTarget; REGRAFT-1 dropped it, so calibration_lut_stage
// vp/auto never took effect. The decision stays in CalibrationLutHost (FrameStageFacts, AutoKeepsVpStage, UseVpStage).
bool VpvHostAccess::TakeDisplayLut(void* h, pl_frame& target)
{
	if (OriginalPathwayOf(h))
		return false;
	ImplState& s = VpvHostStore::ImplOf(h);
	const bool orig = s.pipelineSlots.OriginalPathway();
	const bool appearanceActs = !orig &&
		s.vpvSettings.appearance && s.vpvSettings.appearanceStrength > 0.0 &&
		s.pipelineSlots.Runs(PipelineSlots::Id::ColourAppearance);
	const bool dvConfigured = !orig &&
		s.vpvSettings.dvDisplayMapping != "original" &&
		((s.vpvSettings.dvTrims && s.pipelineSlots.Runs(PipelineSlots::Id::ColourDmTrims)) ||
		 (s.pipelineSlots.Runs(PipelineSlots::Id::ColourDmCurve) &&
		  DvDolbyStyle::ParseMode(s.vpvSettings.dvToneMapping) == DvDolbyStyle::Mode::DolbyStyle));
	const bool dvWantsNow = dvConfigured && s.dvStage.DisplayMappingWantsLutAfter();
	const bool ddMeasuresNow = CalibrationLutHost::DynamicDriveMeasures(
		s.dynamicDrive.Module() != nullptr, s.pipelineSlots.Runs(PipelineSlots::Id::DriveLedMeasure), orig);
	s.calibrationHost.SetAutoNeed(
		s.vpvSettings.calibrationLutStageConfigured == "auto",
		CalibrationLutHost::AutoStepWants(appearanceActs, dvWantsNow, ddMeasuresNow),
		ddMeasuresNow);
	const CalibrationLutHost::StageFacts facts = CalibrationLutHost::FrameStageFacts(
		s.vpvSettings.calibrationLutStageConfigured, s.vpvSettings.calibrationLutStage,
		orig, s.pipelineSlots.Runs(PipelineSlots::Id::OutputCalibrationLut));
	if (s.displayLutParsed && s.displayLut != nullptr && !s.displayLutPath.empty())
	{
		const uint64_t sig = s.displayLut->signature;
		if (s.lastNotedDisplayLutPath != s.displayLutPath ||
			s.lastNotedDisplayLutSignature != sig)
		{
			s.calibrationHost.NoteLutFileVersion(
				LibplaceboDisplayLut::ProbeFileVersion(s.displayLutPath),
				GetTickCount64());
			s.lastNotedDisplayLutPath = s.displayLutPath;
			s.lastNotedDisplayLutSignature = sig;
		}
	}
	else
	{
		s.lastNotedDisplayLutPath.clear();
		s.lastNotedDisplayLutSignature = 0;
	}
	const CalibrationLutHost::TakeResult taken = s.calibrationHost.TakeLut(
		s.displayLutParsed ? s.displayLut : nullptr, facts, s.displayLutPath, s.displayLutStatus, target.lut_type);
	s.SyncFallback(s.calibrationHost.DomainFallbackDecision());
	return static_cast<bool>(taken);
}

void VpvHostAccess::StageShaderSelectionOnOriginal(void* h, const std::string& selector,
	const std::vector<ConfiguredShaderRule>& selection)
{
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(h);
	if (!s || s->unattachedOriginalLock.load(std::memory_order_acquire))
		return;
	if (Vpv::RendererHost::HasFailedVpNlsSignature(s.get()))
	{
		Vpv::RendererHost::ClearVpNlsSafeFit(
			s.get(), s->renderer, s->temporalRenderer.ProcessingRenderer(s->renderer));
	}
	else
	{
		Vpv::RendererHost::ClearVpNlsSafeFit(s.get(), nullptr, nullptr);
	}
	Vpv::RendererHost::RestoreBillNlsShaderSource(s.get(), s->nlsShaderSource);
	s->SyncFallback(FallbackCatalog::GeometrySafeFit(false));
	Vpv::RendererHost::RecordShaderSelection(
		s->shaderSelection, selector, selection, false);
}

// VPV-GATED
void VpvHostAccess::OnShaderSelection(void* h, const std::string& selector,
	const std::vector<ConfiguredShaderRule>& selection)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return StageShaderSelectionOnOriginal(h, selector, selection);
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(h);
	if (!s)
		return;
	if (Vpv::RendererHost::HasFailedVpNlsSignature(s.get()))
	{
		Vpv::RendererHost::ClearVpNlsSafeFit(
			s.get(), s->renderer, s->temporalRenderer.ProcessingRenderer(s->renderer));
	}
	else
	{
		Vpv::RendererHost::ClearVpNlsSafeFit(s.get(), nullptr, nullptr);
	}
	Vpv::RendererHost::RestoreBillNlsShaderSource(s.get(), s->nlsShaderSource);
	s->SyncFallback(FallbackCatalog::GeometrySafeFit(false));
	Vpv::RendererHost::RecordShaderSelection(
		s->shaderSelection, selector, selection, s->pipelineSlots.OriginalPathway());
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
	const bool wasLocked = rs.m_unattachedOriginalLock.exchange(locked, std::memory_order_acq_rel);
	if (const std::shared_ptr<ImplState> s = rs.FindImplShared())
	{
		s->unattachedOriginalLock.store(locked, std::memory_order_release);
		if (locked)
		{
#if defined(PL_VPV_LIMITED_RANGE_BTB_WTW_SWITCH)
			pl_vpv_set_limited_range_btb_wtw(false);
#endif
#if defined(PL_VPV_DARK_SCENE_PEAK_CLAMP_SWITCH)
			pl_vpv_set_dark_scene_peak_clamp(false);
#endif
		}
		if (wasLocked && !locked && s->hasConfiguredVpvSettings)
			VpvLvrHelpers::ApplyVpvSettingsToImpl(*s, s->configuredVpvSettings);
	}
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
		DisplayRuleExpression::ValueLookup videoLookup;
		if (videoState)
		{
			VideoStateComPtr stateRef(videoState);
			videoLookup = StateVariables::VideoStateLookup(stateRef);
		}
		DisplayRuleExpression::ValueLookup lookup = videoLookup;
		if (RendererState* rs = VpvHostStore::FindRenderer(&r))
		{
			std::lock_guard<std::mutex> lock(rs->m_ruleContextMutex);
			if (videoLookup)
			{
				const DisplayRuleExpression::ValueLookup snapFallback = rs->m_lastSnapshotLookup;
				if (snapFallback)
				{
					lookup = [videoLookup, snapFallback](const std::string& name, std::string& value) {
						return videoLookup(name, value) || snapFallback(name, value);
					};
				}
				rs->m_lastRuleLookup = lookup;
			}
			else
			{
				lookup = rs->m_lastRuleLookup;
			}
		}
		if (lookup)
			VpvHostStore::SetLatestRuleLookup(lookup);
		VpvHostStore::ThreadSettings().activeRuleLookup = std::move(lookup);
	}
	catch (const std::exception& e)
	{
		static std::atomic<uint64_t> s_ruleCtxFaults(0);
		const uint64_t n = s_ruleCtxFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
		if (n <= 3u || (n & 255u) == 0u)
		{
			try
			{
				DebugLog::Log("VpvHostAccess::BeginThreadRuleContext(VideoState) exception (count=%llu): %s",
					static_cast<unsigned long long>(n),
					e.what() ? e.what() : "unknown");
			}
			catch (...) {}
		}
	}
	catch (...)
	{
		static std::atomic<uint64_t> s_ruleCtxUnknownFaults(0);
		const uint64_t n = s_ruleCtxUnknownFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
		if (n <= 3u || (n & 255u) == 0u)
		{
			try
			{
				DebugLog::Log("VpvHostAccess::BeginThreadRuleContext(VideoState) unknown exception (count=%llu)",
					static_cast<unsigned long long>(n));
			}
			catch (...) {}
		}
	}
}

void VpvHostAccess::BeginThreadRuleContext(
	LibplaceboVideoRenderer& r,
	const UnifiedProfileRuntime::Snapshot& snapshot) noexcept
{
	try
	{
		// Lock order matches BeforeBuild: snapshot m_videoState under r.m_stateMutex BEFORE acquiring
		// rs->m_ruleContextMutex so live VideoState variables ($source_rate, $width, $height, $eotf,
		// $colorspace, $format, etc.) stay visible during ApplyApplicationState conditional vpv.cfg evaluation.
		VideoStateComPtr state;
		{
			std::lock_guard<std::mutex> guard(r.m_stateMutex);
			state = r.m_videoState;
		}
		auto ownedVars = std::make_shared<StateVariables::Snapshot>(snapshot.variables);
		DisplayRuleExpression::ValueLookup snapLookup =
			[ownedVars](const std::string& name, std::string& value) {
				return ownedVars->Lookup(name, value);
			};
		const DisplayRuleExpression::ValueLookup videoLookup =
			state ? StateVariables::VideoStateLookup(state) : DisplayRuleExpression::ValueLookup();
		DisplayRuleExpression::ValueLookup effectiveLookup = videoLookup
			? DisplayRuleExpression::ValueLookup(
				[snapLookup, videoLookup](const std::string& name, std::string& value) {
					return snapLookup(name, value) || videoLookup(name, value);
				})
			: snapLookup;
		if (RendererState* rs = VpvHostStore::FindRenderer(&r))
		{
			std::lock_guard<std::mutex> lock(rs->m_ruleContextMutex);
			rs->m_lastSnapshotLookup = snapLookup;
			rs->m_lastRuleLookup = effectiveLookup;
		}
		VpvHostStore::SetLatestRuleLookup(effectiveLookup);
		VpvHostStore::ThreadSettings().activeRuleLookup = std::move(effectiveLookup);
	}
	catch (const std::exception& e)
	{
		static std::atomic<uint64_t> s_ruleSnapFaults(0);
		const uint64_t n = s_ruleSnapFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
		if (n <= 3u || (n & 255u) == 0u)
		{
			try
			{
				DebugLog::Log("VpvHostAccess::BeginThreadRuleContext(Snapshot) exception (count=%llu): %s",
					static_cast<unsigned long long>(n),
					e.what() ? e.what() : "unknown");
			}
			catch (...) {}
		}
	}
	catch (...)
	{
		static std::atomic<uint64_t> s_ruleSnapUnknownFaults(0);
		const uint64_t n = s_ruleSnapUnknownFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
		if (n <= 3u || (n & 255u) == 0u)
		{
			try
			{
				DebugLog::Log("VpvHostAccess::BeginThreadRuleContext(Snapshot) unknown exception (count=%llu)",
					static_cast<unsigned long long>(n));
			}
			catch (...) {}
		}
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
	staging.preOverrideSubtitleHoldMs = 0;
	staging.preOverrideSubtitleNearBarDistance = 0;
	staging.billDebandExplicit = true;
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
		const DisplayRuleExpression::ValueLookup videoLookup =
			state ? StateVariables::VideoStateLookup(state) : DisplayRuleExpression::ValueLookup();
		DisplayRuleExpression::ValueLookup lookup = videoLookup;
		{
			std::lock_guard<std::mutex> lock(rs.m_ruleContextMutex);
			if (videoLookup)
			{
				const DisplayRuleExpression::ValueLookup snapFallback = rs.m_lastSnapshotLookup;
				if (snapFallback)
				{
					lookup = [videoLookup, snapFallback](const std::string& name, std::string& value) {
						return videoLookup(name, value) || snapFallback(name, value);
					};
				}
				rs.m_lastRuleLookup = lookup;
			}
			else
			{
				lookup = rs.m_lastRuleLookup;
			}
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
		// S2A4-03: keep disk I/O and VpvHostStore registration outside r.m_stateMutex.
		std::shared_ptr<const ConfigFile> existingConfig;
		{
			std::lock_guard<std::mutex> guard(r.m_stateMutex);
			existingConfig = r.m_rendererConfiguration;
		}
		auto uniqueBuildConfig = existingConfig
			? std::make_shared<ConfigFile>(*existingConfig)
			: std::make_shared<ConfigFile>();
		if (!existingConfig)
			uniqueBuildConfig->Load(ConfigFile::RENDERER_FILENAME);
		{
			std::lock_guard<std::mutex> guard(r.m_stateMutex);
			if (r.m_rendererConfiguration && r.m_rendererConfiguration != existingConfig)
				uniqueBuildConfig = std::make_shared<ConfigFile>(*r.m_rendererConfiguration);
			r.m_rendererConfiguration = uniqueBuildConfig;
		}
		VpvHostStore::RegisterUnattachedBuildConfig(uniqueBuildConfig.get());
		rs.m_unattachedBuildConfig = uniqueBuildConfig.get();
	}
	if (rs.m_boundImpl)
	{
		if (rs.m_boundImpl == r.m_impl.get())
			VpvHostAccess::OnGpuReleased(static_cast<void*>(rs.m_boundImpl));
		else
		{
			if (const std::shared_ptr<ImplState> bound = VpvHostStore::FindImplShared(rs.m_boundImpl))
			{
				VpSkeleton::VramUsers::Instance().WithdrawAll(bound.get());
				VpWarmupReaper::UnbindHostOwner(bound.get(), bound->warmupReaperOwnerId);
			}
			VpvHostStore::DestroyImpl(rs.m_boundImpl);
		}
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
	bool buildOriginal = locked;
	bool haveBuildOriginal = locked;
	ConfigFile buildVpvCfg;
	bool buildSidecarOk = false;
	if (locked)
	{
		s.pipelineSlots.ApplyOriginalPathway();
	}
	else if (r.m_buildConfiguration)
	{
		// Pre-seed Original pathway on pipelineSlots before RenderLoop runs PrepareGpuDevice
		// so immediate post-Build calls (e.g. SetPostStallResetTelemetrySuppressedUntil) honour
		// [vpv] pipeline_original_pathway: on. M2/M3/F6: validate before accepting, retain
		// process-wide last accepted config across renderer rebuilds, or stay in VP-V with defaults.
		const std::string buildCfgKey = NormalizeVpvConfigStoreKey(*r.m_buildConfiguration);
		bool buildUsedLegacy = false;
		std::string buildSidecarErr;
		std::string buildIssueText;
		bool buildUsedRetainedOnError = false;
		buildSidecarOk = LoadAndValidateSidecar(
			*r.m_buildConfiguration, buildVpvCfg, &buildUsedLegacy, &buildSidecarErr, &buildIssueText, &buildUsedRetainedOnError);
		if (buildSidecarOk)
		{
			StoreLastAcceptedVpvConfig(
				buildCfgKey, std::make_shared<const ConfigFile>(buildVpvCfg), buildUsedLegacy);
		}
		else if (buildUsedRetainedOnError)
		{
			buildSidecarOk = true;
			// VPV-FALLBACK vpv-sidecar-load: rejected live reload retains last accepted config and its own pathway
			DebugLog::Log(
				"vpv.cfg: AfterBuild rejected sidecar config; retaining last accepted config and its pathway: %s",
				buildSidecarErr.c_str());
		}
		else
		{
			// VPV-FALLBACK vpv-sidecar-load: no last accepted config; staying in VP-V with defaults
			DebugLog::Log(
				"vpv.cfg: AfterBuild rejected sidecar config; staying in VP-V with defaults: %s",
				buildSidecarErr.c_str());
		}
		// MUST-FIX #1: when retaining a last-accepted copy, honour THAT copy's own pathway.
		buildOriginal = buildSidecarOk && OriginalPathwayForConfig(
			[&buildVpvCfg](const char* section, const char* key, std::string& out) {
				return buildVpvCfg.TryGetString(section, key, out);
			});
		haveBuildOriginal = true;
		Vpv::RunningPathway::Store(buildOriginal);
		if (buildOriginal)
			s.pipelineSlots.ApplyOriginalPathway();
	}
	RendererState::DeferredRestartState deferred;
	{
		std::lock_guard<std::mutex> lock(rs.m_deferredRestartMutex);
		if (rs.m_deferredRestart.valid)
		{
			deferred = std::move(rs.m_deferredRestart);
			rs.m_deferredRestart = RendererState::DeferredRestartState{};
		}
	}
	if (!locked)
	{
		if (deferred.valid)
		{
			const bool effectiveOriginal = haveBuildOriginal ? buildOriginal : deferred.candidateOriginalPathway;
			const bool effectiveProjectorRuns = !effectiveOriginal && deferred.projectorRuns;
			rs.m_lowLatencyQueue.store(!effectiveOriginal && deferred.lowLatencyQueue, std::memory_order_release);
			{
				std::lock_guard<std::mutex> stateGuard(r.m_stateMutex);
				rs.m_dynamicDrive.ApplyAcceptedSnapshot(
					&r,
					deferred.effectiveDriveCandidate.get(),
					deferred.hasExplicitPathway,
					effectiveOriginal,
					deferred.effectiveDriveSnapshot,
					deferred.sourceKind,
					rs.DynamicDriveContext(),
					/*rebuilding=*/false,
					/*implInitialized=*/false,
					effectiveProjectorRuns);
				rs.m_hasAcceptedDriveSnapshot.store(!effectiveOriginal, std::memory_order_release);
				rs.m_acceptedDriveProjectorRuns.store(effectiveProjectorRuns, std::memory_order_release);
				rs.m_pendingDynamicDriveAttach.store(!effectiveOriginal, std::memory_order_release);
			}
		}
		else if (haveBuildOriginal && buildOriginal)
		{
			rs.m_lowLatencyQueue.store(false, std::memory_order_release);
			{
				std::lock_guard<std::mutex> stateGuard(r.m_stateMutex);
				rs.m_dynamicDrive.ApplyAcceptedSnapshot(
					&r,
					buildSidecarOk ? &buildVpvCfg : nullptr,
					/*hasExplicitPathway=*/true,
					/*explicitOriginalPathway=*/true,
					std::shared_ptr<const ConfigFile>(),
					std::string(),
					rs.DynamicDriveContext(),
					/*rebuilding=*/false,
					/*implInitialized=*/false,
					/*candidateProjectorAllowedIn=*/false);
				rs.m_hasAcceptedDriveSnapshot.store(false, std::memory_order_release);
				rs.m_acceptedDriveProjectorRuns.store(false, std::memory_order_release);
				rs.m_pendingDynamicDriveAttach.store(false, std::memory_order_release);
			}
		}
		else if (haveBuildOriginal && !buildOriginal && buildSidecarOk)
		{
			if (!rs.m_hasAcceptedDriveSnapshot.load(std::memory_order_acquire))
			{
				// Cold-start VP-V Build() without a preceding OnApplyApplicationState: deliver the
				// build configuration to DynamicDriveHost now and defer Attach() until RenderLoop
				// finishes Initialize() and publishes m_implInitialized = true.
				RendererSettingsExtension buildVpv;
				RendererSettingsHooks::ReadBase(buildVpvCfg, buildVpv);
				{
					RendererExtension::SettingsLoadContext c;
					c.phase = RendererExtension::SettingsPhase::ReadGlobal;
					c.config = &buildVpvCfg;
					c.settings = &buildVpv;
					RendererExtension::SettingsLoad(c);
				}
				const bool buildProjectorRuns = !buildVpv.pipelineOriginalPathway &&
					OutputSegments::BuildPipelineSlotsPlan(buildVpv).next.Runs(
						PipelineSlots::Id::DriveProjectorControl);
				std::string buildSourceKind;
				{
					std::lock_guard<std::mutex> ruleLock(rs.m_ruleContextMutex);
					buildSourceKind = rs.m_ruleVariables.source;
				}
				const auto buildDriveCfg = std::make_shared<const ConfigFile>(buildVpvCfg);
				{
					std::lock_guard<std::mutex> stateGuard(r.m_stateMutex);
					rs.m_dynamicDrive.ApplyAcceptedSnapshot(
						&r,
						buildDriveCfg.get(),
						/*hasExplicitPathway=*/true,
						/*explicitOriginalPathway=*/false,
						buildDriveCfg,
						buildSourceKind,
						rs.DynamicDriveContext(),
						/*rebuilding=*/false,
						/*implInitialized=*/false,
						buildProjectorRuns);
					rs.m_pendingDynamicDriveAttach.store(!buildVpv.pipelineOriginalPathway, std::memory_order_release);
				}
			}
			else
			{
				std::lock_guard<std::mutex> stateGuard(r.m_stateMutex);
				rs.m_pendingDynamicDriveAttach.store(
					rs.m_hasAcceptedDriveSnapshot.load(std::memory_order_acquire),
					std::memory_order_release);
			}
		}
	}
	else
	{
		rs.m_pendingDynamicDriveAttach.store(false, std::memory_order_release);
	}
	s.diagRendererGeneration = r.m_callbackGeneration;
	s.queueProfileLowLatency.store(rs.m_lowLatencyQueue.load(std::memory_order_acquire), std::memory_order_release);
	s.SyncEffectiveLowLatency();
	DiagnosticHistory::Global().RecordDecision(
		"renderer-build",
		"renderer constructed",
		static_cast<int64_t>(r.m_callbackGeneration));
	if (!locked)
		rs.m_dynamicDrive.Attach(rs.DynamicDriveContext());
}


void VpvHostAccess::BeforeDisplayChange(LibplaceboVideoRenderer& r)
{
	if (const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get()))
	{
		s->InvalidateOutputDepthCache();
		if (s->unattachedOriginalLock.load(std::memory_order_acquire) || s->pipelineSlots.OriginalPathway())
			return;
		s->lowLatencyDiscontinuityPending.store(true, std::memory_order_release);
		s->lastLowLatencyRepeatVsyncs.store(0u, std::memory_order_release);
		{
			std::lock_guard<std::mutex> guard(s->llPaceMutex);
			s->llPaceAnchor = ImplState::LowLatencyPaceAnchor{};
		}
		RendererExtension::NotifyLifecycle(RendererExtension::Lifecycle::DisplayChange, s.get());
	}
}


void VpvHostAccess::OnStateRefused(LibplaceboVideoRenderer& r, const VideoState* refusedState)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs || rs->m_unattachedOriginalLock.load(std::memory_order_acquire))
		return;
	const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get());
	if (!s || s->unattachedOriginalLock.load(std::memory_order_acquire))
		return;
	if (s->pipelineSlots.OriginalPathway())
		return;
	VideoStateComPtr currentState;
	{
		std::lock_guard<std::mutex> stateGuard(r.m_stateMutex);
		currentState = r.m_videoState;
	}
	bool publishedReady = false;
	{
		std::lock_guard<std::mutex> lock(s->publishedVpvMutex);
		publishedReady = s->publishedVpvAvailable;
	}
	const int32_t code = publishedReady
		? Vpv::Resync::kRefusalClassify
		: Vpv::Resync::kRefusalInitRace;
	RendererExtension::NotifyLifecycle(
		RendererExtension::Lifecycle::StateRefused,
		s.get(),
		nullptr,
		nullptr,
		refusedState,
		currentState.p,
		code);
}

bool VpvHostAccess::OnVideoStateCheckRebuild(LibplaceboVideoRenderer& r)
{
	auto& staging = VpvHostStore::ThreadSettings();
	const bool haveLoaded = staging.hasLastLoaded;
	const RendererSettingsExtension candidate = staging.lastLoaded;
	const bool stagedBillDebandExplicit = staging.billDebandExplicit;
	const auto stagedCustomParams = staging.customShaderParams;
	staging.hasLastLoaded = false;
	staging.billDebandExplicit = true;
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
	bool publishedBillDebandExplicit = true;
	{
		std::lock_guard<std::mutex> lock(s->publishedVpvMutex);
		if (!s->publishedVpvAvailable)
		{
			std::atomic_store(&s->customShaderParams, stagedCustomParams);
			return true;
		}
		published = s->publishedVpvSettings;
		publishedBillDebandExplicit = s->publishedBillDebandExplicit;
	}
	RendererSettingsExtension currentTransport = published;
	RendererSettingsHooks::CopyLive(currentTransport, candidate);
	if (RendererSettingsHooks::Fingerprint(currentTransport, false) !=
		RendererSettingsHooks::Fingerprint(candidate, false))
	{
		RendererExtension::NotifyLifecycle(
			RendererExtension::Lifecycle::StateRefused,
			s.get(),
			nullptr,
			nullptr,
			nullptr,
			nullptr,
			Vpv::Resync::kRefusalSettingsRebuild);
		return false;
	}
	std::atomic_store(&s->customShaderParams, stagedCustomParams);
	const bool vpvChanged = RendererSettingsHooks::Fingerprint(published, true) !=
		RendererSettingsHooks::Fingerprint(candidate, true);
	{
		std::lock_guard<std::mutex> lock(s->pendingVpvMutex);
		const bool effectiveBillDebandExplicit = s->hasPendingBillDebandExplicit
			? s->pendingBillDebandExplicit
			: (s->hasLatestBillDebandExplicit
				? s->latestBillDebandExplicit
				: publishedBillDebandExplicit);
		const bool debandExplicitChanged = stagedBillDebandExplicit != effectiveBillDebandExplicit;
		if (vpvChanged || debandExplicitChanged)
		{
			s->pendingVpvSettings = candidate;
			s->hasPendingVpvSettings = true;
			s->pendingBillDebandExplicit = stagedBillDebandExplicit;
			s->hasPendingBillDebandExplicit = true;
			s->latestBillDebandExplicit = stagedBillDebandExplicit;
			s->hasLatestBillDebandExplicit = true;
		}
		else if (s->hasPendingBillDebandExplicit)
		{
			s->pendingBillDebandExplicit = stagedBillDebandExplicit;
			s->latestBillDebandExplicit = stagedBillDebandExplicit;
			s->hasLatestBillDebandExplicit = true;
		}
	}
	return true;
}


void VpvHostAccess::OnQueueFramePolicyUpdated(LibplaceboVideoRenderer& r)
{
	if (const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get()))
	{
		size_t desiredDepth = 0;
		size_t maxSize = 0;
		{
			std::lock_guard<std::mutex> lock(r.m_queueMutex);
			desiredDepth = r.m_frameQueueDesiredDepth;
			maxSize = r.m_frameQueueMaxSize;
		}
		size_t effectiveTarget = desiredDepth;
		if (RendererState* rs = VpvHostStore::FindRenderer(&r))
		{
			const RendererState::QueueHold hold = rs->CurrentQueueHold();
			if (hold.active && hold.targetFrames > 0)
			{
				const size_t holdWant = (std::min)(
					maxSize > 0 ? maxSize : (hold.targetFrames + 1),
					hold.targetFrames + 1);
				effectiveTarget = (std::max)(effectiveTarget, holdWant);
			}
		}
		s->earlyUploadQueueTarget.store(
			effectiveTarget,
			std::memory_order_release);
	}
}

void VpvHostAccess::OnFrameQueueMaxSizeUpdated(LibplaceboVideoRenderer& r)
{
	if (const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(r.m_impl.get()))
	{
		size_t desiredDepth = 0;
		size_t maxSize = 0;
		{
			std::lock_guard<std::mutex> lock(r.m_queueMutex);
			desiredDepth = r.m_frameQueueDesiredDepth;
			maxSize = r.m_frameQueueMaxSize;
		}
		size_t effectiveTarget = desiredDepth;
		if (RendererState* rs = VpvHostStore::FindRenderer(&r))
		{
			const RendererState::QueueHold hold = rs->CurrentQueueHold();
			if (hold.active && hold.targetFrames > 0)
			{
				const size_t holdWant = (std::min)(
					maxSize > 0 ? maxSize : (hold.targetFrames + 1),
					hold.targetFrames + 1);
				effectiveTarget = (std::max)(effectiveTarget, holdWant);
			}
		}
		s->earlyUploadQueueTarget.store(
			effectiveTarget,
			std::memory_order_release);
	}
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
	const bool stagedBillDebandExplicit = staging.billDebandExplicit;
	const auto stagedCustomParams = staging.customShaderParams;
	staging.hasLastLoaded = false;
	staging.billDebandExplicit = true;
	staging.customShaderParams.reset();
	if (!accepted)
		return;
	RendererState& rs = VpvHostStore::RendererOf(r);

	const std::shared_ptr<ImplState> sHold = rs.FindImplShared();
	ImplState* const s = sHold.get();
	const bool implReady = s != nullptr && r.m_implInitialized.load(std::memory_order_acquire);
	bool hasVideoState = false;
	VideoStateComPtr liveVideoState;
	std::shared_ptr<const ConfigFile> candidateConfig;
	{
		std::lock_guard<std::mutex> guard(r.m_stateMutex);
		hasVideoState = r.m_videoState != nullptr;
		liveVideoState = r.m_videoState;
		candidateConfig = r.m_rendererConfiguration;
	}

	const bool unattachedLocked = rs.m_unattachedOriginalLock.load(std::memory_order_acquire);
	const std::shared_ptr<const ConfigFile> sourceHostConfig =
		snapshot.configuration ? snapshot.configuration : candidateConfig;
	std::shared_ptr<const ConfigFile> effectiveSourceConfig;
	bool sourceSidecarFailed = false;
	bool sourceUsedLegacy = false;
	std::string sourceSidecarErr;
	std::string sourceIssueText;
	bool sourceRetainedOnError = false;
	std::vector<ReportedRuntimeIssue> sourceReportedIssues;
	std::shared_ptr<const ConfigFile> effectiveCandidateConfig;
	bool candidateSidecarFailed = false;
	std::string candidateSidecarErr;
	std::string candidateIssueText;
	bool candidateRetainedOnError = false;
	std::vector<ReportedRuntimeIssue> candidateReportedIssues;
	if (!unattachedLocked)
	{
		if (sourceHostConfig)
		{
			const std::string sourceCfgKey = NormalizeVpvConfigStoreKey(*sourceHostConfig);
			auto vpvCfg = std::make_shared<ConfigFile>();
			if (LoadAndValidateSidecar(*sourceHostConfig, *vpvCfg, &sourceUsedLegacy, &sourceSidecarErr, &sourceIssueText, &sourceRetainedOnError, &sourceReportedIssues))
			{
				effectiveSourceConfig = std::move(vpvCfg);
				StoreLastAcceptedVpvConfig(sourceCfgKey, effectiveSourceConfig, sourceUsedLegacy);
			}
			else
			{
				sourceSidecarFailed = true;
				if (sourceRetainedOnError)
					effectiveSourceConfig = std::move(vpvCfg);
				// VPV-FALLBACK vpv-sidecar-load: rejected live reload retains last accepted config & pathway (or VP-V defaults if none)
				DebugLog::Log("vpv.cfg: OnApplyApplicationState rejected sidecar config (%s): %s",
					effectiveSourceConfig ? "retaining last accepted config and its pathway" : "no last accepted config; staying in VP-V with defaults",
					sourceSidecarErr.empty() ? "failed to load vpv.cfg" : sourceSidecarErr.c_str());
			}
		}
		if (candidateConfig)
		{
			if (candidateConfig.get() == sourceHostConfig.get())
			{
				effectiveCandidateConfig = effectiveSourceConfig;
				candidateSidecarFailed = sourceSidecarFailed;
				candidateSidecarErr = sourceSidecarErr;
				candidateIssueText = sourceIssueText;
				candidateRetainedOnError = sourceRetainedOnError;
				candidateReportedIssues = sourceReportedIssues;
			}
			else
			{
				const std::string candidateCfgKey = NormalizeVpvConfigStoreKey(*candidateConfig);
				auto vpvCfg = std::make_shared<ConfigFile>();
				bool usedLegacy = false;
				if (LoadAndValidateSidecar(*candidateConfig, *vpvCfg, &usedLegacy, &candidateSidecarErr, &candidateIssueText, &candidateRetainedOnError, &candidateReportedIssues))
				{
					effectiveCandidateConfig = std::move(vpvCfg);
					StoreLastAcceptedVpvConfig(candidateCfgKey, effectiveCandidateConfig, usedLegacy);
				}
				else
				{
					candidateSidecarFailed = true;
					if (candidateRetainedOnError)
						effectiveCandidateConfig = std::move(vpvCfg);
					// VPV-FALLBACK vpv-sidecar-load: rejected candidate reload retains last accepted config & pathway (or VP-V defaults if none)
					DebugLog::Log("vpv.cfg: OnApplyApplicationState rejected candidate sidecar config (%s): %s",
						effectiveCandidateConfig ? "retaining last accepted config and its pathway" : "no last accepted config; staying in VP-V with defaults",
						candidateSidecarErr.empty() ? "failed to load vpv.cfg" : candidateSidecarErr.c_str());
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
	DisplayRuleExpression::ValueLookup fallbackRuleLookup;
	{
		std::lock_guard<std::mutex> lock(rs.m_ruleContextMutex);
		fallbackRuleLookup = rs.m_lastRuleLookup;
	}
	const DisplayRuleExpression::ValueLookup snapLookup = snapshot.variables.ExpressionLookup();
	const DisplayRuleExpression::ValueLookup liveStateLookup =
		liveVideoState ? StateVariables::VideoStateLookup(liveVideoState) : DisplayRuleExpression::ValueLookup();
	const DisplayRuleExpression::ValueLookup chainedBaseLookup =
		[snapLookup, liveStateLookup, fallbackRuleLookup](const std::string& key, std::string& value) -> bool {
			if (snapLookup && snapLookup(key, value)) return true;
			if (liveStateLookup && liveStateLookup(key, value)) return true;
			return fallbackRuleLookup ? fallbackRuleLookup(key, value) : false;
		};
	const DisplayRuleExpression::ValueLookup effectiveRuleLookup =
		Vpv::ProfileRules::WrapLookup(chainedBaseLookup, activeRuleVars);

	RendererSettingsExtension candidateVpv{};
	candidateVpv.sceneCameraModel = false;
	bool candidateBillDebandExplicit = true;
	bool hasCandidateBillDebandExplicit = false;
	bool hasExplicitPathway = false;
	auto readCandidateFromSidecar = [&](const ConfigFile& cfg, bool usedLegacy, bool forceStayVpv) {
		RendererSettingsHooks::ReadBase(cfg, candidateVpv);
		if (forceStayVpv)
			candidateVpv.pipelineOriginalPathway = false;
		const size_t problemsBeforeGlobal = candidateVpv.pipelineSettingsProblems.size();
		RendererExtension::SettingsLoadContext c;
		c.phase = RendererExtension::SettingsPhase::ReadGlobal;
		c.config = &cfg;
		c.settings = &candidateVpv;
		RendererExtension::SettingsLoad(c);
		const size_t problemsAfterGlobal = candidateVpv.pipelineSettingsProblems.size();
		if (!candidateVpv.pipelineOriginalPathway)
		{
			std::vector<VpvLvrHelpers::SidecarSectionApplyEntry> hostSelectedSections;
			static const char* const kSelectionGroups[] = { "display", "input", "scaling", "motion", "viewport" };
			for (size_t gi = 0; gi < 5; ++gi)
			{
				const std::string group(kSelectionGroups[gi]);
				const auto selIt = snapshot.effectiveSelections.find(group);
				if (selIt == snapshot.effectiveSelections.end())
					continue;
				const auto manualIt = snapshot.manualSelections.find(group);
				const std::string root = (group == "display")
					? std::string("vprenderer")
					: ("vprenderer." + group);
				for (const std::string& profileName : selIt->second)
				{
					if (profileName.empty())
						continue;
					const std::string sec =
						ProfileSectionIdentity::Resolve(cfg, root, profileName);
					if (sec.empty() || !cfg.HasSection(sec))
						continue;
					bool isManual = false;
					if (manualIt != snapshot.manualSelections.end())
					{
						const std::string normProfile = ConfigFile::NormalizeName(profileName);
						for (const std::string& manualName : manualIt->second)
						{
							if (ConfigFile::NormalizeName(manualName) == normProfile)
							{
								isManual = true;
								break;
							}
						}
					}
					hostSelectedSections.push_back({ sec, profileName, false, isManual });
				}
			}
			std::string sidecarRuleErr;
			const std::vector<VpvLvrHelpers::SidecarSectionApplyEntry> orderedSections =
				VpvLvrHelpers::OrderSidecarSectionsForApply(
					cfg,
					effectiveRuleLookup,
					hostSelectedSections,
					/*evaluateSidecarRules=*/true,
					&sidecarRuleErr);
			if (!sidecarRuleErr.empty())
			{
				candidateVpv.pipelineSettingsProblems += "vpv.cfg: sidecar profile rule evaluation failed: " + sidecarRuleErr + "; ";
				// VPV-FALLBACK vpv-sidecar-load: sidecar rule error surfaced in pipelineSettingsProblems and logged
				DebugLog::Log("vpv.cfg: sidecar profile rule evaluation failed: %s", sidecarRuleErr.c_str());
			}
			for (const auto& sec : orderedSections)
				RendererSettingsHooks::ReadProfile(cfg, sec.section, sec.name, sec.contentGated, candidateVpv);
			// Remove problems appended by the first ReadGlobal (preserving ReadBase and ReadProfile problems)
			// before the second ReadGlobal runs so each invalid key is reported once.
			if (problemsAfterGlobal > problemsBeforeGlobal &&
				problemsAfterGlobal <= candidateVpv.pipelineSettingsProblems.size())
			{
				candidateVpv.pipelineSettingsProblems.erase(
					problemsBeforeGlobal, problemsAfterGlobal - problemsBeforeGlobal);
			}
			RendererExtension::SettingsLoad(c);
			if (sourceHostConfig)
			{
				std::string hostQueueProfile;
				if (effectiveRuleLookup)
					effectiveRuleLookup("profile.queue", hostQueueProfile);
				Vpv::ProfileQueueAdvice::ValidateLoadedSidecarQueue(
					cfg,
					*sourceHostConfig,
					usedLegacy,
					hostQueueProfile,
					effectiveRuleLookup);
			}
		}
	};

	if (unattachedLocked)
	{
		candidateVpv = RendererSettingsExtension{};
		candidateVpv.pipelineOriginalPathway = true;
		candidateVpv.sceneCameraModel = false;
		candidateBillDebandExplicit = true;
		hasCandidateBillDebandExplicit = true;
		hasExplicitPathway = true;
	}
	else if (sourceSidecarFailed || candidateSidecarFailed)
	{
		InvalidChoice::ResetSession();
		RetiredChoice::ResetSession();
		ReportRuntimeIssuesToChoices(sourceReportedIssues);
		if (candidateConfig.get() != sourceHostConfig.get())
			ReportRuntimeIssuesToChoices(candidateReportedIssues);
		// M2/M3/F6/F71 (Owner 2026-12-24): damaged/invalid vpv.cfg STAYS IN VP-V. Keep last accepted
		// VP-V settings from this renderer or the process-wide cache (survives renderer rebuilds),
		// else VP-V defaults, and run PostLoad so every restart-fingerprint field matches identically.
		bool haveLastGood = false;
		if (s)
		{
			std::lock_guard<std::mutex> lock(s->publishedVpvMutex);
			if (s->publishedVpvAvailable)
			{
				candidateVpv = s->publishedVpvSettings;
				candidateBillDebandExplicit = s->publishedBillDebandExplicit;
				haveLastGood = true;
			}
		}
		if (!haveLastGood)
		{
			candidateVpv = RendererSettingsExtension{};
			if (effectiveSourceConfig)
			{
				// MUST-FIX #1: retain the last-accepted copy's OWN pathway.
				readCandidateFromSidecar(*effectiveSourceConfig, sourceUsedLegacy, /*forceStayVpv=*/false);
			}
			else
			{
				// No last-accepted copy exists: force VP-V with defaults.
				// CAMERA-BUILD-SPEC-2 s2.4/s9.3: unreadable settings file explicitly sets camera_model off (never inherits default on).
				candidateVpv.pipelineOriginalPathway = false;
				candidateVpv.sceneCameraModel = false;
			}
			candidateBillDebandExplicit = true;
		}
		candidateVpv.pipelineSettingsProblems.clear();
		if (!sourceSidecarErr.empty())
			candidateVpv.pipelineSettingsProblems += sourceSidecarErr + "; ";
		else if (!sourceIssueText.empty())
			candidateVpv.pipelineSettingsProblems += sourceIssueText + "; ";
		if (!candidateSidecarErr.empty() && candidateSidecarErr != sourceSidecarErr)
			candidateVpv.pipelineSettingsProblems += candidateSidecarErr + "; ";
		else if (!candidateIssueText.empty() && candidateIssueText != sourceIssueText)
			candidateVpv.pipelineSettingsProblems += candidateIssueText + "; ";
		{
			std::string fallbackChroma;
			bool fallbackPresentEveryVsync = false;
			if (sourceHostConfig)
			{
				RendererConfigView(*sourceHostConfig).TryGetDisplayString("chroma_upscaler", fallbackChroma);
				RendererConfigView(*sourceHostConfig).TryGetDisplayBool("present_every_vsync", fallbackPresentEveryVsync);
			}
			RendererExtension::SettingsLoadContext c;
			RendererExtension::SettingsOverrides overrides;
			c.phase = RendererExtension::SettingsPhase::PostLoad;
			c.config = effectiveSourceConfig ? effectiveSourceConfig.get() : sourceHostConfig.get();
			c.settings = &candidateVpv;
			c.flag = fallbackPresentEveryVsync;
			c.other = fallbackChroma.empty() ? nullptr : &fallbackChroma;
			c.result = &overrides;
			RendererExtension::SettingsLoad(c);
		}
		hasCandidateBillDebandExplicit = true;
		hasExplicitPathway = true;
	}
	else if (hasVideoState && hadStaging)
	{
		candidateVpv = stagedSettings;
		candidateBillDebandExplicit = stagedBillDebandExplicit;
		hasCandidateBillDebandExplicit = true;
		hasExplicitPathway = true;
	}
	else if (effectiveSourceConfig)
	{
		InvalidChoice::ResetSession();
		RetiredChoice::ResetSession();
		ReportRuntimeIssuesToChoices(sourceReportedIssues);
		if (candidateConfig.get() != sourceHostConfig.get())
			ReportRuntimeIssuesToChoices(candidateReportedIssues);
		readCandidateFromSidecar(*effectiveSourceConfig, sourceUsedLegacy, /*forceStayVpv=*/false);
		if (!sourceIssueText.empty())
			candidateVpv.pipelineSettingsProblems += sourceIssueText + "; ";
		std::string fallbackChroma;
		bool fallbackPresentEveryVsync = false;
		if (sourceHostConfig)
		{
			RendererConfigView(*sourceHostConfig).TryGetDisplayString("chroma_upscaler", fallbackChroma);
			RendererConfigView(*sourceHostConfig).TryGetDisplayBool("present_every_vsync", fallbackPresentEveryVsync);
		}
		RendererExtension::SettingsLoadContext c;
		RendererExtension::SettingsOverrides overrides;
		c.phase = RendererExtension::SettingsPhase::PostLoad;
		c.config = effectiveSourceConfig.get();
		c.settings = &candidateVpv;
		c.flag = fallbackPresentEveryVsync;
		c.other = fallbackChroma.empty() ? nullptr : &fallbackChroma;
		c.result = &overrides;
		RendererExtension::SettingsLoad(c);
		if (sourceHostConfig)
		{
			std::vector<std::string> hostMatchedSections;
			const bool targetModel = RendererProfileConfig::IsTargetModel(*sourceHostConfig);
			const std::vector<std::string> hostSectionNames = targetModel
				? sourceHostConfig->GetSectionNames()
				: std::vector<std::string>();
			static const char* const kHostSelectionGroups[] = {
				"input", "scaling", "motion", "display", "color", "viewport", "zoom", "output"
			};
			for (size_t gi = 0; gi < sizeof(kHostSelectionGroups) / sizeof(kHostSelectionGroups[0]); ++gi)
			{
				const std::string group(kHostSelectionGroups[gi]);
				const auto selIt = snapshot.effectiveSelections.find(group);
				if (selIt == snapshot.effectiveSelections.end() || selIt->second.empty())
					continue;
				if (targetModel)
				{
					// Mirror LibplaceboVideoRenderer.cpp ApplyAutomaticProfiles: target model
					// evaluates only the first selected profile and skips the group if missing.
					const std::string& profileName = selIt->second.front();
					const std::string normProfile = ConfigFile::NormalizeName(profileName);
					if (normProfile.empty())
						continue;
					const std::string root = (group == "display")
						? std::string("vprenderer")
						: ("vprenderer." + group);
					const std::string section =
						ProfileSectionIdentity::Resolve(*sourceHostConfig, root, profileName);
					if (section.empty() || !sourceHostConfig->HasSection(section))
						continue;
					const bool hasRoot = sourceHostConfig->HasSection(root);
					// Mirror LibplaceboVideoRenderer.cpp ApplyAutomaticProfiles target-model order.
					if (group == "color" && normProfile != "base" && hasRoot)
						hostMatchedSections.push_back(root);
					if (!hasRoot)
					{
						// Mirror RendererProfileConfig::ReadTarget: namedBaseline picks the first
						// valid variant in file order (no special precedence for "default").
						std::string defaultSelection;
						const std::string prefix = root + ".";
						for (const std::string& candidate : hostSectionNames)
						{
							if (candidate.rfind(prefix, 0) != 0)
								continue;
							const std::string name = candidate.substr(prefix.size());
							if (group == "display" && RendererProfileConfig::IsRendererChildNamespace(name))
								continue;
							if (name.find('.') != std::string::npos ||
								!RendererProfileConfig::IsIdentifier(name) ||
								((group == "viewport" || group == "zoom") &&
									RendererProfileConfig::IsReservedViewportIdentifier(name)))
								continue;
							defaultSelection = name;
							break;
						}
						if (!defaultSelection.empty())
						{
							const std::string baselineSection =
								ProfileSectionIdentity::Resolve(*sourceHostConfig, root, defaultSelection);
							if (!baselineSection.empty() && baselineSection != section &&
								sourceHostConfig->HasSection(baselineSection))
								hostMatchedSections.push_back(baselineSection);
						}
					}
					hostMatchedSections.push_back(section);
				}
				else
				{
					for (const std::string& profileName : selIt->second)
					{
						if (!profileName.empty())
							hostMatchedSections.push_back("profiles." + group + "." + profileName);
					}
				}
			}
			candidateBillDebandExplicit = VpvLvrHelpers::ScanExplicitBillOverrides(
				*sourceHostConfig, hostMatchedSections).debandExplicit;
			hasCandidateBillDebandExplicit = true;
		}
		if (candidateVpv.pipelineOriginalPathway)
		{
			InvalidChoice::ResetSession();
			RetiredChoice::ResetSession();
		}
		hasExplicitPathway = true;
	}

	if (s && implReady && (hasVideoState || effectiveSourceConfig || sourceSidecarFailed || candidateSidecarFailed))
	{
		RendererSettingsExtension published;
		bool publishedBillDebandExplicit = true;
		bool havePublished = false;
		{
			std::lock_guard<std::mutex> lock(s->publishedVpvMutex);
			havePublished = s->publishedVpvAvailable;
			if (havePublished)
			{
				published = s->publishedVpvSettings;
				publishedBillDebandExplicit = s->publishedBillDebandExplicit;
			}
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
			else
			{
				const bool vpvChanged = RendererSettingsHooks::Fingerprint(published, true) !=
					RendererSettingsHooks::Fingerprint(candidateVpv, true);
				std::lock_guard<std::mutex> lock(s->pendingVpvMutex);
				const bool effectiveBillDebandExplicit = s->hasPendingBillDebandExplicit
					? s->pendingBillDebandExplicit
					: (s->hasLatestBillDebandExplicit
						? s->latestBillDebandExplicit
						: publishedBillDebandExplicit);
				const bool debandExplicitChanged = hasCandidateBillDebandExplicit &&
					candidateBillDebandExplicit != effectiveBillDebandExplicit;
				if (vpvChanged || debandExplicitChanged)
				{
					s->pendingVpvSettings = candidateVpv;
					s->hasPendingVpvSettings = true;
					if (hasCandidateBillDebandExplicit)
					{
						s->pendingBillDebandExplicit = candidateBillDebandExplicit;
						s->hasPendingBillDebandExplicit = true;
						s->latestBillDebandExplicit = candidateBillDebandExplicit;
						s->hasLatestBillDebandExplicit = true;
					}
				}
				else if (hasCandidateBillDebandExplicit && s->hasPendingBillDebandExplicit)
				{
					s->pendingBillDebandExplicit = candidateBillDebandExplicit;
					s->latestBillDebandExplicit = candidateBillDebandExplicit;
					s->hasLatestBillDebandExplicit = true;
				}
			}
		}
	}

	if (s && !unattachedLocked && !rendererRestartRequired && !sourceSidecarFailed && !candidateSidecarFailed)
	{
		if (hadStaging)
		{
			std::atomic_store(&s->customShaderParams, stagedCustomParams);
		}
		else if (sourceHostConfig)
		{
			auto customParams = std::make_shared<Vpv::TargetShaderPolicy::CustomShaderParamTable>();
			if (effectiveSourceConfig && effectiveSourceConfig.get() != sourceHostConfig.get() &&
				!candidateVpv.pipelineOriginalPathway)
				Vpv::TargetShaderPolicy::CollectCustomShaderParametersWithSidecar(*sourceHostConfig, *effectiveSourceConfig, *customParams);
			else
				Vpv::TargetShaderPolicy::CollectCustomShaderParameters(*sourceHostConfig, *customParams);
			std::atomic_store(&s->customShaderParams,
				std::shared_ptr<const Vpv::TargetShaderPolicy::CustomShaderParamTable>(std::move(customParams)));
		}
	}

	// Compute Dynamic Drive & lowLatencyQueue next state once; apply immediately when no restart is
	// pending, or stage on RendererState for AfterBuild when (rendererRestartRequired && implReady)
	// so RunningPathway, Dynamic Drive, and lowLatencyQueue never split-brain a live Impl before restart.
	std::string sourceKind;
	if (snapshot.configuration && !snapshot.LookupVariable("source", sourceKind))
		sourceKind.clear();
	if (sourceKind.empty())
		sourceKind = activeRuleVars.source;
	const bool projectorRuns = !unattachedLocked && (!hasExplicitPathway ||
		OutputSegments::BuildPipelineSlotsPlan(candidateVpv).next.Runs(
			PipelineSlots::Id::DriveProjectorControl));
	const std::shared_ptr<const ConfigFile> effectiveDriveSnapshot =
		(!unattachedLocked && snapshot.configuration)
			? effectiveSourceConfig
			: std::shared_ptr<const ConfigFile>();
	const std::shared_ptr<const ConfigFile> effectiveDriveCandidate =
		unattachedLocked
			? std::shared_ptr<const ConfigFile>()
			: (candidateConfig
				? effectiveCandidateConfig
				: effectiveSourceConfig);
	// S2/F71: pass retained accepted effectiveSourceConfig so applying while vpv.cfg is
	// damaged preserves a low-latency profile instead of flipping to the normal queue.
	const bool nextLowLatencyQueue = !unattachedLocked &&
		!candidateVpv.pipelineOriginalPathway &&
		Vpv::ProfileQueueAdvice::ForSnapshot(
			snapshot,
			&activeRuleVars,
			effectiveSourceConfig.get(),
			sourceUsedLegacy,
			effectiveRuleLookup).queue.lowLatencyPath;

	if (!(rendererRestartRequired && implReady))
	{
		{
			std::lock_guard<std::mutex> lock(rs.m_deferredRestartMutex);
			rs.m_deferredRestart = RendererState::DeferredRestartState{};
		}
		if (!unattachedLocked && (hasExplicitPathway || sourceSidecarFailed || candidateSidecarFailed))
		{
			Vpv::RunningPathway::Store(candidateVpv.pipelineOriginalPathway);
		}
		// Retires A3-R4 cleanly: Dynamic Drive learns every accepted snapshot (including Original
		// to close the port, and build-in-progress / no-renderer cases). Pass effective sidecar
		// vpv.cfg (never stale VideoProcessor.cfg once vpv.cfg exists; F6/F71 keeps last accepted on error).
		const bool acceptedVpvDrive = !unattachedLocked && !candidateVpv.pipelineOriginalPathway && (effectiveDriveCandidate || effectiveDriveSnapshot);
		{
			std::lock_guard<std::mutex> stateGuard(r.m_stateMutex);
			const bool implReadyNow = s != nullptr && r.m_implInitialized.load(std::memory_order_acquire);
			rs.m_dynamicDrive.ApplyAcceptedSnapshot(
				&r,
				effectiveDriveCandidate.get(),
				hasExplicitPathway,
				candidateVpv.pipelineOriginalPathway,
				effectiveDriveSnapshot,
				sourceKind,
				rs.DynamicDriveContext(),
				rendererRestartRequired,
				implReadyNow,
				projectorRuns);
			rs.m_hasAcceptedDriveSnapshot.store(acceptedVpvDrive, std::memory_order_release);
			rs.m_acceptedDriveProjectorRuns.store(acceptedVpvDrive && projectorRuns, std::memory_order_release);
			rs.m_pendingDynamicDriveAttach.store(!implReadyNow && acceptedVpvDrive, std::memory_order_release);
		}

		rs.m_lowLatencyQueue.store(nextLowLatencyQueue, std::memory_order_release);
		if (s)
		{
			s->queueProfileLowLatency.store(rs.m_lowLatencyQueue.load(std::memory_order_acquire), std::memory_order_release);
			s->SyncEffectiveLowLatency();
		}
	}
	else if (!unattachedLocked)
	{
		std::lock_guard<std::mutex> lock(rs.m_deferredRestartMutex);
		rs.m_deferredRestart.valid = true;
		rs.m_deferredRestart.hasExplicitPathway = hasExplicitPathway || sourceSidecarFailed || candidateSidecarFailed;
		rs.m_deferredRestart.candidateOriginalPathway = candidateVpv.pipelineOriginalPathway;
		rs.m_deferredRestart.projectorRuns = projectorRuns;
		rs.m_deferredRestart.lowLatencyQueue = nextLowLatencyQueue;
		rs.m_deferredRestart.effectiveDriveCandidate = effectiveDriveCandidate;
		rs.m_deferredRestart.effectiveDriveSnapshot = effectiveDriveSnapshot;
		rs.m_deferredRestart.sourceKind = sourceKind;
	}
}

