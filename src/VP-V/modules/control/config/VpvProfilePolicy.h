// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Declarations for VP-V profile policy helpers compiled in VpvSchemaValidation.cpp,
// kept outside Bill's untouched RendererProfileConfig.h / DisplayRuleExpression.h.

#include <ConfigFile.h>
#include <DisplayRuleExpression.h>
#include <RendererProfileConfig.h>

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

class ConfigFile;

namespace DisplayRuleExpression
{
	std::string NominalSourceRateText(double rateHz);
}

namespace RendererProfileConfig
{
	bool IsContentClassifierInput(const std::string& key);
	bool IsContentGated(const Profile& profile);
	std::string DefaultSectionNotAppliedWarning(const ConfigFile& config,
		const std::set<std::string>& appliedSections, const std::string& activeProfiles = {});
	void AppendContentGateWarnings(Model& model);
}

namespace Vpv
{
	// Standalone VP-V rule expression compiler/evaluator supporting both Bill's variables
	// and VP-V's 4 custom variables (source, content, ambient, hdr_inferred, plus previous.*)
	// without modifying Bill's DisplayRuleExpression.h or RendererProfileConfig.h.
	namespace RuleExpression
	{
		bool IsVpvVariable(const std::string& name);
		bool GetVariableType(const std::string& name, DisplayRuleExpression::ValueType& type);

		class Expression
		{
		public:
			struct Node;

			Expression();
			~Expression();
			Expression(const Expression&);
			Expression& operator=(const Expression&);
			Expression(Expression&&) noexcept;
			Expression& operator=(Expression&&) noexcept;

			bool Compile(const std::string& source, std::string& error, bool strict = false);
			bool Matches(const DisplayRuleExpression::ValueLookup& lookup, int& specificity, std::string& error) const;
			const std::set<std::string>& Variables() const { return m_variables; }
			const std::string& Source() const { return m_source; }

		private:
			std::string m_source;
			std::shared_ptr<const Node> m_root;
			std::set<std::string> m_variables;
		};

		bool Validate(const std::string& expression, std::string& error, bool strict = false);
		bool Matches(const std::string& expression, const DisplayRuleExpression::ValueLookup& lookup,
			int& specificity, std::string& error, bool strict = false);
	}

	// Standalone VP-V sidecar display-profile rule reader and selector (vpv.cfg),
	// including content-gate classifier input warnings (Hunt 2, 02-dv L6).
	namespace ProfileRules
	{
		struct Profile
		{
			std::string name;
			std::string section;
			std::string when;
			RuleExpression::Expression whenExpression;
			std::map<std::string, std::string> settings;
		};

		struct Model
		{
			std::string defaultProfile;
			std::vector<Profile> profiles;
			std::vector<std::string> warnings;
		};

		// Runtime VP-V rule-variable snapshot shared across GUI/FileHost -> renderer seams
		// (supports $source, $ambient, $content, $hdr_inferred without modifying Bill's files).
		struct RuleVariables
		{
			std::string source;        // "capture", "file", or ""
			std::string ambient;       // "dark", "lit", or ""
			std::string content;       // "film", "sports", "animation", "video", etc., or ""
			bool hasHdrInferred = false;
			bool hdrInferred = false;
			std::string renderer;      // optional fallback when base lookup omits renderer
			double actualRefreshHz = 0.0;

			bool operator==(const RuleVariables& other) const
			{
				return source == other.source &&
					ambient == other.ambient &&
					content == other.content &&
					hasHdrInferred == other.hasHdrInferred &&
					hdrInferred == other.hdrInferred &&
					renderer == other.renderer &&
					actualRefreshHz == other.actualRefreshHz;
			}
			bool operator!=(const RuleVariables& other) const { return !(*this == other); }
		};

		struct MatchedSection
		{
			std::string group;         // "display", "input", "scaling", "motion", "viewport"
			std::string name;          // profile name within group
			std::string section;       // normalized ConfigFile section name
			bool contentGated = false; // true if when: references content
		};

		// Wraps a base ValueLookup so VP-V variables (source, ambient, content, hdr_inferred,
		// and fallback renderer/actual_refresh) are visible to Vpv::RuleExpression evaluation.
		DisplayRuleExpression::ValueLookup WrapLookup(
			const DisplayRuleExpression::ValueLookup& base,
			const RuleVariables& vars);

