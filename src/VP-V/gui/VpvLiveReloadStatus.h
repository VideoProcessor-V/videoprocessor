// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <string>

// CB-D-3 (no silent fallbacks): a live reload of vpv.cfg that is rejected keeps the old settings in force. That is
// a downgrade the operator must see: a one-time notice per rejection episode (the first rejection after an accepted
// load, or after startup) and a status line until the next accepted load. Pure (no Windows, no clock): the GUI host
// feeds it at each rejection site and shows Line() through the Fallbacks line (Config status, Ctrl+I).
namespace Vpv
{
	namespace Gui
	{
		class LiveReloadStatus
		{
		public:
			// The id of the Fallbacks entry that carries Line().
			static constexpr const char* kId = "live configuration reload";

			void NoteRejected(const std::string& reason)
			{
				if (!engaged_ || startupIgnored_ || reason != reason_)
					noticePending_ = true;
				engaged_ = true;
				startupIgnored_ = false;
				reason_ = reason;
			}

			// S3: startup cleaned/ignored unknown or invalid keys while the rest of vpv.cfg
			// remains in use. Distinct from a live-reload refusal during playback.
			void NoteStartupIgnored(const std::string& detail)
			{
				if (!engaged_ || !startupIgnored_ || detail != reason_)
					noticePending_ = true;
				engaged_ = true;
				startupIgnored_ = true;
				reason_ = detail;
			}

			void NoteAccepted()
			{
				engaged_ = false;
				startupIgnored_ = false;
				noticePending_ = false;
				reason_.clear();
			}

			bool Engaged() const { return engaged_; }

			// "" when no rejection or startup-ignored notice is in force.
			std::string Line() const
			{
				if (!engaged_)
					return std::string();
				if (startupIgnored_)
				{
					return "vpv.cfg: ignored " +
						(reason_.empty() ? std::string("unknown or invalid entries") : reason_);
				}
				return "vpv.cfg live reload rejected: " + (reason_.empty() ? std::string("no reason given") : reason_) +
					"; the previous settings stay in force";
			}

			// The brief notice of this episode, once; false when none is due.
			bool TakeNotice(std::string* text)
			{
				if (!noticePending_)
					return false;
				noticePending_ = false;
				if (text)
				{
					if (startupIgnored_)
						*text = "vpv.cfg: ignored " + (reason_.empty() ? std::string("unknown or invalid entries") : reason_);
					else
						*text = "The changed vpv.cfg was not applied (" + reason_ + "); the previous settings stay in force";
				}
				return true;
			}

		private:
			bool engaged_ = false;
			bool startupIgnored_ = false;
			bool noticePending_ = false;
			std::string reason_;
		};
	}
}
