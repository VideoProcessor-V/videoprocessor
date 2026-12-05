// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// FP2 (OD:357/359/630, 115 SID 46): the five Source-ID Config keys applied to the monitor, and the host's notice site.
//   source_id_consensus (off | shadow | on), source_id_abr_notice, source_id_safety_rules, source_identity_abr_relatch,
//   source_resolution_single_axis - all default OFF (the notice defaults on but only shows while consensus is on); the Original
//   pathway forces every one off and the monitor keeps source identity Off there whatever was requested.
// ApplySourceIdKeys is IDEMPOTENT without any state of its own: every setter is called only when the monitor does not already hold
// that value (the monitor records what was last set), so an unchanged key set restarts no chain, resets no evidence and sets no
// dirty flag. The debug switch VP_SOURCE_ID_CONSENSUS (off | shadow | on) wins over the key (diagnostic): while it holds a valid
// value neither the mode nor the chain switch is applied from the key, and SourceIdEnvOverrideNote() names it. The other four keys
// still apply. Header-only, C++14.
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/identity/AbrNoticeRelay.h>

#include <cstdint>
#include <cstdlib>
#include <string>

namespace SourceIdentity
{
	struct SourceIdKeys
	{
		SourceResolutionMonitor::Monitor::SourceIdMode mode = SourceResolutionMonitor::Monitor::SourceIdMode::Off;
		bool notice = true;
		bool safetyRules = false;
		bool abrRelatch = false;
		bool singleAxis = false;
		bool originalPathway = false;
	};

	// "off" | "shadow" | "on" -> true and the mode; anything else false (the caller keeps its default and logs).
	inline bool ParseSourceIdMode(const std::string& text, SourceResolutionMonitor::Monitor::SourceIdMode& out)
	{
		using Mode = SourceResolutionMonitor::Monitor::SourceIdMode;
		if (text == "off") out = Mode::Off;
		else if (text == "shadow") out = Mode::Shadow;
		else if (text == "on") out = Mode::On;
		else return false;
		return true;
	}

	inline const char* SourceIdModeName(SourceResolutionMonitor::Monitor::SourceIdMode mode)
	{
		using Mode = SourceResolutionMonitor::Monitor::SourceIdMode;
		return mode == Mode::On ? "on" : (mode == Mode::Shadow ? "shadow" : "off");
	}

	// The debug switch's value when it holds a valid one (off | shadow | on).
	inline bool SourceIdEnvMode(SourceResolutionMonitor::Monitor::SourceIdMode& out)
	{
		char* value = nullptr;
		size_t length = 0;
		bool valid = false;
		if (_dupenv_s(&value, &length, "VP_SOURCE_ID_CONSENSUS") == 0 && value != nullptr)
			valid = ParseSourceIdMode(value, out);
		std::free(value);
		return valid;
	}

	// "" without the override; else "Source identity: <mode> (VP_SOURCE_ID_CONSENSUS override)".
	inline std::string SourceIdEnvOverrideNote()
	{
		SourceResolutionMonitor::Monitor::SourceIdMode mode = SourceResolutionMonitor::Monitor::SourceIdMode::Off;
		if (!SourceIdEnvMode(mode))
			return std::string();
		return std::string("Source identity: ") + SourceIdModeName(mode) + " (VP_SOURCE_ID_CONSENSUS override)";
	}

	// The Ctrl+I / Config status lines: Monitor::SourceIdStatusLine while source identity runs (shadow / on), then the debug
	// override's note when VP_SOURCE_ID_CONSENSUS holds the mode. Off without the override: nothing is added (no always-on line).
	template<class Lines>
	void AppendSourceIdStatus(const SourceResolutionMonitor::Monitor& monitor, Lines& lines)
	{
		if (monitor.SourceIdRunning())
			lines.push_back(monitor.SourceIdStatusLine());
		const std::string note = SourceIdEnvOverrideNote();
		if (!note.empty())
			lines.push_back(note);
	}