		// Compact key=value wire format for cross-DLL vpv.modules.v1 ("vpv_rule_vars") updates.
		std::string SerializeRuleVariables(const RuleVariables& vars);
		bool ParseRuleVariables(const std::string& text, RuleVariables& out);

		// Process-local active VP-V rule variables (updated by GUI/FileHost and renderer DLL
		// "vpv_rule_vars" command handler).
		void SetActiveRuleVariables(const RuleVariables& vars);
		RuleVariables ActiveRuleVariables();

		bool ReadDisplayProfiles(const ConfigFile& config, Model& model, std::string& error);
		bool SelectDisplayProfile(const Model& model, const DisplayRuleExpression::ValueLookup& lookup,
			std::string& selectedProfile, std::string& error);

		// Evaluates when:-gated renderer profile sections in vpv.cfg across all VP-V groups
		// (display, input, scaling, motion, viewport), picking the highest-specificity match
		// per group in deterministic group order.
		bool SelectSidecarRendererSections(
			const ConfigFile& vpvConfig,
			const DisplayRuleExpression::ValueLookup& lookup,
			std::vector<MatchedSection>& outMatched,
			std::string* errorOut = nullptr);

		// Evaluates when:-gated [queue.<name>] / [profiles.queue.<name>] sections in vpv.cfg.
		// Returns true and populates outProfileName + outSection if a when:-gated variant matched.
		bool SelectSidecarQueueProfile(
			const ConfigFile& vpvConfig,
			const DisplayRuleExpression::ValueLookup& lookup,
			std::string& outProfileName,
			std::string& outSection,
			std::string* errorOut = nullptr);

		// F15 / F109 / S8: ONE shared precedence order used by BOTH OnSettingsLoaded and OnApplyApplicationState:
		//   1. Base defaults ([vprenderer.Default] / [vprenderer.<group>.Default] + any matched "default" rule),
		//   2. Rule-matched sidecar profile sections (in rule order),
		//   3. Host-selected / manually chosen profile sections LAST (including a manually chosen "Default"
		//      when manualSelection == true, so manual choice ALWAYS wins over matching rules).
		struct SidecarSectionApplyEntry
		{
			std::string section;
			std::string name;
			bool contentGated = false;
			bool manualSelection = false;
		};

