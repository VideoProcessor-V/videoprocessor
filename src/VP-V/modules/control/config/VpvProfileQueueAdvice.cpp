// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "VpvProfileQueueAdvice.h"
#include "VpvProfilePolicy.h"
#include "VpvSidecarConfig.h"
#include "VpvStartupSchema.h"
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <VP-V/core/lib/RetiredChoiceNotice.h>
#include <VP-V/core/vprenderer/EdgeBlanking.h>
#include <RendererConfigView.h>

#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/modules/input/queue_timing/QueueDefaults.h>
#include <VP-V/modules/input/queue_timing/QueueLookahead.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <RendererProfileConfig.h>
#include <UnifiedProfileRuntime.h>
#include <VP-V/core/lib/ShortcutDefaults.h>   // OriginalPathwayForConfig: the pathway read as the renderer reads it

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <locale>
#include <sstream>
#include <vector>

namespace Vpv
{
	namespace ProfileQueueAdvice
	{
		namespace
		{
			bool ParseDoubleClassic(const std::string& raw, double& out)
			{
				std::istringstream iss(raw);
				iss.imbue(std::locale::classic());
				double v = 0.0;
				if (!(iss >> v) || !std::isfinite(v))
					return false;
				iss >> std::ws;
				if (!iss.eof())
					return false;
				out = v;
				return true;
			}

			bool ParseIntClamped(const std::string& raw, int lo, int hi, int& out)
			{
				const std::string t = ConfigFile::Trim(raw);
				if (t.empty()) return false;
				char* end = nullptr;
				const long v = std::strtol(t.c_str(), &end, 10);
				if (end == t.c_str() || *end != '\0' || v < lo || v > hi) return false;
				out = static_cast<int>(v);
				return true;
			}

			bool ParseOnOffBool(const std::string& raw, bool& out)
			{
				const std::string n = ConfigFile::NormalizeName(raw);
				if (n == "on" || n == "true" || n == "1" || n == "yes") { out = true; return true; }
				if (n == "off" || n == "false" || n == "0" || n == "no") { out = false; return true; }
				return false;
			}

			double ParseSourceCadenceHz(const UnifiedProfileRuntime::Snapshot& snapshot,
				const DisplayRuleExpression::ValueLookup& fallbackLookup)
			{
				auto lookupRate = [&](const char* key, std::string& text) -> bool {
					if (snapshot.LookupVariable(key, text)) return true;
					return fallbackLookup ? fallbackLookup(key, text) : false;
				};
				std::string text;
				if (lookupRate("source_rate", text) || lookupRate("cadence", text))
				{
					double v = 0.0;
					if (ParseDoubleClassic(text, v) && v > 0.0) return v;
				}
				return 0.0;
			}

			bool SectionHasWhenGate(const ConfigFile& config, const std::string& section)
			{
				std::string rawWhen;
				return config.TryGetString(section, "when", rawWhen) &&
					!ConfigFile::Trim(rawWhen).empty();
			}

			bool SidecarSectionAllowed(const ConfigFile& vpvCfg,
				const std::string& section,
				const DisplayRuleExpression::ValueLookup* lookup)
			{
				if (!lookup)
					return true;
				std::string rawWhen;
				if (!vpvCfg.TryGetString(section, "when", rawWhen))
					return true;
				const std::string trimmed = ConfigFile::Trim(rawWhen);
				if (trimmed.empty())
					return true;
				int specificity = 0;
				std::string error;
				return Vpv::RuleExpression::Matches(trimmed, *lookup, specificity, error, false);
			}

			std::string FindDefaultQueueSection(const ConfigFile& config)
			{
				if (config.HasSection("queue")) return "queue";
				if (config.HasSection("queue.normal") && !SectionHasWhenGate(config, "queue.normal"))
					return "queue.normal";
				if (config.HasSection("profiles.queue.default") && !SectionHasWhenGate(config, "profiles.queue.default"))
					return "profiles.queue.default";
				if (config.HasSection("profiles.queue.standard") && !SectionHasWhenGate(config, "profiles.queue.standard"))
					return "profiles.queue.standard";
				for (const std::string& sec : config.GetSectionNames())
				{
					if (sec.rfind("queue.", 0) == 0 && sec.find('.', 6) == std::string::npos &&
						!SectionHasWhenGate(config, sec))
					{
						return sec;
					}
				}
				return {};
			}

