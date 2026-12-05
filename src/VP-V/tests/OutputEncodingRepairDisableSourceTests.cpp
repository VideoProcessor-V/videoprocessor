// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// SW-OUTPUT SCO-O-1, the run-time red half (compiles on the base e25669215, fails there at run time). The pinned
// contract is in OutputEncodingRepairDisableApiTests.cpp (excluded from the red phase: it needs the new API).
// Why each check fails on the base:
//   - FallbackCatalog::AllIds() has no "output.encoding_repair" (no catalog entry exists for the disabled repair);
//   - ReportRenderErrors (segments/CoreSegments.inl, a VP-V file) never hands a
//     FallbackCatalog::OutputEncodingRepairDisabled decision to SyncFallback and never notes a DisableLatch: it
//     engages an off-catalog ad-hoc id "output encoding repair" through EngageFallback instead (no stable catalog id,
//     no catalog wording, never released through the catalog);
//   - the insertion site (OutputSegments::OutputFinishSegment::Repair, S3 step 4) calls Needed() with 3 arguments, so
//     a disabled repair keeps being re-inserted every frame in an API < 377 build;
//   - output/dither/README.md does not state the API-388 dependency (it still says "never needed with Beta 377").
// No host harness can make libplacebo disable the repair on a CPU test (that needs a live renderer and a failing
// hook), so the host level is a source-structure check of ReportRenderErrors and of the insertion site (as
// CrossfadeMixFallbackSourceTests.cpp does for its host branches).

