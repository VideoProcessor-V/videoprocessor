// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// P6-CROSSFADE (TR-7): the catalog decision for the source-resolution crossfade's downgrades
// (spec p3-audit\p6-crossfade-spec.md, pinned API):
//   FallbackCatalog::CrossfadeMix(bool vpMixFailed, bool frameMixerFailed, unsigned long long failures)
//   id "crossfade mix"; engaged when VP's signal-domain mix failed (libplacebo's frame mixer clips
//   below-black/above-white while the fade runs, + " (N failures)"); with the frame mixer failed as
//   well: "source-resolution change shown at once (no crossfade)"; released on the next frame VP's
//   mixer mixed, and when no crossfade runs.
// This file needs the new builder: on c9a7edae8 it does not compile (FallbackCatalog::CrossfadeMix
// is not declared). The red phase excludes it; CrossfadeMixFallbackSourceTests.cpp holds the
// run-time red checks that compile on c9a7.

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>

#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace FallbackCatalog;

namespace CrossfadeMixFallbackApiTest
{
	namespace
	{
		const char* const kId = "crossfade mix";

		bool Has(const Decision& d, const char* text) { return d.reason.find(text) != std::string::npos; }

		// One frame of the host's crossfade, as the two fallback sites see it (EntranceHostMembers.inl):
		// RenderCrossfadeMix's result, then (only after a VP mix failure) pl_render_image_mix's.
		struct FadeFrame
		{
			bool vpMixed;
			bool frameMixerRendered;
		};

		// The host's sync per frame: the decision built from the facts of this frame.
		bool SyncFrame(FallbackStatus::Registry& registry, const FadeFrame& f, unsigned long long failures)
		{
			return Sync(registry, CrossfadeMix(!f.vpMixed, !f.vpMixed && !f.frameMixerRendered, failures));
		}
	}

	TEST_CLASS(CrossfadeMixFallbackApiTests)
	{
	public:
		// Nothing failed: released, stable id.
		TEST_METHOD(CrossfadeMixReleasedWhenVpMixes)
		{
			const Decision d = CrossfadeMix(false, false, 0);
			Assert::AreEqual(std::string(kId), d.id);
			Assert::IsFalse(d.engaged);
			// Negative control (a normal crossfade never engages): earlier failures counted by the
			// mixer do not keep the entry engaged once VP's mixer mixes again.
			const Decision later = CrossfadeMix(false, false, 7);
			Assert::AreEqual(std::string(kId), later.id);
			Assert::IsFalse(later.engaged, L"a frame VP's mixer mixed releases the entry whatever the failure count");
		}

		// VP's mix failed, the frame mixer ran: engaged, names the clipping and the failure count.
		TEST_METHOD(CrossfadeMixEngagedWhenTheFrameMixerRuns)
		{
			const Decision d = CrossfadeMix(true, false, 3);
			Assert::AreEqual(std::string(kId), d.id);
			Assert::IsTrue(d.engaged);
			const std::wstring reason(d.reason.begin(), d.reason.end());
			Assert::IsTrue(Has(d, "libplacebo frame mixer"), (L"names what runs instead: " + reason).c_str());
			Assert::IsTrue(Has(d, "clipped"), L"names the below-black/above-white clipping");
			Assert::IsTrue(Has(d, "below-black") && Has(d, "above-white"), L"names both ends clipped");
			Assert::IsTrue(Has(d, "3 failures"), L"carries the failure count");
			Assert::IsFalse(Has(d, "shown at once"), L"the frame mixer ran: the fade is shown, not skipped");
		}

		// Both mixers failed: engaged with the "shown at once" reason.
		TEST_METHOD(CrossfadeMixEngagedShownAtOnceWhenBothMixersFail)
		{
			for (unsigned long long n : { 1ull, 4ull })
			{
				const Decision d = CrossfadeMix(true, true, n);
				Assert::AreEqual(std::string(kId), d.id);
				Assert::IsTrue(d.engaged);
				Assert::IsTrue(Has(d, "source-resolution change shown at once"), L"the change is shown at once");
				Assert::IsTrue(Has(d, "no crossfade"), L"says there is no crossfade");
			}
			// The two engaged reasons differ, so the heading changes when the second downgrade adds on.
			Assert::IsTrue(CrossfadeMix(true, true, 3).reason != CrossfadeMix(true, false, 3).reason);
		}

		// The catalog lists the id and FallbackPlainText has its sentence (the notice keys on it).
		TEST_METHOD(CrossfadeMixIdIsListedWithItsSentence)
		{
			const std::string sentence = FallbackPlainText::Sentence(kId);
			Assert::IsFalse(sentence.empty(), L"plain sentence for \"crossfade mix\"");
			const Decision on = CrossfadeMix(true, false, 2);
			const std::string notice = FallbackPlainText::FallbackNoticeText(on.id, on.reason);
			Assert::IsTrue(notice.find(sentence) == 0, L"the notice opens with the id's own sentence");
		}

		// Host level (sequence of frames through the registry): a forced VP-mix failure engages the
		// entry once; the following good mix releases it; the frame mixer failing as well changes the
		// reason; the end of the crossfade (no fade running: the host releases) leaves nothing engaged.
		TEST_METHOD(CrossfadeMixHostSequenceEngagesOnFailureAndReleasesOnAGoodMix)
		{
			FallbackStatus::Registry registry;
			unsigned long long failures = 0;
			Assert::IsFalse(SyncFrame(registry, FadeFrame{ true, false }, failures), L"a good mix changes nothing");
			Assert::IsFalse(registry.Engaged(kId));

			++failures;   // forced: VP's mixer failed, libplacebo's frame mixer rendered
			Assert::IsTrue(SyncFrame(registry, FadeFrame{ false, true }, failures), L"the failure engages the entry");
			Assert::IsTrue(registry.Engaged(kId));
			Assert::IsTrue(registry.Heading().find(kId) != std::string::npos, L"the Ctrl+I heading names the entry");
			Assert::IsFalse(SyncFrame(registry, FadeFrame{ false, true }, failures), L"the same facts again: no new notice");

			Assert::IsTrue(SyncFrame(registry, FadeFrame{ true, false }, failures), L"the next good VP mix releases it");
			Assert::IsFalse(registry.Engaged(kId));
			Assert::AreEqual(std::string("Fallbacks engaged: none"), registry.Heading());

			++failures;   // forced: both mixers failed
			Assert::IsTrue(SyncFrame(registry, FadeFrame{ false, false }, failures));
			Assert::IsTrue(registry.Engaged(kId));
			Assert::IsTrue(registry.Heading().find("shown at once") != std::string::npos, L"the heading says the change was shown at once");

			// No crossfade running: the host syncs the released decision.
			Assert::IsTrue(Sync(registry, CrossfadeMix(false, false, failures)));
			Assert::IsFalse(registry.Engaged(kId));
		}

		// Negative control (host level): a normal crossfade (every frame mixed by VP) never engages
		// the entry, from its first frame to its last and after it.
		TEST_METHOD(CrossfadeMixNormalCrossfadeNeverEngages)
		{
			FallbackStatus::Registry registry;
			for (int frame = 0; frame < 48; ++frame)
			{
				Assert::IsFalse(SyncFrame(registry, FadeFrame{ true, false }, 0), L"no change on a good mix");
				Assert::IsFalse(registry.Engaged(kId));
			}
			Assert::IsFalse(Sync(registry, CrossfadeMix(false, false, 0)), L"no fade running: nothing to release");
			Assert::AreEqual(std::string("Fallbacks engaged: none"), registry.Heading());
		}
	};
}