			void ReadQueueLatencyFromSection(const ConfigFile& vpvConfig, const ConfigFile& hostConfig,
				const std::string& section, QueueExtras& out, bool isVariant,
				bool sidecarAllowed = true)
			{
				if (section.empty()) return;
				std::string raw;
				int latency = 0;
				bool hasOwnLatency = false;
				if (sidecarAllowed && vpvConfig.HasSection(section) &&
					vpvConfig.TryGetString(section, "target_latency_ms", raw))
				{
					if (ParseIntClamped(raw, 0, 1000, latency))
						hasOwnLatency = true;
					else
					{
						DebugLog::Log("queue [%s]: invalid target_latency_ms '%s' (must be 0..1000); ignoring",
							section.c_str(), raw.c_str());
						InvalidChoice::Report(section, "target_latency_ms", raw, "default");
					}
				}
				if (hasOwnLatency)
				{
					out.hasTargetLatencyMs = true;
					out.targetLatencyMs = latency;
					out.latencyDecided = true;
				}
				else if (isVariant)
				{
					// F72 (Owner 12-05): only low_latency may clear the inherited 200-250 ms target_latency_ms.
					const bool isLowLatencySection =
						ConfigFile::NormalizeName(section) == "queue.low_latency";
					if (isLowLatencySection)
					{
						out.hasTargetLatencyMs = false;
						out.targetLatencyMs = 0;
						out.latencyDecided = true;
					}
				}
			}

			void ReadQueueLowLatencyFromSection(const ConfigFile& config, const std::string& section,
				QueueExtras& out)
			{
				if (section.empty() || !config.HasSection(section)) return;
				std::string raw;
				bool lowLatency = false;
				if (config.TryGetString(section, "low_latency_path", raw))
				{
					if (ParseOnOffBool(raw, lowLatency))
					{
						out.hasLowLatencyPath = true;
						out.lowLatencyPath = lowLatency;
					}
					else
					{
						DebugLog::Log("queue [%s]: invalid low_latency_path '%s'; keeping %s",
							section.c_str(), raw.c_str(), out.lowLatencyPath ? "on" : "off");
						InvalidChoice::Report(section, "low_latency_path", raw, out.lowLatencyPath ? "on" : "off");
					}
				}
			}

			void ApplyLookaheadValue(const std::string& section,
				const std::string& raw,
				bool& hasValue, size_t& value)
			{
				std::string lower = ConfigFile::Trim(raw);
				for (char& ch : lower)
					ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
				if (lower == "auto" || lower == "-1")
				{
					hasValue = false;
					value = 0;
					return;
				}
				int parsed = 0;
				const int maxFrames = static_cast<int>(QueueLookahead::kMaxActivePictureLookahead);
				if (ParseIntClamped(raw, 0, maxFrames, parsed))
				{
					hasValue = true;
					value = static_cast<size_t>(parsed);
				}
				else
				{
					const std::string retained = hasValue ? std::to_string(value) : std::string("auto");
					DebugLog::Log(
						"vpv.cfg [%s]: invalid active_picture_lookahead_frames='%s' (expected auto, -1, or 0..%d); ignoring value",
						section.c_str(),
						raw.c_str(),
						maxFrames);
					InvalidChoice::Report(section, "active_picture_lookahead_frames", raw, retained);
				}
			}

