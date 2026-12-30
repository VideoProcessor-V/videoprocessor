// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>
#include "VpvRendererSettings.h"
#include "VpvSidecarConfig.h"
#include "VpvTdV2Settings.h"

#include <ConfigFile.h>
#include <DebugLog.h>
#include <DisplayRuleExpression.h>
#include <QualityProfileMigration.h>
#include <VP-V/core/lib/IntentDescriptor.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSettings.h>
#include <RendererConfigView.h>
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <VP-V/core/lib/RetiredChoiceNotice.h>
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/host/MainSchemaHooks.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/core/SlotSwitchSettings.h>
#include <VP-V/modules/colour/appearance/AmbientConfig.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutHostPolicy.h>
#include <VP-V/modules/output/dither/OutputDepthPolicy.h>
#include <VP-V/modules/output/presentation/PresentationOwner.h>
#include <VP-V/modules/repair/grain_split/GrainTierPolicy.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/core/vprenderer/EdgeBlanking.h>
#include <VP-V/modules/motion/consumers/InterpolationPolicy.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <locale>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

namespace
{
	// The value that runs instead, for an InvalidChoice report (printf-style; the same text the log line carries).
	const char* LatencyModeToken(VpSkeleton::Admission::LatencyMode m)
	{
		switch (m)
		{
		case VpSkeleton::Admission::LatencyMode::Standard: return "standard";
		case VpSkeleton::Admission::LatencyMode::AvrSafe: return "avr_safe";
		case VpSkeleton::Admission::LatencyMode::Games: return "games";
		case VpSkeleton::Admission::LatencyMode::Competitive: return "competitive";
		}
		return "standard";
	}

	std::string FormatUsed(const char* format, ...)
	{
		char buffer[128];
		va_list args;
		va_start(args, format);
		std::vsnprintf(buffer, sizeof(buffer), format, args);
		va_end(args);
		return std::string(buffer);
	}

	// Copies of the host's ParseDouble / ParseInteger (LibplaceboVideoRenderer.cpp), same behaviour.
	// The host helpers sit in that file's anonymous namespace (no seam without a Bill-file edit), so every numeric
	// read in this file goes through these copies; raw strtod/strtol are not used (they accept leading blanks).
	bool ParseDouble(const std::string& value, double& parsed)
	{
		const std::string trimmed = ConfigFile::Trim(value);
		return DisplayRuleExpression::ParseNumber(trimmed, parsed) && std::isfinite(parsed);
	}

	bool ParseInteger(const std::string& value, int minimum, int maximum, int& parsed)
	{
		try
		{
			const std::string trimmed = ConfigFile::Trim(value);
			size_t consumed = 0;
			const int candidate = std::stoi(trimmed, &consumed);
			if (consumed != trimmed.size() || candidate < minimum || candidate > maximum)
				return false;
			parsed = candidate;
			return true;
		}
		catch (const std::exception&)
		{
			return false;
		}
	}

	// Copies of the host's TryGetDisplayString / ReadChoice (LibplaceboVideoRenderer.cpp), same behaviour and log text.
	bool TryGetDisplayString(const ConfigFile& config, const char* key, std::string& value)
	{
		return RendererConfigView(config).TryGetDisplayString(key, value);
	}

	std::string ReadChoice(const ConfigFile& config, const char* key, const char* defaultValue,
		std::initializer_list<const char*> choices)
	{
		std::string rawValue;
		if (!TryGetDisplayString(config, key, rawValue))
			return defaultValue;

		const std::string value = ConfigFile::NormalizeName(rawValue);
		for (const char* choice : choices)
		{
			if (value == choice)
				return value;
		}

		DebugLog::Log(
			"libplacebo: invalid %s value '%s'; using %s",
			key,
			rawValue.c_str(),
			defaultValue);
		InvalidChoice::Report("vprenderer", key, rawValue, defaultValue);
		return defaultValue;
	}

	// Pruning 2026-10-17: one log line per retired key or value a profile section still holds
	// (once per section and key for the process); the file loads and the setting is ignored or
	// migrated (RetiredSettings.h).
	void LogRetiredSettings(const std::string& section, const std::map<std::string, std::string>& values)
	{
		static std::mutex lock;
		static std::set<std::string> logged;
		for (const auto& value : values)
		{
			std::string note;
			const RetiredSettings::Key* key = RetiredSettings::FindKey(value.first);
			if (key == nullptr)
				key = RetiredSettings::FindVpvKey(value.first);   // A2: VP-V's own retired keys, the same mechanism
			if (key != nullptr)
				note = RetiredSettings::KeyNote(section, *key);
			else if (const RetiredSettings::Value* retired = RetiredSettings::FindValue(value.first, value.second))
				note = RetiredSettings::ValueNote(section, *retired);
			if (note.empty()) continue;
			std::lock_guard<std::mutex> guard(lock);
			if (logged.insert(note).second)
				DebugLog::Log("profile settings: %s", note.c_str());
		}
	}

	bool IsLoadedVpvSidecarPath(const std::string& loadedPath)
	{
		if (loadedPath.empty())
			return false;
		const size_t slash = loadedPath.find_last_of("\\/");
		const std::string base = (slash == std::string::npos) ? loadedPath : loadedPath.substr(slash + 1);
		const size_t expectedLen = std::strlen(Vpv::SidecarConfig::kFilename);
		if (base.size() != expectedLen)
			return false;
		for (size_t i = 0; i < expectedLen; ++i)
		{
			if (std::tolower(static_cast<unsigned char>(base[i])) !=
				std::tolower(static_cast<unsigned char>(Vpv::SidecarConfig::kFilename[i])))
				return false;
		}
		return true;
	}

	bool IsRetiredDefaultNormalizedEntry(const std::string& rawKey, const std::string& rawValue)
	{
		const std::string key = ConfigFile::NormalizeName(rawKey);
		const std::string val = ConfigFile::NormalizeName(rawValue);
		if (RetiredSettings::FindKey(key) != nullptr || RetiredSettings::FindVpvKey(key) != nullptr)
			return true;
		if (key == "interpolation_grain" && (val == "blend" || val == "preserve"))
			return true;
		if (key == "dither_vectors" && (val == "own" || val == "auto"))
			return true;
		if (key == "dither_need" && val == "off")
			return true;
		return false;
	}

	// Stage C: resolve sibling vpv.cfg via Vpv::SidecarConfig::LoadEffective.
	// If the caller already loaded vpv.cfg directly, reuse it without re-loading.
	// When vpv.cfg exists, it is the single source of truth; on load error, surface
	// visibly in pipelineSettingsProblems and return an empty ConfigFile (never silently
	// merge stale VideoProcessor.cfg keys).
	const ConfigFile& EffectiveSidecarConfig(
		const ConfigFile& hostConfig,
		ConfigFile& storage,
		VpvRenderer::Fields& settings,
		bool* outLoadFailed = nullptr)
	{
		if (outLoadFailed)
			*outLoadFailed = false;
		if (IsLoadedVpvSidecarPath(hostConfig.GetLoadedPath()))
			return hostConfig;
		std::string sidecarError;
		if (!Vpv::SidecarConfig::LoadEffective(hostConfig, storage, nullptr, &sidecarError))
		{
			if (outLoadFailed)
				*outLoadFailed = true;
			if (!sidecarError.empty() &&
				settings.pipelineSettingsProblems.find(sidecarError) == std::string::npos)
			{
				settings.pipelineSettingsProblems += sidecarError + "; ";
			}
			storage = ConfigFile();
		}
		return storage;
	}

	// CAMERA-BUILD-SPEC-2 s2: resolves [vpv.camera] camera_model through the ONE shared helper.
	void ApplySceneCameraModelSetting(const ConfigFile& config, bool configReadable, VpvRenderer::Fields& settings, bool emitWarnings = true)
	{
		const Vpv::Camera::CameraModelDecision dec =
			Vpv::Camera::ResolveCameraModelConfig(config, settings.pipelineOriginalPathway, configReadable);
		settings.sceneCameraModel = dec.enabled;
		if (emitWarnings && dec.invalid && !settings.pipelineOriginalPathway)
		{
			const std::string prob = "camera_model '" + dec.rawValue + "' (on|off); ";
			if (settings.pipelineSettingsProblems.find(prob) == std::string::npos)
			{
				DebugLog::Log("libplacebo: invalid [vpv.camera] camera_model value '%s'; using on", dec.rawValue.c_str());
				InvalidChoice::Report("vpv.camera", "camera_model", dec.rawValue, "on");
				settings.pipelineSettingsProblems += prob;
			}
		}
	}
}

