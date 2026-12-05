// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// FP2 (OD:357, 115 SID 46): the host-side relay of the one-time "stream quality dropped" notice (identity/AbrNoticePolicy.h).
// The monitor fires the notice (Monitor::TakeSourceIdNotice, only in consensus On); this relay turns it into ONE "Fallbacks
// engaged" decision (id "abr_quality_drop", whose plain sentence also makes the one brief GUI notice, FallbackStatus::Notices)
// (D1: at EACH change, every dip and every recovery, with a "(change N)" reason so the reason differs each time) and releases it again at the next title (a resync FULL / discontinuity), when consensus is not On, when the notice key is off,
// or on the Original pathway (consensusOn is false there). Pure header, standard library + FallbackCatalog only: no Windows, no clock.
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/input/source_analysis/identity/AbrNoticePolicy.h>

#include <string>

namespace SourceIdentity
{
	class AbrNoticeRelay
	{
	public:
		// One render-thread step. `fired` / `text`: the monitor's notice for this step. Returns true only when the decision changed
		// (the caller then SyncFallback(out)); `out` is untouched otherwise.
		bool Step(bool fired, const std::string& text, bool consensusOn, bool noticeOn, bool newTitle, FallbackCatalog::Decision& out)
		{
			const bool active = consensusOn && noticeOn;
			bool changed = false;
			if (engaged_ && (!active || newTitle))
			{
				engaged_ = false;
				out = FallbackCatalog::Released(AbrNoticeId());
				changed = true;
			}
			if (!active || newTitle)
				changes_ = 0;
			if (fired && active)
			{
				// FP2 D1b: every fired notice (drop or recovery) is a new reason, so the GUI can announce each change.
				engaged_ = true;
				out = FallbackCatalog::Engaged(AbrNoticeId(), text + " (change " + std::to_string(++changes_) + ")");
				changed = true;
			}
			return changed;
		}
		// The Original pathway reset / a settings change that removes the feature: release at once. True when it was engaged.
		bool Release(FallbackCatalog::Decision& out)
		{
			if (!engaged_)
				return false;
			engaged_ = false;
			changes_ = 0;
			out = FallbackCatalog::Released(AbrNoticeId());
			return true;
		}
		bool Engaged() const { return engaged_; }

	private:
		bool engaged_ = false;
		unsigned changes_ = 0;   // notices fired in the current title
	};
}