			void ResolveActivePictureLookaheadFromVpv(const ConfigFile& vpvCfg,
				const ConfigFile& hostCfg,
				const std::string& profileName,
				bool& hasValue, size_t& value,
				const DisplayRuleExpression::ValueLookup* sidecarWhenLookup = nullptr)
			{
				hasValue = false;
				value = 0;

				auto applySection = [&](const std::string& section) {
					if (section.empty() || !vpvCfg.HasSection(section))
						return;
					if (!SidecarSectionAllowed(vpvCfg, section, sidecarWhenLookup))
						return;
					std::string raw;
					if (vpvCfg.TryGetString(section, "active_picture_lookahead_frames", raw))
						ApplyLookaheadValue(section, raw, hasValue, value);
				};

				// Base sections: [vprenderer], then [queue].
				applySection("vprenderer");
				applySection("queue");

				// Default queue profile section in hostCfg (e.g. [queue.normal]) supplies the
				// baseline inherited by variant profiles, read strictly from vpvCfg.
				const std::string hostDefSec = FindDefaultQueueSection(hostCfg);
				if (!hostDefSec.empty() && hostDefSec != "queue")
					applySection(hostDefSec);

				// Matched queue profile section in snapshot (exact override; "auto" / -1 clears
				// any inherited base setting back to automatic).
				const std::string norm = ConfigFile::NormalizeName(profileName);
				if (!norm.empty())
				{
					const std::string directSec = "queue." + norm;
					const std::string legacySec = "profiles.queue." + norm;
					if (vpvCfg.HasSection(directSec) &&
						SidecarSectionAllowed(vpvCfg, directSec, sidecarWhenLookup))
					{
						applySection(directSec);
					}
					else if (vpvCfg.HasSection(legacySec) &&
						SidecarSectionAllowed(vpvCfg, legacySec, sidecarWhenLookup))
					{
						applySection(legacySec);
					}
				}
				else if (hostDefSec.empty())
				{
					const std::string vpvDefSec = FindDefaultQueueSection(vpvCfg);
					if (!vpvDefSec.empty() && vpvDefSec != "queue")
						applySection(vpvDefSec);
				}
			}

			std::string LookupEffectiveSetting(const ConfigFile& config,
				const RendererProfileConfig::Selections& effective,
				const std::vector<Vpv::ProfileRules::MatchedSection>& sidecarMatched,
				const char* key, const std::string& fallback,
				const DisplayRuleExpression::ValueLookup* sidecarWhenLookup = nullptr)
			{
				std::string found;
				bool hasValue = false;
				auto checkSection = [&](const std::string& sec) {
					std::string val;
					if (config.TryGetString(sec, key, val))
					{
						found = ConfigFile::NormalizeName(val);
						hasValue = true;
					}
				};
				auto checkBillMatchedSection = [&](const std::string& sec) {
					if (!SidecarSectionAllowed(config, sec, sidecarWhenLookup))
						return;
					checkSection(sec);
				};
				checkSection("vprenderer");
				checkSection("vpvr.display");
				checkSection("display");
				checkSection("vpv");
				// F15: apply unmatched [vprenderer.Default] / [vprenderer.<group>.Default] base BEFORE matched profiles.
				for (const char* defSec : {
					"vprenderer.default",
					"vprenderer.display.default",
					"vprenderer.scaling.default",
					"vprenderer.motion.default",
					"vprenderer.output.default",
					"vprenderer.viewport.default",
					"vprenderer.input.default" })
				{
					if (config.HasSection(defSec) && !SectionHasWhenGate(config, defSec))
						checkSection(defSec);
				}
				static const char* const kGroupOrder[] = {
					"display", "scaling", "motion", "output", "viewport", "input"
				};
				for (const char* group : kGroupOrder)
				{
					const auto it = effective.find(group);
					if (it == effective.end()) continue;
					for (const std::string& profile : it->second)
					{
						if (std::string(group) == "display")
						{
							checkBillMatchedSection("vprenderer." + profile);
							checkBillMatchedSection("profiles.display." + profile);
						}
						else
						{
							checkBillMatchedSection(std::string("vprenderer.") + group + "." + profile);
							checkBillMatchedSection(std::string("profiles.") + group + "." + profile);
						}
					}
				}
				// F15: sidecar default bases first, matched non-default profiles second.
				for (const Vpv::ProfileRules::MatchedSection& matched : sidecarMatched)
					if (matched.name == "default")
						checkSection(matched.section);
				for (const Vpv::ProfileRules::MatchedSection& matched : sidecarMatched)
					if (matched.name != "default")
						checkSection(matched.section);
				return hasValue ? found : fallback;
			}
			void ApplyOriginalPathwayToQueue(RendererProfileConfig::ResolvedQueue& queue,
				QueueExtras* extras)
			{
				if (extras)
				{
					extras->hasTargetLatencyMs = true;
					extras->targetLatencyMs = 0;
					extras->hasLowLatencyPath = true;
					extras->lowLatencyPath = false;
				}
				if (!queue.hasActivePictureLookaheadFrames)
				{
					queue.hasActivePictureLookaheadFrames = true;
					queue.activePictureLookaheadFrames = 0;
				}
			}

