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

			// Extra non-catalog runtime ids kept mapped in FallbackPlainText, plus explicit spot checks for catalog ids.
			const char* extras[] = { "re-base warm-up", "timeline", "picture precision", "libplacebo errors",
				"motion.u7_scene", "refresh rate", "skeleton_scene_no_grid" };
			for (const char* id : extras)
			{
				Assert::IsFalse(std::string(FallbackPlainText::Sentence(id)).empty(), L"extra runtime id must stay mapped");
			}
		}

		TEST_METHOD(ReasonIsAppendedInBrackets)
		{
			const std::string plain = FallbackNoticeText("deband", std::string());
			Assert::AreEqual(plain + " (shader failed)", FallbackNoticeText("deband", "shader failed"));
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