		inline std::vector<SidecarSectionApplyEntry> OrderSidecarSectionsForApply(
			const ConfigFile& vpvConfig,
			const DisplayRuleExpression::ValueLookup& effectiveRuleLookup,
			const std::vector<SidecarSectionApplyEntry>& hostSelectedSections,
			bool evaluateSidecarRules,
			std::string* sidecarRuleErrOut = nullptr)
		{
			if (sidecarRuleErrOut)
				sidecarRuleErrOut->clear();
			std::vector<SidecarSectionApplyEntry> ordered;
			std::set<std::string> seen;

			if (!evaluateSidecarRules)
			{
				for (const auto& entry : hostSelectedSections)
				{
					const std::string normSec = ConfigFile::NormalizeName(entry.section);
					if (seen.insert(normSec).second)
						ordered.push_back(entry);
				}
				return ordered;
			}

			// Pre-validate host-selected sections before Tier 1 so any manually chosen profile
			// (including a manually chosen "Default" per S8) is deferred past Tier 1/1b/2 to Tier 3
			// and always wins last over matching rules.
			// Match Bill's OnProfileRuleApplied section/rule names (e.g. section "vprenderer.scaling.default"
			// with ruleName "scaling.Default" or "default") so automatic group defaults stay in Tier 1.
			auto isDefaultSectionOrName = [](const std::string& normSec, const std::string& normName) -> bool
			{
				if (normName == "default")
					return true;
				if (normName.size() > 8 &&
					(normName.compare(normName.size() - 8, 8, ".default") == 0 ||
					 normName.compare(normName.size() - 8, 8, ":default") == 0))
				{
					return true;
				}
				return normSec == "vprenderer.default" ||
					normSec == "vprenderer.display.default" ||
					normSec == "vprenderer.input.default" ||
					normSec == "vprenderer.scaling.default" ||
					normSec == "vprenderer.motion.default" ||
					normSec == "vprenderer.viewport.default";
			};

			std::vector<SidecarSectionApplyEntry> validatedHostSections;
			validatedHostSections.reserve(hostSelectedSections.size());
			std::set<std::string> manualDeferredKeys;
			for (const auto& entry : hostSelectedSections)
			{
				const std::string normSec = ConfigFile::NormalizeName(entry.section);
				const std::string normName = ConfigFile::NormalizeName(entry.name);
				bool allowSec = true;
				bool contentGated = entry.contentGated;
				std::string rawWhen;
				if (vpvConfig.TryGetString(entry.section, "when", rawWhen))
				{
					const std::string trimmedWhen = ConfigFile::Trim(rawWhen);
					if (!trimmedWhen.empty())
					{
						int spec = 0;
						std::string whenErr;
						Vpv::RuleExpression::Expression expr;
						allowSec = expr.Compile(trimmedWhen, whenErr, false)
							&& expr.Matches(effectiveRuleLookup, spec, whenErr);
						if (allowSec && expr.Variables().count("content") != 0)
							contentGated = true;
					}
				}
				if (!allowSec)
					continue;
				validatedHostSections.push_back({ entry.section, entry.name, contentGated, entry.manualSelection });
				if (!isDefaultSectionOrName(normSec, normName) || entry.manualSelection)
					manualDeferredKeys.insert(normSec);
			}

			// Tier 1: unmatched base default sections first (deferring any manually chosen Default to Tier 3).
			static const char* const kBaseDefaults[] = {
				"vprenderer.default",
				"vprenderer.display.default",
				"vprenderer.input.default",
				"vprenderer.scaling.default",
				"vprenderer.motion.default",
				"vprenderer.viewport.default"
			};
			for (size_t i = 0; i < sizeof(kBaseDefaults) / sizeof(kBaseDefaults[0]); ++i)
			{
				const char* defSec = kBaseDefaults[i];
				if (manualDeferredKeys.count(defSec) != 0)
					continue;
				std::string rawWhen;
				const bool hasWhen = vpvConfig.TryGetString(defSec, "when", rawWhen);
				if (vpvConfig.HasSection(defSec) && (!hasWhen || ConfigFile::Trim(rawWhen).empty()) &&
					seen.insert(defSec).second)
				{
					ordered.push_back({ defSec, "default", false, false });
				}
			}

			std::vector<MatchedSection> sidecarMatched;
			if (SelectSidecarRendererSections(
					vpvConfig, effectiveRuleLookup, sidecarMatched, sidecarRuleErrOut))
			{
				// Tier 1b: any rule-matched "default" sections before non-default overrides
				// (deferring manually chosen "Default" to Tier 3).
				for (const auto& m : sidecarMatched)
				{
					if (ConfigFile::NormalizeName(m.name) != "default")
						continue;
					if (manualDeferredKeys.count(m.section) != 0)
						continue;
					if (seen.insert(m.section).second)
						ordered.push_back({ m.section, m.name, m.contentGated, false });
				}
				// Tier 2: rule-matched non-default sidecar profile sections (in rule order),
				// deferring any manually chosen section to Tier 3 so manual choice always wins.
				for (const auto& m : sidecarMatched)
				{
					if (ConfigFile::NormalizeName(m.name) == "default")
						continue;
					if (manualDeferredKeys.count(m.section) != 0)
						continue;
					if (seen.insert(m.section).second)
						ordered.push_back({ m.section, m.name, m.contentGated, false });
				}
			}

			// Tier 3: host-selected / manually chosen profile sections LAST.
			for (const auto& entry : validatedHostSections)
			{
				const std::string normSec = ConfigFile::NormalizeName(entry.section);
				const std::string normName = ConfigFile::NormalizeName(entry.name);
				if (seen.count(normSec) != 0)
					continue;
				// F15 / S8: never let an automatic host-order "default" section overwrite an already-applied
				// profile, while an explicit manual "Default" choice MUST apply last and win over matching rules.
				if (isDefaultSectionOrName(normSec, normName) && !entry.manualSelection && !ordered.empty())
					continue;
				seen.insert(normSec);
				ordered.push_back(entry);
			}
			return ordered;
		}
	}
}