			QueueExtras ResolveQueueExtrasFromLoaded(const ConfigFile& vpvCfg,
				const ConfigFile& hostConfig, const std::string& profileName,
				const DisplayRuleExpression::ValueLookup* sidecarWhenLookup = nullptr)
			{
				QueueExtras out;
				std::string defSec = FindDefaultQueueSection(hostConfig);
				if (defSec.empty())
					defSec = FindDefaultQueueSection(vpvCfg);
				const bool defAllowed = !defSec.empty() &&
					SidecarSectionAllowed(vpvCfg, defSec, sidecarWhenLookup);
				if (!defSec.empty())
					ReadQueueLatencyFromSection(vpvCfg, hostConfig, defSec, out, false, defAllowed);
				const std::string norm = ConfigFile::NormalizeName(profileName);
				if (!norm.empty())
				{
					const std::string directSec = "queue." + norm;
					const std::string legacySec = "profiles.queue." + norm;
					const bool directAllowed = SidecarSectionAllowed(vpvCfg, directSec, sidecarWhenLookup);
					const bool legacyAllowed = SidecarSectionAllowed(vpvCfg, legacySec, sidecarWhenLookup);
					if ((directAllowed && vpvCfg.HasSection(directSec)) || hostConfig.HasSection(directSec))
					{
						ReadQueueLatencyFromSection(vpvCfg, hostConfig, directSec, out, directSec != defSec, directAllowed);
						if (directAllowed)
							ReadQueueLowLatencyFromSection(vpvCfg, directSec, out);
					}
					else if ((legacyAllowed && vpvCfg.HasSection(legacySec)) || hostConfig.HasSection(legacySec))
					{
						ReadQueueLatencyFromSection(vpvCfg, hostConfig, legacySec, out, legacySec != defSec, legacyAllowed);
						if (legacyAllowed)
							ReadQueueLowLatencyFromSection(vpvCfg, legacySec, out);
					}
					else if (vpvCfg.HasSection("queue"))
					{
						ReadQueueLowLatencyFromSection(vpvCfg, "queue", out);
					}
					if (!out.hasLowLatencyPath && norm == "low_latency")
					{
						out.hasLowLatencyPath = true;
						out.lowLatencyPath = true;
					}
				}
				else if (!defSec.empty() && defAllowed)
				{
					ReadQueueLowLatencyFromSection(vpvCfg, defSec, out);
				}
				// CFB-LAT: VP-V pathway only (Original keeps Bill's frames; ApplyOriginalPathwayToQueue forces 0 too):
				// no section decided the delay, so it is the standard (the one helper every reader shares).
				const bool original = OriginalPathwayForConfig(
					[&vpvCfg](const char* section, const char* key, std::string& value) { return vpvCfg.TryGetString(section, key, value); });
				if (!original)
				{
					out.latencyIsStandardDefault = Vpv::QueueDefaults::ApplyStandardIfUnset(
						out.latencyDecided, out.hasLowLatencyPath && out.lowLatencyPath,
						out.hasTargetLatencyMs, out.targetLatencyMs);
				}
				return out;
			}
		}

