// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// SW-FALLBACK item 6 (CB-D-3; D:\codex\vp-handover\p3-audit\swc-fallback-spec.md CONTRACT): a rejected live reload of
// vpv.cfg kept the old settings with only a log line. The decision lives in the new header (the gui .cpp is not in the
// test project), tested through the header only:
//   class Vpv::Gui::LiveReloadStatus { void NoteRejected(const std::string& reason); void NoteAccepted();
//     bool Engaged() const; std::string Line() const; bool TakeNotice(std::string* text); }
// one notice per rejection episode; the status line stays until the next accepted load.
// RED on e25669215 by compile: src/VP-V/gui/VpvLiveReloadStatus.h does not exist.
// The wiring in VpvGuiHost.cpp is checked by FallbackVisibilitySourceTests::EveryLiveReloadRejectionReachesTheStatus.

#include <VP-V/gui/VpvLiveReloadStatus.h>

#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvLiveReloadStatusTest
{
	TEST_CLASS(VpvLiveReloadStatusTests)
	{
	public:
		TEST_METHOD(ARejectedReloadIsShownOnceAndListedUntilTheNextAcceptedLoad)
		{
			Vpv::Gui::LiveReloadStatus status;
			std::string notice;
			Assert::IsFalse(status.Engaged(), L"nothing rejected yet");
			Assert::IsTrue(status.Line().empty(), L"no line before a rejection");
			Assert::IsFalse(status.TakeNotice(&notice), L"no notice before a rejection");

			const std::string parse = "parse warning: unknown value 'fast' for scaling.rebase";
			status.NoteRejected(parse);
			Assert::IsTrue(status.Engaged(), L"a rejection is in force");
			Assert::IsTrue(status.Line().find(parse) != std::string::npos, L"the status line names the reason");
			Assert::IsTrue(status.TakeNotice(&notice), L"the rejection is announced");
			Assert::IsFalse(notice.empty(), L"the notice has text");
			notice.clear();
			Assert::IsFalse(status.TakeNotice(&notice), L"announced once");
			Assert::IsTrue(status.Engaged(), L"taking the notice does not clear the line");
			Assert::IsTrue(status.Line().find(parse) != std::string::npos, L"the line stays");

			// F49: repeating the exact same rejection reason stays quiet (no repeat notice).
			status.NoteRejected(parse);
			Assert::IsTrue(status.Engaged());
			Assert::IsTrue(status.Line().find(parse) != std::string::npos);
			Assert::IsFalse(status.TakeNotice(&notice), L"repeating the exact same reason must stay quiet");

			// F49: a different rejection reason while already engaged MUST raise a new notice.
			const std::string validation = "sidecar validation: video.motion_ahead_frames out of range";
			status.NoteRejected(validation);
			Assert::IsTrue(status.Engaged());
			Assert::IsTrue(status.Line().find(validation) != std::string::npos, L"the status line updates to the new reason");
			Assert::IsTrue(status.TakeNotice(&notice), L"F49: a changed rejection reason must raise a new notice");
			Assert::IsTrue(notice.find(validation) != std::string::npos, L"the new notice must name the new reason");
			Assert::IsFalse(status.TakeNotice(&notice), L"repeating the notice pull stays quiet");

			// An accepted load ends the episode.
			status.NoteAccepted();
			Assert::IsFalse(status.Engaged(), L"cleared by an accepted load");
			Assert::IsTrue(status.Line().empty(), L"no line after an accepted load");
			Assert::IsFalse(status.TakeNotice(&notice), L"no notice after an accepted load");

			// A new rejection after it is a new episode with its own notice.
			const std::string staging = "staging: renderer refused the delta";
			status.NoteRejected(staging);
			Assert::IsTrue(status.Engaged());
			Assert::IsTrue(status.Line().find(staging) != std::string::npos, L"the new reason is named");
			Assert::IsTrue(status.TakeNotice(&notice), L"a new episode is announced");
			Assert::IsFalse(notice.empty());
		}

		// F49: re-notifies when failure reason changes while already engaged, stays quiet on repeat.
		TEST_METHOD(P2a_NoteRejectedRaisesNewNoticeWhenReasonChanges)
		{
			// Same-input negative control: pre-F49 rule (`if (!engaged_) noticePending_ = true;`)
			// suppresses the notice when the rejection reason changes during an active episode.
			{
				bool negEngaged = false;
				bool negPending = false;
				auto negNote = [&](const std::string&) {
					if (!negEngaged)
						negPending = true;
					negEngaged = true;
				};
				auto negTake = [&]() {
					const bool due = negPending;
					negPending = false;
					return due;
				};
				negNote("duplicate key foo");
				Assert::IsTrue(negTake());
				negNote("invalid value bar");
				Assert::IsFalse(negTake(), L"negative control: pre-F49 logic drops the changed-reason notice");
			}

			Vpv::Gui::LiveReloadStatus s;
			std::string text;
			s.NoteRejected("duplicate key foo");
			Assert::IsTrue(s.Engaged());
			Assert::IsTrue(s.TakeNotice(&text));
			Assert::IsTrue(text.find("duplicate key foo") != std::string::npos);

			// Identical reason repeated: MUST stay quiet.
			s.NoteRejected("duplicate key foo");
			Assert::IsFalse(s.TakeNotice(&text), L"identical repeated reason must stay quiet");

			// Changed reason while already engaged: MUST raise a new notice.
			s.NoteRejected("invalid value bar");
			Assert::IsTrue(s.Engaged());
			Assert::IsTrue(s.TakeNotice(&text), L"changed reason while engaged must re-notify");
			Assert::IsTrue(text.find("invalid value bar") != std::string::npos);
			Assert::IsTrue(s.Line().find("invalid value bar") != std::string::npos);
			Assert::IsTrue(s.Line().find("duplicate key foo") == std::string::npos);

			// Identical new reason repeated: stays quiet again.
			s.NoteRejected("invalid value bar");
			Assert::IsFalse(s.TakeNotice(&text));

			// Accepted load clears everything.
			s.NoteAccepted();
			Assert::IsFalse(s.Engaged());
			Assert::IsTrue(s.Line().empty());
			Assert::IsFalse(s.TakeNotice(&text));
		}

		// Negative control: accepted loads alone never show anything.
		TEST_METHOD(AcceptedLoadsAloneShowNothing)
		{
			Vpv::Gui::LiveReloadStatus status;
			std::string notice;
			for (int i = 0; i < 3; ++i)
			{
				status.NoteAccepted();
				Assert::IsFalse(status.Engaged());
				Assert::IsTrue(status.Line().empty());
				Assert::IsFalse(status.TakeNotice(&notice));
			}
		}
	};
}
