// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Source-ID consensus, part 4: the one-time "stream quality dropped" notice (input.source_analysis (identity/)).
//
// When the streaming player switches to a lower-quality rendition mid-title, the picture gets worse
// for reasons nothing in VP can repair. Restarting playback on the player usually brings full
// quality back, so the user is told ONCE per title. The notice is deliberately conservative:
//   - it fires only for a Drop event of enough confidence (AbrStepDetector);
//   - only AFTER the consensus has latched the lower state (the quality tier and/or an axis ratio
//     went down in the consensus Result, i.e. the drop persisted through the dwell): a flicker
//     never latches, so it never fires;
//   - at most once per title key (the call site passes the Indicator's FULL/era counter).
// The call site keeps the last Drop event and calls Consider() with each new consensus Result until
// it fires or a new title starts.
// The text never claims a cause it did not measure; resolutions are named only when the call site
// knows them (NoticeContext), otherwise the wording carries no numbers.
// Header-only, standard library only, C++14, no clock.
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/input/source_analysis/identity/AbrStepDetector.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdConsensus.h>

#include <cstdint>
#include <string>

namespace SourceIdentity
{
	// Stable id of the notice (the GUI's one-time notice keys on it).
	inline const char* AbrNoticeId() { return "abr_quality_drop"; }

	struct NoticeContext
	{
		int fromHeight = 0;   // 0 = unknown; the call site fills them only when it measured them
		int toHeight = 0;
	};

	inline std::string AbrNoticeText(const NoticeContext& c, bool recovery);
	inline std::string AbrNoticeText(const NoticeContext& c)
	{
		return AbrNoticeText(c, false);
	}

	// FP2 D1a: `recovery` = the player switched to a HIGHER-quality stream (shown at each change, owner 12-05).
	inline std::string AbrNoticeText(const NoticeContext& c, bool recovery)
	{
		std::string t = recovery ? "Stream quality recovered: the player switched to a higher-quality stream"
			: "Stream quality dropped: the player switched to a lower-quality stream";
		if (c.fromHeight > 0 && c.toHeight > 0)
			t += " (about " + std::to_string(c.fromHeight) + "p to " + std::to_string(c.toHeight) + "p)";
		t += recovery ? "." : ". Restarting playback on the player usually brings full quality back.";
		return t;
	}

	class NoticePolicy
	{
	public:
		struct Settings
		{
			bool enabled = true;          // source_id_abr_notice
			double minConfidence = 0.5;   // of the Drop event
			int minTierDrop = 1;          // quality tiers the consensus must have dropped by
			double minRatioDrop = 0.1;    // delivered-ratio drop the consensus must have latched
			int64_t maxLatchDelayUs = 15000000; // the latch must follow the Drop event within this (source time)
		};

		NoticePolicy() {}
		explicit NoticePolicy(const Settings& s) : s_(s) {}

		// A new title (the call site passes the Indicator's FULL/era counter). A new key re-arms.
		void NewTitle(uint64_t titleKey)
		{
			if (!haveTitle_ || titleKey != titleKey_)
			{
				fired_ = false;
				haveSeq_ = false;
			}
			haveTitle_ = true;
			titleKey_ = titleKey;
		}

		bool Fired() const {
			return fired_;
		} void SetEnabled(bool on) {
			s_.enabled = on;
		}

		bool Consider(const AbrEvent& event, const Result& after, std::string& text, const NoticeContext& context = NoticeContext())
		{
			// FP2 D1a: one notice per qualifying event (drop or recovery), not once per title.
			if (!s_.enabled || (haveSeq_ && event.seq == lastSeq_))
				return false;
			if (event.confidence < s_.minConfidence)
				return false;
			const bool recovery = event.direction == AbrDirection::Rise;
			// A stale remembered event must not be paired with a later, unrelated latch.
			if (after.timeUs < event.timeUs || after.timeUs - event.timeUs > s_.maxLatchDelayUs)
				return false;
			const int sign = recovery ? -1 : 1;   // a Drop needs the consensus LOWER, a Rise needs it HIGHER
			bool latched = false;
			if (after.Changed(Field::Quality) && after.before.qualityTier >= 0 &&
				sign * (after.before.qualityTier - after.value.qualityTier) >= s_.minTierDrop)
				latched = true;
			if (after.Changed(Field::AxisH) && sign * (after.before.ratioH - after.value.ratioH) >= s_.minRatioDrop)
				latched = true;
			if (after.Changed(Field::AxisV) && sign * (after.before.ratioV - after.value.ratioV) >= s_.minRatioDrop)
				latched = true;
			if (!latched)
				return false;
			fired_ = true;
			haveSeq_ = true;
			lastSeq_ = event.seq;
			text = AbrNoticeText(context, recovery);
			return true;
		}

	private:
		Settings s_;
		bool haveTitle_ = false;
		uint64_t titleKey_ = 0;
		bool fired_ = false;     // a notice fired this title (kFlagNoticeFired)
		bool haveSeq_ = false;
		uint64_t lastSeq_ = 0;   // the last event that fired: the same event never fires twice
	};

	// The registry entry for a fired notice (engaged) or none (released).
	inline FallbackCatalog::Decision NoticeDecision(bool fired, const std::string& text)
	{
		if (!fired)
			return FallbackCatalog::Released(AbrNoticeId());
		return FallbackCatalog::Engaged(AbrNoticeId(), text);
	}
}