		namespace
		{
			void ReportCleanedRuntimeIssues(
				const ConfigFile& rawCfg,
				const std::vector<Vpv::Schema::RuntimeConfigIssue>& issues)
			{
				for (size_t i = 0; i < issues.size(); ++i)
				{
					const Vpv::Schema::RuntimeConfigIssue& issue = issues[i];
					if (issue.key.empty())
						continue;
					std::string rawVal;
					if (!issue.section.empty())
						rawCfg.TryGetString(issue.section, issue.key, rawVal);
					if (RetiredChoice::Find(issue.key, rawVal) != nullptr)
					{
						RetiredChoice::Report(issue.section, issue.key, rawVal);
						continue;
					}
					if (issue.isWarningOnly)
						continue;
					const std::string normKey = ConfigFile::NormalizeName(issue.key);
					if (normKey == "active_picture_lookahead_frames")
					{
						DebugLog::Log(
							"vpv.cfg [%s]: invalid active_picture_lookahead_frames='%s' (expected auto, -1, or 0..%zu); ignoring value",
							issue.section.c_str(), rawVal.c_str(), QueueLookahead::kMaxActivePictureLookahead);
						InvalidChoice::Report(issue.section, issue.key, rawVal, "auto");
					}
					else
					{
						InvalidChoice::Report(issue.section, issue.key, rawVal, "default");
					}
				}
			}

			bool LoadAndCleanSidecar(
				const ConfigFile& hostConfig,
				ConfigFile& outVpvCfg,
				bool* usedLegacyOut,
				std::string* sidecarErrOut,
				const char* callerTag)
			{
				const std::string hostPath = hostConfig.GetLoadedPath();
				bool usedLegacy = false;
				std::string err;
				ConfigFile rawCfg;
				if (!Vpv::SidecarConfig::LoadEffective(hostConfig, rawCfg, &usedLegacy, &err))
				{
					bool acceptedLegacy = false;
					if (Vpv::SidecarConfig::TryLoadAcceptedRuntimeConfig(hostPath, outVpvCfg, &acceptedLegacy))
					{
						// VPV-FALLBACK vpv-sidecar-load: unreadable/parse-damaged live vpv.cfg retains last-accepted config
						DebugLog::Log("vpv.cfg: %s unreadable (%s); retaining last-accepted runtime config",
							callerTag, err.empty() ? "failed to load vpv.cfg" : err.c_str());
						if (usedLegacyOut) *usedLegacyOut = acceptedLegacy;
						if (sidecarErrOut) sidecarErrOut->clear();
						return true;
					}
					if (usedLegacyOut) *usedLegacyOut = usedLegacy;
					if (sidecarErrOut) *sidecarErrOut = err;
					return false;
				}
				if (!usedLegacy)
				{
					ConfigFile cleaned;
					std::vector<Vpv::Schema::RuntimeConfigIssue> issues;
					const bool valid = Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(rawCfg, cleaned, issues);
					if (!issues.empty())
						ReportCleanedRuntimeIssues(rawCfg, issues);
					if (!valid)
					{
						bool acceptedLegacy = false;
						if (Vpv::SidecarConfig::TryLoadAcceptedRuntimeConfig(hostPath, outVpvCfg, &acceptedLegacy))
						{
							const std::string summary = Vpv::SidecarConfig::FormatRuntimeConfigIssues(issues);
							// VPV-FALLBACK vpv-sidecar-load: bad value on live reload refuses whole file and keeps last-accepted
							DebugLog::Log("vpv.cfg: %s refused invalid live reload (%s); retaining last-accepted runtime config",
								callerTag, summary.c_str());
							if (usedLegacyOut) *usedLegacyOut = acceptedLegacy;
							if (sidecarErrOut) sidecarErrOut->clear();
							return true;
						}
					}
					if (!issues.empty())
					{
						const std::string summary = Vpv::SidecarConfig::FormatRuntimeConfigIssues(issues);
						DebugLog::Log("vpv.cfg: %s cleaned runtime issues: %s", callerTag, summary.c_str());
					}
					outVpvCfg = std::move(cleaned);
				}
				else
				{
					outVpvCfg = std::move(rawCfg);
				}
				Vpv::SidecarConfig::StoreAcceptedRuntimeConfig(hostPath, outVpvCfg, usedLegacy);
				if (usedLegacyOut) *usedLegacyOut = usedLegacy;
				if (sidecarErrOut) sidecarErrOut->clear();
				return true;
			}
		}

