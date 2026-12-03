// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Declarations for VP-V profile policy helpers compiled in VpvSchemaValidation.cpp,
// kept outside Bill's untouched RendererProfileConfig.h / DisplayRuleExpression.h.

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

		bool ReadDisplayProfiles(const ConfigFile& config, Model& model, std::string& error);
		bool SelectDisplayProfile(const Model& model, const DisplayRuleExpression::ValueLookup& lookup,
			std::string& selectedProfile, std::string& error);
	}
}
