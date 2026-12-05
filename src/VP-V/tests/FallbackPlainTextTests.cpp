// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Every id in src/VP-V/core/FallbackCatalog.h has its own plain sentence.

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>

#include <set>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace FallbackPlainTextTest
{
	TEST_CLASS(FallbackPlainTextTests)
	{
	public:
		TEST_METHOD(EveryCatalogIdHasItsOwnSentence)
		{
			const std::vector<std::string> ids = FallbackCatalog::AllIds();
			Assert::IsTrue(ids.size() >= 102u, L"FallbackCatalog::AllIds must list all static and dynamic catalog ids");
			const std::string unknownPrefix = "A processing step was switched off";
			std::set<std::string> seen;
			for (const std::string& id : ids)
			{
				Assert::IsTrue(seen.insert(id).second, L"FallbackCatalog::AllIds must not contain duplicates");
				const std::string direct = FallbackPlainText::Sentence(id);
				Assert::IsFalse(direct.empty(), L"FallbackPlainText::Sentence must be non-empty for every catalog id");
				const std::string text = FallbackNoticeText(id, std::string());
				Assert::IsFalse(text.empty(), L"sentence is empty");
				Assert::IsTrue(text.compare(0, unknownPrefix.size(), unknownPrefix) != 0, L"id fell through to the default");
				Assert::IsTrue(text != id, L"sentence is the raw id");
				Assert::IsTrue(text.find(' ') != std::string::npos, L"sentence is not a sentence");
				if (id.find('_') != std::string::npos || id.find('.') != std::string::npos)
					Assert::IsTrue(text.find(id) == std::string::npos, L"technical id must not leak verbatim into plain text");
			}

			// Every product.* entry in ProductEntries also resolves to a plain sentence rather than leaking "product.*".
			size_t productCount = 0;
			const FallbackCatalog::ProductEntry* products = FallbackCatalog::ProductEntries(&productCount);
			Assert::IsTrue(products != nullptr && productCount >= 30u, L"ProductEntries must be non-empty");
			for (size_t i = 0; i < productCount; ++i)
			{
				const std::string pid = products[i].id;
				const std::string direct = FallbackPlainText::Sentence(pid);
				Assert::IsFalse(direct.empty(), L"product.* id must resolve to a plain sentence");
				const std::string text = FallbackNoticeText(pid, std::string());
				Assert::IsTrue(text.compare(0, unknownPrefix.size(), unknownPrefix) != 0, L"product.* fell through to default");
				Assert::IsTrue(text.find("product.") == std::string::npos, L"raw product.* prefix must not leak");
			}

			// Extra non-catalog host, module, and segment runtime ids kept mapped in FallbackPlainText.
			const char* extras[] = {
				"re-base warm-up", "timeline", "picture precision", "libplacebo errors",
				"motion.u7_scene", "refresh rate", "skeleton_scene_no_grid",
				"global shortcuts", "frame analysis", "entrance segment S1", "output segment S2", "output segment S3",
				"entrance once", "entrance once fill", "re-base precision", "ingress switches",
				"extended range one-pass carry", "temporal entrance", "presentation owner", "repeat reuse",
				"LED measurement", "gamma boost", "Dynamic Drive", "LED drive", "projector",
				"LED cut judge", "LED look-ahead cut judge", "projector framing",
				"nets: bypassed", "nets: degraded",
				"capture GPU unpack", "native RGB GPU unpack", "delay budget", "look-ahead",
				"queue analysis floor", "render-ahead", "calibration LUT BTB/WTW", "calibration LUT stage",
				"calibration LUT slope", "vector_engine_refined_field", "vector_engine_long_pair",
				"grain_level_temporal", "Dolby Vision metadata", "Dolby Vision source range",
				"Dolby Vision scene metadata", "Dolby Vision GPU unpack", "Dolby Vision trims",
				"DV tone mapping", "VP deband", "4K route", "display repeat"
			};
			for (const char* id : extras)
			{
				const std::string sid(id);
				const std::string sentence = FallbackPlainText::Sentence(sid);
				Assert::IsFalse(sentence.empty(), L"extra runtime id must stay mapped");
				const std::string notice = FallbackNoticeText(sid, std::string());
				Assert::IsTrue(notice.compare(0, unknownPrefix.size(), unknownPrefix) != 0,
					L"runtime id must not fall through to generic template");
				if (sid.find('_') != std::string::npos || sid.find('.') != std::string::npos)
					Assert::IsTrue(notice.find(sid) == std::string::npos, L"technical id must not leak verbatim");
			}
		}

		TEST_METHOD(PRepairM3CropBandsMissingIdsAreCatalogued)
		{
			// P-REPAIR M3 (C4): the crop success is a status-line suffix, not a fallback. The .crop product ids are fallbacks for
			// the one degraded case, a crop product read WITHOUT grain-split bands; their catalogue texts say so, they differ
			// from the parent entries, and they resolve to plain sentences.
			struct Want { const char* id; const char* parent; const char* text; };
			const Want wants[] = {
				{ "product.detail_pulse.crop", "product.detail_pulse", "detail pulse reads a crop product without grain-split bands for the active picture" },
				{ "product.debander.crop", "product.debander", "debander reads a crop product without grain-split bands for the active picture" },
			};
			const std::string unknownPrefix = "A processing step was switched off";
			for (const Want& w : wants)
			{
				const FallbackCatalog::ProductEntry* e = FallbackCatalog::FindProductEntry(w.id);
				Assert::IsTrue(e != nullptr, L"M3 crop id must be in ProductEntries");
				Assert::AreEqual(std::string(w.text), std::string(e->text), L"M3 crop catalog text must be exact");
				Assert::IsTrue(std::string(e->text).find("reads the shared crop products") == std::string::npos,
					L"the catalogue text is the missing-bands case, not the success wording");
				const FallbackCatalog::ProductEntry* parent = FallbackCatalog::FindProductEntry(w.parent);
				Assert::IsTrue(parent != nullptr, L"parent product id stays catalogued");
				Assert::IsTrue(std::string(parent->text) != std::string(e->text), L"crop line differs from the parent decline line");

				const std::string note = "P11 crop rect (0,16)-(256,112) block 8: no grain-split bands for the crop grid (no P10 crop blocks); "
					"default display facts for terms 3 zw / 4 z";
				const FallbackCatalog::Decision d = FallbackCatalog::ProductFallback(w.id, note);
				Assert::IsTrue(d.engaged, L"ProductFallback engages the crop id");
				Assert::AreEqual(std::string(w.id), std::string(d.id));
				Assert::AreEqual(std::string(w.text) + ": " + note, std::string(d.reason), L"reason = catalog text + ': ' + note");

				const std::string notice = FallbackNoticeText(w.id, std::string());
				Assert::IsTrue(notice.compare(0, unknownPrefix.size(), unknownPrefix) != 0, L"crop id must not fall through to the default sentence");
				Assert::IsTrue(notice.find(w.id) == std::string::npos, L"crop id must not leak verbatim");
			}
		}

		TEST_METHOD(ReasonIsAppendedInBrackets)
		{
			const std::string plain = FallbackNoticeText("deband", std::string());
			Assert::AreEqual(plain + " (shader failed)", FallbackNoticeText("deband", "shader failed"));
		}

		TEST_METHOD(FormatHeadingNoticeExtractsReasonAndHidesRawIds)
		{
			const std::string heading = FallbackStatus::Format({
				{ "skeleton_gpu_light_pending", "warming up (pass 1; wait)" },
				{ "grain_sep.repeat_gate_off", "repeat gate disabled" },
				{ "global shortcuts", "hotkey hook refused" },
				{ "projector framing", "" },
			});
			const std::string light = FallbackPlainText::FormatHeadingNotice("skeleton_gpu_light_pending", heading);
			Assert::IsTrue(light.find("skeleton_gpu_light_pending") == std::string::npos, L"raw snake_case id must not leak");
			Assert::IsTrue(light.find("(warming up (pass 1; wait))") != std::string::npos, L"nested parens and '; ' preserved");

			const std::string grain = FallbackPlainText::FormatHeadingNotice("grain_sep.repeat_gate_off", heading);
			Assert::IsTrue(grain.find("grain_sep.repeat_gate_off") == std::string::npos, L"raw dotted id must not leak");
			Assert::IsTrue(grain.find("(repeat gate disabled)") != std::string::npos, L"matching reason appended");

			const std::string shortcuts = FallbackPlainText::FormatHeadingNotice("global shortcuts", heading);
			Assert::AreEqual(std::string("Global keyboard shortcuts could not be registered (hotkey hook refused)"), shortcuts);

			const std::string framing = FallbackPlainText::FormatHeadingNotice("projector framing", heading);
			Assert::AreEqual(std::string("Projector command framing fell back to script mode after no response"), framing);

			// Negative control: unknown id in heading falls back to the generic template.
			const std::string unknown = FallbackPlainText::FormatHeadingNotice("__unknown_heading_id__", heading);
			Assert::AreEqual(std::string("A processing step was switched off: __unknown_heading_id__"), unknown);
		}

		TEST_METHOD(UnknownIdUsesTheDefaultSentence)
		{
			// Mandatory negative control: an unregistered sentinel id must fall through to the generic template.
			Assert::AreEqual(std::string(""), std::string(FallbackPlainText::Sentence("__unknown_sentinel_id__")));
			Assert::AreEqual(std::string("A processing step was switched off: __unknown_sentinel_id__"),
				FallbackNoticeText("__unknown_sentinel_id__", "x"));
			Assert::AreEqual(std::string("A processing step was switched off: nope"), FallbackNoticeText("nope", "x"));
		}
	};
}