		bool BillQueueOnOriginal(const ConfigFile* config, RendererProfileConfig::ResolvedQueue& queue,
			QueueExtras* extras)
		{
			bool original = false;
			if (config)
			{
				ConfigFile vpvCfg;
				std::string sidecarErr;
				if (LoadAndCleanSidecar(*config, vpvCfg, nullptr, &sidecarErr, "BillQueueOnOriginal"))
				{
					original = Vpv::RunningPathway::Store(OriginalPathwayForConfig(
						[&vpvCfg](const char* section, const char* key, std::string& out) { return vpvCfg.TryGetString(section, key, out); }));
				}
				else
				{
					// M1/F6 (Owner 2026-12-24): damaged/unreadable vpv.cfg stays on the VP-V pathway with defaults,
					// never dropping to Original.
					DebugLog::Log(
						"vpv.cfg: BillQueueOnOriginal rejected sidecar config; staying on VP-V pathway with defaults: %s",
						sidecarErr.empty() ? "failed to load vpv.cfg" : sidecarErr.c_str());
					original = Vpv::RunningPathway::Store(false);
				}
			}
			if (!original)
				return false;
			ApplyOriginalPathwayToQueue(queue, extras);
			return true;
		}

		Advice Compute(const Setting& setting, double sourceHz, bool originalPathway)
		{
			Advice advice;
			if (originalPathway)
			{
				advice.generalRateFixes = false;
				advice.lookAheadQueueFrames = 0;
				return advice;
			}
			const bool engine = setting("vector_demand", "on") != "off";
			const bool flow = setting("optical_flow", "on") != "off";
			auto parsePositive = [](const std::string& raw) {
				double v = 0.0;
				return ParseDoubleClassic(raw, v) && v > 0.0;
			};
			const bool ahead = parsePositive(setting("motion_ahead_frames", "4"));
			const bool dejudder = parsePositive(setting("dejudder_strength", "0")) ||
				parsePositive(setting("dejudder_strength_even", "0"));
			const bool interpolation = setting("interpolation", "off") != "off";
			advice.generalRateFixes = setting("general_rate_fixes", "on") != "off";
			if (engine && flow && ahead && (dejudder || interpolation))
				advice.lookAheadQueueFrames = MotionAhead::QueueFramesFor(
					MotionAhead::DepthAt(MotionAhead::kDefaultDepth, sourceHz, advice.generalRateFixes));
			return advice;
		}

		QueueExtras ResolveQueueExtras(const ConfigFile& hostConfig, const std::string& profileName)
		{
			QueueExtras out;
			ConfigFile vpvCfg;
			if (!LoadAndCleanSidecar(hostConfig, vpvCfg, nullptr, nullptr, "ResolveQueueExtras"))
				return out;
			return ResolveQueueExtrasFromLoaded(vpvCfg, hostConfig, profileName);
		}

