// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P14 (LIB-MISC moves): the VP-V part of UnifiedProfileRuntime's snapshot builder, moved out of
// UnifiedProfileRuntime.cpp. Computes motion lookahead depth, general_rate_fixes, and VP-V queue
// extras (target_latency_ms, low_latency_path, Original pathway queue neutralisation) directly
// from Bill's untouched UnifiedProfileRuntime::Snapshot and ConfigFile with ZERO edits to Bill's
// UnifiedProfileRuntime.{h,cpp} or RendererProfileConfig::ResolvedQueue.
// Declarations only: bodies compile in VpvProfileQueueAdvice.cpp.

#include <DisplayRuleExpression.h>

#include <cstddef>
#include <functional>
#include <string>

class ConfigFile;
namespace RendererProfileConfig { struct ResolvedQueue; }
namespace UnifiedProfileRuntime { struct Snapshot; }

namespace Vpv
{
	namespace ProfileRules { struct RuleVariables; }
	namespace ProfileQueueAdvice
	{
		struct Advice
		{
			size_t lookAheadQueueFrames = 0;
			bool generalRateFixes = true;
		};

		struct QueueExtras
		{
			bool hasTargetLatencyMs = false;
			int targetLatencyMs = 0;
			// CFB-LAT: a section decided the delay (explicit value, or a variant's own target_frames switched it off).
			bool latencyDecided = false;
			// CFB-LAT: the delay is the VP-V standard default (nothing in the configuration set it); logged as such.
			bool latencyIsStandardDefault = false;
			bool hasLowLatencyPath = false;
			bool lowLatencyPath = false;
		};

		struct SnapshotAdvice
		{
			size_t lookAheadQueueFrames = 0;
			bool generalRateFixes = true;
			bool originalPathway = false;
			bool hasActivePictureLookaheadFrames = false;
			size_t activePictureLookaheadFrames = 0;
			std::string effectiveQueueProfile;
			QueueExtras queue;
		};

		struct ViewportBlanking
		{
			int left = 0;
			int top = 0;
			int right = 0;
			int bottom = 0;
		};

		// setting(key, fallback) returns the normalized profile value of a key (the fallback when no profile sets it).
		using Setting = std::function<std::string(const char* key, const std::string& fallback)>;

		// GEM-032 (config-schema MUST-2) and GEM-034: updates RunningPathway atomically from `config`
		// and neutralises VP-V queue keys when Original pathway is active.
		bool BillQueueOnOriginal(const ConfigFile* config, RendererProfileConfig::ResolvedQueue& queue,
			QueueExtras* extras = nullptr);

		// sourceHz is the measured source rate (0 = unknown). originalPathway: the Original pathway is in force
		// (GEM-034: Bill's queue, so no look-ahead depth and no general-rate fixes).
		Advice Compute(const Setting& setting, double sourceHz, bool originalPathway = false);

		// Resolves VP-V queue extras (target_latency_ms with default-queue inheritance + target_frames override,
		// and per-profile low_latency_path with Low_Latency name default) for a single queue profile.
		QueueExtras ResolveQueueExtras(const ConfigFile& config, const std::string& profileName);

		// Resolves VP-V queue extras, lookAheadQueueFrames, generalRateFixes, and Original-pathway
		// neutralisation directly from Bill's untouched UnifiedProfileRuntime::Snapshot, evaluating
		// sidecar vpv.cfg when: rules against ruleVars (or ActiveRuleVariables() when null).
		// When retainedVpvConfig is non-null (during a CB-D-3 rejected live reload episode), a
		// sidecar load failure retains *retainedVpvConfig instead of flipping RunningPathway.
		SnapshotAdvice ForSnapshot(const UnifiedProfileRuntime::Snapshot& snapshot,
			const Vpv::ProfileRules::RuleVariables* ruleVars = nullptr,
			const ConfigFile* retainedVpvConfig = nullptr,
			bool retainedIsLegacyFallback = false,
			DisplayRuleExpression::ValueLookup fallbackLookup = DisplayRuleExpression::ValueLookup());

		// Validates VP-V sidecar [queue] / [queue.<profile>] keys (target_latency_ms, low_latency_path,
		// active_picture_lookahead_frames) during OnSettingsLoaded so InvalidChoice notices survive Build / OnVideoState.
		void ValidateLoadedSidecarQueue(
			const ConfigFile& vpvCfg,
			const ConfigFile& hostCfg,
			bool usedLegacyFallback,
			const std::string& hostQueueProfile,
			const DisplayRuleExpression::ValueLookup& combinedLookup);

		// Reads VP-V panel-edge blanking keys (blank_left/top/right/bottom) for a viewport profile.
		ViewportBlanking ReadViewportBlanking(const ConfigFile& config, const std::string& profileName);
	}
}
