// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V settings metadata & GPU cost-budget model (Blueprint 5: Tier-Slider Removal + Migration;
// OD:148, OD:474, CR:CF-C5, CR:CF-C6). Pure C++17: no Qt, no Windows, so the Config widget,
// Config tests and any host share one implementation.
//
// Presets and unit tier sliders have been removed: every setting is edited individually with
// measured 4K30 laptop GPU cost marks (+ / ++ / +++, blank when untimed) routed strictly through
// the single source VpSkeleton::Admission::CostMark (core/AdmissionTable.h).
//
// The data comes from VpvTierTable.generated.h (tools/gen_vpv_tiers.py).

#include <VP-V/core/AdmissionTable.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <locale>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace Vpv
{
	struct KeyValue { const char* key; const char* value; };
	struct Toggle
	{
		const char* key;
		const char* label;
		std::vector<const char*> values;
		const char* slot;
	};
	struct Planned { const char* key; const char* label; const char* slot; };
	// A guide section-12 candidate (coverage audit 2026-10-24): shown as "proposed retirement" (A-C)
	// or "proposed: hide as diagnostic" (D) until the owner approves; nothing is removed.
	struct Retirement { const char* section; const char* key; const char* group; const char* reason; };
	struct SlotInfo
	{
		const char* id;
		const char* name;
		const char* unit;
		const char* status;     // built / partial / placeholder
		int order;
		const char* fallback;   // the "Fallbacks engaged" entry text, or nullptr
	};

	// One feature's 4K30 laptop GPU cost entry (OD:474, docs/audit/laptop-4k30-budget-2026-10-17.md,
	// docs/design/core-pathways.md s6).
	//   measured == true  -> costMs >= 0 is a measured 4K30 laptop ledger figure; CostMark returns "+", "++", or "+++".
	//   measured == false -> untimed (costMs < 0); CostMark returns "" and enabled untimed features are counted
	//                        separately as "+ N untimed" without fabricating ms.
	//   offValues         -> comma-separated values that mean the feature is OFF/inactive (e.g. "off", "off,libplacebo",
	//                        "native", "standard", "0").
	struct FeatureCost
	{
		const char* key = nullptr;
		const char* label = nullptr;
		const char* unit = nullptr;
		double costMs = -1.0;
		bool measured = false;
		const char* offValues = "off";
		const char* provenance = nullptr;
	};

	struct Unit
	{
		const char* id = nullptr;
		const char* name = nullptr;
		const char* summary = nullptr;
		const char* more = nullptr;         // where the rest of the unit's settings are (upstream pages)
		std::vector<const char*> slotIds;
		std::vector<const char*> taste;     // never greyed upstream (the motion slider)
		std::vector<Toggle> toggles;
		std::vector<Planned> planned;       // shown disabled: "not yet implemented"
	};

	struct Table
	{
		const char* slotsFrozen = nullptr;
		const char* section = nullptr;      // [vpv]
		const char* pathwayKey = nullptr;
		const char* pathwayDefault = nullptr;
		const char* delaySection = nullptr;
		const char* delayKey = nullptr;
		int recommendedFrames = 4;
		std::vector<KeyValue> defaults;     // built-in value when a key is absent
		std::vector<SlotInfo> slotList;
		std::vector<Unit> units;
		std::vector<FeatureCost> featureCosts;
		const char* retirementNote = nullptr;
		std::vector<KeyValue> retirementGroups;   // group letter -> title
		std::vector<Retirement> retirements;

		// The proposed retirement of a key (any section when section is empty), or nullptr.
		const Retirement* FindRetirement(const std::string& key, const std::string& section = std::string()) const
		{
			for (const Retirement& r : retirements)
				if (key == r.key && (section.empty() || section == r.section)) return &r;
			return nullptr;
		}
		const char* RetirementGroupTitle(const std::string& group) const
		{
			for (const KeyValue& g : retirementGroups)
				if (group == g.key) return g.value;
			return "";
		}
		const char* Default(const std::string& key) const
		{
			for (const KeyValue& kv : defaults)
				if (key == kv.key) return kv.value;
			return "";
		}
		const SlotInfo* Slot(const std::string& id) const
		{
			for (const SlotInfo& s : slotList)
				if (id == s.id) return &s;
			return nullptr;
		}
		const Unit* FindUnit(const std::string& id) const
		{
			for (const Unit& u : units)
				if (id == u.id) return &u;
			return nullptr;
		}
		const FeatureCost* FindCost(const std::string& key) const
		{
			for (const FeatureCost& fc : featureCosts)
				if (fc.key && key == fc.key) return &fc;
			return nullptr;
		}
	};

	// The stored value of a key in the profile being edited (inherited values included), or ""
	// when nothing sets it (the built-in default then applies).
	using Getter = std::function<std::string(const std::string& key)>;

	// Reference 4K 29.97p frame period in milliseconds: 1000 / (30000 / 1001) = 33.36666... ms.
	// Derived strictly from the NTSC 30000/1001 Hz 4K30 reference rate (OD:474; zero magic constants).
	constexpr double kReference4k30PeriodMs = 1000.0 * 1001.0 / 30000.0; // GENERAL-REF: 4K30 laptop reference period for static budget bar (OD:474)

	inline std::string Lower(std::string s)
	{
		for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
		return s;
	}

	inline std::string Trim(const std::string& s)
	{
		const size_t a = s.find_first_not_of(" \t");
		if (a == std::string::npos) return {};
		const size_t b = s.find_last_not_of(" \t");
		return s.substr(a, b - a + 1);
	}

	// Config writes on/off; older files and the parsers also accept true/false/yes/no.
	inline std::string Canonical(const std::string& raw)
	{
		const std::string v = Lower(Trim(raw));
		if (v == "true" || v == "yes") return "on";
		if (v == "false" || v == "no") return "off";
		return v;
	}

	inline bool SameValue(const std::string& a, const std::string& b)
	{
		const std::string x = Canonical(a), y = Canonical(b);
		double dx = 0.0;
		double dy = 0.0;
		std::istringstream issX(x);
		std::istringstream issY(y);
		issX.imbue(std::locale::classic());
		issY.imbue(std::locale::classic());
		if (!x.empty() && !y.empty() && (issX >> dx) && issX.eof() &&
			(issY >> dy) && issY.eof() && std::isfinite(dx) && std::isfinite(dy))
			return std::abs(dx - dy) < 1e-9;
		return x == y;
	}

	inline std::string Effective(const Table& table, const Getter& get, const std::string& key)
	{
		const std::string v = Trim(get(key));
		return v.empty() ? std::string(table.Default(key)) : v;
	}

	// Cost mark ("+", "++", "+++", or "" if untimed) routed strictly through VpSkeleton::Admission::CostMark.
	inline const char* CostMarkFor(const FeatureCost* fc)
	{
		if (!fc) return "";
		return VpSkeleton::Admission::CostMark(fc->costMs, fc->measured);
	}

	inline const char* CostMarkForKey(const Table& table, const std::string& key)
	{
		return CostMarkFor(table.FindCost(key));
	}

	// True when the feature's effective value is active (not empty and not matching any comma-separated
	// token in fc.offValues).
	inline bool IsValueInOffList(const std::string& val, const char* offValues)
	{
		if (val.empty()) return true;
		const std::string canon = Canonical(val);
		const std::string offs = offValues ? offValues : "off";
		size_t pos = 0;
		while (pos <= offs.size())
		{
			const size_t comma = offs.find(',', pos);
			const std::string tok = Trim(offs.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
			if (!tok.empty())
			{
				if (SameValue(val, tok)) return true;
				const std::string tokCanon = Canonical(tok);
				if (tokCanon == "off" && (canon == "0" || SameValue(val, "0"))) return true;
			}
			if (comma == std::string::npos) break;
			pos = comma + 1;
		}
		return false;
	}

	inline bool IsFeatureEnabled(const Table& table, const FeatureCost& fc, const Getter& get)
	{
		if (!fc.key || !*fc.key) return false;
		const std::string val = Effective(table, get, fc.key);
		if (!IsValueInOffList(val, fc.offValues))
			return true;
		if (std::string(fc.key) == "dejudder_strength")
		{
			const std::string evenVal = Effective(table, get, "dejudder_strength_even");
			if (!IsValueInOffList(evenVal, "0,0.0,0.00,0.000,off"))
				return true;
		}
		return false;
	}

	struct EnabledCostItem
	{
		const FeatureCost* cost = nullptr;
		const char* mark = "";
	};

	struct BudgetSummary
	{
		double measuredMs = 0.0;
		double budgetMs = kReference4k30PeriodMs;
		int measuredCount = 0;
		int untimedCount = 0;
		std::vector<EnabledCostItem> measuredEnabled;
		std::vector<const FeatureCost*> untimedEnabled;
	};

	// Static running-total GPU budget over all enabled costed features at the 4K30 laptop reference.
	// Enabled untimed features increment untimedCount and NEVER fabricate milliseconds (OD:474).
	// When the Motion engine master switch (vector_demand) is off, all motion-unit consumers are excluded.
	inline BudgetSummary ComputeBudget(const Table& table, const Getter& get, double budgetMs = kReference4k30PeriodMs)
	{
		BudgetSummary out;
		out.budgetMs = (budgetMs > 0.0) ? budgetMs : kReference4k30PeriodMs;
		const bool motionEngineOff = SameValue(Effective(table, get, "vector_demand"), "off");
		for (const FeatureCost& fc : table.featureCosts)
		{
			if (motionEngineOff && fc.unit && std::string(fc.unit) == "motion") continue;
			if (!IsFeatureEnabled(table, fc, get)) continue;
			const char* mark = CostMarkFor(&fc);
			if (fc.measured && fc.costMs >= 0.0 && mark && *mark)
			{
				out.measuredMs += fc.costMs;
				++out.measuredCount;
				out.measuredEnabled.push_back({ &fc, mark });
			}
			else
			{
				++out.untimedCount;
				out.untimedEnabled.push_back(&fc);
			}
		}
		return out;
	}

	// Keys the VP-V section owns via VP-V toggle widgets while its pathway is on (greyed "managed by VP-V"
	// in upstream pages): toggles, never taste keys.
	inline std::set<std::string> ManagedKeys(const Table& table)
	{
		std::set<std::string> keys, taste;
		for (const Unit& u : table.units)
		{
			for (const char* k : u.taste) taste.insert(k);
			for (const Toggle& t : u.toggles) keys.insert(t.key);
		}
		for (const std::string& k : taste) keys.erase(k);
		return keys;
	}
}