		SnapshotAdvice ForSnapshot(const UnifiedProfileRuntime::Snapshot& snapshot,
			const Vpv::ProfileRules::RuleVariables* ruleVars,
			const ConfigFile* retainedVpvConfig,
			bool retainedIsLegacyFallback,
			DisplayRuleExpression::ValueLookup fallbackLookup)
		{
			SnapshotAdvice out;
			out.hasActivePictureLookaheadFrames = snapshot.queue.hasActivePictureLookaheadFrames;
			out.activePictureLookaheadFrames = snapshot.queue.activePictureLookaheadFrames;
			out.effectiveQueueProfile = snapshot.queue.profile;
			const ConfigFile* config = snapshot.configuration.get();
			ConfigFile vpvCfg;
			bool usedLegacyFallback = false;
			std::string sidecarErr;
			bool hasEffective = false;
			if (config && retainedVpvConfig != nullptr)
			{
				vpvCfg = *retainedVpvConfig;
				hasEffective = true;
				usedLegacyFallback = retainedIsLegacyFallback;
			}
			else if (config)
			{
				hasEffective = LoadAndCleanSidecar(
					*config, vpvCfg, &usedLegacyFallback, &sidecarErr, "ForSnapshot");
			}
			const Vpv::ProfileRules::RuleVariables activeVars =
				ruleVars ? *ruleVars : Vpv::ProfileRules::ActiveRuleVariables();
			const DisplayRuleExpression::ValueLookup combinedLookup = Vpv::ProfileRules::WrapLookup(
				[&snapshot, &fallbackLookup](const std::string& name, std::string& value) {
					if (snapshot.LookupVariable(name, value)) return true;
					return fallbackLookup ? fallbackLookup(name, value) : false;
				},
				activeVars);
			const DisplayRuleExpression::ValueLookup* const sidecarWhenLookup =
				(hasEffective && !usedLegacyFallback) ? &combinedLookup : nullptr;
			std::vector<Vpv::ProfileRules::MatchedSection> sidecarMatched;
			RendererProfileConfig::ResolvedQueue queueCopy = snapshot.queue;
			if (config && !hasEffective)
			{
				// M1/F6 (Owner 2026-12-24): damaged/unreadable vpv.cfg stays on the VP-V pathway with VP-V defaults
				// (standard delay budget via QueueDefaults::ApplyStandardIfUnset), never dropping to Original.
				DebugLog::Log(
					"vpv.cfg: ProfileQueueAdvice::ForSnapshot rejected sidecar config; staying on VP-V pathway with defaults: %s",
					sidecarErr.empty() ? "failed to load vpv.cfg" : sidecarErr.c_str());
				out.originalPathway = Vpv::RunningPathway::Store(false);
				out.queue = QueueExtras();
				out.queue.latencyIsStandardDefault = Vpv::QueueDefaults::ApplyStandardIfUnset(
					out.queue.latencyDecided, out.queue.hasLowLatencyPath && out.queue.lowLatencyPath,
					out.queue.hasTargetLatencyMs, out.queue.targetLatencyMs);
				out.hasActivePictureLookaheadFrames = queueCopy.hasActivePictureLookaheadFrames;
				out.activePictureLookaheadFrames = queueCopy.activePictureLookaheadFrames;
			}
			else if (config && hasEffective)
			{
				out.originalPathway = Vpv::RunningPathway::Store(OriginalPathwayForConfig(
					[&vpvCfg](const char* section, const char* key, std::string& outVal) { return vpvCfg.TryGetString(section, key, outVal); }));
				if (out.originalPathway)
				{
					ApplyOriginalPathwayToQueue(queueCopy, &out.queue);
					out.hasActivePictureLookaheadFrames = queueCopy.hasActivePictureLookaheadFrames;
					out.activePictureLookaheadFrames = queueCopy.activePictureLookaheadFrames;
				}
				else if (usedLegacyFallback)
				{
					out.queue = ResolveQueueExtrasFromLoaded(vpvCfg, *config, out.effectiveQueueProfile);
					out.hasActivePictureLookaheadFrames = queueCopy.hasActivePictureLookaheadFrames;
					out.activePictureLookaheadFrames = queueCopy.activePictureLookaheadFrames;
				}
				else
				{
					std::string sidecarQueueProfile;
					std::string sidecarQueueSection;
					if (Vpv::ProfileRules::SelectSidecarQueueProfile(
						vpvCfg, combinedLookup, sidecarQueueProfile, sidecarQueueSection))
					{
						out.effectiveQueueProfile = sidecarQueueProfile;
					}
					Vpv::ProfileRules::SelectSidecarRendererSections(vpvCfg, combinedLookup, sidecarMatched);
					out.queue = ResolveQueueExtrasFromLoaded(
						vpvCfg, *config, out.effectiveQueueProfile, sidecarWhenLookup);
					ResolveActivePictureLookaheadFromVpv(
						vpvCfg, *config, out.effectiveQueueProfile,
						out.hasActivePictureLookaheadFrames, out.activePictureLookaheadFrames,
						sidecarWhenLookup);
				}
			}
			else
			{
				out.originalPathway = false;
				out.hasActivePictureLookaheadFrames = queueCopy.hasActivePictureLookaheadFrames;
				out.activePictureLookaheadFrames = queueCopy.activePictureLookaheadFrames;
			}
			const double sourceHz = ParseSourceCadenceHz(snapshot, combinedLookup);
			auto setting = [&](const char* key, const std::string& fallback) {
				if (!hasEffective) return fallback;
				return LookupEffectiveSetting(
					vpvCfg, snapshot.effectiveSelections, sidecarMatched, key, fallback, sidecarWhenLookup);
			};
			const Advice advice = Compute(setting, sourceHz, out.originalPathway);
			out.lookAheadQueueFrames = advice.lookAheadQueueFrames;
			out.generalRateFixes = advice.generalRateFixes;
			return out;
		}

