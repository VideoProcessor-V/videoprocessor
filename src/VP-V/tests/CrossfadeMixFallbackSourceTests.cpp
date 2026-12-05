// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// P6-CROSSFADE (TR-7; S03 N4 = TR-16): the source-resolution crossfade had two silent downgrades,
// reported only through DebugLog (segments/EntranceHostMembers.inl):
//   1. VP's signal-domain CrossfadeMix failed -> libplacebo's frame mixer runs (it clips BTB while the
//      fade runs: owner rule BTB/WTW preserved);
//   2. the frame mixer failed as well -> the change is shown at once.
// The fix routes both through the catalog id "crossfade mix" (FallbackCatalog::CrossfadeMix).
// These tests compile against c9a7edae8 (no new API) and fail there at run time:
//   - FallbackPlainText has no sentence for "crossfade mix";
//   - neither fallback branch of the host hands its facts to FallbackCatalog::CrossfadeMix.
// No host harness can force a CrossfadeMix failure on a CPU test (the mixer needs a GPU and a live
// renderer), so the host level is a source-structure check of both branches (spec: Red contract).

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace CrossfadeMixFallbackSourceTest
{
	namespace
	{
		const char* const kId = "crossfade mix";
		const char* const kBuilder = "FallbackCatalog::CrossfadeMix(";
		const std::string kGenericNotice = "A processing step was switched off";

		std::string ReadText(const std::string& path)
		{
			std::ifstream in(path, std::ios::binary);
			return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		}

		std::string RepositoryRoot()
		{
			std::string root = __FILE__;
			std::replace(root.begin(), root.end(), '/', '\\');
			root.resize(root.rfind("\\src\\VP-V\\tests\\"));
			return root;
		}

		std::string HostMembers()
		{
			return ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntranceHostMembers.inl");
		}

		// The text of the function whose definition starts with `signature`, up to the first
		// column-0 closing brace after it ("" when the signature is absent).
		std::string FunctionBody(const std::string& text, const char* signature)
		{
			const size_t start = text.find(signature);
			if (start == std::string::npos)
				return std::string();
			const size_t end = text.find("\n}", start);
			return text.substr(start, end == std::string::npos ? std::string::npos : end - start);
		}

		// True when `region` hands a FallbackCatalog::CrossfadeMix decision to a sync
		// (SyncFallback / FallbackCatalog::Sync), at or after `from`. A builder call that is never
		// synced is no visible report, so both are required; the sync may wrap the call or follow a
		// local Decision.
		bool SyncsBuilderAfter(const std::string& region, size_t from)
		{
			if (from == std::string::npos)
				return false;
			const size_t call = region.find(kBuilder, from);
			if (call == std::string::npos)
				return false;
			const size_t lookBack = call >= 120 ? call - 120 : 0;
			return region.find("Sync", (std::max)(lookBack, from)) != std::string::npos;
		}

		// Branch 1 (VP's mixer failed): inside RenderCrossfadeMix, where the failure is logged today.
		bool VpMixBranchReports(const std::string& host)
		{
			const std::string body = FunctionBody(host, "bool VpvHostAccess::ImplFn::RenderCrossfadeMix(");
			return !body.empty() && SyncsBuilderAfter(body, 0);
		}

		// Branch 2 (the frame mixer failed as well): in DrawFrame, after pl_render_image_mix returned
		// false (its success path returns true straight away).
		bool FrameMixerBranchReports(const std::string& host)
		{
			const std::string body = FunctionBody(host, "bool VpvHostAccess::DrawFrame(");
			if (body.empty())
				return false;
			return SyncsBuilderAfter(body, body.find("pl_render_image_mix(s.renderer, &mix"));
		}
	}

	TEST_CLASS(CrossfadeMixFallbackSourceTests)
	{
	public:
		// The id has its own plain sentence (FallbackPlainText table, as "extended range one-pass carry").
		TEST_METHOD(CrossfadeMixFallbackHasAPlainSentence)
		{
			const std::string sentence = FallbackPlainText::Sentence(kId);
			Assert::IsFalse(sentence.empty(), L"FallbackPlainText must define a sentence for \"crossfade mix\"");
			const std::string notice = FallbackPlainText::FallbackNoticeText(kId, std::string());
			Assert::IsTrue(notice.compare(0, kGenericNotice.size(), kGenericNotice) != 0,
				L"\"crossfade mix\" must not fall through to the generic notice");
			Assert::IsTrue(notice.find(' ') != std::string::npos, L"the notice is a sentence");
		}

		// Negative control: the lookup is exact, so the assertion above can fail. A near-miss id has
		// no sentence and falls through to the generic notice.
		TEST_METHOD(CrossfadeMixPlainSentenceNegativeControl)
		{
			Assert::IsTrue(std::string(FallbackPlainText::Sentence("crossfade mix (not an id)")).empty(),
				L"an unknown id has no sentence");
			const std::string generic = FallbackPlainText::FallbackNoticeText("crossfade mix (not an id)", std::string());
			Assert::IsTrue(generic.compare(0, kGenericNotice.size(), kGenericNotice) == 0, L"unknown ids get the generic notice");
		}

		// Both fallback branches of the host hand their facts to the builder through a sync.
		TEST_METHOD(CrossfadeMixBothFallbackBranchesCallTheBuilder)
		{
			const std::string host = HostMembers();
			Assert::IsFalse(host.empty(), L"EntranceHostMembers.inl source");
			Assert::IsTrue(VpMixBranchReports(host),
				L"RenderCrossfadeMix (VP's signal-domain mix failed: libplacebo's frame mixer clips BTB) must sync FallbackCatalog::CrossfadeMix");
			Assert::IsTrue(FrameMixerBranchReports(host),
				L"DrawFrame after pl_render_image_mix failed (change shown at once) must sync FallbackCatalog::CrossfadeMix");
		}

		// Negative controls for the structure check: (a) the regions it inspects exist in today's
		// source and hold the two log-only downgrades it is about (so a pass is not a vacuous scan of
		// the wrong text); (b) it is branch-specific: a builder call in one branch does not satisfy
		// the other, and an unsynced call does not count.
		TEST_METHOD(CrossfadeMixBranchCheckNegativeControls)
		{
			const std::string host = HostMembers();
			const std::string mixBody = FunctionBody(host, "bool VpvHostAccess::ImplFn::RenderCrossfadeMix(");
			const std::string drawBody = FunctionBody(host, "bool VpvHostAccess::DrawFrame(");
			Assert::IsTrue(mixBody.find("VP's signal-domain mix failed") != std::string::npos &&
				mixBody.find("clips BTB while the fade runs") != std::string::npos,
				L"(a) RenderCrossfadeMix holds the 'libplacebo's frame mixer instead (it clips BTB)' log line");
			const size_t mixCall = drawBody.find("pl_render_image_mix(s.renderer, &mix");
			Assert::IsTrue(mixCall != std::string::npos, L"(a) DrawFrame holds the frame-mixer fallback");
			Assert::IsTrue(drawBody.find("the change is shown at once", mixCall) != std::string::npos,
				L"(a) the 'shown at once' log line follows the frame mixer call in DrawFrame");

			const std::string head = "bool VpvHostAccess::ImplFn::RenderCrossfadeMix(\n{\n";
			const std::string draw = "bool VpvHostAccess::DrawFrame(\n{\n";
			const std::string sync = "\tself.SyncFallback(FallbackCatalog::CrossfadeMix(true, false, 1));\n";
			const std::string mixer = "\tif (pl_render_image_mix(s.renderer, &mix, &d, &f))\n\t\treturn true;\n";
			const std::string onlyVp = head + sync + "}\n" + draw + mixer + "}\n";
			Assert::IsTrue(VpMixBranchReports(onlyVp), L"(b) the call in RenderCrossfadeMix is found");
			Assert::IsFalse(FrameMixerBranchReports(onlyVp), L"(b) ... and does not cover the frame-mixer branch");
			const std::string beforeMixer = head + "}\n" + draw + sync + mixer + "}\n";
			Assert::IsFalse(FrameMixerBranchReports(beforeMixer), L"(b) a call before pl_render_image_mix is not its failure branch");
			Assert::IsFalse(VpMixBranchReports(beforeMixer), L"(b) a DrawFrame call does not cover RenderCrossfadeMix");
			const std::string unsynced = head + "\tconst auto d = FallbackCatalog::CrossfadeMix(true, false, 1);\n}\n" + draw + "}\n";
			Assert::IsFalse(VpMixBranchReports(unsynced), L"(b) a builder call that is never synced is no report");
		}
	};
}