#include <VP-V/core/FallbackCatalog.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace OutputEncodingRepairDisableSourceTest
{
	namespace
	{
		const char* const kId = "output.encoding_repair";
		const char* const kBuilder = "FallbackCatalog::OutputEncodingRepairDisabled(";
		const char* const kReportSignature = "void VpvHostAccess::ImplState::ReportRenderErrors()";
		const char* const kRepairSignature = "bool OutputFinishSegment::Repair(";
		const char* const kNeededCall = "OutputEncodingRepair::Needed(";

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

		std::string Source(const char* relative)
		{
			return ReadText(RepositoryRoot() + "\\src\\VP-V\\" + relative);
		}

		// The text of the function whose definition starts with `signature`, up to the first closing brace at the
		// function's own indentation ("\n}" for a namespace-scope definition, "\n\t}" for one inside a namespace
		// block). "" when the signature is absent.
		std::string FunctionBody(const std::string& text, const char* signature, const char* closing)
		{
			const size_t start = text.find(signature);
			if (start == std::string::npos)
				return std::string();
			const size_t end = text.find(closing, start);
			return text.substr(start, end == std::string::npos ? std::string::npos : end - start);
		}

		// True when `region` hands a builder decision to SyncFallback: either the call wraps the builder or a local
		// Decision built by it is synced afterwards. A builder call that is never synced is no visible report.
		bool SyncsBuilder(const std::string& region)
		{
			const size_t call = region.find(kBuilder);
			if (call == std::string::npos)
				return false;
			const size_t wrapStart = region.rfind("SyncFallback(", call);
			const bool wrapped = wrapStart != std::string::npos && region.find(';', wrapStart) > call;
			return wrapped || region.find("SyncFallback(", call) != std::string::npos;
		}

		// The number of top-level arguments of the first call `name(` in `region` (0 when absent or empty).
		int ArgumentCount(const std::string& region, const char* name)
		{
			const size_t at = region.find(name);
			if (at == std::string::npos)
				return 0;
			int depth = 0;
			int commas = 0;
			bool any = false;
			for (size_t i = at + std::string(name).size(); i < region.size(); ++i)
			{
				const char c = region[i];
				if (c == '(' || c == '{' || c == '[')
					++depth;
				else if ((c == ')' || c == '}' || c == ']') && depth > 0)
					--depth;
				else if (c == ')')
					return any ? commas + 1 : 0;
				else if (c == ',' && depth == 0)
					++commas;
				if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
					any = true;
			}
			return 0;
		}
	}

	TEST_CLASS(OutputEncodingRepairDisableSourceTests)
	{
	public:
		// Fails on the base: no catalog id for the disabled repair.
		TEST_METHOD(CatalogListsTheEncodingRepairId)
		{
			const std::vector<std::string> ids = FallbackCatalog::AllIds();
			// Negative control (the reader works): a neighbouring output-hook entry is listed today.
			Assert::IsTrue(std::find(ids.begin(), ids.end(), std::string("occlusion mask")) != ids.end());
			Assert::IsTrue(std::find(ids.begin(), ids.end(), std::string(kId)) != ids.end(),
				L"FallbackCatalog::AllIds must list \"output.encoding_repair\" (SCO-O-1)");
		}

		// Fails on the base: ReportRenderErrors engages an off-catalog id and has no catalog decision / latch.
		TEST_METHOD(ReportRenderErrorsSyncsTheCatalogDecisionAndNotesTheLatch)
		{
			const std::string body = FunctionBody(Source("segments\\CoreSegments.inl"), kReportSignature, "\n}");
			// Negative controls: the function is found, and it is the one that reads libplacebo's errors today.
			Assert::IsFalse(body.empty(), L"ReportRenderErrors found in CoreSegments.inl");
			Assert::IsTrue(body.find("pl_renderer_get_errors(") != std::string::npos, L"the region is the errors report");
			Assert::IsTrue(body.find("OcclusionMaskDisabled(") != std::string::npos, L"a neighbouring catalog sync is seen");

			Assert::IsTrue(SyncsBuilder(body),
				L"ReportRenderErrors must sync FallbackCatalog::OutputEncodingRepairDisabled (SCO-O-1)");
			Assert::IsTrue(body.find(".Note(") != std::string::npos,
				L"ReportRenderErrors must note the OutputEncodingRepair::DisableLatch with this frame's errors");
		}

		// Fails on the base: the disabled repair is also engaged under an off-catalog id, so one downgrade would show
		// twice (and the ad-hoc entry has no catalog wording or release).
		TEST_METHOD(ReportRenderErrorsHasNoOffCatalogRepairEntry)
		{
			const std::string body = FunctionBody(Source("segments\\CoreSegments.inl"), kReportSignature, "\n}");
			Assert::IsFalse(body.empty(), L"ReportRenderErrors found in CoreSegments.inl");
			Assert::IsTrue(body.find("EngageFallback(\"output encoding repair\"") == std::string::npos,
				L"the disabled repair must be reported through the catalog entry only");
			// Negative control (the matcher sees the pattern when present).
			const std::string synthetic = "    EngageFallback(\"output encoding repair\",\n        \"x\");\n";
			Assert::IsTrue(synthetic.find("EngageFallback(\"output encoding repair\"") != std::string::npos);
		}

		// Fails on the base: the S3 insertion site calls Needed() without the latch (3 arguments).
		TEST_METHOD(InsertionSitePassesTheLatchToNeeded)
		{
			const std::string body = FunctionBody(Source("segments\\OutputSegments.cpp"), kRepairSignature, "\n\t}");
			Assert::IsFalse(body.empty(), L"OutputFinishSegment::Repair found in OutputSegments.cpp");
			Assert::IsTrue(body.find(kNeededCall) != std::string::npos, L"the insertion site asks Needed()");
			Assert::AreEqual(4, ArgumentCount(body, kNeededCall),
				L"Needed(hooks, errors, targetLut, latch): the insertion site must pass the DisableLatch");
			// Negative controls of the argument counter on synthetic calls.
			Assert::AreEqual(3, ArgumentCount("if (!OutputEncodingRepair::Needed(hooks, errors, f(a, b)))", kNeededCall));
			Assert::AreEqual(4, ArgumentCount("OutputEncodingRepair::Needed(h, &e,\n\t\tt ? x : y, &latch)", kNeededCall));
		}

		// Fails on the base: the module README does not state that the repair is compiled out at API 388.
		TEST_METHOD(DitherReadmeDocumentsTheApi388Dependency)
		{
			const std::string readme = Source("modules\\output\\dither\\README.md");
			Assert::IsFalse(readme.empty(), L"output/dither/README.md read");
			size_t line = readme.find("`OutputEncodingRepair.h`");
			Assert::IsTrue(line != std::string::npos, L"the README has the OutputEncodingRepair entry");
			bool mentions388 = false;
			for (size_t at = readme.find("OutputEncodingRepair"); at != std::string::npos;
				at = readme.find("OutputEncodingRepair", at + 1))
			{
				const size_t begin = readme.rfind('\n', at);
				const size_t end = readme.find('\n', at);
				const std::string text = readme.substr(begin == std::string::npos ? 0 : begin, end - begin);
				mentions388 = mentions388 || text.find("388") != std::string::npos;
			}
			Assert::IsTrue(mentions388, L"a README line on OutputEncodingRepair must state the API-388 dependency");
		}
	};
}