	// True when anything was applied (false = the monitor already held exactly this key set).
	inline bool ApplySourceIdKeys(SourceResolutionMonitor::Monitor& monitor, const SourceIdKeys& keys)
	{
		using Mode = SourceResolutionMonitor::Monitor::SourceIdMode;
		bool applied = false;
		if (monitor.OriginalPathway() != keys.originalPathway) { monitor.SetOriginalPathway(keys.originalPathway); applied = true; }
		Mode envMode = Mode::Off;
		if (!SourceIdEnvMode(envMode))
		{
			if (monitor.RequestedSourceIdMode() != keys.mode) { monitor.SetSourceIdMode(keys.mode); applied = true; }
			const bool chain = keys.mode != Mode::Off;
			if (monitor.ChainEnabled() != chain) { monitor.SetChainEnabled(chain); applied = true; }
		}
		if (monitor.SourceIdNoticeEnabled() != keys.notice) { monitor.SetSourceIdNotice(keys.notice); applied = true; }
		if (monitor.SourceIdSafetyRulesSet() != keys.safetyRules) { monitor.SetSourceIdSafetyRules(keys.safetyRules); applied = true; }
		if (monitor.SourceIdLatchAbrTriggerSet() != keys.abrRelatch) { monitor.SetSourceIdLatchAbrTrigger(keys.abrRelatch); applied = true; }
		if (monitor.SingleAxisRebase() != keys.singleAxis) { monitor.SetSingleAxisRebase(keys.singleAxis); applied = true; }
		return applied;
	}

	// The keys from the renderer settings (any struct with the five fields and pipelineOriginalPathway: the config module's
	// RendererSettingsExtension). An unparsable consensus value reads as off (the settings loader already logged it).
	template<class Settings>
	SourceIdKeys SourceIdKeysFrom(const Settings& s)
	{
		SourceIdKeys keys;
		ParseSourceIdMode(s.sourceIdConsensus, keys.mode);
		keys.notice = s.sourceIdAbrNotice;
		keys.safetyRules = s.sourceIdSafetyRules;
		keys.abrRelatch = s.sourceIdentityAbrRelatch;
		keys.singleAxis = s.sourceResolutionSingleAxis;
		keys.originalPathway = s.pipelineOriginalPathway;
		return keys;
	}

	// The host's per-renderer object (a member of Vpv::SourceAnalysisState): the relay and the notice serial the monitor hands out.
	class AbrNoticeSite
	{
	public:
		// Render thread, once per planned frame: true when `out` is a decision to SyncFallback. A discontinuity or a new stream key
		// since the last call is a new title.
		bool Poll(const SourceResolutionMonitor::Monitor& monitor, FallbackCatalog::Decision& out)
		{
			std::string text;
			const bool fired = monitor.TakeSourceIdNotice(seen_, text);
			const uint64_t epoch = monitor.DiscontinuityEpoch();
			const bool newTitle = epoch != epoch_;
			epoch_ = epoch;
			return relay_.Step(fired, text, monitor.SourceIdConsensus(), monitor.SourceIdNoticeEnabled(), newTitle, out);
		}
		// Poll, then hand a changed decision to `sync` (the host's SyncFallback): one statement at the call site.
		template<class Sync>
		void PollSync(const SourceResolutionMonitor::Monitor& monitor, Sync&& sync)
		{
			FallbackCatalog::Decision decision;
			if (Poll(monitor, decision))
				sync(decision);
		}
		// The Original pathway reset: release at once.
		bool Release(FallbackCatalog::Decision& out) { return relay_.Release(out); }
		template<class Sync>
		void ReleaseSync(Sync&& sync)
		{
			FallbackCatalog::Decision decision;
			if (Release(decision))
				sync(decision);
		}
		const AbrNoticeRelay& Relay() const { return relay_; }

	private:
		AbrNoticeRelay relay_;
		uint64_t seen_ = 0;
		uint64_t epoch_ = 0;
	};
}