namespace VpvRendererSettings
{
	void ReadProfile(const ConfigFile& hostConfig, const std::string& ruleSection, const std::string& ruleName,
		bool ruleContentGated, VpvRenderer::Fields& settings)
	{
		ConfigFile effectiveStorage;
		const ConfigFile& config = EffectiveSidecarConfig(hostConfig, effectiveStorage, settings);
		// The host's DisplayRule fields this reads, kept under the old name so the moved text is verbatim.
		const struct { const std::string& section; const std::string& name; bool contentGated; } rule{ ruleSection, ruleName, ruleContentGated };
		// Hunk B1 (profile-start block: content-gate guard, ignored keys, retired-key log, raw values)
		// Hunt 2 (cadence_class_fixes, 02-dv L6): a profile selected by `content` that set the
		// classifier's own inputs (intent_content, source_class, dejudder_pulldown,
		// cadence_class_fixes) would drop itself and loop with the hold time: those keys are
		// ignored there (the configuration check warns). Restored when this rule is done.
		struct ContentInputsGuard
		{
			VpvRenderer::Fields& settings;
			bool active;
			InterpolationPolicy::SourceClass sourceClass;
			bool intentContent, dejudderPulldown, cadenceClassFixes;
			~ContentInputsGuard()
			{
				if (!active)
					return;
				settings.sourceClass = sourceClass;
				settings.intentContent = intentContent;
				settings.dejudderPulldown = dejudderPulldown;
				settings.cadenceClassFixes = cadenceClassFixes;
			}
		} contentInputsGuard{ settings, rule.contentGated && settings.cadenceClassFixes, settings.sourceClass,
			settings.intentContent, settings.dejudderPulldown, settings.cadenceClassFixes };
		if (contentInputsGuard.active)
			for (const char* key : { "intent_content", "source_class", "dejudder_pulldown", "cadence_class_fixes" })
			{
				std::string ignored;
				if (config.TryGetString(rule.section, key, ignored))
					DebugLog::Log("profile '%s': %s ignored - its when: rule reads content (cadence_class_fixes)",
						rule.section.c_str(), key);
			}
		if (const auto* values = config.GetSectionValues(rule.section))
		{
			LogRetiredSettings(rule.section, *values);
			std::string fingerprintEntries;
			for (const auto& value : *values)
			{
				// Stage C sidecar parity: ConfigFile::Load runs Bill's QualityProfileMigration on
				// any config containing [vprenderer.*], synthesizing Bill's scaling/tone preset keys
				// in memory. Those keys are already serialized by Bill's own EffectiveSettingsFingerprint,
				// so exclude their non-VP-V entries here so empty/default vpv.cfg matches no-vpv.cfg
				// without dropping any other Bill or future VP-V keys.
				if (!Vpv::SidecarConfig::IsVpvOwnedKey(rule.section, value.first, value.second))
				{
					const std::string normKey = ConfigFile::NormalizeName(value.first);
					if (QualityProfileMigration::ProcessingKey(normKey) ||
						normKey == "peak_detection" || normKey == "contrast_recovery" || normKey == "quality")
						continue;
				}
				if (!IsRetiredDefaultNormalizedEntry(value.first, value.second))
					fingerprintEntries += value.first + "=" + value.second + ";";
			}
			if (!fingerprintEntries.empty())
				settings.profileValues += rule.section + "{" + fingerprintEntries + "}";
		}
		// Hunk B2 (tryChoice) and the readChoice helper copied from the host (identical log text)
		auto readChoice = [&config, &rule](const char* key, std::string& target,
			std::initializer_list<const char*> choices)
		{
			std::string raw;
			if (!config.TryGetString(rule.section, key, raw)) return;
			const std::string value = ConfigFile::NormalizeName(raw);
			for (const char* choice : choices)
				if (value == choice) { target = value; return; }
			{
				DebugLog::Log("display rule '%s': invalid %s value '%s'; retaining base setting", rule.name.c_str(), key, raw.c_str());
				InvalidChoice::Report(rule.section, key, raw, "base setting");
			}
		};
		// The raw on/off-style compares below, case-insensitive like the validation (audit 2026-10-16:
		// a hand-written "On" passed Apply and was then ignored).
		auto tryChoice = [&config, &rule](const char* key, std::string& out)
		{
			if (!config.TryGetString(rule.section, key, out)) return false;
			out = ConfigFile::NormalizeName(out);
			return true;
		};
		const auto readViewportString = [&](const char* genericKey,
			std::string& value)
		{
			return config.TryGetString(rule.section, genericKey, value);
		};
		std::string raw;
		// Hunk B3 (capture, source resolution, deband_vp, ...)
		readChoice("motion_engine", settings.motionEngine, { "auto", "vp", "smooth_motion" });
		readChoice("dejudder_low_res", settings.dejudderLowRes, { "off", "search", "all" });
		readChoice("capture_path", settings.capturePath, { "standard", "gpu" });
		readChoice("capture_upload", settings.captureUpload, { "auto", "render", "early" });
		readChoice("dv_display_mapping", settings.dvDisplayMapping, { "vp", "original" });   // CF-1 P3
		readChoice("dv_post_decode_deband", settings.dvPostDecodeDeband, { "auto", "off" });   // CF-DV P5
		readChoice("dv_tone_mapping", settings.dvToneMapping, { "libplacebo", "dolby_style" });   // feat/dv-l8
		readChoice("appearance_room", settings.appearanceRoom, { "cinema", "living_low", "living_lit", "auto" });   // CF-1 CAM-4
		config.TryGetString(rule.section, "dv_compare_capture_folder", settings.dvCompareCaptureFolder);   // feat/dv-l8 WIP
		config.TryGetString(rule.section, "source_geometry_detect", settings.sourceGeometryDetect);   // SID r2: recognition set
		readChoice("source_range", settings.sourceRange, { "auto", "full", "limited" });
		readChoice("hdr10_plus", settings.hdr10Plus, { "off", "auto" });
		readChoice("deband_vp", settings.debandVp, { "off", "auto", "on" });
		readChoice("low_bitrate_handling", settings.lowBitrateHandling, { "auto", "off", "on" });
		{
			size_t tdFieldCount = 0;
			const VpvTdV2Settings::FieldRef* tdFields = VpvTdV2Settings::Fields(tdFieldCount);
			for (size_t i = 0; i < tdFieldCount; ++i)
			{
				std::string tdRaw;
				if (!config.TryGetString(rule.section, tdFields[i].key, tdRaw))
					continue;
				std::string problem;
				if (!VpvTdV2Settings::Assign(settings, tdFields[i], tdRaw, problem))
				{
					DebugLog::Log("display rule '%s': %s; retaining base setting",
						rule.name.c_str(), problem.c_str());
					InvalidChoice::Report(rule.section, tdFields[i].key, tdRaw, VpvTdV2Settings::ValueOf(settings, tdFields[i]));
				}
			}
		}
		{
			// native | auto | any height in lines (general, owner's standing rule).
			std::string value;
			if (config.TryGetString(rule.section, "source_resolution", value))
			{
				value = ConfigFile::NormalizeName(value);
				if (value == "native" || value == "auto" || SourceRebase::ClassHeight(value) > 0)
					settings.sourceResolution = value;
				else
				{
					DebugLog::Log("display rule '%s': invalid source_resolution '%s'; retaining base setting",
						rule.name.c_str(), value.c_str());
					InvalidChoice::Report(rule.section, "source_resolution", value, settings.sourceResolution);   // SR-13: visible, once
				}
			}
			// A refused value is also listed under "Fallbacks engaged" (pipelineSettingsProblems), not only logged.
			auto refuse = [&](const char* key, const std::string& refused, const char* expected) {
				DebugLog::Log("display rule '%s': invalid %s '%s'; retaining base setting",
					rule.name.c_str(), key, refused.c_str());
				settings.pipelineSettingsProblems += std::string(key) + ": '" + refused + "' is not " + expected +
					"; base setting kept; ";
			};
			if (config.TryGetString(rule.section, "source_resolution_auto_min_confidence", value))
			{
				double v = 0.0;
				if (ParseDouble(value, v) && v >= 0.0 && v <= 1.0)
					settings.sourceResolutionAutoMinConfidence = v;
				else
					refuse("source_resolution_auto_min_confidence", value, "a number in 0..1");
			}
			// Latch review 2026-10-17: the switch timing (seconds).
			auto readSeconds = [&](const char* key, double lo, double hi, double& out) {
				if (!config.TryGetString(rule.section, key, value)) return;
				double v = 0.0;
				if (ParseDouble(value, v) && v >= lo && v <= hi)
					out = v;
				else
					refuse(key, value, ("a number in " + std::to_string(lo) + ".." + std::to_string(hi)).c_str());
			};
			readSeconds("source_resolution_engage_max_wait_s", 0.0, 600.0, settings.sourceResolutionEngageMaxWait);
			readSeconds("source_resolution_crossfade_s", 0.0, 10.0, settings.sourceResolutionCrossfade);
			readSeconds("source_resolution_release_fade_s", 0.0, 0.25, settings.sourceResolutionReleaseFade);
			if (config.TryGetString(rule.section, "source_resolution_evidence_shots", value))
			{
				int v = 0;
				if (ParseInteger(value, 1, 10, v))
					settings.sourceResolutionEvidenceShots = v;
				else
					refuse("source_resolution_evidence_shots", value, "a whole number in 1..10");
			}
			if (config.TryGetString(rule.section, "fast_object_storm_ceiling", value))
			{
				int v = 0;
				if (ParseInteger(value, 1, 32, v))
					settings.fastObjectStormCeiling = v;
				else
					refuse("fast_object_storm_ceiling", value, "a whole number in 1..32");
			}
			if (config.TryGetString(rule.section, "grain_separation_stepdown_share", value))
			{
				int wholePct = 0;
				double share = 0.0;
				std::string problem;
				if (ParseInteger(value, 1, 50, wholePct) &&
					GrainLevel::ParseStepdownSharePercent(value, share, problem))
				{
					settings.grainSeparationStepdownShare = wholePct;
				}
				else
					refuse("grain_separation_stepdown_share", value, "a whole number in 1..50");
			}
			if (config.TryGetString(rule.section, "source_resolution_evidence_seconds", value))
			{
				double v = 0.0;
				if (ParseDouble(value, v) && v >= 2.0 && v <= 120.0)
					settings.sourceResolutionEvidenceSeconds = v;
				else
					refuse("source_resolution_evidence_seconds", value, "a number in 2..120");
			}
		}
		readChoice("downscale_light", settings.downscaleLight, { "linear", "gamma" });
		readChoice("upscale_light", settings.upscaleLight, { "linear", "gamma" });
		readChoice("upscale_route", settings.upscaleRoute, { "off", "rebased_only", "always_4k" });
		readChoice("upscale_sharp", settings.upscaleSharp, { "lanczos3", "ewa_lanczossharp", "catmull_rom", "lanczos2", "lanczos4", "bicubic" });
		readChoice("upscale_safe", settings.upscaleSafe, { "hermite", "lanczos3", "catmull_rom", "ewa_lanczossharp", "bicubic", "bilinear" });
		settings.adaptive.upscaleSharp = settings.upscaleSharp;
		settings.adaptive.upscaleSafe = settings.upscaleSafe;
		// Hunk B4 (saturation, de-judder, repair, intent, ... )
		if (config.TryGetString(rule.section, "saturation", raw))
		{
			int parsedSaturation = 0;
			if (ParseInteger(raw, -100, 100, parsedSaturation))
				settings.saturation = parsedSaturation;
			else
				{
					DebugLog::Log("profile '%s': invalid saturation '%s'; keeping %d",
						rule.section.c_str(), raw.c_str(), settings.saturation);
					InvalidChoice::Report(rule.section, "saturation", raw, FormatUsed("%d", settings.saturation));
				}
		}
		if (tryChoice("dejudder_even_rates", raw))
		{
			// General (owner 2026-10-14): whole-number source rates, or also the
			// 1000/1001 rates; "30" / "30_and_29.97" are retired names (RetiredSettings).
			raw = RetiredSettings::Migrate("dejudder_even_rates", raw);
			if (raw == "whole")
				settings.dejudderEvenIncludes1001 = false;
			else if (raw == "whole_and_1001")
				settings.dejudderEvenIncludes1001 = true;
			else
				{
					DebugLog::Log("profile '%s': invalid dejudder_even_rates '%s'; keeping %s", rule.section.c_str(),
						raw.c_str(), settings.dejudderEvenIncludes1001 ? "whole_and_1001" : "whole");
					InvalidChoice::Report(rule.section, "dejudder_even_rates", raw,
						FormatUsed("%s", settings.dejudderEvenIncludes1001 ? "whole_and_1001" : "whole"));
				}
		}
		for (const auto& numeric : { std::make_tuple("dejudder_strength", 0.0, 1.0, &settings.dejudderStrength),
			std::make_tuple("dejudder_strength_even", 0.0, 1.0, &settings.dejudderStrengthEven),
			std::make_tuple("dejudder_match_tolerance", 0.5, 16.0, &settings.dejudderMatchTolerance),
			std::make_tuple("dejudder_frame_trust", 0.0, 1.0, &settings.dejudderFrameTrust),
			std::make_tuple("dejudder_motion_scale_lo", 0.0, 16.0, &settings.dejudderMotionScaleLo),
			std::make_tuple("dejudder_motion_scale_hi", 0.0, 32.0, &settings.dejudderMotionScaleHi),
			std::make_tuple("dejudder_trust_scale", 0.0, 1.0, &settings.dejudderTrustScale),
			std::make_tuple("dejudder_est_lambda", 0.0, 8.0, &settings.dejudderEstLambda),
			std::make_tuple("dejudder_est_split_sad", 0.0, 16.0, &settings.dejudderEstSplitSad),
			std::make_tuple("dejudder_roll_lo", 0.0, 200.0, &settings.dejudderRollLo),
			std::make_tuple("dejudder_roll_hi", 0.0, 400.0, &settings.dejudderRollHi),
			std::make_tuple("dejudder_roll_floor", 0.0, 1.0, &settings.dejudderRollFloor),
			std::make_tuple("dejudder_object_strength", 0.0, 1.0, &settings.dejudderObjectStrength),
			std::make_tuple("dejudder_texture_tolerance", 0.0, 4.0, &settings.dejudderTextureTolerance),
			std::make_tuple("dejudder_cut_histogram", 0.0, 2.0, &settings.dejudderCutHistogram),
			std::make_tuple("dejudder_consistency_px", 0.5, 8.0, &settings.dejudderConsistencyPx),
			std::make_tuple("dejudder_fade_floor", 0.0, 1.0, &settings.dejudderFadeFloor),
			std::make_tuple("dejudder_verify_share", 0.02, 1.0, &settings.dejudderVerifyShare),
			std::make_tuple("dejudder_pixel_trust_lo", 0.25, 16.0, &settings.dejudderPixelTrustLo),
			std::make_tuple("dejudder_pixel_trust_hi", 0.5, 32.0, &settings.dejudderPixelTrustHi),
			std::make_tuple("dejudder_hold_feather_px", 0.0, 16.0, &settings.dejudderHoldFeatherPx),
			std::make_tuple("dejudder_taper_sad", 0.0, 32.0, &settings.dejudderTaperSad),
			std::make_tuple("dither_grain_tolerance_scale", 1.0, 8.0, &settings.ditherGrainToleranceScale),
			std::make_tuple("intent_content_hold_seconds", 1.0, 60.0, &settings.intentContentHoldSeconds),
			std::make_tuple("detail_pulse_cap", DetailPulse::kCapMin, DetailPulse::kCapMax, &settings.detailPulseCap),
			std::make_tuple("texture_restore_cap", TextureRestore::kCapMin, TextureRestore::kCapMax, &settings.textureRestoreCap),
			std::make_tuple("intent_motion_min", 0.0, 1.0, &settings.intentMotionMin),
			std::make_tuple("intent_motion_min_shot_s", 0.5, 30.0, &settings.intentMotionMinShotSeconds),
			std::make_tuple("intent_ease_s", 0.0, 5.0, &settings.intentEaseSeconds),
			std::make_tuple("ambient_screen_reflect", 0.0, 1.0, &settings.ambientScreenReflect),
			std::make_tuple("ambient_max_black_nits", 0.0, 10.0, &settings.ambientMaxBlackNits),
			std::make_tuple("ambient_tau_up_s", 1.0, 600.0, &settings.ambientTauUpSeconds),
			std::make_tuple("ambient_tau_down_s", 1.0, 1800.0, &settings.ambientTauDownSeconds),
			std::make_tuple("appearance_strength", 0.0, 1.0, &settings.appearanceStrength),   // CF-1 CAM-4
			std::make_tuple("appearance_screen_white_nits", 1.0, 1000.0, &settings.appearanceScreenWhiteNits) })
		{
			if (!config.TryGetString(rule.section, std::get<0>(numeric), raw))
				continue;
			double parsed = 0.0;
			if (DisplayRuleExpression::ParseNumber(raw, parsed) &&
				parsed >= std::get<1>(numeric) && parsed <= std::get<2>(numeric))
				*std::get<3>(numeric) = parsed;
			else
				{
					DebugLog::Log("profile '%s': invalid %s '%s'; keeping %g",
						rule.section.c_str(), std::get<0>(numeric), raw.c_str(), *std::get<3>(numeric));
					InvalidChoice::Report(rule.section, std::get<0>(numeric), raw, FormatUsed("%g", *std::get<3>(numeric)));
				}
		}
		if (config.TryGetString(rule.section, "dejudder_search_range", raw))
		{
			int parsed = 0;
			if (ParseInteger(raw, 1, 16, parsed))
				settings.dejudderSearchRange = parsed;
			else
				{
					DebugLog::Log("profile '%s': invalid dejudder_search_range '%s'; keeping %d",
						rule.section.c_str(), raw.c_str(), settings.dejudderSearchRange);
					InvalidChoice::Report(rule.section, "dejudder_search_range", raw, FormatUsed("%d", settings.dejudderSearchRange));
				}
		}
		if (config.TryGetString(rule.section, "dejudder_hold_hysteresis", raw))
		{
			int parsed = 0;
			if (ParseInteger(raw, 1, 8, parsed))
				settings.dejudderHoldHysteresis = parsed;
			else
				{
					DebugLog::Log("profile '%s': invalid dejudder_hold_hysteresis '%s'; keeping %d",
						rule.section.c_str(), raw.c_str(), settings.dejudderHoldHysteresis);
					InvalidChoice::Report(rule.section, "dejudder_hold_hysteresis", raw, FormatUsed("%d", settings.dejudderHoldHysteresis));
				}
		}
		// D11: the choice "own" was removed; an old file runs the default (auto) and the session raises one visible notice.
		if (tryChoice("dither_vectors", raw))
		{
			if (RetiredChoice::Find("dither_vectors", raw))
				RetiredChoice::Report(rule.section, "dither_vectors", raw);
			else if (raw != "auto")
				{
					DebugLog::Log("profile '%s': invalid dither_vectors '%s'; keeping auto", rule.section.c_str(), raw.c_str());
					InvalidChoice::Report(rule.section, "dither_vectors", raw, "auto");
				}
		}
		// ambient_adapt is retired (owner 2026-11-12): it does nothing; a saved "on" raises the one-time notice (RetiredChoice).
		if (tryChoice("ambient_adapt", raw) && RetiredChoice::Find("ambient_adapt", raw))
			RetiredChoice::Report(rule.section, "ambient_adapt", raw);
		if (tryChoice("fbo_float32", raw))
		{
			if (raw == "auto" || raw == "on" || raw == "off")
				settings.fboFloat32 = raw == "auto" ? -1 : (raw == "on" ? 1 : 0);
			else
				{
					DebugLog::Log("profile '%s': invalid fbo_float32 '%s'; keeping %s", rule.section.c_str(), raw.c_str(),
						settings.fboFloat32 < 0 ? "auto" : (settings.fboFloat32 ? "on" : "off"));
					InvalidChoice::Report(rule.section, "fbo_float32", raw,
						FormatUsed("%s", settings.fboFloat32 < 0 ? "auto" : (settings.fboFloat32 ? "on" : "off")));
				}
		}
		for (const auto& toggle : { std::make_pair("occlusion_mask", &settings.occlusionMask),
			std::make_pair("repeat_render_reuse", &settings.repeatRenderReuse),
			std::make_pair("dejudder_global_prior", &settings.dejudderGlobalPrior),
			std::make_pair("dejudder_vector_smooth", &settings.dejudderVectorSmooth),
			std::make_pair("dejudder_occlusion_fill", &settings.dejudderOcclusionFill),
			std::make_pair("dejudder_est_candidates", &settings.dejudderEstCandidates),
			std::make_pair("dejudder_est_qpel", &settings.dejudderEstQpel),
			std::make_pair("dejudder_est_still_zero", &settings.dejudderEstStillZero),
			std::make_pair("dejudder_est_gate", &settings.dejudderEstGate),
			std::make_pair("dejudder_est_split", &settings.dejudderEstSplit),
			std::make_pair("dejudder_block_taper", &settings.dejudderBlockTaper),
			std::make_pair("dejudder_estimate_ahead", &settings.dejudderEstimateAhead),
			std::make_pair("dejudder_motion_rolloff", &settings.dejudderMotionRolloff),
			std::make_pair("dejudder_global_two", &settings.dejudderGlobalTwo),
			std::make_pair("dejudder_regional_hold", &settings.dejudderRegionalHold),
			std::make_pair("dejudder_fade_match", &settings.dejudderFadeMatch),
			std::make_pair("dejudder_verify", &settings.dejudderVerify),
			std::make_pair("dejudder_pixel_trust", &settings.dejudderPixelTrust),
			std::make_pair("dejudder_landing_check", &settings.dejudderLandingCheck),
			std::make_pair("dejudder_pulldown", &settings.dejudderPulldown),
			std::make_pair("native_rgb_ingest", &settings.nativeRgbIngest),
			std::make_pair("dv_tunnel_gpu_unpack", &settings.dvTunnelGpuUnpack),
			std::make_pair("dv_trims", &settings.dvTrims),
			std::make_pair("dv_tunnel_fixes", &settings.dvTunnelFixes),
			// R2-FIX-DVFID H1: the DV metadata fidelity switches (DvFidelitySwitches.h), each its own key, default off.
			std::make_pair("dv_l1_authority", &settings.dvFidelity.l1Authority),
			std::make_pair("dv_l1_cie_y", &settings.dvFidelity.l1CieY),
			std::make_pair("dv_l3_scene_min", &settings.dvFidelity.l3SceneMin),
			std::make_pair("dv_l9_primaries", &settings.dvFidelity.l9Primaries),
			std::make_pair("dv_scene_refresh_reset", &settings.dvFidelity.sceneRefreshReset),
			std::make_pair("dv_l5_bounds", &settings.dvFidelity.l5Bounds),
			std::make_pair("dv_ms_weight", &settings.dvFidelity.msWeight),
			std::make_pair("dv_l8_targets", &settings.dvFidelity.l8Targets),
			std::make_pair("dv_l8_gamut_match", &settings.dvFidelity.l8GamutMatch),
			std::make_pair("dv_l254_trim_level", &settings.dvFidelity.l254Level),
			std::make_pair("dv_trims_ictcp_hue", &settings.dvFidelity.ictcpHue),
			std::make_pair("dv_trims_tone_chroma", &settings.dvFidelity.toneChroma),
			std::make_pair("dv_l11_whitepoint", &settings.dvFidelity.l11Whitepoint),
			std::make_pair("dv_resync_relatch", &settings.dvFidelity.resyncRelatch),
			// Stage 12 §2c / S8-1 / Q2-B3: the residual held along the vectors (on = when they exist).
			// Legacy cnn_residual_stabilise is read before sharp_residual_stabilise so sharp_residual_stabilise takes precedence when both exist.
			std::make_pair("cnn_residual_stabilise", &settings.adaptive.cnnResidualStabilise),
			std::make_pair("sharp_residual_stabilise", &settings.adaptive.cnnResidualStabilise),
			std::make_pair("ssim_residual_stabilise", &settings.adaptive.ssimResidualStabilise),
			std::make_pair("ssim_bitrate_aware", &settings.ssimBitrateAware),
			// Film grain (owner 2026-10-17): the faithful defaults on / deband_grain off.
			std::make_pair("residual_stabilise_grain_guard", &settings.adaptive.residualGrainGuard),
			std::make_pair("deband_grain", &settings.debandGrain),
			std::make_pair("deband_vp_exclusive", &settings.debandVpExclusive),
			std::make_pair("detail_pulse_stabilise", &settings.detailPulseStabilise),
			std::make_pair("detail_pulse_fast", &settings.detailPulseFast),
			// C5 batch B (owner 2026-11-15 08:35 U7 Q4): the soft reset of detail pulse / texture restore, default on.
			std::make_pair("cut_soft_reset", &settings.cutSoftReset) })
		{
			if (!tryChoice(toggle.first, raw))
				continue;
			if (raw == "on" || raw == "off")
				*toggle.second = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid %s '%s'; keeping %s",
						rule.section.c_str(), toggle.first, raw.c_str(), *toggle.second ? "on" : "off");
					InvalidChoice::Report(rule.section, toggle.first, raw, FormatUsed("%s", *toggle.second ? "on" : "off"));
				}
		}
		// Stage 8-2: the adaptive downscale (rendering profile).
		for (const auto& numeric : { std::make_tuple("adaptive_w_base", 0.0, 1.0, &settings.adaptive.wBase),
			std::make_tuple("adaptive_edge_lo", 0.0, 255.0, &settings.adaptive.edgeLo),
			std::make_tuple("adaptive_edge_hi", 0.0, 255.0, &settings.adaptive.edgeHi),
			std::make_tuple("adaptive_grain_lo", 0.0, 64.0, &settings.adaptive.grainLo),
			std::make_tuple("adaptive_grain_hi", 0.0, 64.0, &settings.adaptive.grainHi),
			std::make_tuple("adaptive_grain_floor", 0.0, 1.0, &settings.adaptive.grainFloor),
			std::make_tuple("adaptive_grain_smooth_ms", 0.0, 10000.0, &settings.adaptive.grainSmoothMs),
			std::make_tuple("adaptive_grain_map_smooth_ms", 0.0, 10000.0, &settings.adaptive.grainMapSmoothMs),
			std::make_tuple("adaptive_grain_shadow_bias", 0.0, 1.0, &settings.adaptive.shadowBias),
			// The motion-adapted blend (VP-V scaling.output; owner 2026-10-31).
			std::make_tuple("adaptive_motion_speed_lo", 0.0, 10.0, &settings.adaptive.motionSpeedLo),
			std::make_tuple("adaptive_motion_speed_hi", 0.0, 10.0, &settings.adaptive.motionSpeedHi),
			std::make_tuple("adaptive_motion_floor", 0.0, 1.0, &settings.adaptive.motionFloor),
			std::make_tuple("adaptive_motion_smooth_ms", 0.0, 10000.0, &settings.adaptive.motionSmoothMs) })
		{
			if (!config.TryGetString(rule.section, std::get<0>(numeric), raw))
				continue;
			double parsed = 0.0;
			if (DisplayRuleExpression::ParseNumber(raw, parsed) &&
				parsed >= std::get<1>(numeric) && parsed <= std::get<2>(numeric))
				*std::get<3>(numeric) = static_cast<float>(parsed);
			else
				{
					DebugLog::Log("profile '%s': invalid %s '%s'; keeping %g",
						rule.section.c_str(), std::get<0>(numeric), raw.c_str(), *std::get<3>(numeric));
					InvalidChoice::Report(rule.section, std::get<0>(numeric), raw, FormatUsed("%g", *std::get<3>(numeric)));
				}
		}
		if (settings.adaptive.edgeHi <= settings.adaptive.edgeLo)
		{
			const float prevHi = settings.adaptive.edgeHi;
			settings.adaptive.edgeHi = (std::min)(255.0f, settings.adaptive.edgeLo + 1.0f);
			InvalidChoice::Report(rule.section, "adaptive_edge_hi", FormatUsed("%g", prevHi),
				FormatUsed("%g", settings.adaptive.edgeHi));
		}
		if (settings.adaptive.grainHi <= settings.adaptive.grainLo)
		{
			const float prevHi = settings.adaptive.grainHi;
			settings.adaptive.grainHi = (std::min)(64.0f, settings.adaptive.grainLo + 0.5f);
			InvalidChoice::Report(rule.section, "adaptive_grain_hi", FormatUsed("%g", prevHi),
				FormatUsed("%g", settings.adaptive.grainHi));
		}
		if (settings.adaptive.motionSpeedHi <= settings.adaptive.motionSpeedLo)
		{
			const float prevHi = settings.adaptive.motionSpeedHi;
			settings.adaptive.motionSpeedHi = (std::min)(10.0f, settings.adaptive.motionSpeedLo + 0.05f);
			InvalidChoice::Report(rule.section, "adaptive_motion_speed_hi", FormatUsed("%g", prevHi),
				FormatUsed("%g", settings.adaptive.motionSpeedHi));
		}
		if (tryChoice("adaptive_faithful", raw))
		{
			// "polar" retired 2026-10-17 (owner: Auto or 1D): runs as auto (RetiredSettings).
			raw = RetiredSettings::Migrate("adaptive_faithful", raw);
			if (raw == "ortho" || raw == "auto")
			{
				settings.adaptive.faithfulOrtho = raw == "ortho";
				settings.adaptive.faithfulAuto = raw == "auto";
			}
			else
				{
					DebugLog::Log("profile '%s': invalid adaptive_faithful '%s'; keeping %s", rule.section.c_str(), raw.c_str(),
						settings.adaptive.faithfulAuto ? "auto" : settings.adaptive.faithfulOrtho ? "ortho" : "polar");
					InvalidChoice::Report(rule.section, "adaptive_faithful", raw,
						FormatUsed("%s", settings.adaptive.faithfulAuto ? "auto" : settings.adaptive.faithfulOrtho ? "ortho" : "polar"));
				}
		}
		if (tryChoice("rebase_kernel_match", raw))
		{
			if (raw == "on" || raw == "off")
				settings.rebaseKernelMatch = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid rebase_kernel_match '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.rebaseKernelMatch ? "on" : "off");
					InvalidChoice::Report(rule.section, "rebase_kernel_match", raw, FormatUsed("%s", settings.rebaseKernelMatch ? "on" : "off"));
				}
		}
		if (tryChoice("source_resolution_mixed_guard", raw))
		{
			if (raw == "on" || raw == "off")
				settings.sourceResolutionMixedGuard = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid source_resolution_mixed_guard '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.sourceResolutionMixedGuard ? "on" : "off");
					InvalidChoice::Report(rule.section, "source_resolution_mixed_guard", raw,
						FormatUsed("%s", settings.sourceResolutionMixedGuard ? "on" : "off"));
				}
		}
		if (tryChoice("source_coding_fixes", raw))
		{
			if (raw == "on" || raw == "off")
				settings.sourceCodingFixes = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid source_coding_fixes '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.sourceCodingFixes ? "on" : "off");
					InvalidChoice::Report(rule.section, "source_coding_fixes", raw, FormatUsed("%s", settings.sourceCodingFixes ? "on" : "off"));
				}
		}
		if (tryChoice("source_resolution_latch_fixes", raw))
		{
			if (raw == "on" || raw == "off")
				settings.sourceResolutionLatchFixes = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid source_resolution_latch_fixes '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.sourceResolutionLatchFixes ? "on" : "off");
					InvalidChoice::Report(rule.section, "source_resolution_latch_fixes", raw,
						FormatUsed("%s", settings.sourceResolutionLatchFixes ? "on" : "off"));
				}
		}
		if (tryChoice("source_resolution_frame_bound", raw))
		{
			if (raw == "on" || raw == "off")
				settings.sourceResolutionFrameBound = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid source_resolution_frame_bound '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.sourceResolutionFrameBound ? "on" : "off");
					InvalidChoice::Report(rule.section, "source_resolution_frame_bound", raw,
						FormatUsed("%s", settings.sourceResolutionFrameBound ? "on" : "off"));
				}
		}
		if (tryChoice("active_picture_startup_hold", raw))
		{
			if (raw == "on" || raw == "off")
				settings.activePictureStartupHold = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid active_picture_startup_hold '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.activePictureStartupHold ? "on" : "off");
					InvalidChoice::Report(rule.section, "active_picture_startup_hold", raw,
						FormatUsed("%s", settings.activePictureStartupHold ? "on" : "off"));
				}
		}
		if (tryChoice("source_resolution_cut_fixes", raw))
		{
			if (raw == "on" || raw == "off")
				settings.sourceResolutionCutFixes = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid source_resolution_cut_fixes '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.sourceResolutionCutFixes ? "on" : "off");
					InvalidChoice::Report(rule.section, "source_resolution_cut_fixes", raw,
						FormatUsed("%s", settings.sourceResolutionCutFixes ? "on" : "off"));
				}
		}
		if (tryChoice("timing_continuity_fixes", raw))
		{
			if (raw == "on" || raw == "off")
				settings.timingContinuityFixes = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid timing_continuity_fixes '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.timingContinuityFixes ? "on" : "off");
					InvalidChoice::Report(rule.section, "timing_continuity_fixes", raw,
						FormatUsed("%s", settings.timingContinuityFixes ? "on" : "off"));
				}
		}
		if (tryChoice("cadence_class_fixes", raw))
		{
			if (raw == "on" || raw == "off")
				settings.cadenceClassFixes = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid cadence_class_fixes '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.cadenceClassFixes ? "on" : "off");
					InvalidChoice::Report(rule.section, "cadence_class_fixes", raw, FormatUsed("%s", settings.cadenceClassFixes ? "on" : "off"));
				}
		}
		if (tryChoice("motion_history_fixes", raw))
		{
			if (raw == "on" || raw == "off")
				settings.motionHistoryFixes = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid motion_history_fixes '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.motionHistoryFixes ? "on" : "off");
					InvalidChoice::Report(rule.section, "motion_history_fixes", raw, FormatUsed("%s", settings.motionHistoryFixes ? "on" : "off"));
				}
		}
		if (tryChoice("fast_objects", raw))
		{
			if (raw == "on" || raw == "off")
			{
				// Entry #40 Should-Fix 6: Config locks fast_objects off, so treat stored "on" as off
				// at runtime while preserving the stored value untouched in the config file.
				settings.fastObjects = false;
				if (raw == "on")
					DebugLog::Log("profile '%s': fast_objects is locked off at runtime (stored value 'on' kept in file)", rule.section.c_str());
			}
			else
			{
				DebugLog::Log("profile '%s': invalid fast_objects '%s'; keeping %s",
					rule.section.c_str(), raw.c_str(), settings.fastObjects ? "on" : "off");
				InvalidChoice::Report(rule.section, "fast_objects", raw, FormatUsed("%s", settings.fastObjects ? "on" : "off"));
			}
		}
		if (tryChoice("latency_mode", raw))
		{
			if (raw == "standard") settings.latencyMode = VpSkeleton::Admission::LatencyMode::Standard;
			else if (raw == "avr_safe") settings.latencyMode = VpSkeleton::Admission::LatencyMode::AvrSafe;
			else if (raw == "games") settings.latencyMode = VpSkeleton::Admission::LatencyMode::Games;
			else if (raw == "competitive") settings.latencyMode = VpSkeleton::Admission::LatencyMode::Competitive;
			else
			{
				const char* kept = LatencyModeToken(settings.latencyMode);
				DebugLog::Log("profile '%s': invalid latency_mode '%s'; keeping %s",
					rule.section.c_str(), raw.c_str(), kept);
				InvalidChoice::Report(rule.section, "latency_mode", raw, kept);
			}
		}
		if (config.TryGetString(rule.section, "grain_separation", raw))
		{
			GrainLevel::GrainSeparationMode parsedMode = settings.grainSeparation;
			std::string problem;
			if (GrainLevel::ParseGrainSeparationMode(raw, parsedMode, problem))
				settings.grainSeparation = parsedMode;
			else
			{
				const char* kept = GrainLevel::Token(settings.grainSeparation);
				DebugLog::Log("profile '%s': invalid grain_separation '%s' (expected off|auto|full|lean|minimal); keeping %s",
					rule.section.c_str(), raw.c_str(), kept);
				InvalidChoice::Report(rule.section, "grain_separation", raw, kept);
			}
		}
		if (tryChoice("grain_sep_repeat_gate", raw))
		{
			if (raw == "auto" || raw == "off")
				settings.grainSepRepeatGate = (raw == "auto");
			else
			{
				const char* kept = settings.grainSepRepeatGate ? "auto" : "off";
				DebugLog::Log("profile '%s': invalid grain_sep_repeat_gate '%s'; keeping %s",
					rule.section.c_str(), raw.c_str(), kept);
				InvalidChoice::Report(rule.section, "grain_sep_repeat_gate", raw, kept);
			}
		}
		if (tryChoice("grain_sep_neighbours", raw))
		{
			if (raw == "auto" || raw == "6" || raw == "8" || raw == "12")
				settings.grainSepNeighbours = raw;
			else
			{
				DebugLog::Log("profile '%s': invalid grain_sep_neighbours '%s' (expected auto|6|8|12); keeping %s",
					rule.section.c_str(), raw.c_str(), settings.grainSepNeighbours.c_str());
				InvalidChoice::Report(rule.section, "grain_sep_neighbours", raw, settings.grainSepNeighbours);
			}
		}
		if (tryChoice("grain_sep_dct_shifts", raw))
		{
			if (raw == "2" || raw == "4")
				settings.grainSepDctShifts = (raw == "2") ? 2 : 4;
			else
			{
				const std::string kept = std::to_string(settings.grainSepDctShifts);
				DebugLog::Log("profile '%s': invalid grain_sep_dct_shifts '%s' (expected 2|4); keeping %s",
					rule.section.c_str(), raw.c_str(), kept.c_str());
				InvalidChoice::Report(rule.section, "grain_sep_dct_shifts", raw, kept);
			}
		}
		if (config.TryGetString(rule.section, "grain_sep_kappa", raw))
		{
			const std::string trimmed = ConfigFile::Trim(raw);
			double parsed = 0.0;
			if (trimmed.find('/') == std::string::npos && ParseDouble(trimmed, parsed) &&
				parsed >= 0.5 && parsed <= 3.0)
			{
				settings.grainSepKappa = parsed;
			}
			else
			{
				std::ostringstream keptOs;
				keptOs.imbue(std::locale::classic());
				keptOs << settings.grainSepKappa;
				DebugLog::Log("profile '%s': invalid grain_sep_kappa '%s' (expected 0.5..3.0); keeping %s",
					rule.section.c_str(), raw.c_str(), keptOs.str().c_str());
				InvalidChoice::Report(rule.section, "grain_sep_kappa", raw, keptOs.str());
			}
		}
		if (tryChoice("source_id_save_suspicious_clips", raw))
		{
			if (raw == "on" || raw == "off")
				settings.sourceIdSaveSuspiciousClips = (raw == "on");
			else
			{
				const char* kept = settings.sourceIdSaveSuspiciousClips ? "on" : "off";
				DebugLog::Log("profile '%s': invalid source_id_save_suspicious_clips '%s' (expected on|off); keeping %s",
					rule.section.c_str(), raw.c_str(), kept);
				InvalidChoice::Report(rule.section, "source_id_save_suspicious_clips", raw, kept);
			}
		}
		if (config.TryGetString(rule.section, "output_depth", raw))
		{
			const std::string trimmed = ConfigFile::Trim(raw);
			bool recognized = false;
			const OutputDepthPolicy::OutputDepthMode parsedMode = OutputDepthPolicy::ParseMode(trimmed, &recognized);
			if (!trimmed.empty() && recognized)
				settings.outputDepth = OutputDepthPolicy::ToString(parsedMode);
			else
			{
				DebugLog::Log("profile '%s': invalid output_depth '%s'; keeping %s",
					rule.section.c_str(), raw.c_str(), settings.outputDepth.c_str());
				InvalidChoice::Report(rule.section, "output_depth", raw, settings.outputDepth);
			}
		}
		if (tryChoice("vector_demand", raw))
		{
			if (raw == "on" || raw == "off")
				settings.vectorDemand = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid vector_demand '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.vectorDemand ? "on" : "off");
					InvalidChoice::Report(rule.section, "vector_demand", raw, FormatUsed("%s", settings.vectorDemand ? "on" : "off"));
				}
		}
		if (tryChoice("queue_timing_fixes", raw))
		{
			if (raw == "on" || raw == "off")
				settings.queueTimingFixes = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid queue_timing_fixes '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.queueTimingFixes ? "on" : "off");
					InvalidChoice::Report(rule.section, "queue_timing_fixes", raw, FormatUsed("%s", settings.queueTimingFixes ? "on" : "off"));
				}
		}
		if (tryChoice("general_rate_fixes", raw))   // fixed-constant batch 2026-10-18
		{
			if (raw == "on" || raw == "off")
				settings.generalRateFixes = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid general_rate_fixes '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.generalRateFixes ? "on" : "off");
					InvalidChoice::Report(rule.section, "general_rate_fixes", raw, FormatUsed("%s", settings.generalRateFixes ? "on" : "off"));
				}
		}
		if (tryChoice("efficiency_fixes", raw))
		{
			if (raw == "on" || raw == "off")
				settings.efficiencyFixes = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid efficiency_fixes '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.efficiencyFixes ? "on" : "off");
					InvalidChoice::Report(rule.section, "efficiency_fixes", raw, FormatUsed("%s", settings.efficiencyFixes ? "on" : "off"));
				}
		}
		// Render-ahead (docs/VP-render-ahead-design.md).
		for (const auto& toggle : { std::make_pair("render_ahead", &settings.renderAhead),
				std::make_pair("render_ahead_queue_credit", &settings.renderAheadQueueCredit) })
			if (tryChoice(toggle.first, raw))
			{
				if (raw == "on" || raw == "off")
					*toggle.second = raw == "on";
				else
					{
						DebugLog::Log("profile '%s': invalid %s '%s'; keeping %s",
							rule.section.c_str(), toggle.first, raw.c_str(), *toggle.second ? "on" : "off");
						InvalidChoice::Report(rule.section, toggle.first, raw, FormatUsed("%s", *toggle.second ? "on" : "off"));
					}
			}
		if (tryChoice("dejudder_gate", raw))
		{
			if (raw == "auto" || raw == "period" || raw == "refresh")
				settings.dejudderGate = raw;
			else
				{
					DebugLog::Log("profile '%s': invalid dejudder_gate '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.dejudderGate.c_str());
					InvalidChoice::Report(rule.section, "dejudder_gate", raw, FormatUsed("%s", settings.dejudderGate.c_str()));
				}
		}
		if (config.TryGetString(rule.section, "render_ahead_utilisation", raw))
		{
			double parsed = 0.0;
			if (DisplayRuleExpression::ParseNumber(raw, parsed) && parsed >= 0.5 && parsed <= 1.0)
				settings.renderAheadUtilisation = parsed;
			else
				{
					DebugLog::Log("profile '%s': invalid render_ahead_utilisation '%s'; keeping %g",
						rule.section.c_str(), raw.c_str(), settings.renderAheadUtilisation);
					InvalidChoice::Report(rule.section, "render_ahead_utilisation", raw, FormatUsed("%g", settings.renderAheadUtilisation));
				}
		}
		if (tryChoice("pulldown_fixes", raw))
		{
			if (raw == "on" || raw == "off")
				settings.pulldownFixes = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid pulldown_fixes '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.pulldownFixes ? "on" : "off");
					InvalidChoice::Report(rule.section, "pulldown_fixes", raw, FormatUsed("%s", settings.pulldownFixes ? "on" : "off"));
				}
		}
		if (tryChoice("source_resolution_text_guard", raw))
		{
			if (raw == "on" || raw == "off")
				settings.sourceResolutionTextGuard = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid source_resolution_text_guard '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.sourceResolutionTextGuard ? "on" : "off");
					InvalidChoice::Report(rule.section, "source_resolution_text_guard", raw,
						FormatUsed("%s", settings.sourceResolutionTextGuard ? "on" : "off"));
				}
		}
		if (tryChoice("interpolation", raw))
		{
			if (raw == "off" || raw == "auto" || raw == "always")
				settings.interpolation = InterpolationPolicy::ParseMode(raw);
			else
				{
					DebugLog::Log("profile '%s': invalid interpolation '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), InterpolationPolicy::Name(settings.interpolation));
					InvalidChoice::Report(rule.section, "interpolation", raw, FormatUsed("%s", InterpolationPolicy::Name(settings.interpolation)));
				}
		}
		if (tryChoice("interpolation_fallback", raw))
		{
			if (raw == "hold" || raw == "blend")
				settings.interpolationFallback = InterpolationPolicy::ParseFallback(raw);
			else
				{
					// VPV-FALLBACK config.invalid_choice (reported visibly via InvalidChoice::Report immediately below)
					DebugLog::Log("profile '%s': invalid interpolation_fallback '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), InterpolationPolicy::Name(settings.interpolationFallback));
					InvalidChoice::Report(rule.section, "interpolation_fallback", raw,
						FormatUsed("%s", InterpolationPolicy::Name(settings.interpolationFallback)));
				}
		}
		if (tryChoice("interpolation_grain", raw))
		{
			// D11: the choice "blend" was removed; an old file runs preserve and the session raises one visible notice.
			if (RetiredChoice::Find("interpolation_grain", raw))
				RetiredChoice::Report(rule.section, "interpolation_grain", raw);
			else if (raw != "preserve")
				{
					DebugLog::Log("profile '%s': invalid interpolation_grain '%s'; keeping preserve",
						rule.section.c_str(), raw.c_str());
					InvalidChoice::Report(rule.section, "interpolation_grain", raw, "preserve");
				}
		}
		// deband_vp_grain_guard: on (the grain split) | veto (the 2026-10-17 spatial-share veto) | off.
		if (tryChoice("deband_vp_grain_guard", raw))
		{
			if (raw == "on" || raw == "veto" || raw == "off")
			{
				settings.debandVpGrainGuard = raw != "off";
				settings.debandVpGrainSplit = raw == "on";
			}
			else
				{
					DebugLog::Log("profile '%s': invalid deband_vp_grain_guard '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), !settings.debandVpGrainGuard ? "off" : settings.debandVpGrainSplit ? "on" : "veto");
					InvalidChoice::Report(rule.section, "deband_vp_grain_guard", raw,
						FormatUsed("%s", !settings.debandVpGrainGuard ? "off" : settings.debandVpGrainSplit ? "on" : "veto"));
				}
		}
		// texture_restore: off | statistical (docs/VP-detail-restore.md).
		if (tryChoice("texture_restore", raw))
		{
			if (raw == "off" || raw == "statistical")
				settings.textureRestore = raw == "statistical";
			else
				{
					DebugLog::Log("profile '%s': invalid texture_restore '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.textureRestore ? "statistical" : "off");
					InvalidChoice::Report(rule.section, "texture_restore", raw, FormatUsed("%s", settings.textureRestore ? "statistical" : "off"));
				}
		}
		if (tryChoice("dejudder_source_warp_filter", raw))
		{
			if (raw == "catmull" || raw == "bilinear")
				settings.dejudderSourceWarpCatmull = raw == "catmull";
			else
				{
					DebugLog::Log("profile '%s': invalid dejudder_source_warp_filter '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.dejudderSourceWarpCatmull ? "catmull" : "bilinear");
					InvalidChoice::Report(rule.section, "dejudder_source_warp_filter", raw,
						FormatUsed("%s", settings.dejudderSourceWarpCatmull ? "catmull" : "bilinear"));
				}
		}
		if (tryChoice("nls_sampling", raw))
		{
			if (raw == "catmull" || raw == "bilinear")
				settings.nlsSamplingCatmull = raw == "catmull";
			else
				{
					DebugLog::Log("profile '%s': invalid nls_sampling '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.nlsSamplingCatmull ? "catmull" : "bilinear");
					InvalidChoice::Report(rule.section, "nls_sampling", raw, FormatUsed("%s", settings.nlsSamplingCatmull ? "catmull" : "bilinear"));
				}
		}
		if (tryChoice("interpolation_fill_gaps", raw))
		{
			if (raw == "on" || raw == "off")
				settings.interpolationFillGaps = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid interpolation_fill_gaps '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.interpolationFillGaps ? "on" : "off");
					InvalidChoice::Report(rule.section, "interpolation_fill_gaps", raw,
						FormatUsed("%s", settings.interpolationFillGaps ? "on" : "off"));
				}
		}
		if (tryChoice("source_class", raw))
		{
			if (raw == "legacy" || raw == "measured")
				settings.sourceClass = InterpolationPolicy::ParseSourceClass(raw);
			else
				{
					DebugLog::Log("profile '%s': invalid source_class '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), InterpolationPolicy::Name(settings.sourceClass));
					InvalidChoice::Report(rule.section, "source_class", raw, FormatUsed("%s", InterpolationPolicy::Name(settings.sourceClass)));
				}
		}
		if (tryChoice("intent_content", raw))
		{
			if (raw == "on" || raw == "off")
				settings.intentContent = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid intent_content '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.intentContent ? "on" : "off");
					InvalidChoice::Report(rule.section, "intent_content", raw, FormatUsed("%s", settings.intentContent ? "on" : "off"));
				}
		}
		// Intent interpreter items 2-5 (2026-10-17).
		for (const auto& toggle : { std::make_pair("intent_motion", &settings.intentMotion),
			std::make_pair("appearance", &settings.appearance),   // CF-1 CAM-4
			std::make_pair("appearance_screen_white_measured", &settings.appearanceScreenWhiteMeasured),
			std::make_pair("appearance_honour_l11", &settings.appearanceHonourL11) })
		{
			if (!tryChoice(toggle.first, raw))
				continue;
			if (raw == "on" || raw == "off")
				*toggle.second = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid %s '%s'; keeping %s",
						rule.section.c_str(), toggle.first, raw.c_str(), *toggle.second ? "on" : "off");
					InvalidChoice::Report(rule.section, toggle.first, raw, FormatUsed("%s", *toggle.second ? "on" : "off"));
				}
		}
		if (tryChoice("intent_motion_policy", raw))
		{
			MotionIntentPolicy policy = settings.intentMotionPolicy;
			if (ParseMotionIntentPolicy(raw, policy))
				settings.intentMotionPolicy = policy;
			else
				{
					DebugLog::Log("profile '%s': invalid intent_motion_policy '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), ToString(settings.intentMotionPolicy));
					InvalidChoice::Report(rule.section, "intent_motion_policy", raw, FormatUsed("%s", ToString(settings.intentMotionPolicy)));
				}
		}
		if (tryChoice("intent_black", raw))
		{
			BlackIntentMode mode = settings.intentBlack;
			if (ParseBlackIntentMode(raw, mode))
				settings.intentBlack = mode;
			else
				{
					DebugLog::Log("profile '%s': invalid intent_black '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), ToString(settings.intentBlack));
					InvalidChoice::Report(rule.section, "intent_black", raw, FormatUsed("%s", ToString(settings.intentBlack)));
				}
		}
		if (tryChoice("intent_display", raw))
		{
			if (raw == "report" || raw == "off")
				settings.intentDisplay = raw == "report";
			else
				{
					DebugLog::Log("profile '%s': invalid intent_display '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.intentDisplay ? "report" : "off");
					InvalidChoice::Report(rule.section, "intent_display", raw, FormatUsed("%s", settings.intentDisplay ? "report" : "off"));
				}
		}
		if (tryChoice("optical_flow", raw))
		{
			if (raw == "on" || raw == "off")
				settings.opticalFlow = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid optical_flow '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.opticalFlow ? "on" : "off");
					InvalidChoice::Report(rule.section, "optical_flow", raw, FormatUsed("%s", settings.opticalFlow ? "on" : "off"));
				}
		}
		if (config.TryGetString(rule.section, "optical_flow_on_demand", raw))
		{
			const std::string v = ConfigFile::NormalizeName(raw);
			if (v == "auto" || v == "on" || v == "off")
				settings.opticalFlowOnDemand = v;
			else
				{
					DebugLog::Log("profile '%s': invalid optical_flow_on_demand '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.opticalFlowOnDemand.c_str());
					InvalidChoice::Report(rule.section, "optical_flow_on_demand", raw, FormatUsed("%s", settings.opticalFlowOnDemand.c_str()));
				}
		}
		if (config.TryGetString(rule.section, "motion_estimate_ahead_spare", raw))
		{
			const std::string v = ConfigFile::NormalizeName(raw);
			if (v == "auto" || v == "on" || v == "off")
				settings.motionEstimateAheadSpare = v;
			else
				{
					DebugLog::Log("profile '%s': invalid motion_estimate_ahead_spare '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.motionEstimateAheadSpare.c_str());
					InvalidChoice::Report(rule.section, "motion_estimate_ahead_spare", raw,
						FormatUsed("%s", settings.motionEstimateAheadSpare.c_str()));
				}
		}
		if (config.TryGetString(rule.section, "temporal_dither", raw))
		{
			const std::string v = ConfigFile::NormalizeName(raw);
			if (v == "auto" || v == "off" || v == "libplacebo" || v == "sigma_delta")
				settings.temporalDither = v;
			else
				{
					DebugLog::Log("profile '%s': invalid temporal_dither '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.temporalDither.c_str());
					InvalidChoice::Report(rule.section, "temporal_dither", raw, FormatUsed("%s", settings.temporalDither.c_str()));
				}
		}
		if (tryChoice("optical_flow_global", raw))
		{
			if (raw == "on" || raw == "off")
				settings.opticalFlowGlobal = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid optical_flow_global '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.opticalFlowGlobal ? "on" : "off");
					InvalidChoice::Report(rule.section, "optical_flow_global", raw, FormatUsed("%s", settings.opticalFlowGlobal ? "on" : "off"));
				}
		}
		// The engine's extras (2026-10-17): on | off each.
		for (const auto& extra : { std::make_pair("optical_flow_global_fallback", &settings.opticalFlowGlobalFallback),
				std::make_pair("optical_flow_cost_trust", &settings.opticalFlowCostTrust),
				std::make_pair("optical_flow_fb_check", &settings.opticalFlowFbCheck) })
			if (tryChoice(extra.first, raw))
			{
				if (raw == "on" || raw == "off")
					*extra.second = raw == "on";
				else
					{
						DebugLog::Log("profile '%s': invalid %s '%s'; keeping %s",
							rule.section.c_str(), extra.first, raw.c_str(), *extra.second ? "on" : "off");
						InvalidChoice::Report(rule.section, extra.first, raw, FormatUsed("%s", *extra.second ? "on" : "off"));
					}
			}
		if (config.TryGetString(rule.section, "motion_ahead_frames", raw))
		{
			double parsed = 0.0;
			// Owner 2026-10-16: on or off - the look-ahead works only with 4 frames ahead, so any
			// value above 0 (older files may say 1-3) is 4.
			if (DisplayRuleExpression::ParseNumber(raw, parsed) && parsed >= 0.0 && parsed <= MotionAhead::kMaxDepth && parsed == static_cast<int>(parsed))
				settings.motionAheadFrames = parsed > 0.0 ? MotionAhead::kDefaultDepth : 0;
			else
				{
					DebugLog::Log("profile '%s': invalid motion_ahead_frames '%s'; keeping %d",
						rule.section.c_str(), raw.c_str(), settings.motionAheadFrames);
					InvalidChoice::Report(rule.section, "motion_ahead_frames", raw, FormatUsed("%d", settings.motionAheadFrames));
				}
		}
		if (config.TryGetString(rule.section, "ssim_bitrate_floor", raw))
		{
			double parsed = 0.0;
			if (DisplayRuleExpression::ParseNumber(raw, parsed) && parsed >= 0.0 && parsed <= 1.0)
				settings.ssimBitrateFloor = parsed;
			else
				{
					DebugLog::Log("profile '%s': invalid ssim_bitrate_floor '%s'; keeping %g",
						rule.section.c_str(), raw.c_str(), settings.ssimBitrateFloor);
					InvalidChoice::Report(rule.section, "ssim_bitrate_floor", raw, FormatUsed("%g", settings.ssimBitrateFloor));
				}
		}
		if (config.TryGetString(rule.section, "adaptive_upscale_w_base", raw))
		{
			double parsed = 0.0;
			if (DisplayRuleExpression::ParseNumber(raw, parsed) && parsed >= 0.0 && parsed <= 1.0)
				settings.adaptiveUpscaleWBase = parsed;
			else
				{
					DebugLog::Log("profile '%s': invalid adaptive_upscale_w_base '%s'; keeping %g",
						rule.section.c_str(), raw.c_str(), settings.adaptiveUpscaleWBase);
					InvalidChoice::Report(rule.section, "adaptive_upscale_w_base", raw, FormatUsed("%g", settings.adaptiveUpscaleWBase));
				}
		}
		if (config.TryGetString(rule.section, "upscale_sharp_antiring", raw))
		{
			double parsed = 0.0;
			if (DisplayRuleExpression::ParseNumber(raw, parsed) && parsed >= 0.0 && parsed <= 1.0)
				settings.upscaleSharpAntiring = parsed;
			else
				{
					DebugLog::Log("profile '%s': invalid upscale_sharp_antiring '%s'; keeping %g",
						rule.section.c_str(), raw.c_str(), settings.upscaleSharpAntiring);
					InvalidChoice::Report(rule.section, "upscale_sharp_antiring", raw, FormatUsed("%g", settings.upscaleSharpAntiring));
				}
		}
		settings.adaptive.upscaleSharpAntiring = settings.upscaleSharpAntiring;
		for (const auto& toggle : { std::make_pair("adaptive_downscale", &settings.adaptiveDownscale),
			std::make_pair("adaptive_chroma_ssim", &settings.adaptive.chromaSsim),
			std::make_pair("adaptive_grain_map", &settings.adaptive.grainMap),
			std::make_pair("adaptive_upscale", &settings.adaptiveUpscale),
			std::make_pair("adaptive_upscale_superres_scale", &settings.adaptiveUpscaleSuperresScale) })
		{
			if (!tryChoice(toggle.first, raw))
				continue;
			if (raw == "on" || raw == "off")
				*toggle.second = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid %s '%s'; keeping %s",
						rule.section.c_str(), toggle.first, raw.c_str(), *toggle.second ? "on" : "off");
					InvalidChoice::Report(rule.section, toggle.first, raw, FormatUsed("%s", *toggle.second ? "on" : "off"));
				}
		}
		if (config.TryGetString(rule.section, "adaptive_motion", raw))
		{
			const std::string normalized = ConfigFile::NormalizeName(raw);
			double parsed = 0.0;
			if (normalized == "off")
				settings.adaptive.motionStrength = 0.0f;
			else if (normalized == "on")
				settings.adaptive.motionStrength = 1.0f;
			else if (DisplayRuleExpression::ParseNumber(raw, parsed) && std::isfinite(parsed) && parsed >= 0.0 && parsed <= 1.0)
				settings.adaptive.motionStrength = static_cast<float>(parsed);
			else
				{
					DebugLog::Log("profile '%s': invalid adaptive_motion '%s'; keeping %g",
						rule.section.c_str(), raw.c_str(), settings.adaptive.motionStrength);
					InvalidChoice::Report(rule.section, "adaptive_motion", raw, FormatUsed("%g", settings.adaptive.motionStrength));
				}
		}
		if (tryChoice("dejudder_warp_stage", raw))
		{
			if (raw == "rendered" || raw == "source")
				settings.dejudderWarpRendered = raw == "rendered";
			else
				{
					DebugLog::Log("profile '%s': invalid dejudder_warp_stage '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.dejudderWarpRendered ? "rendered" : "source");
					InvalidChoice::Report(rule.section, "dejudder_warp_stage", raw,
						FormatUsed("%s", settings.dejudderWarpRendered ? "rendered" : "source"));
				}
		}
		if (tryChoice("extended_range_more_cases", raw))
		{
			if (raw == "on" || raw == "off")
				settings.extendedRangeMoreCases = raw == "on";
			else
				{
					DebugLog::Log("profile '%s': invalid extended_range_more_cases '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.extendedRangeMoreCases ? "on" : "off");
					InvalidChoice::Report(rule.section, "extended_range_more_cases", raw,
						FormatUsed("%s", settings.extendedRangeMoreCases ? "on" : "off"));
				}
		}
		// A2 (OD 11-15 12:20, OD 11-11 15:09): preserve_extended_range is retired - BTB/WTW are always kept on the VP-V
		// pathway (VpvRenderer::Fields default; ApplyOriginal keeps the Original pathway's internal off). A stored value
		// loads, does nothing, and is logged once by LogRetiredSettings (RetiredSettings.h).
		// Delta 13: the SDR tone shape and headroom.
		if (tryChoice("sdr_tone_shape", raw))
		{
			if (raw == "off" || raw == "knee")
				settings.sdrTone.knee = raw == "knee";
			else
				{
					DebugLog::Log("profile '%s': invalid sdr_tone_shape '%s'; keeping %s",
						rule.section.c_str(), raw.c_str(), settings.sdrTone.knee ? "knee" : "off");
					InvalidChoice::Report(rule.section, "sdr_tone_shape", raw, FormatUsed("%s", settings.sdrTone.knee ? "knee" : "off"));
				}
		}
		{
			const auto readTone = [&](const char* key, double minimum, double maximum, double& target)
			{
				std::string text;
				if (!config.TryGetString(rule.section, key, text))
					return;
				double value = 0.0;
				if (ParseDouble(text, value) && value >= minimum && value <= maximum)
					target = value;
				else
					{
						DebugLog::Log("profile '%s': invalid %s '%s'; keeping %.3f", rule.section.c_str(), key, text.c_str(), target);
						InvalidChoice::Report(rule.section, key, text, FormatUsed("%.3f", target));
					}
			};
			readTone("sdr_white_headroom", 0.0, 0.5, settings.sdrTone.headroom);
			readTone("sdr_knee_start", 0.5, 0.99, settings.sdrTone.kneeStart);
			readTone("sdr_knee_strength", 0.0, 1.0, settings.sdrTone.kneeStrength);
		}
		if (config.TryGetString(rule.section, "sdr_contrast_recovery", raw))
		{
			const std::string normalized = ConfigFile::NormalizeName(raw);
			double value = 0.0;
			if (normalized == "auto")
				settings.sdrTone.recovery = -1.0;
			else if (normalized == "off")
				settings.sdrTone.recovery = 0.0;
			else if (ParseDouble(raw, value) && value >= 0.0 && value <= 2.0)
				settings.sdrTone.recovery = value;
			else
				{
					DebugLog::Log("profile '%s': invalid sdr_contrast_recovery '%s'; keeping it", rule.section.c_str(), raw.c_str());
					InvalidChoice::Report(rule.section, "sdr_contrast_recovery", raw, "it");
				}
		}
		// Hunk B6 (edge blanking)
		for (const auto& blank : {
			std::make_pair("blank_left", &settings.edgeBlanking.left),
			std::make_pair("blank_top", &settings.edgeBlanking.top),
			std::make_pair("blank_right", &settings.edgeBlanking.right),
			std::make_pair("blank_bottom", &settings.edgeBlanking.bottom) })
		{
			int parsed = 0;
			if (readViewportString(blank.first, raw))
			{
				if (ParseInteger(raw, 0, EdgeBlanking::MAX_INSET_PIXELS, parsed))
					*blank.second = parsed;
				else
				{
					DebugLog::Log("profile '%s': invalid %s '%s' (must be 0..%d); retaining %d",
						rule.section.c_str(), blank.first, raw.c_str(), EdgeBlanking::MAX_INSET_PIXELS, *blank.second);
					InvalidChoice::Report(rule.section, blank.first, raw, FormatUsed("%d", *blank.second));
				}
			}
		}
	}

	// ---- ReadBase: the VP-V keys the host reads before any profile rule (flat / [display] level) ----
	void ReadBase(const ConfigFile& hostConfig, VpvRenderer::Fields& settings)
	{
		ConfigFile effectiveStorage;
		bool sidecarFailed = false;
		const ConfigFile& config = EffectiveSidecarConfig(hostConfig, effectiveStorage, settings, &sidecarFailed);
		// Base renderer sections ([display], [vpvr.display], [vprenderer]) accept all profile keys per
		// VpvSchemaValidation::RendererSectionGroup; preserve profileValues so flat base sections stay transparent.
		const std::string savedProfileValues = settings.profileValues;
		for (const char* baseSec : { "display", "vpvr.display", "vprenderer" })
		{
			if (config.HasSection(baseSec))
				ReadProfile(config, baseSec, baseSec, false, settings);
		}
		settings.profileValues = savedProfileValues;
		std::string rawValue;
		settings.downscaleLight = ReadChoice(config, "downscale_light", settings.downscaleLight.empty() ? "linear" : settings.downscaleLight.c_str(), { "linear", "gamma" });
		settings.upscaleLight = ReadChoice(config, "upscale_light", settings.upscaleLight.empty() ? "linear" : settings.upscaleLight.c_str(), { "linear", "gamma" });
		if (TryGetDisplayString(config, "deband_grain", rawValue))
		{
			const std::string value = ConfigFile::NormalizeName(rawValue);
			if (value == "on" || value == "off")
				settings.debandGrain = value == "on";
			else
			{
				DebugLog::Log("libplacebo: deband_grain must be on or off; retaining %s", settings.debandGrain ? "on" : "off");
				InvalidChoice::Report("vprenderer", "deband_grain", rawValue, settings.debandGrain ? "on" : "off");
			}
		}
		// Bill's [vprenderer] base edge blanking (base=1 in VpvSchemaKeys.h); profile/viewport rules override in ReadProfile.
		for (const auto& blank : {
			std::make_pair("blank_left", &settings.edgeBlanking.left),
			std::make_pair("blank_top", &settings.edgeBlanking.top),
			std::make_pair("blank_right", &settings.edgeBlanking.right),
			std::make_pair("blank_bottom", &settings.edgeBlanking.bottom) })
		{
			int parsed = 0;
			if (TryGetDisplayString(config, blank.first, rawValue))
			{
				if (ParseInteger(rawValue, 0, EdgeBlanking::MAX_INSET_PIXELS, parsed))
					*blank.second = parsed;
				else
				{
					DebugLog::Log("libplacebo: invalid %s '%s' (must be 0..%d); retaining %d",
						blank.first, rawValue.c_str(), EdgeBlanking::MAX_INSET_PIXELS, *blank.second);
					InvalidChoice::Report("vprenderer", blank.first, rawValue, std::to_string(*blank.second));
				}
			}
		}
		// W23-CFG-H1: capture canonicalized [vpv.camera] and [vpv.skeleton] snapshots so live edits
		// change EffectiveSettingsFingerprint and trigger UpdatePipelineSlots -> SettingsApplied.
		auto snapshotSection = [&config](const char* sec) -> std::string {
			const auto* vals = config.GetSectionValues(sec);
			if (!vals || vals->empty()) return {};
			std::vector<std::pair<std::string, std::string>> sorted;
			sorted.reserve(vals->size());
			for (const auto& kv : *vals)
				sorted.emplace_back(ConfigFile::NormalizeName(kv.first), ConfigFile::NormalizeName(kv.second));
			std::sort(sorted.begin(), sorted.end());
			std::string out;
			for (const auto& kv : sorted)
			{
				if (!out.empty()) out.push_back(';');
				out += kv.first + '=' + kv.second;
			}
			return out;
		};
		settings.vpvCameraSnapshot = snapshotSection("vpv.camera");
		settings.vpvSkeletonSnapshot = snapshotSection("vpv.skeleton");
		const auto* skeletonValues = config.GetSectionValues("vpv.skeleton");
		const auto* cameraValues = config.GetSectionValues("vpv.camera");
		settings.vpvSkeletonValues = skeletonValues ? *skeletonValues : std::map<std::string, std::string>();
		settings.vpvCameraValues = cameraValues ? *cameraValues : std::map<std::string, std::string>();
		ApplySceneCameraModelSetting(config, !sidecarFailed, settings, false);
	}

	// ---- ReadGlobal: the global pipeline keys ([vpv] first, then [vprenderer]) ----
	void ReadGlobal(const ConfigFile& hostConfig, VpvRenderer::Fields& settings)
	{
		ConfigFile effectiveStorage;
		bool sidecarFailed = false;
		const ConfigFile& config = EffectiveSidecarConfig(hostConfig, effectiveStorage, settings, &sidecarFailed);
		std::string raw;
		// ADR-0023: the VP-V Config section stores these global keys in [vpv] (renderer profiles are
		// renamed and reordered by Config, the [vpv] section never is); [vprenderer] stays readable.
		const auto TryGetPipelineString = [](const ConfigFile& file, const char* key, std::string& value)
		{
			return file.TryGetString("vpv", key, value) || TryGetDisplayString(file, key, value);
		};
		if (TryGetPipelineString(config, "pipeline_original_pathway", raw))
		{
			const std::string value = ConfigFile::NormalizeName(raw);
			if (value == "on" || value == "off")
				settings.pipelineOriginalPathway = value == "on";
			else
				settings.pipelineSettingsProblems += "pipeline_original_pathway '" + raw + "' (on|off); ";
		}
		if (TryGetPipelineString(config, "pipeline_order", raw))
			settings.pipelineOrder = ConfigFile::NormalizeName(raw);
		if (TryGetPipelineString(config, "pipeline_slots_off", raw))
			settings.pipelineSlotsOff = ConfigFile::NormalizeName(raw);
		if (TryGetPipelineString(config, "calibration_lut_stage", raw))
		{
			const std::string value = ConfigFile::NormalizeName(raw);
			if (value == "libplacebo" || value == "vp" || value == "auto")
				settings.calibrationLutStageConfigured = value;
			else
				settings.pipelineSettingsProblems += "calibration_lut_stage '" + raw + "' (libplacebo|vp|auto); ";
		}
		if (TryGetPipelineString(config, "output_segments_merged", raw))
		{
			const std::string value = ConfigFile::NormalizeName(raw);
			if (value == "on" || value == "off")
				settings.outputSegmentsMerged = value == "on";
			else
				settings.pipelineSettingsProblems += "output_segments_merged '" + raw + "' (on|off); ";
		}
		if (TryGetPipelineString(config, "hdr_inference", raw))   // F-8 (HdrInferenceChoice.h)
		{
			const std::string value = ConfigFile::NormalizeName(raw);
			if (value == "vp" || value == "original")
				settings.hdrInference = value;
			else
				settings.pipelineSettingsProblems += "hdr_inference '" + raw + "' (vp|original); ";
		}
		if (TryGetPipelineString(config, "pipeline_entrance_once", raw))
		{
			const std::string value = ConfigFile::NormalizeName(raw);
			if (value == "on" || value == "off")
				settings.pipelineEntranceOnce = value == "on";
			else
				settings.pipelineSettingsProblems += "pipeline_entrance_once '" + raw + "' (on|off); ";
		}
		// F171: frame_analysis_store is retired - frame analysis demand is managed automatically by active consumers.
		// A stored value in [vpv] or a profile section loads, does nothing, never blocks reload, and logs once.
		if (TryGetPipelineString(config, "frame_analysis_store", raw))
		{
			static std::atomic<bool> sLoggedRetiredFrameAnalysis{ false };
			if (!sLoggedRetiredFrameAnalysis.exchange(true, std::memory_order_relaxed))
				DebugLog::Log("profile settings: frame_analysis_store is retired (frame analysis demand is managed automatically by active consumers); value '%s' ignored",
					raw.c_str());
		}
		if (TryGetPipelineString(config, "resync_event", raw))
		{
			const std::string value = ConfigFile::NormalizeName(raw);
			if (value == "off" || value == "shadow" || value == "on")
				settings.resyncEvent = value;
			else
				settings.pipelineSettingsProblems += "resync_event '" + raw + "' (off|shadow|on); ";
		}
		if (TryGetPipelineString(config, "entrance_gpu_drain", raw))
		{
			const std::string value = ConfigFile::NormalizeName(raw);
			if (value == "off" || value == "flush" || value == "finish")
				settings.entranceGpuDrain = value;
			else
				settings.pipelineSettingsProblems += "entrance_gpu_drain '" + raw + "' (off|flush|finish); ";
		}
		if (TryGetPipelineString(config, "dither_need", raw))
		{
			const std::string value = ConfigFile::NormalizeName(raw);
			if (value == "off" || value == "auto")
				settings.ditherNeed = value;
			else
				settings.pipelineSettingsProblems += "dither_need '" + raw + "' (off|auto); ";
		}
		// CF-1 FIX1 SHOULD 3: the room anchors are [ambient] lux_dark / lux_lit, read by their owner (Ambient::Read; an invalid
		// value keeps that key's default and is listed with the pipeline problems, never silent).
		{
			Ambient::Settings ambientRoom;
			std::string ambientError;
			if (!Ambient::Read(config, ambientRoom, ambientError))
				settings.pipelineSettingsProblems += ambientError + "; ";
			settings.ambientLuxDark = ambientRoom.luxDark;
			settings.ambientLuxLit = ambientRoom.luxLit;
		}
		ApplySceneCameraModelSetting(config, !sidecarFailed, settings);
	}

	// ---- PostLoad: the Original pathway overlay, the slot switches, the presentation owner ----
	void ApplyOriginal(VpvRenderer::Fields& settings);   // below

	Overrides PostLoad(VpvRenderer::Fields& settings, bool presentEveryVsyncRequested, const std::string* hostChromaUpscaler)
	{
		Overrides overrides;
		if (settings.pipelineOriginalPathway)
		{
			ApplyOriginal(settings);
			// GEM-031 (config-schema MUST-1, owner Q4): a saved one of Bill's five filters stays (his program
			// uses it); unset / VP-only values become bicubic. No host value given: bicubic, as before.
			overrides.chromaUpscaler = OriginalPathway::ChromaOverride(hostChromaUpscaler);   // key=chroma_upscaler (a host field, so returned)
		}
		// CF-1 P3 / FIX1 MUST 1-2: calibration_lut_stage auto (the default) -> vp while a VP colour step that must follow
		// the LUT runs: dm_trims (dv_trims on, dv_display_mapping vp, the slot not in pipeline_slots_off) or appearance
		// (appearance on, the slot not off); never on the Original pathway. The renderer reads calibrationLutStage as
		// vp | libplacebo, so the resolution goes there; calibrationLutStageConfigured keeps the user's value (SHOULD 7).
		settings.calibrationLutStage = CalibrationLutHost::ResolveStage(settings.calibrationLutStageConfigured,
			CalibrationLutHost::DisplayMappingStepsRun(settings.pipelineOriginalPathway, settings.dvDisplayMapping,
				settings.dvTrims, settings.appearance, settings.pipelineSlotsOff));
		// CF-1 CAM-4: colour.appearance replaces the saturation step while it runs (appearance on, the slot not in
		// pipeline_slots_off, never on the Original pathway). ambient_adapt is retired (owner 2026-11-12): nothing lifts the black.
		{
			const bool appearanceSlotOff = CalibrationLutHost::ContainsSlotToken(settings.pipelineSlotsOff, "colour.appearance");
			// CF1-FIN SHOULD B: strength 0 is the identity (the pass is not active), so it replaces nothing. A calibration LUT
			// before the pass (lutConflict) is per frame: the colour segment gives saturation back on such frames.
			const bool appearanceRuns = settings.appearance && settings.appearanceStrength > 0.0 && !settings.pipelineOriginalPathway &&
				!appearanceSlotOff;
			// FIX1 MUST 6 (refs/125 s4 "replaces gamma boost + saturation"; doc 115 B15): the saturation step is the
			// appearance model's job while it runs (its M), so the step is off, visibly; the user's value is kept for the line.
			settings.saturationReplaced = appearanceRuns && settings.saturation != 0;
			settings.saturationConfigured = settings.saturationReplaced ? settings.saturation : 0;
			if (settings.saturationReplaced)
				settings.saturation = 0;
		}
		// Motion + queue/timing slots switched off run in their upstream form (owner 2026-10-25).
		SlotSwitchSettings::Apply(SlotSwitchSettings::FromText(settings.pipelineSlotsOff), settings);
		// Batch B Q3: the motion engine is one switch; OFF forces de-judder and hiccup smoothing off, visibly (the line is the Ctrl+I text).
		settings.engineOffForced = SlotSwitchSettings::DescribeEngineOff(SlotSwitchSettings::ApplyEngineOff(settings));
		// Bill merge (owner decision 2): Bill's presentation vs VP-V's render-ahead, either/or on
		// render_ahead (off on the Original pathway = Bill's presentation exactly).
		const PresentationOwner::Decision presentation =
			PresentationOwner::Decide(settings.renderAhead, presentEveryVsyncRequested);
		overrides.presentEveryVsync = presentation.presentEveryVsync;
		settings.presentEveryVsyncWithheld = presentation.presentEveryVsyncWithheld;
		settings.adaptive.upscaleSharp = settings.upscaleSharp;
		settings.adaptive.upscaleSafe = settings.upscaleSafe;
		settings.adaptive.upscaleSharpAntiring = settings.upscaleSharpAntiring;
		return overrides;
	}

	// ADR-0019: the Original pathway baseline. Every VP addition is switched off and every slot
	// that exists upstream runs in its upstream form, so the renderer reproduces Bill's original
	// pathway. The list is src/VP-V/core/OriginalPathway.h (verified against bill-v1.4.02); each
	// line here names its key, and the drift check fails when the two disagree.
	void ApplyOriginal(VpvRenderer::Fields& settings)
	{
		settings.capturePath = "standard";                 // key=capture_path
		settings.captureUpload = "render";                 // key=capture_upload
		settings.nativeRgbIngest = false;                  // key=native_rgb_ingest
		settings.dvTunnelGpuUnpack = false;                // key=dv_tunnel_gpu_unpack
		settings.dvTunnelFixes = false;                    // key=dv_tunnel_fixes
		settings.dvCompareCaptureFolder.clear();           // key=dv_compare_capture_folder
		settings.dvTrims = false;                          // key=dv_trims
		settings.dvFidelity.l1Authority = false;           // key=dv_l1_authority
		settings.dvFidelity.l1CieY = false;                // key=dv_l1_cie_y
		settings.dvFidelity.l3SceneMin = false;            // key=dv_l3_scene_min
		settings.dvFidelity.l9Primaries = false;           // key=dv_l9_primaries
		settings.dvFidelity.sceneRefreshReset = false;     // key=dv_scene_refresh_reset
		settings.dvFidelity.l5Bounds = false;              // key=dv_l5_bounds
		settings.dvFidelity.msWeight = false;              // key=dv_ms_weight
		settings.dvFidelity.l8Targets = false;             // key=dv_l8_targets
		settings.dvFidelity.l8GamutMatch = false;          // key=dv_l8_gamut_match
		settings.dvFidelity.l254Level = false;             // key=dv_l254_trim_level
		settings.dvFidelity.ictcpHue = false;              // key=dv_trims_ictcp_hue
		settings.dvFidelity.toneChroma = false;            // key=dv_trims_tone_chroma
		settings.dvFidelity.l11Whitepoint = false;         // key=dv_l11_whitepoint
		settings.dvFidelity.resyncRelatch = false;         // key=dv_resync_relatch
		settings.dvToneMapping = "libplacebo";             // key=dv_tone_mapping
		settings.dvDisplayMapping = "original";            // key=dv_display_mapping
		settings.dvPostDecodeDeband = "off";               // key=dv_post_decode_deband
		settings.queueTimingFixes = false;                 // key=queue_timing_fixes
		settings.pulldownFixes = false;                    // key=pulldown_fixes
		settings.timingContinuityFixes = false;            // key=timing_continuity_fixes
		settings.cadenceClassFixes = false;                // key=cadence_class_fixes
		settings.generalRateFixes = false;                 // key=general_rate_fixes
		settings.efficiencyFixes = false;                  // key=efficiency_fixes
		settings.sourceResolution = "native";              // key=source_resolution
		settings.rebaseKernelMatch = false;                // key=rebase_kernel_match
		settings.sourceCodingFixes = false;                // key=source_coding_fixes
		settings.sourceResolutionLatchFixes = false;       // key=source_resolution_latch_fixes
		settings.sourceResolutionCutFixes = false;         // key=source_resolution_cut_fixes
		settings.sourceResolutionFrameBound = false;       // key=source_resolution_frame_bound
		settings.sourceGeometryDetect = "all";             // key=source_geometry_detect
		settings.debandVp = "off";                         // key=deband_vp
		settings.debandVpExclusive = false;                // key=deband_vp_exclusive
		settings.debandGrain = true;                       // key=deband_grain
		settings.sourceRange = "auto";                     // key=source_range
		settings.upscaleLight = "linear";                  // key=upscale_light
		settings.detailPulseStabilise = false;             // key=detail_pulse_stabilise
		settings.textureRestore = false;                   // key=texture_restore
		settings.dejudderStrength = 0.0;                   // key=dejudder_strength
		settings.dejudderStrengthEven = 0.0;               // key=dejudder_strength_even
		settings.interpolation = InterpolationPolicy::Mode::Off;   // key=interpolation
		settings.interpolationFillGaps = false;            // key=interpolation_fill_gaps
		settings.occlusionMask = false;                    // key=occlusion_mask
		settings.repeatRenderReuse = false;                // key=repeat_render_reuse
		settings.dejudderEstStillZero = false;             // key=dejudder_est_still_zero
		settings.opticalFlow = false;                      // key=optical_flow
		settings.motionAheadFrames = 0;                    // key=motion_ahead_frames
		settings.motionHistoryFixes = false;               // key=motion_history_fixes
		settings.vectorDemand = false;                     // key=vector_demand
		settings.dejudderSourceWarpCatmull = false;        // key=dejudder_source_warp_filter
		settings.nlsSamplingCatmull = false;               // key=nls_sampling
		settings.adaptiveDownscale = false;                // key=adaptive_downscale
		settings.adaptiveUpscale = false;                  // key=adaptive_upscale
		settings.upscaleRoute = "off";                     // key=upscale_route
		settings.upscaleSharp = "lanczos3";                // key=upscale_sharp
		settings.upscaleSafe = "catmull_rom";              // key=upscale_safe
		settings.upscaleSharpAntiring = 0.5;               // key=upscale_sharp_antiring
		settings.adaptive.upscaleSharp = settings.upscaleSharp;
		settings.adaptive.upscaleSafe = settings.upscaleSafe;
		settings.adaptive.upscaleSharpAntiring = settings.upscaleSharpAntiring;
		settings.ssimBitrateAware = false;                 // key=ssim_bitrate_aware
		settings.downscaleLight = "linear";                // key=downscale_light
		settings.fboFloat32 = 0;                           // key=fbo_float32
		settings.preserveExtendedRange = false;            // key=preserve_extended_range
		settings.extendedRangeMoreCases = false;           // key=extended_range_more_cases
		settings.sdrTone.knee = false;                     // key=sdr_tone_shape
		settings.sdrTone.headroom = 0.0;                   // key=sdr_white_headroom
		settings.intentContent = false;                    // key=intent_content
		settings.intentMotion = false;                     // key=intent_motion
		settings.intentDisplay = false;                    // key=intent_display
		settings.intentBlack = BlackIntentMode::Off;       // key=intent_black
		settings.appearance = false;                       // key=appearance
		settings.appearanceRoom = "cinema";                // key=appearance_room
		settings.temporalDither = "libplacebo";            // key=temporal_dither
		settings.outputSegmentsMerged = false;             // key=output_segments_merged
		settings.renderAhead = false;                      // key=render_ahead
		settings.calibrationLutStage = "libplacebo";       // key=calibration_lut_stage
		settings.calibrationLutStageConfigured = "libplacebo";   // the user's value under the Original pathway (FIX1 MUST 1)
		settings.hdrInference = "original";                // key=hdr_inference
		// Settings audit 2026-10-24: VP additions the first table missed (absent from Bill's v1.4.02-beta).
		settings.activePictureStartupHold = false;         // key=active_picture_startup_hold
		settings.lowBitrateHandling = "off";               // key=low_bitrate_handling
		settings.adaptive.ssimResidualStabilise = false;   // key=ssim_residual_stabilise
		settings.adaptive.cnnResidualStabilise = false;    // key=cnn_residual_stabilise
		settings.adaptive.cnnResidualStabilise = false;    // key=sharp_residual_stabilise
		settings.adaptive.residualGrainGuard = false;      // key=residual_stabilise_grain_guard
		settings.adaptive.motionStrength = 0.0f;           // key=adaptive_motion
		settings.dejudderEstimateAhead = false;            // key=dejudder_estimate_ahead
		settings.interpolationFallback = InterpolationPolicy::Fallback::Hold; // key=interpolation_fallback
		settings.pipelineOrder.clear();                    // the designed order
		settings.pipelineEntranceOnce = false;             // B3: per-picture stages, as upstream
		settings.frameAnalysisStore = false;               // key=frame_analysis_store (WP-23: upstream's own decodes only)
		settings.resyncEvent = "off";                      // key=resync_event
		settings.entranceGpuDrain = "off";                 // key=entrance_gpu_drain
		settings.ditherNeed = "off";                       // key=dither_need
		settings.temporalDetail = "off";                   // orig-key=temporal_detail (TD-S7: Original matches Bill bit-exact; draft module)
		settings.fastObjects = false;                      // orig-key=fast_objects (Wave B: Original matches Bill bit-exact; 0 VRAM / 0 GPU passes)
		settings.sceneCameraModel = false;                 // orig-key=camera_model (CAMERA-BUILD-SPEC-2 s2: Original matches Bill bit-exact; 0 passes / 0 MB / 0 shaders)
		settings.latencyMode = VpSkeleton::Admission::LatencyMode::Standard; // orig-key=latency_mode (Wave B T-A3: Original matches Bill bit-exact)
		settings.tdGamesMode = false;                      // orig-key=td_games_mode (Wave B T-A3: Original matches Bill bit-exact)
		settings.tdLookaheadFrames = DelayBudget::kDesignDepth; // orig-key=td_lookahead_frames (Wave B T-A7: Original matches Bill bit-exact)
		settings.grainSeparation = GrainLevel::GrainSeparationMode::Off; // orig-key=grain_separation (Wave B T-A4: Original matches Bill bit-exact)
		settings.grainSeparationStepdownShare = 12;        // orig-key=grain_separation_stepdown_share (Wave B T-A4: reset to default in Original)
		settings.grainSepRepeatGate = true;                // orig-key=grain_sep_repeat_gate (Wave B T-A4: reset to auto in Original)
		settings.grainSepNeighbours = "auto";              // orig-key=grain_sep_neighbours (reset to auto in Original)
		settings.grainSepDctShifts = 4;                    // orig-key=grain_sep_dct_shifts (reset to 4 in Original)
		settings.grainSepKappa = 1.0;                      // orig-key=grain_sep_kappa (reset to 1.0 in Original)
		settings.sourceIdSaveSuspiciousClips = false;      // orig-key=source_id_save_suspicious_clips (reset to off in Original)
		settings.outputDepth = "auto";                     // orig-key=output_depth (Wave B T-A5: no-op in Original; never overrides Bill's display_bit_depth)
		settings.hdr10Plus = "off";                        // orig-key=hdr10_plus (Wave B T-A6: Original matches Bill bit-exact)
		settings.saturation = 0;                           // orig-key=saturation (Original matches Bill bit-exact)
		settings.edgeBlanking = EdgeBlanking::Insets{};    // orig-key=blank_* (Original matches Bill bit-exact)
		settings.tdLimitKappa = 1.0;                       // TD-U3: reset to default in Original pathway
		settings.tdMode = "cell";                          // TD-S7: reset to default in Original pathway
		settings.tdOverlay = "off";                        // TD-S7: overlay off in Original pathway
		settings.tdSolver = "active_set";
		settings.tdQualitySignal = "aligned_a2e";
		settings.tdStatsPooling = "band_shrink";
		settings.tdAnchoredCarry = "off";
		settings.tdSmoothWarp = "on";
		settings.tdHardFbGate = "on";
		settings.tdChromaWeights = "independent";
		settings.tdSmoothGrainGuard = "on";
		settings.tdSubpixelDebias = "off";
		settings.tdEdgeUpsample = "off";
		settings.tdNeighborhoodClamp = "off";
		settings.tdRegionTailoring = "off";
		settings.tdBokehMatchDelta = "off";
		settings.tdRegionDeband = "off";
		settings.tdHBandTopSigma = 0.0;                    // orig-key=td_h_band_top_sigma (Original forces 0)
	}

	// deband_vp_exclusive: see Vpv::DebandYield::Decide (modules/repair/deband/DebandYield.h).

	// Fingerprint terms of the VP-V settings, appended after the host's own (VpvRendererSettings::AppendFingerprint).
	// Starts with the '|' that joins it to the host's text, values separated by '|', no trailing '|', so the string stays unambiguous; its ORDER differs from the old
	// interleaved one, the equality partition over configurations is the same (RendererSettingsIdentityTests).
	std::string Fingerprint(const VpvRenderer::Fields& settings, bool includeLive)
	{
		std::ostringstream stream;
		stream.imbue(std::locale::classic());
		stream.precision(17);
		stream << '|'
			<< settings.saturation << '|'
			<< settings.dejudderStrength << '|'
			<< settings.dejudderStrengthEven << '|'
			<< settings.dejudderEvenIncludes1001 << '|'
			<< settings.dejudderMatchTolerance << '|'
			<< settings.dejudderFrameTrust << '|'
			<< settings.occlusionMask << '|'
			<< settings.dejudderGlobalPrior << '|'
			<< settings.dejudderMotionScaleLo << '|'
			<< settings.dejudderMotionScaleHi << '|'
			<< settings.dejudderVectorSmooth << '|'
			<< settings.dejudderTrustScale << '|'
			<< settings.dejudderOcclusionFill << '|'
			<< settings.dejudderEstCandidates << '|'
			<< settings.dejudderEstLambda << '|'
			<< settings.dejudderEstQpel << '|'
			<< settings.dejudderEstStillZero << '|'
			<< settings.dejudderEstGate << '|'
			<< settings.dejudderEstSplit << '|'
			<< settings.dejudderEstSplitSad << '|'
			<< settings.dejudderLowRes << '|'
			<< settings.dejudderEstimateAhead << '|'
			<< settings.capturePath << '|'
			<< settings.dejudderMotionRolloff << '|'
			<< settings.dejudderRollLo << '|'
			<< settings.dejudderRollHi << '|'
			<< settings.dejudderRollFloor << '|'
			<< settings.dejudderObjectStrength << '|'
			<< settings.dejudderTextureTolerance << '|'
			<< settings.dejudderGlobalTwo << '|'
			<< settings.dejudderRegionalHold << '|'
			<< settings.dejudderCutHistogram << '|'
			<< settings.dejudderSearchRange << '|'
			<< settings.dejudderConsistencyPx << '|'
			<< settings.dejudderFadeMatch << '|'
			<< settings.dejudderFadeFloor << '|'
			<< settings.dejudderVerify << '|'
			<< settings.dejudderVerifyShare << '|'
			<< settings.dejudderPixelTrust << '|'
			<< settings.dejudderPixelTrustLo << '|'
			<< settings.dejudderPixelTrustHi << '|'
			<< settings.dejudderLandingCheck << '|'
			<< settings.dejudderPulldown << '|'
			<< settings.nativeRgbIngest << '|'
			<< settings.dvTunnelGpuUnpack << '|'
			<< settings.dvTrims << '|'
			<< settings.dvTunnelFixes << '|'
			<< settings.dvFidelity.l1Authority << '|'
			<< settings.dvFidelity.l1CieY << '|'
			<< settings.dvFidelity.l3SceneMin << '|'
			<< settings.dvFidelity.l9Primaries << '|'
			<< settings.dvFidelity.sceneRefreshReset << '|'
			<< settings.dvFidelity.l5Bounds << '|'
			<< settings.dvFidelity.msWeight << '|'
			<< settings.dvFidelity.l8Targets << '|'
			<< settings.dvFidelity.l8GamutMatch << '|'
			<< settings.dvFidelity.l254Level << '|'
			<< settings.dvFidelity.ictcpHue << '|'
			<< settings.dvFidelity.toneChroma << '|'
			<< settings.dvFidelity.l11Whitepoint << '|'
			<< settings.dvFidelity.resyncRelatch << '|'
			<< settings.dejudderHoldFeatherPx << '|'
			<< settings.dejudderHoldHysteresis << '|'
			<< settings.dejudderBlockTaper << '|'
			<< settings.dejudderTaperSad << '|'
			<< settings.ditherGrainToleranceScale << '|'
			<< settings.fboFloat32 << '|'
			<< settings.preserveExtendedRange << '|'
			<< settings.extendedRangeMoreCases << '|'
			<< settings.dejudderWarpRendered << '|'
			<< settings.outputSegmentsMerged << '|'
			<< settings.captureUpload << '|'
			<< settings.sourceRange << '|'
			<< settings.sourceResolution << '|'
			<< settings.dvToneMapping << '|'
			<< settings.dvDisplayMapping << '|'
			<< settings.dvPostDecodeDeband << '|'
			<< settings.dvCompareCaptureFolder << '|'
			<< settings.sourceResolutionAutoMinConfidence << '|'
			<< settings.sourceResolutionEvidenceShots << '|'
			<< (settings.fastObjects ? 1 : 0) << '|'
			<< settings.fastObjectStormCeiling << '|'
			<< settings.sourceResolutionEvidenceSeconds << '|'
			<< settings.debandVp << '|'
			<< settings.lowBitrateHandling << '|'
			<< settings.pipelineOriginalPathway << '|'
			<< settings.motionEngine << '|'
			<< settings.pipelineOrder << '|'
			<< settings.pipelineSlotsOff << '|'
			<< settings.calibrationLutStage << '|'
			<< settings.calibrationLutStageConfigured << '|'
			<< settings.pipelineEntranceOnce << '|'
			<< settings.frameAnalysisStore << '|'
			<< settings.resyncEvent << '|'
			<< settings.entranceGpuDrain << '|'
			<< settings.ditherNeed << '|'
			<< settings.pipelineSettingsProblems << '|'
			<< settings.billChoicesReplaced << '|'
			<< settings.repeatRenderReuse << '|'
			<< settings.hdrInference << '|'
			<< settings.adaptive.cnnResidualStabilise << '|'
			<< settings.adaptive.ssimResidualStabilise << '|'
			<< settings.ssimBitrateAware << '|'
			<< settings.ssimBitrateFloor << '|'
			<< settings.motionAheadFrames << '|'
			<< settings.opticalFlow << '|'
			<< settings.opticalFlowGlobal << '|'
			<< settings.opticalFlowGlobalFallback << '|'
			<< settings.opticalFlowCostTrust << '|'
			<< settings.opticalFlowFbCheck << '|'
			<< settings.opticalFlowOnDemand << '|'
			<< settings.motionEstimateAheadSpare << '|'
			<< static_cast<int>(settings.interpolationGrain) << '|'
			<< settings.dejudderSourceWarpCatmull << '|'
			<< settings.nlsSamplingCatmull << '|'
			<< settings.sourceCodingFixes << '|'
			<< settings.debandVpGrainGuard << '|'
			<< settings.debandVpGrainSplit << '|'
			<< settings.debandVpExclusive << '|'
			<< settings.detailPulseStabilise << '|'
			<< settings.detailPulseCap << '|'
			<< settings.detailPulseFast << '|'
			<< settings.textureRestore << '|'
			<< settings.textureRestoreCap << '|'
			<< settings.cutSoftReset << '|'
			<< settings.debandGrain << '|'
			<< settings.adaptive.residualGrainGuard << '|'
			<< static_cast<int>(settings.interpolation) << '|'
			<< static_cast<int>(settings.interpolationFallback) << '|'
			<< settings.interpolationFillGaps << '|'
			<< static_cast<int>(settings.sourceClass) << '|'
			<< settings.intentContent << '|'
			<< settings.intentContentHoldSeconds << '|'
			<< settings.intentMotion << '|'
			<< static_cast<int>(settings.intentMotionPolicy) << '|'
			<< settings.intentMotionMin << '|'
			<< settings.intentMotionMinShotSeconds << '|'
			<< settings.intentEaseSeconds << '|'
			<< settings.ambientScreenReflect << '|'
			<< settings.ambientMaxBlackNits << '|'
			<< settings.ambientLuxDark << '|'
			<< settings.ambientLuxLit << '|'
			<< settings.ambientTauUpSeconds << '|'
			<< settings.ambientTauDownSeconds << '|'
			<< settings.appearance << '|'
			<< settings.appearanceStrength << '|'
			<< settings.appearanceRoom << '|'
			<< settings.appearanceScreenWhiteNits << '|'
			<< settings.appearanceScreenWhiteMeasured << '|'
			<< settings.appearanceHonourL11 << '|'
			<< static_cast<int>(settings.intentBlack) << '|'
			<< settings.intentDisplay << '|'
			<< settings.temporalDither << '|'
			<< settings.rebaseKernelMatch << '|'
			<< settings.sourceResolutionTextGuard << '|'
			<< settings.sourceResolutionMixedGuard << '|'
			<< settings.sourceResolutionLatchFixes << '|'
			<< settings.sourceResolutionCutFixes << '|'
			<< settings.sourceGeometryDetect << '|'
			<< settings.sourceResolutionFrameBound << '|'
			<< settings.activePictureStartupHold << '|'
			<< settings.sourceResolutionEngageMaxWait << '|'
			<< settings.sourceResolutionCrossfade << '|'
			<< settings.sourceResolutionReleaseFade << '|'
			<< settings.pulldownFixes << '|'
			<< settings.timingContinuityFixes << '|'
			<< settings.cadenceClassFixes << '|'
			<< settings.motionHistoryFixes << '|'
			<< settings.vectorDemand << '|'
			<< settings.engineOffForced << '|'
			<< settings.presentEveryVsyncWithheld << '|'
			<< settings.saturationReplaced << '|'
			<< settings.saturationConfigured << '|'
			<< settings.queueTimingFixes << '|'
			<< settings.generalRateFixes << '|'
			<< settings.efficiencyFixes << '|'
			<< settings.renderAhead << '|'
			<< settings.dejudderGate << '|'
			<< settings.renderAheadUtilisation << '|'
			<< settings.renderAheadQueueCredit << '|'
			<< settings.sdrTone.knee << '|'
			<< settings.sdrTone.headroom << '|'
			<< settings.sdrTone.kneeStart << '|'
			<< settings.sdrTone.kneeStrength << '|'
			<< settings.sdrTone.recovery << '|'
			<< settings.downscaleLight << '|'
			<< settings.adaptiveUpscale << '|'
			<< settings.adaptiveUpscaleWBase << '|'
			<< settings.adaptiveUpscaleSuperresScale << '|'
			<< settings.upscaleLight << '|'
			<< settings.upscaleRoute << '|'
			<< settings.upscaleSharp << '|'
			<< settings.upscaleSafe << '|'
			<< settings.upscaleSharpAntiring << '|'
			<< settings.adaptiveDownscale << '|'
			<< settings.adaptive.wBase << '|'
			<< settings.adaptive.edgeLo << '|'
			<< settings.adaptive.edgeHi << '|'
			<< settings.adaptive.grainLo << '|'
			<< settings.adaptive.grainHi << '|'
			<< settings.adaptive.grainFloor << '|'
			<< settings.adaptive.grainSmoothMs << '|'
			<< settings.adaptive.shadowBias << '|'
			<< settings.adaptive.chromaSsim << '|'
			<< settings.adaptive.faithfulOrtho << '|'
			<< settings.adaptive.faithfulAuto << '|'
			<< settings.adaptive.grainMap << '|'
			<< settings.adaptive.grainMapSmoothMs << '|'
			<< settings.adaptive.motionStrength << '|'
			<< settings.adaptive.motionSpeedLo << '|'
			<< settings.adaptive.motionSpeedHi << '|'
			<< settings.adaptive.motionFloor << '|'
			<< settings.adaptive.motionSmoothMs << '|'
			<< settings.temporalDetail << '|'
			<< settings.tdLookaheadFrames << '|'
			<< (settings.tdGamesMode ? 1 : 0) << '|'
			<< static_cast<int>(settings.latencyMode) << '|'
			<< static_cast<int>(settings.grainSeparation) << '|'
			<< settings.grainSeparationStepdownShare << '|'
			<< (settings.grainSepRepeatGate ? 1 : 0) << '|'
			<< settings.grainSepNeighbours << '|'
			<< settings.grainSepDctShifts << '|'
			<< settings.grainSepKappa << '|'
			<< (settings.sourceIdSaveSuspiciousClips ? 1 : 0) << '|'
			<< settings.outputDepth << '|'
			<< settings.hdr10Plus << '|'
			<< settings.tdMode << '|'
			<< settings.tdOverlay << '|'
			<< settings.tdLimitKappa << '|'
			<< settings.tdSolver << '|'
			<< settings.tdQualitySignal << '|'
			<< settings.tdStatsPooling << '|'
			<< settings.tdAnchoredCarry << '|'
			<< settings.tdSmoothWarp << '|'
			<< settings.tdHardFbGate << '|'
			<< settings.tdChromaWeights << '|'
			<< settings.tdSmoothGrainGuard << '|'
			<< settings.tdSubpixelDebias << '|'
			<< settings.tdEdgeUpsample << '|'
			<< settings.tdNeighborhoodClamp << '|'
			<< settings.tdRegionTailoring << '|'
			<< settings.tdBokehMatchDelta << '|'
			<< settings.tdRegionDeband << '|'
			<< settings.tdHBandTopSigma << '|'
			<< (settings.sceneCameraModel ? 1 : 0) << '|';
		if (includeLive)
		{
			// Planner Q4: the applied profiles' raw values (structural: any key, present or
			// future). Not in the rebuild / transport fingerprint (includeLive off),
			// so they never force a restart by themselves.
			stream << settings.profileValues << '|'
				<< settings.vpvCameraSnapshot << '|'
				<< settings.vpvSkeletonSnapshot << '|';
			// Edge blanking (W6 fix A3 R1: moved out of the host's viewport terms, LVR EffectiveSettingsFingerprint):
			// live terms only, exactly where the host had them (includeViewportSettings == includeLive).
			stream << settings.edgeBlanking.left << '|' << settings.edgeBlanking.top << '|'
				<< settings.edgeBlanking.right << '|' << settings.edgeBlanking.bottom << '|';
		}
		// The host's text ends without a separator and this text starts with one; drop the trailing one so
		// the join adds no empty field (the host's own part stays byte-identical to Bill's).
		std::string text = stream.str();
		if (!text.empty() && text.back() == '|') text.pop_back();
		return text;
	}

	// The live-applied settings: dst takes src's (the host's transport copy of the active settings).
	void CopyLive(VpvRenderer::Fields& currentTransport, const VpvRenderer::Fields& next)
	{
		currentTransport.motionEngine = next.motionEngine;
		currentTransport.saturation = next.saturation;
		currentTransport.saturationReplaced = next.saturationReplaced;
		currentTransport.saturationConfigured = next.saturationConfigured;
		currentTransport.dejudderStrength = next.dejudderStrength;
		currentTransport.dejudderStrengthEven = next.dejudderStrengthEven;
		currentTransport.dejudderEvenIncludes1001 = next.dejudderEvenIncludes1001;
		currentTransport.dejudderMatchTolerance = next.dejudderMatchTolerance;
		currentTransport.dejudderFrameTrust = next.dejudderFrameTrust;
		currentTransport.occlusionMask = next.occlusionMask;
		currentTransport.repeatRenderReuse = next.repeatRenderReuse;
		currentTransport.dejudderGlobalPrior = next.dejudderGlobalPrior;
		currentTransport.dejudderMotionScaleLo = next.dejudderMotionScaleLo;
		currentTransport.dejudderMotionScaleHi = next.dejudderMotionScaleHi;
		currentTransport.dejudderVectorSmooth = next.dejudderVectorSmooth;
		currentTransport.dejudderTrustScale = next.dejudderTrustScale;
		currentTransport.dejudderOcclusionFill = next.dejudderOcclusionFill;
		currentTransport.dejudderEstCandidates = next.dejudderEstCandidates;
		currentTransport.dejudderEstLambda = next.dejudderEstLambda;
		currentTransport.dejudderEstQpel = next.dejudderEstQpel;
		currentTransport.dejudderEstStillZero = next.dejudderEstStillZero;
		currentTransport.dejudderEstGate = next.dejudderEstGate;
		currentTransport.dejudderEstSplit = next.dejudderEstSplit;
		currentTransport.dejudderEstSplitSad = next.dejudderEstSplitSad;
		currentTransport.dejudderMotionRolloff = next.dejudderMotionRolloff;
		currentTransport.dejudderRollLo = next.dejudderRollLo;
		currentTransport.dejudderRollHi = next.dejudderRollHi;
		currentTransport.dejudderRollFloor = next.dejudderRollFloor;
		currentTransport.dejudderObjectStrength = next.dejudderObjectStrength;
		currentTransport.dejudderTextureTolerance = next.dejudderTextureTolerance;
		currentTransport.dejudderGlobalTwo = next.dejudderGlobalTwo;
		currentTransport.dejudderRegionalHold = next.dejudderRegionalHold;
		currentTransport.dejudderCutHistogram = next.dejudderCutHistogram;
		currentTransport.dejudderSearchRange = next.dejudderSearchRange;
		currentTransport.dejudderConsistencyPx = next.dejudderConsistencyPx;
		currentTransport.dejudderFadeMatch = next.dejudderFadeMatch;
		currentTransport.dejudderFadeFloor = next.dejudderFadeFloor;
		currentTransport.dejudderVerify = next.dejudderVerify;
		currentTransport.dejudderVerifyShare = next.dejudderVerifyShare;
		currentTransport.dejudderPixelTrust = next.dejudderPixelTrust;
		currentTransport.dejudderPixelTrustLo = next.dejudderPixelTrustLo;
		currentTransport.dejudderPixelTrustHi = next.dejudderPixelTrustHi;
		currentTransport.dejudderLowRes = next.dejudderLowRes;
		currentTransport.dejudderEstimateAhead = next.dejudderEstimateAhead;
		currentTransport.capturePath = next.capturePath;
		currentTransport.captureUpload = next.captureUpload;
		currentTransport.dejudderHoldFeatherPx = next.dejudderHoldFeatherPx;
		currentTransport.dejudderHoldHysteresis = next.dejudderHoldHysteresis;
		currentTransport.dejudderBlockTaper = next.dejudderBlockTaper;
		currentTransport.dejudderTaperSad = next.dejudderTaperSad;
		currentTransport.ditherGrainToleranceScale = next.ditherGrainToleranceScale;
		currentTransport.fboFloat32 = next.fboFloat32;
		currentTransport.preserveExtendedRange = next.preserveExtendedRange;
		currentTransport.extendedRangeMoreCases = next.extendedRangeMoreCases;
		currentTransport.sdrTone = next.sdrTone;
		currentTransport.dejudderWarpRendered = next.dejudderWarpRendered;
		currentTransport.downscaleLight = next.downscaleLight;
		currentTransport.adaptiveDownscale = next.adaptiveDownscale;
		currentTransport.adaptiveUpscale = next.adaptiveUpscale;
		currentTransport.adaptiveUpscaleWBase = next.adaptiveUpscaleWBase;
		currentTransport.adaptiveUpscaleSuperresScale = next.adaptiveUpscaleSuperresScale;
		currentTransport.upscaleLight = next.upscaleLight;
		currentTransport.upscaleRoute = next.upscaleRoute;
		currentTransport.upscaleSharp = next.upscaleSharp;
		currentTransport.upscaleSafe = next.upscaleSafe;
		currentTransport.upscaleSharpAntiring = next.upscaleSharpAntiring;
		currentTransport.adaptive = next.adaptive;
		currentTransport.adaptive.upscaleSharp = next.upscaleSharp;
		currentTransport.adaptive.upscaleSafe = next.upscaleSafe;
		currentTransport.adaptive.upscaleSharpAntiring = next.upscaleSharpAntiring;
		currentTransport.debandGrain = next.debandGrain;
		currentTransport.debandVpExclusive = next.debandVpExclusive;
		currentTransport.temporalDetail = next.temporalDetail;
		currentTransport.tdLookaheadFrames = next.tdLookaheadFrames;
		currentTransport.tdGamesMode = next.tdGamesMode;
		currentTransport.latencyMode = next.latencyMode;
		currentTransport.grainSeparation = next.grainSeparation;
		currentTransport.grainSeparationStepdownShare = next.grainSeparationStepdownShare;
		currentTransport.grainSepRepeatGate = next.grainSepRepeatGate;
		currentTransport.grainSepNeighbours = next.grainSepNeighbours;
		currentTransport.grainSepDctShifts = next.grainSepDctShifts;
		currentTransport.grainSepKappa = next.grainSepKappa;
		currentTransport.sourceIdSaveSuspiciousClips = next.sourceIdSaveSuspiciousClips;
		currentTransport.outputDepth = next.outputDepth;
		currentTransport.hdr10Plus = next.hdr10Plus;
		currentTransport.tdLimitKappa = next.tdLimitKappa;
		currentTransport.tdMode = next.tdMode;
		currentTransport.tdOverlay = next.tdOverlay;
		currentTransport.tdSolver = next.tdSolver;
		currentTransport.tdQualitySignal = next.tdQualitySignal;
		currentTransport.tdStatsPooling = next.tdStatsPooling;
		currentTransport.tdAnchoredCarry = next.tdAnchoredCarry;
		currentTransport.tdSmoothWarp = next.tdSmoothWarp;
		currentTransport.tdHardFbGate = next.tdHardFbGate;
		currentTransport.tdChromaWeights = next.tdChromaWeights;
		currentTransport.tdSmoothGrainGuard = next.tdSmoothGrainGuard;
		currentTransport.tdSubpixelDebias = next.tdSubpixelDebias;
		currentTransport.tdEdgeUpsample = next.tdEdgeUpsample;
		currentTransport.tdNeighborhoodClamp = next.tdNeighborhoodClamp;
		currentTransport.tdRegionTailoring = next.tdRegionTailoring;
		currentTransport.tdBokehMatchDelta = next.tdBokehMatchDelta;
		currentTransport.tdRegionDeband = next.tdRegionDeband;
		currentTransport.tdHBandTopSigma = next.tdHBandTopSigma;
		// Live-safe [vpv] and [vprenderer.*] fields (Slice 4 HIGH-03, Slice 6 HIGH-02, Slice 7 HIGH-02).
		// Only the 7 restart-requiring [vpv] keys in VpvSchemaValidation::IsVpvRestartKey
		// (pipelineOriginalPathway, pipelineOrder, pipelineEntranceOnce, outputSegmentsMerged,
		// frameAnalysisStore, resyncEvent, entranceGpuDrain) stay out of CopyLive so
		// LiveProfileSettingsCompatible agrees 100% with Vpv::ApplyPolicy::ClassifyChanges.
		currentTransport.dejudderLandingCheck = next.dejudderLandingCheck;
		currentTransport.dejudderPulldown = next.dejudderPulldown;
		currentTransport.nativeRgbIngest = next.nativeRgbIngest;
		currentTransport.dvTunnelGpuUnpack = next.dvTunnelGpuUnpack;
		currentTransport.dvTrims = next.dvTrims;
		currentTransport.dvTunnelFixes = next.dvTunnelFixes;
		currentTransport.dvFidelity = next.dvFidelity;
		currentTransport.sourceRange = next.sourceRange;
		currentTransport.sourceResolution = next.sourceResolution;
		currentTransport.dvToneMapping = next.dvToneMapping;
		currentTransport.dvDisplayMapping = next.dvDisplayMapping;
		currentTransport.dvPostDecodeDeband = next.dvPostDecodeDeband;
		currentTransport.dvCompareCaptureFolder = next.dvCompareCaptureFolder;
		currentTransport.sourceResolutionAutoMinConfidence = next.sourceResolutionAutoMinConfidence;
		currentTransport.sourceResolutionEvidenceShots = next.sourceResolutionEvidenceShots;
		currentTransport.fastObjects = next.fastObjects;
		currentTransport.fastObjectStormCeiling = next.fastObjectStormCeiling;
		currentTransport.sourceResolutionEvidenceSeconds = next.sourceResolutionEvidenceSeconds;
		currentTransport.debandVp = next.debandVp;
		currentTransport.lowBitrateHandling = next.lowBitrateHandling;
		currentTransport.pipelineSlotsOff = next.pipelineSlotsOff;
		currentTransport.calibrationLutStage = next.calibrationLutStage;
		currentTransport.calibrationLutStageConfigured = next.calibrationLutStageConfigured;
		currentTransport.ditherNeed = next.ditherNeed;
		currentTransport.pipelineSettingsProblems = next.pipelineSettingsProblems;
		currentTransport.billChoicesReplaced = next.billChoicesReplaced;
		currentTransport.hdrInference = next.hdrInference;
		currentTransport.ssimBitrateAware = next.ssimBitrateAware;
		currentTransport.ssimBitrateFloor = next.ssimBitrateFloor;
		currentTransport.motionAheadFrames = next.motionAheadFrames;
		currentTransport.opticalFlow = next.opticalFlow;
		currentTransport.opticalFlowGlobal = next.opticalFlowGlobal;
		currentTransport.opticalFlowGlobalFallback = next.opticalFlowGlobalFallback;
		currentTransport.opticalFlowCostTrust = next.opticalFlowCostTrust;
		currentTransport.opticalFlowFbCheck = next.opticalFlowFbCheck;
		currentTransport.opticalFlowOnDemand = next.opticalFlowOnDemand;
		currentTransport.motionEstimateAheadSpare = next.motionEstimateAheadSpare;
		currentTransport.interpolationGrain = next.interpolationGrain;
		currentTransport.dejudderSourceWarpCatmull = next.dejudderSourceWarpCatmull;
		currentTransport.nlsSamplingCatmull = next.nlsSamplingCatmull;
		currentTransport.sourceCodingFixes = next.sourceCodingFixes;
		currentTransport.debandVpGrainGuard = next.debandVpGrainGuard;
		currentTransport.debandVpGrainSplit = next.debandVpGrainSplit;
		currentTransport.detailPulseStabilise = next.detailPulseStabilise;
		currentTransport.detailPulseCap = next.detailPulseCap;
		currentTransport.detailPulseFast = next.detailPulseFast;
		currentTransport.textureRestore = next.textureRestore;
		currentTransport.textureRestoreCap = next.textureRestoreCap;
		currentTransport.cutSoftReset = next.cutSoftReset;
		currentTransport.interpolation = next.interpolation;
		currentTransport.interpolationFallback = next.interpolationFallback;
		currentTransport.interpolationFillGaps = next.interpolationFillGaps;
		currentTransport.sourceClass = next.sourceClass;
		currentTransport.intentContent = next.intentContent;
		currentTransport.intentContentHoldSeconds = next.intentContentHoldSeconds;
		currentTransport.intentMotion = next.intentMotion;
		currentTransport.intentMotionPolicy = next.intentMotionPolicy;
		currentTransport.intentMotionMin = next.intentMotionMin;
		currentTransport.intentMotionMinShotSeconds = next.intentMotionMinShotSeconds;
		currentTransport.intentEaseSeconds = next.intentEaseSeconds;
		currentTransport.ambientScreenReflect = next.ambientScreenReflect;
		currentTransport.ambientMaxBlackNits = next.ambientMaxBlackNits;
		currentTransport.ambientLuxDark = next.ambientLuxDark;
		currentTransport.ambientLuxLit = next.ambientLuxLit;
		currentTransport.ambientTauUpSeconds = next.ambientTauUpSeconds;
		currentTransport.ambientTauDownSeconds = next.ambientTauDownSeconds;
		currentTransport.appearance = next.appearance;
		currentTransport.appearanceStrength = next.appearanceStrength;
		currentTransport.appearanceRoom = next.appearanceRoom;
		currentTransport.appearanceScreenWhiteNits = next.appearanceScreenWhiteNits;
		currentTransport.appearanceScreenWhiteMeasured = next.appearanceScreenWhiteMeasured;
		currentTransport.appearanceHonourL11 = next.appearanceHonourL11;
		currentTransport.intentBlack = next.intentBlack;
		currentTransport.intentDisplay = next.intentDisplay;
		currentTransport.temporalDither = next.temporalDither;
		currentTransport.rebaseKernelMatch = next.rebaseKernelMatch;
		currentTransport.sourceResolutionTextGuard = next.sourceResolutionTextGuard;
		currentTransport.sourceResolutionMixedGuard = next.sourceResolutionMixedGuard;
		currentTransport.sourceResolutionLatchFixes = next.sourceResolutionLatchFixes;
		currentTransport.sourceResolutionCutFixes = next.sourceResolutionCutFixes;
		currentTransport.sourceGeometryDetect = next.sourceGeometryDetect;
		currentTransport.sourceResolutionFrameBound = next.sourceResolutionFrameBound;
		currentTransport.activePictureStartupHold = next.activePictureStartupHold;
		currentTransport.sourceResolutionEngageMaxWait = next.sourceResolutionEngageMaxWait;
		currentTransport.sourceResolutionCrossfade = next.sourceResolutionCrossfade;
		currentTransport.sourceResolutionReleaseFade = next.sourceResolutionReleaseFade;
		currentTransport.pulldownFixes = next.pulldownFixes;
		currentTransport.timingContinuityFixes = next.timingContinuityFixes;
		currentTransport.cadenceClassFixes = next.cadenceClassFixes;
		currentTransport.motionHistoryFixes = next.motionHistoryFixes;
		currentTransport.vectorDemand = next.vectorDemand;
		currentTransport.engineOffForced = next.engineOffForced;
		currentTransport.presentEveryVsyncWithheld = next.presentEveryVsyncWithheld;
		currentTransport.queueTimingFixes = next.queueTimingFixes;
		currentTransport.generalRateFixes = next.generalRateFixes;
		currentTransport.efficiencyFixes = next.efficiencyFixes;
		currentTransport.renderAhead = next.renderAhead;
		currentTransport.dejudderGate = next.dejudderGate;
		currentTransport.renderAheadUtilisation = next.renderAheadUtilisation;
		currentTransport.renderAheadQueueCredit = next.renderAheadQueueCredit;
		currentTransport.profileValues = next.profileValues;
		currentTransport.edgeBlanking = next.edgeBlanking;
		currentTransport.vpvCameraSnapshot = next.vpvCameraSnapshot;
		currentTransport.vpvSkeletonSnapshot = next.vpvSkeletonSnapshot;
		currentTransport.sceneCameraModel = next.sceneCameraModel;
		currentTransport.vpvSkeletonValues = next.vpvSkeletonValues;
		currentTransport.vpvCameraValues = next.vpvCameraValues;
	}

	// Names of the VP-V settings that differ (appended after the host's own; the order differs from the old interleaved one).
	void AppendDelta(const VpvRenderer::Fields& current, const VpvRenderer::Fields& next, std::vector<const char*>& fields)
	{
		auto changed = [&fields](bool differs, const char* name)
		{
			if (differs)
				fields.push_back(name);
		};
		changed(current.motionEngine != next.motionEngine, "motion_engine");
		changed(current.saturation != next.saturation || current.saturationReplaced != next.saturationReplaced ||
			current.saturationConfigured != next.saturationConfigured, "saturation");
		changed(current.pipelineSettingsProblems != next.pipelineSettingsProblems, "pipeline_settings_problems");
		changed(current.billChoicesReplaced != next.billChoicesReplaced, "bill_choices_replaced");
		changed(current.engineOffForced != next.engineOffForced, "engine_off_forced");
		changed(current.presentEveryVsyncWithheld != next.presentEveryVsyncWithheld, "present_every_vsync_withheld");
		changed(current.captureUpload != next.captureUpload, "capture_upload");
		changed(current.sourceRange != next.sourceRange, "source_range");
		changed(current.sourceResolution != next.sourceResolution ||
			current.sourceResolutionAutoMinConfidence != next.sourceResolutionAutoMinConfidence ||
			current.sourceResolutionEvidenceShots != next.sourceResolutionEvidenceShots ||
			current.sourceResolutionEvidenceSeconds != next.sourceResolutionEvidenceSeconds, "source_resolution");
		changed(current.fastObjects != next.fastObjects, "fast_objects");
		changed(current.fastObjectStormCeiling != next.fastObjectStormCeiling, "fast_object_storm_ceiling");
		changed(current.debandVp != next.debandVp || current.lowBitrateHandling != next.lowBitrateHandling, "deband_vp");
		changed(current.temporalDetail != next.temporalDetail, "temporal_detail");
		changed(current.tdLookaheadFrames != next.tdLookaheadFrames, "td_lookahead_frames");
		changed(current.tdGamesMode != next.tdGamesMode, "td_games_mode");
		changed(current.latencyMode != next.latencyMode, "latency_mode");
		changed(current.grainSeparation != next.grainSeparation, "grain_separation");
		changed(current.grainSeparationStepdownShare != next.grainSeparationStepdownShare, "grain_separation_stepdown_share");
		changed(current.grainSepRepeatGate != next.grainSepRepeatGate, "grain_sep_repeat_gate");
		changed(current.grainSepNeighbours != next.grainSepNeighbours, "grain_sep_neighbours");
		changed(current.grainSepDctShifts != next.grainSepDctShifts, "grain_sep_dct_shifts");
		changed(current.grainSepKappa != next.grainSepKappa, "grain_sep_kappa");
		changed(current.sourceIdSaveSuspiciousClips != next.sourceIdSaveSuspiciousClips, "source_id_save_suspicious_clips");
		changed(current.outputDepth != next.outputDepth, "output_depth");
		changed(current.hdr10Plus != next.hdr10Plus, "hdr10_plus");
		changed(current.tdLimitKappa != next.tdLimitKappa, "td_limit_kappa");
		changed(current.tdMode != next.tdMode, "td_mode");
		changed(current.tdOverlay != next.tdOverlay, "td_overlay");
		changed(current.tdSolver != next.tdSolver, "td_solver");
		changed(current.tdQualitySignal != next.tdQualitySignal, "td_quality_signal");
		changed(current.tdStatsPooling != next.tdStatsPooling, "td_stats_pooling");
		changed(current.tdAnchoredCarry != next.tdAnchoredCarry, "td_anchored_carry");
		changed(current.tdSmoothWarp != next.tdSmoothWarp, "td_smooth_warp");
		changed(current.tdHardFbGate != next.tdHardFbGate, "td_hard_fb_gate");
		changed(current.tdChromaWeights != next.tdChromaWeights, "td_chroma_weights");
		changed(current.tdSmoothGrainGuard != next.tdSmoothGrainGuard, "td_smooth_grain_guard");
		changed(current.tdSubpixelDebias != next.tdSubpixelDebias, "td_subpixel_debias");
		changed(current.tdEdgeUpsample != next.tdEdgeUpsample, "td_edge_upsample");
		changed(current.tdNeighborhoodClamp != next.tdNeighborhoodClamp, "td_neighborhood_clamp");
		changed(current.tdRegionTailoring != next.tdRegionTailoring, "td_region_tailoring");
		changed(current.tdBokehMatchDelta != next.tdBokehMatchDelta, "td_bokeh_match_delta");
		changed(current.tdRegionDeband != next.tdRegionDeband, "td_region_deband");
		changed(current.tdHBandTopSigma != next.tdHBandTopSigma, "td_h_band_top_sigma");
		changed(current.pipelineOriginalPathway != next.pipelineOriginalPathway, "pipeline_original_pathway");
		changed(current.pipelineOrder != next.pipelineOrder, "pipeline_order");
		changed(current.pipelineSlotsOff != next.pipelineSlotsOff, "pipeline_slots_off");
		changed(current.calibrationLutStage != next.calibrationLutStage ||
			current.calibrationLutStageConfigured != next.calibrationLutStageConfigured, "calibration_lut_stage");
		changed(current.hdrInference != next.hdrInference, "hdr_inference");
		changed(current.pipelineEntranceOnce != next.pipelineEntranceOnce, "pipeline_entrance_once");
		changed(current.frameAnalysisStore != next.frameAnalysisStore, "frame_analysis_store");
		changed(current.resyncEvent != next.resyncEvent, "resync_event");
		changed(current.outputSegmentsMerged != next.outputSegmentsMerged, "output_segments_merged");
		changed(current.entranceGpuDrain != next.entranceGpuDrain, "entrance_gpu_drain");
		changed(current.ditherNeed != next.ditherNeed, "dither_need");
		changed(current.vpvCameraSnapshot != next.vpvCameraSnapshot, "vpv.camera");
		changed(current.sceneCameraModel != next.sceneCameraModel, "camera_model");
		changed(current.vpvSkeletonSnapshot != next.vpvSkeletonSnapshot, "vpv.skeleton");
		changed(current.adaptive.cnnResidualStabilise != next.adaptive.cnnResidualStabilise ||
			current.adaptive.ssimResidualStabilise != next.adaptive.ssimResidualStabilise, "residual_stabilise");
		changed(current.ssimBitrateAware != next.ssimBitrateAware || current.ssimBitrateFloor != next.ssimBitrateFloor, "ssim_bitrate_aware");
		changed(current.motionAheadFrames != next.motionAheadFrames, "motion_ahead_frames");
		changed(current.opticalFlow != next.opticalFlow, "optical_flow");
		changed(current.opticalFlowGlobal != next.opticalFlowGlobal, "optical_flow_global");
		changed(current.opticalFlowGlobalFallback != next.opticalFlowGlobalFallback, "optical_flow_global_fallback");
		changed(current.opticalFlowCostTrust != next.opticalFlowCostTrust, "optical_flow_cost_trust");
		changed(current.opticalFlowFbCheck != next.opticalFlowFbCheck, "optical_flow_fb_check");
		changed(current.opticalFlowOnDemand != next.opticalFlowOnDemand, "optical_flow_on_demand");
		changed(current.motionEstimateAheadSpare != next.motionEstimateAheadSpare, "motion_estimate_ahead_spare");
		changed(current.interpolationGrain != next.interpolationGrain, "interpolation_grain");
		changed(current.dejudderSourceWarpCatmull != next.dejudderSourceWarpCatmull, "dejudder_source_warp_filter");
		changed(current.nlsSamplingCatmull != next.nlsSamplingCatmull, "nls_sampling");
		changed(current.sourceCodingFixes != next.sourceCodingFixes, "source_coding_fixes");
		changed(current.debandVpGrainGuard != next.debandVpGrainGuard || current.debandVpGrainSplit != next.debandVpGrainSplit, "deband_vp_grain_guard");
		changed(current.debandGrain != next.debandGrain, "deband_grain");
		changed(current.debandVpExclusive != next.debandVpExclusive, "deband_vp_exclusive");
		changed(current.detailPulseStabilise != next.detailPulseStabilise, "detail_pulse_stabilise");
		changed(current.detailPulseCap != next.detailPulseCap, "detail_pulse_cap");
		changed(current.detailPulseFast != next.detailPulseFast, "detail_pulse_fast");
		changed(current.textureRestore != next.textureRestore, "texture_restore");
		changed(current.textureRestoreCap != next.textureRestoreCap, "texture_restore_cap");
		changed(current.cutSoftReset != next.cutSoftReset, "cut_soft_reset");
		changed(current.adaptive.residualGrainGuard != next.adaptive.residualGrainGuard, "residual_stabilise_grain_guard");
		changed(current.adaptive.motionStrength != next.adaptive.motionStrength, "adaptive_motion");
		changed(current.interpolation != next.interpolation, "interpolation");
		changed(current.interpolationFallback != next.interpolationFallback, "interpolation_fallback");
		changed(current.interpolationFillGaps != next.interpolationFillGaps, "interpolation_fill_gaps");
		changed(current.sourceClass != next.sourceClass, "source_class");
		changed(current.intentContent != next.intentContent ||
			current.intentContentHoldSeconds != next.intentContentHoldSeconds, "intent_content");
		changed(current.intentMotion != next.intentMotion || current.intentMotionPolicy != next.intentMotionPolicy ||
			current.intentMotionMin != next.intentMotionMin ||
			current.intentMotionMinShotSeconds != next.intentMotionMinShotSeconds ||
			current.intentEaseSeconds != next.intentEaseSeconds, "intent_motion");
		changed(current.ambientScreenReflect != next.ambientScreenReflect || current.ambientMaxBlackNits != next.ambientMaxBlackNits ||
			current.ambientLuxDark != next.ambientLuxDark || current.ambientLuxLit != next.ambientLuxLit ||
			current.ambientTauUpSeconds != next.ambientTauUpSeconds ||
			current.ambientTauDownSeconds != next.ambientTauDownSeconds, "room_light_filter");
		changed(current.appearance != next.appearance || current.appearanceStrength != next.appearanceStrength ||
			current.appearanceRoom != next.appearanceRoom || current.appearanceScreenWhiteNits != next.appearanceScreenWhiteNits ||
			current.appearanceScreenWhiteMeasured != next.appearanceScreenWhiteMeasured ||
			current.appearanceHonourL11 != next.appearanceHonourL11, "appearance");
		changed(current.intentBlack != next.intentBlack, "intent_black");
		changed(current.intentDisplay != next.intentDisplay, "intent_display");
		changed(current.temporalDither != next.temporalDither, "temporal_dither");
		changed(current.rebaseKernelMatch != next.rebaseKernelMatch, "rebase_kernel_match");
		changed(current.sourceResolutionTextGuard != next.sourceResolutionTextGuard, "source_resolution_text_guard");
		changed(current.sourceResolutionMixedGuard != next.sourceResolutionMixedGuard, "source_resolution_mixed_guard");
		changed(current.sourceResolutionLatchFixes != next.sourceResolutionLatchFixes, "source_resolution_latch_fixes");
		changed(current.sourceResolutionCutFixes != next.sourceResolutionCutFixes, "source_resolution_cut_fixes");
		changed(current.sourceGeometryDetect != next.sourceGeometryDetect, "source_geometry_detect");
		changed(current.sourceResolutionFrameBound != next.sourceResolutionFrameBound, "source_resolution_frame_bound");
		changed(current.activePictureStartupHold != next.activePictureStartupHold, "active_picture_startup_hold");
		changed(current.sourceResolutionEngageMaxWait != next.sourceResolutionEngageMaxWait ||
			current.sourceResolutionCrossfade != next.sourceResolutionCrossfade ||
			current.sourceResolutionReleaseFade != next.sourceResolutionReleaseFade, "source_resolution_crossfade_s");
		changed(current.pulldownFixes != next.pulldownFixes, "pulldown_fixes");
		changed(current.timingContinuityFixes != next.timingContinuityFixes, "timing_continuity_fixes");
		changed(current.cadenceClassFixes != next.cadenceClassFixes, "cadence_class_fixes");
		changed(current.motionHistoryFixes != next.motionHistoryFixes, "motion_history_fixes");
		changed(current.vectorDemand != next.vectorDemand, "vector_demand");
		changed(current.queueTimingFixes != next.queueTimingFixes, "queue_timing_fixes");
		changed(current.generalRateFixes != next.generalRateFixes, "general_rate_fixes");
		changed(current.efficiencyFixes != next.efficiencyFixes, "efficiency_fixes");
		changed(current.renderAhead != next.renderAhead, "render_ahead");
		changed(current.dejudderGate != next.dejudderGate, "dejudder_gate");
		changed(current.renderAheadUtilisation != next.renderAheadUtilisation, "render_ahead_utilisation");
		changed(current.renderAheadQueueCredit != next.renderAheadQueueCredit, "render_ahead_queue_credit");
		changed(current.dejudderStrength != next.dejudderStrength, "dejudder_strength");
		changed(current.dejudderStrengthEven != next.dejudderStrengthEven ||
			current.dejudderEvenIncludes1001 != next.dejudderEvenIncludes1001, "dejudder_strength_even");
		changed(current.dejudderMatchTolerance != next.dejudderMatchTolerance, "dejudder_match_tolerance");
		changed(current.dejudderFrameTrust != next.dejudderFrameTrust, "dejudder_frame_trust");
		changed(current.occlusionMask != next.occlusionMask, "occlusion_mask");
		changed(current.repeatRenderReuse != next.repeatRenderReuse, "repeat_render_reuse");
		changed(current.dejudderGlobalPrior != next.dejudderGlobalPrior, "dejudder_global_prior");
		changed(current.edgeBlanking.left != next.edgeBlanking.left, "blank_left");
		changed(current.edgeBlanking.top != next.edgeBlanking.top, "blank_top");
		changed(current.edgeBlanking.right != next.edgeBlanking.right, "blank_right");
		changed(current.edgeBlanking.bottom != next.edgeBlanking.bottom, "blank_bottom");
		changed(current.dejudderMotionScaleLo != next.dejudderMotionScaleLo, "dejudder_motion_scale_lo");
		changed(current.dejudderMotionScaleHi != next.dejudderMotionScaleHi, "dejudder_motion_scale_hi");
		changed(current.dejudderVectorSmooth != next.dejudderVectorSmooth, "dejudder_vector_smooth");
		changed(current.dejudderTrustScale != next.dejudderTrustScale, "dejudder_trust_scale");
		changed(current.dejudderOcclusionFill != next.dejudderOcclusionFill, "dejudder_occlusion_fill");
		changed(current.dejudderEstCandidates != next.dejudderEstCandidates ||
			current.dejudderEstLambda != next.dejudderEstLambda || current.dejudderEstQpel != next.dejudderEstQpel ||
			current.dejudderEstStillZero != next.dejudderEstStillZero ||
			current.dejudderEstGate != next.dejudderEstGate || current.dejudderEstSplit != next.dejudderEstSplit ||
			current.dejudderEstSplitSad != next.dejudderEstSplitSad, "dejudder_est");
		changed(current.dejudderLowRes != next.dejudderLowRes, "dejudder_low_res");
		changed(current.dejudderEstimateAhead != next.dejudderEstimateAhead, "dejudder_estimate_ahead");
		changed(current.capturePath != next.capturePath, "capture_path");
		changed(current.dejudderMotionRolloff != next.dejudderMotionRolloff || current.dejudderRollLo != next.dejudderRollLo ||
			current.dejudderRollHi != next.dejudderRollHi || current.dejudderRollFloor != next.dejudderRollFloor,
			"dejudder_motion_rolloff");
		changed(current.dejudderObjectStrength != next.dejudderObjectStrength, "dejudder_object_strength");
		changed(current.dejudderTextureTolerance != next.dejudderTextureTolerance || current.dejudderGlobalTwo != next.dejudderGlobalTwo ||
			current.dejudderRegionalHold != next.dejudderRegionalHold || current.dejudderCutHistogram != next.dejudderCutHistogram ||
			current.dejudderSearchRange != next.dejudderSearchRange || current.dejudderConsistencyPx != next.dejudderConsistencyPx ||
			current.dejudderFadeMatch != next.dejudderFadeMatch || current.dejudderFadeFloor != next.dejudderFadeFloor ||
			current.dejudderVerify != next.dejudderVerify || current.dejudderVerifyShare != next.dejudderVerifyShare ||
			current.dejudderPixelTrust != next.dejudderPixelTrust || current.dejudderPixelTrustLo != next.dejudderPixelTrustLo ||
			current.dejudderPixelTrustHi != next.dejudderPixelTrustHi ||
			current.dejudderLandingCheck != next.dejudderLandingCheck,
			"dejudder_motion_fixes");
		changed(current.dejudderPulldown != next.dejudderPulldown, "dejudder_pulldown");
		changed(current.nativeRgbIngest != next.nativeRgbIngest, "native_rgb_ingest");
		changed(current.dvTunnelGpuUnpack != next.dvTunnelGpuUnpack, "dv_tunnel_gpu_unpack");
		changed(current.dvTrims != next.dvTrims, "dv_trims");
		changed(current.dvToneMapping != next.dvToneMapping, "dv_tone_mapping");
		changed(current.dvDisplayMapping != next.dvDisplayMapping, "dv_display_mapping");
		changed(current.dvPostDecodeDeband != next.dvPostDecodeDeband, "dv_post_decode_deband");
		changed(current.dvCompareCaptureFolder != next.dvCompareCaptureFolder, "dv_compare_capture_folder");
		changed(current.dvTunnelFixes != next.dvTunnelFixes, "dv_tunnel_fixes");
		changed(current.dvFidelity.l1Authority != next.dvFidelity.l1Authority, "dv_l1_authority");
		changed(current.dvFidelity.l1CieY != next.dvFidelity.l1CieY, "dv_l1_cie_y");
		changed(current.dvFidelity.l3SceneMin != next.dvFidelity.l3SceneMin, "dv_l3_scene_min");
		changed(current.dvFidelity.l9Primaries != next.dvFidelity.l9Primaries, "dv_l9_primaries");
		changed(current.dvFidelity.sceneRefreshReset != next.dvFidelity.sceneRefreshReset, "dv_scene_refresh_reset");
		changed(current.dvFidelity.l5Bounds != next.dvFidelity.l5Bounds, "dv_l5_bounds");
		changed(current.dvFidelity.msWeight != next.dvFidelity.msWeight, "dv_ms_weight");
		changed(current.dvFidelity.l8Targets != next.dvFidelity.l8Targets, "dv_l8_targets");
		changed(current.dvFidelity.l8GamutMatch != next.dvFidelity.l8GamutMatch, "dv_l8_gamut_match");
		changed(current.dvFidelity.l254Level != next.dvFidelity.l254Level, "dv_l254_trim_level");
		changed(current.dvFidelity.ictcpHue != next.dvFidelity.ictcpHue, "dv_trims_ictcp_hue");
		changed(current.dvFidelity.toneChroma != next.dvFidelity.toneChroma, "dv_trims_tone_chroma");
		changed(current.dvFidelity.l11Whitepoint != next.dvFidelity.l11Whitepoint, "dv_l11_whitepoint");
		changed(current.dvFidelity.resyncRelatch != next.dvFidelity.resyncRelatch, "dv_resync_relatch");
		changed(current.dejudderHoldFeatherPx != next.dejudderHoldFeatherPx ||
			current.dejudderHoldHysteresis != next.dejudderHoldHysteresis ||
			current.dejudderBlockTaper != next.dejudderBlockTaper || current.dejudderTaperSad != next.dejudderTaperSad,
			"dejudder_hold");
		changed(current.ditherGrainToleranceScale != next.ditherGrainToleranceScale, "dither_grain_tolerance_scale");
		changed(current.fboFloat32 != next.fboFloat32, "fbo_float32");
		changed(current.preserveExtendedRange != next.preserveExtendedRange, "preserve_extended_range");
		changed(current.extendedRangeMoreCases != next.extendedRangeMoreCases, "extended_range_more_cases");
		changed(current.sdrTone.knee != next.sdrTone.knee || current.sdrTone.headroom != next.sdrTone.headroom ||
			current.sdrTone.kneeStart != next.sdrTone.kneeStart || current.sdrTone.kneeStrength != next.sdrTone.kneeStrength ||
			current.sdrTone.recovery != next.sdrTone.recovery, "sdr_tone_shape");
		changed(current.dejudderWarpRendered != next.dejudderWarpRendered, "dejudder_warp_stage");
		changed(current.downscaleLight != next.downscaleLight, "downscale_light");
		changed(current.upscaleLight != next.upscaleLight, "upscale_light");
		changed(current.upscaleRoute != next.upscaleRoute, "upscale_route");
		changed(current.upscaleSharp != next.upscaleSharp, "upscale_sharp");
		changed(current.upscaleSafe != next.upscaleSafe, "upscale_safe");
		changed(current.upscaleSharpAntiring != next.upscaleSharpAntiring, "upscale_sharp_antiring");
		changed(current.adaptiveUpscale != next.adaptiveUpscale ||
			current.adaptiveUpscaleWBase != next.adaptiveUpscaleWBase ||
			current.adaptiveUpscaleSuperresScale != next.adaptiveUpscaleSuperresScale, "adaptive_upscale");
		changed(current.adaptiveDownscale != next.adaptiveDownscale ||
			!(current.adaptive == next.adaptive), "adaptive_downscale");
		// The host's "deband" entry covers deband_strength / deband; deband_grain is a VP-V setting of the same entry.
		if (current.debandGrain != next.debandGrain &&
			std::none_of(fields.begin(), fields.end(), [](const char* name) { return std::strcmp(name, "deband") == 0; }))
			fields.push_back("deband");
	}

	// The VP-V part of the settings test export (VideoProcessorLibplaceboDescribeSettingsForTest): key=value lines of the
	// settings a configuration activates and of the matcher's settings; `motionFingerprint` is the host's motion setting.
	std::string Describe(const VpvRenderer::Fields& s, const std::string& motionFingerprint, const Dejudder::Settings& m,
		const std::string& rule)
	{
		std::ostringstream o;
		o.imbue(std::locale::classic());
	o << "rule=" << rule << "\n"
		<< "capture_path=" << s.capturePath << "\n"
		<< "capture_upload=" << s.captureUpload << "\n"
		<< "source_range=" << s.sourceRange << "\n"
		<< "source_resolution=" << s.sourceResolution << "\n"
		<< "source_resolution_auto_min_confidence=" << s.sourceResolutionAutoMinConfidence << "\n"
		<< "source_resolution_evidence_shots=" << s.sourceResolutionEvidenceShots << "\n"
		<< "source_resolution_evidence_seconds=" << s.sourceResolutionEvidenceSeconds << "\n"
		<< "fast_objects=" << (s.fastObjects ? "on" : "off") << "\n"
		<< "fast_object_storm_ceiling=" << s.fastObjectStormCeiling << "\n"
		<< "deband_vp=" << s.debandVp << "\n"
		<< "low_bitrate_handling=" << s.lowBitrateHandling << "\n"
		<< "cnn_residual_stabilise=" << (s.adaptive.cnnResidualStabilise ? "on" : "off") << "\n"
		<< "sharp_residual_stabilise=" << (s.adaptive.cnnResidualStabilise ? "on" : "off") << "\n"
		<< "ssim_residual_stabilise=" << (s.adaptive.ssimResidualStabilise ? "on" : "off") << "\n"
		<< "ssim_bitrate_aware=" << (s.ssimBitrateAware ? "on" : "off") << "\n"
		<< "ssim_bitrate_floor=" << s.ssimBitrateFloor << "\n"
		<< "motion_ahead_frames=" << s.motionAheadFrames << "\n"
		<< "optical_flow=" << (s.opticalFlow ? "on" : "off") << "\n"
		<< "optical_flow_global=" << (s.opticalFlowGlobal ? "on" : "off") << "\n"
		<< "optical_flow_global_fallback=" << (s.opticalFlowGlobalFallback ? "on" : "off") << "\n"
		<< "optical_flow_cost_trust=" << (s.opticalFlowCostTrust ? "on" : "off") << "\n"
		<< "optical_flow_fb_check=" << (s.opticalFlowFbCheck ? "on" : "off") << "\n"
		<< "optical_flow_on_demand=" << s.opticalFlowOnDemand << "\n"
		<< "motion_estimate_ahead_spare=" << s.motionEstimateAheadSpare << "\n"
		<< "motion=" << motionFingerprint << "\n"
		<< "interpolation_grain=" << InterpolationPolicy::Name(s.interpolationGrain) << "\n"
		<< "dejudder_source_warp_filter=" << (s.dejudderSourceWarpCatmull ? "catmull" : "bilinear") << "\n"
		<< "nls_sampling=" << (s.nlsSamplingCatmull ? "catmull" : "bilinear") << "\n"
		<< "source_coding_fixes=" << (s.sourceCodingFixes ? "on" : "off") << "\n"
		<< "deband_vp_grain_guard=" << (!s.debandVpGrainGuard ? "off" : s.debandVpGrainSplit ? "on" : "veto") << "\n"
		<< "deband_vp_exclusive=" << (s.debandVpExclusive ? "on" : "off") << "\n"
		<< "detail_pulse_stabilise=" << (s.detailPulseStabilise ? "on" : "off") << "\n"
		<< "detail_pulse_cap=" << s.detailPulseCap << "\n"
		<< "detail_pulse_fast=" << (s.detailPulseFast ? "on" : "off") << "\n"
		<< "texture_restore=" << (s.textureRestore ? "statistical" : "off") << "\n"
		<< "texture_restore_cap=" << s.textureRestoreCap << "\n"
		<< "cut_soft_reset=" << (s.cutSoftReset ? "on" : "off") << "\n"
		<< "deband_grain=" << (s.debandGrain ? "on" : "off") << "\n"
		<< "residual_stabilise_grain_guard=" << (s.adaptive.residualGrainGuard ? "on" : "off") << "\n"
		<< "adaptive_motion=";
	if (!std::isfinite(s.adaptive.motionStrength) || s.adaptive.motionStrength <= 0.0f)
		o << "off";
	else if (s.adaptive.motionStrength >= 1.0f)
		o << "on";
	else
		o << s.adaptive.motionStrength;
	o << "\n"
		<< "adaptive_motion_speed_lo=" << s.adaptive.motionSpeedLo << "\n"
		<< "adaptive_motion_speed_hi=" << s.adaptive.motionSpeedHi << "\n"
		<< "adaptive_motion_floor=" << s.adaptive.motionFloor << "\n"
		<< "adaptive_motion_smooth_ms=" << s.adaptive.motionSmoothMs << "\n"
		<< "interpolation=" << InterpolationPolicy::Name(s.interpolation) << "\n"
		<< "interpolation_fallback=" << InterpolationPolicy::Name(s.interpolationFallback) << "\n"
		<< "interpolation_fill_gaps=" << (s.interpolationFillGaps ? "on" : "off") << "\n"
		<< "source_class=" << InterpolationPolicy::Name(s.sourceClass) << "\n"
		<< "intent_content=" << (s.intentContent ? "on" : "off") << "\n"
		<< "intent_content_hold_seconds=" << s.intentContentHoldSeconds << "\n"
		<< "intent_motion=" << (s.intentMotion ? "on" : "off") << "\n"
		<< "intent_motion_policy=" << ToString(s.intentMotionPolicy) << "\n"
		<< "intent_motion_min=" << s.intentMotionMin << "\n"
		<< "intent_motion_min_shot_s=" << s.intentMotionMinShotSeconds << "\n"
		<< "intent_ease_s=" << s.intentEaseSeconds << "\n"
		<< "ambient_screen_reflect=" << s.ambientScreenReflect << "\n"
		<< "ambient_max_black_nits=" << s.ambientMaxBlackNits << "\n"
		<< "ambient_lux_dark=" << s.ambientLuxDark << "\n"
		<< "ambient_lux_lit=" << s.ambientLuxLit << "\n"
		<< "ambient_tau_up_s=" << s.ambientTauUpSeconds << "\n"
		<< "ambient_tau_down_s=" << s.ambientTauDownSeconds << "\n"
		<< "appearance=" << (s.appearance ? "on" : "off") << "\n"
		<< "appearance_strength=" << s.appearanceStrength << "\n"
		<< "appearance_room=" << s.appearanceRoom << "\n"
		<< "appearance_screen_white_nits=" << s.appearanceScreenWhiteNits << "\n"
		<< "appearance_screen_white_measured=" << (s.appearanceScreenWhiteMeasured ? "on" : "off") << "\n"
		<< "appearance_honour_l11=" << (s.appearanceHonourL11 ? "on" : "off") << "\n"
		<< "intent_black=" << ToString(s.intentBlack) << "\n"
		<< "intent_display=" << (s.intentDisplay ? "report" : "off") << "\n"
		<< "temporal_dither=" << s.temporalDither << "\n"
		<< "rebase_kernel_match=" << (s.rebaseKernelMatch ? "on" : "off") << "\n"
		<< "source_resolution_text_guard=" << (s.sourceResolutionTextGuard ? "on" : "off") << "\n"
		<< "source_resolution_mixed_guard=" << (s.sourceResolutionMixedGuard ? "on" : "off") << "\n"
		<< "source_resolution_latch_fixes=" << (s.sourceResolutionLatchFixes ? "on" : "off") << "\n"
		<< "source_resolution_cut_fixes=" << (s.sourceResolutionCutFixes ? "on" : "off") << "\n"
		<< "source_geometry_detect=" << s.sourceGeometryDetect << "\n"
		<< "source_resolution_frame_bound=" << (s.sourceResolutionFrameBound ? "on" : "off") << "\n"
		<< "active_picture_startup_hold=" << (s.activePictureStartupHold ? "on" : "off") << "\n"
		<< "source_resolution_engage_max_wait_s=" << s.sourceResolutionEngageMaxWait << "\n"
		<< "source_resolution_crossfade_s=" << s.sourceResolutionCrossfade << "\n"
		<< "source_resolution_release_fade_s=" << s.sourceResolutionReleaseFade << "\n"
		<< "pulldown_fixes=" << (s.pulldownFixes ? "on" : "off") << "\n"
		<< "timing_continuity_fixes=" << (s.timingContinuityFixes ? "on" : "off") << "\n"
		<< "cadence_class_fixes=" << (s.cadenceClassFixes ? "on" : "off") << "\n"
		<< "motion_history_fixes=" << (s.motionHistoryFixes ? "on" : "off") << "\n"
		<< "queue_timing_fixes=" << (s.queueTimingFixes ? "on" : "off") << "\n"
		<< "general_rate_fixes=" << (s.generalRateFixes ? "on" : "off") << "\n"
		<< "efficiency_fixes=" << (s.efficiencyFixes ? "on" : "off") << "\n"
		<< "render_ahead=" << (s.renderAhead ? "on" : "off") << "\n"
		<< "dejudder_gate=" << s.dejudderGate << "\n"
		<< "render_ahead_utilisation=" << s.renderAheadUtilisation << "\n"
		<< "render_ahead_queue_credit=" << (s.renderAheadQueueCredit ? "on" : "off") << "\n"
		<< "dejudder_strength=" << s.dejudderStrength << "\n"
		<< "dejudder_strength_even=" << s.dejudderStrengthEven << "\n"
		<< "dejudder_even_includes_1001=" << s.dejudderEvenIncludes1001 << "\n"
		<< "dejudder_warp_rendered=" << s.dejudderWarpRendered << "\n"
		<< "dejudder_estimate_ahead=" << s.dejudderEstimateAhead << "\n"
		<< "dejudder_pulldown=" << s.dejudderPulldown << "\n"
		<< "native_rgb_ingest=" << s.nativeRgbIngest << "\n"
		<< "dv_tunnel_gpu_unpack=" << s.dvTunnelGpuUnpack << "\n"
		<< "dv_trims=" << s.dvTrims << "\n"
		<< "dv_tone_mapping=" << s.dvToneMapping << "\n"
		<< "dv_display_mapping=" << s.dvDisplayMapping << "\n"
		<< "dv_post_decode_deband=" << s.dvPostDecodeDeband << "\n"
		<< "dv_compare_capture_folder=" << s.dvCompareCaptureFolder << "\n"
		<< "dv_tunnel_fixes=" << (s.dvTunnelFixes ? "on" : "off") << "\n"
		<< "dv_l1_authority=" << (s.dvFidelity.l1Authority ? "on" : "off") << "\n"
		<< "dv_l1_cie_y=" << (s.dvFidelity.l1CieY ? "on" : "off") << "\n"
		<< "dv_l3_scene_min=" << (s.dvFidelity.l3SceneMin ? "on" : "off") << "\n"
		<< "dv_l9_primaries=" << (s.dvFidelity.l9Primaries ? "on" : "off") << "\n"
		<< "dv_scene_refresh_reset=" << (s.dvFidelity.sceneRefreshReset ? "on" : "off") << "\n"
		<< "dv_l5_bounds=" << (s.dvFidelity.l5Bounds ? "on" : "off") << "\n"
		<< "dv_ms_weight=" << (s.dvFidelity.msWeight ? "on" : "off") << "\n"
		<< "dv_l8_targets=" << (s.dvFidelity.l8Targets ? "on" : "off") << "\n"
		<< "dv_l8_gamut_match=" << (s.dvFidelity.l8GamutMatch ? "on" : "off") << "\n"
		<< "dv_l254_trim_level=" << (s.dvFidelity.l254Level ? "on" : "off") << "\n"
		<< "dv_trims_ictcp_hue=" << (s.dvFidelity.ictcpHue ? "on" : "off") << "\n"
		<< "dv_trims_tone_chroma=" << (s.dvFidelity.toneChroma ? "on" : "off") << "\n"
		<< "dv_l11_whitepoint=" << (s.dvFidelity.l11Whitepoint ? "on" : "off") << "\n"
		<< "dv_resync_relatch=" << (s.dvFidelity.resyncRelatch ? "on" : "off") << "\n"
		<< "hdr_inference=" << s.hdrInference << "\n"
		<< "occlusion_mask=" << s.occlusionMask << "\n"
		<< "dither_grain_tolerance_scale=" << s.ditherGrainToleranceScale << "\n"
		<< "sdr_knee=" << s.sdrTone.knee << "\n"
		<< "sdr_headroom=" << s.sdrTone.headroom << "\n"
		<< "sdr_knee_start=" << s.sdrTone.kneeStart << "\n"
		<< "sdr_knee_strength=" << s.sdrTone.kneeStrength << "\n"
		<< "sdr_recovery=" << s.sdrTone.recovery << "\n"
		<< "adaptive_downscale=" << s.adaptiveDownscale << "\n"
		<< "adaptive_upscale=" << s.adaptiveUpscale << "\n"
		<< "upscale_light=" << s.upscaleLight << "\n"
		<< "upscale_route=" << s.upscaleRoute << "\n"
		<< "upscale_sharp=" << s.upscaleSharp << "\n"
		<< "upscale_safe=" << s.upscaleSafe << "\n"
		<< "upscale_sharp_antiring=" << s.upscaleSharpAntiring << "\n"
		<< "fbo_float32=" << s.fboFloat32 << "\n"
		<< "matcher.matchTolerance=" << m.matchTolerance << "\n"
		<< "matcher.minTrustedShare=" << m.minTrustedShare << "\n"
		<< "matcher.globalPrior=" << m.globalPrior << "\n"
		<< "matcher.vectorSmooth=" << m.vectorSmooth << "\n"
		<< "matcher.motionScaleLo=" << m.motionScaleLo << "\n"
		<< "matcher.motionScaleHi=" << m.motionScaleHi << "\n"
		<< "matcher.trustScaleFull=" << m.trustScaleFull << "\n"
		<< "matcher.occlusionFill=" << m.occlusionFill << "\n"
		<< "matcher.estCandidates=" << m.estCandidates << "\n"
		<< "matcher.opticalFlow=" << m.opticalFlow << "\n"
		<< "matcher.estLambda=" << m.estLambda << "\n"
		<< "matcher.estQpel=" << m.estQpel << "\n"
		<< "dejudder_est_still_zero=" << m.estStillZero << "\n"
		<< "entrance_gpu_drain=" << s.entranceGpuDrain << "\n"
		<< "dither_need=" << s.ditherNeed << "\n"
		<< "matcher.estGate=" << m.estGate << "\n"
		<< "matcher.estSplit=" << m.estSplit << "\n"
		<< "matcher.estSplitSad=" << m.estSplitSad << "\n"
		<< "matcher.motionRolloff=" << m.motionRolloff << "\n"
		<< "matcher.rollLo=" << m.rollLo << "\n"
		<< "matcher.rollHi=" << m.rollHi << "\n"
		<< "matcher.rollFloor=" << m.rollFloor << "\n"
		<< "matcher.objectStrength=" << m.objectStrength << "\n"
		<< "matcher.textureTolerance=" << m.textureTolerance << "\n"
		<< "matcher.globalTwo=" << m.globalTwo << "\n"
		<< "matcher.regionalHold=" << m.regionalHold << "\n"
		<< "matcher.cutHistogram=" << m.cutHistogram << "\n"
		<< "matcher.coarseRange=" << m.coarseRange << "\n"
		<< "matcher.consistencyPixels=" << m.consistencyPixels << "\n"
		<< "matcher.fadeMatch=" << m.fadeMatch << "\n"
		<< "matcher.fadeFloor=" << m.fadeFloor << "\n"
		<< "matcher.verifyPixels=" << m.verifyPixels << "\n"
		<< "matcher.verifyShare=" << m.verifyShare << "\n"
		<< "matcher.pixelTrust=" << m.pixelTrust << "\n"
		<< "matcher.pixelTrustLo=" << m.pixelTrustLo << "\n"
		<< "matcher.pixelTrustHi=" << m.pixelTrustHi << "\n"
		<< "matcher.landingCheck=" << m.landingCheck << "\n"
		<< "matcher.pictureArea=" << m.pictureArea << "\n"
		<< "matcher.lowRes=" << m.lowRes << "\n"
		<< "matcher.lowResAll=" << m.lowResAll << "\n"
		<< "matcher.holdFeatherPx=" << m.holdFeatherPx << "\n"
		<< "matcher.holdHysteresis=" << m.holdHysteresis << "\n"
		<< "matcher.blockTaper=" << m.blockTaper << "\n"
		<< "matcher.taperSad=" << m.taperSad << "\n"
		<< "temporal_detail=" << s.temporalDetail << "\n"
		<< "td_lookahead_frames=" << s.tdLookaheadFrames << "\n"
		<< "td_games_mode=" << (s.tdGamesMode ? "on" : "off") << "\n"
		<< "latency_mode=" << LatencyModeToken(s.latencyMode) << "\n"
		<< "grain_separation=" << GrainLevel::Token(s.grainSeparation) << "\n"
		<< "grain_separation_stepdown_share=" << s.grainSeparationStepdownShare << "\n"
		<< "grain_sep_repeat_gate=" << (s.grainSepRepeatGate ? "auto" : "off") << "\n"
		<< "grain_sep_neighbours=" << s.grainSepNeighbours << "\n"
		<< "grain_sep_dct_shifts=" << s.grainSepDctShifts << "\n"
		<< "grain_sep_kappa=" << s.grainSepKappa << "\n"
		<< "source_id_save_suspicious_clips=" << (s.sourceIdSaveSuspiciousClips ? "on" : "off") << "\n"
		<< "output_depth=" << s.outputDepth << "\n"
		<< "hdr10_plus=" << s.hdr10Plus << "\n"
		<< "td_mode=" << s.tdMode << "\n"
		<< "td_overlay=" << s.tdOverlay << "\n"
		<< "td_limit_kappa=" << s.tdLimitKappa << "\n"
		<< "td_solver=" << s.tdSolver << "\n"
		<< "td_quality_signal=" << s.tdQualitySignal << "\n"
		<< "td_stats_pooling=" << s.tdStatsPooling << "\n"
		<< "td_anchored_carry=" << s.tdAnchoredCarry << "\n"
		<< "td_smooth_warp=" << s.tdSmoothWarp << "\n"
		<< "td_hard_fb_gate=" << s.tdHardFbGate << "\n"
		<< "td_chroma_weights=" << s.tdChromaWeights << "\n"
		<< "td_smooth_grain_guard=" << s.tdSmoothGrainGuard << "\n"
		<< "td_subpixel_debias=" << s.tdSubpixelDebias << "\n"
		<< "td_edge_upsample=" << s.tdEdgeUpsample << "\n"
		<< "td_neighborhood_clamp=" << s.tdNeighborhoodClamp << "\n"
		<< "td_region_tailoring=" << s.tdRegionTailoring << "\n"
		<< "td_bokeh_match_delta=" << s.tdBokehMatchDelta << "\n"
		<< "td_region_deband=" << s.tdRegionDeband << "\n"
		<< "td_h_band_top_sigma=" << s.tdHBandTopSigma << "\n"
		<< "camera_model=" << (s.sceneCameraModel ? "on" : "off") << "\n";
		return o.str();
	}

	// @@CPP-END
}