		void ValidateLoadedSidecarQueue(
			const ConfigFile& vpvCfg,
			const ConfigFile& hostCfg,
			bool usedLegacyFallback,
			const std::string& hostQueueProfile,
			const DisplayRuleExpression::ValueLookup& combinedLookup)
		{
			const bool original = OriginalPathwayForConfig(
				[&vpvCfg](const char* section, const char* key, std::string& outVal) {
					return vpvCfg.TryGetString(section, key, outVal);
				});
			if (original)
				return;
			if (usedLegacyFallback)
			{
				(void)ResolveQueueExtrasFromLoaded(vpvCfg, hostCfg, hostQueueProfile);
				return;
			}
			std::string effectiveQueueProfile = hostQueueProfile;
			std::string sidecarQueueProfile;
			std::string sidecarQueueSection;
			if (Vpv::ProfileRules::SelectSidecarQueueProfile(
				vpvCfg, combinedLookup, sidecarQueueProfile, sidecarQueueSection))
			{
				effectiveQueueProfile = sidecarQueueProfile;
			}
			const DisplayRuleExpression::ValueLookup* const whenLookup =
				combinedLookup ? &combinedLookup : nullptr;
			(void)ResolveQueueExtrasFromLoaded(vpvCfg, hostCfg, effectiveQueueProfile, whenLookup);
			bool hasLookahead = false;
			size_t lookaheadFrames = 0;
			ResolveActivePictureLookaheadFromVpv(
				vpvCfg, hostCfg, effectiveQueueProfile, hasLookahead, lookaheadFrames, whenLookup);
		}

		ViewportBlanking ReadViewportBlanking(const ConfigFile& hostConfig, const std::string& profileName)
		{
			ViewportBlanking out;
			ConfigFile config;
			if (!LoadAndCleanSidecar(hostConfig, config, nullptr, nullptr, "ReadViewportBlanking"))
				return out;
			std::string pathway;
			if ((config.TryGetString("vpv", "pipeline_original_pathway", pathway) ||
				 RendererConfigView(config).TryGetDisplayString("pipeline_original_pathway", pathway)) &&
				ConfigFile::NormalizeName(pathway) == "on")
				return out;
			auto readKey = [&](const std::string& sec, const char* key, int& target) {
				std::string raw;
				int v = 0;
				if (!config.TryGetString(sec, key, raw))
					return;
				if (ParseIntClamped(raw, 0, EdgeBlanking::MAX_INSET_PIXELS, v))
					target = v;
				else
				{
					DebugLog::Log("viewport [%s]: invalid %s '%s' (must be 0..%d); retaining %d",
						sec.c_str(), key, raw.c_str(), EdgeBlanking::MAX_INSET_PIXELS, target);
					InvalidChoice::Report(sec, key, raw, std::to_string(target));
				}
			};
			auto readSec = [&](const std::string& sec) {
				if (!config.HasSection(sec)) return;
				readKey(sec, "blank_left", out.left);
				readKey(sec, "blank_top", out.top);
				readKey(sec, "blank_right", out.right);
				readKey(sec, "blank_bottom", out.bottom);
			};
			readSec("display");
			readSec("vpvr.display");
			readSec("vprenderer");
			if (!profileName.empty())
			{
				readSec("vprenderer.viewport." + profileName);
				readSec("profiles.viewport." + profileName);
			}
			return out;
		}
	}
}
