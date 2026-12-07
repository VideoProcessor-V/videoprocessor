// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Plan 58 T1 (B5): the diagnostic override line reaches the Fallbacks status through the hub.
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/modules/control/diagnostics/DiagnosticOverridesModule.h>

#include <algorithm>

#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace DiagnosticOverridesModuleTest
{
	TEST_CLASS(DiagnosticOverridesModuleTests)
	{
	public:
		TEST_METHOD(FallbacksStatusCarriesTheOverrideRowOnly)
		{
			namespace RE = RendererExtension;
			Vpv::Diagnostics::DiagnosticOverridesModule shown([] { return std::vector<std::string>{ "VP_DISABLE_AVX2", "VP_TEST_ADAPTER" }; });
			Vpv::Diagnostics::DiagnosticOverridesModule none([] { return std::vector<std::string>(); });
			Assert::AreEqual("diagnostic_overrides", shown.Name(), L"module identity");

			RE::Context ctx;
			std::vector<std::string> lines{ "existing fallback row" };
			shown.OnStatus(ctx, RE::StatusKind::Fallbacks, lines, nullptr, nullptr);
			Assert::AreEqual<size_t>(2, lines.size(), L"appends override row without clobbering existing fallbacks");
			Assert::AreEqual(std::string("existing fallback row"), lines[0]);
			Assert::AreEqual(std::string("diagnostic override: active: VP_DISABLE_AVX2, VP_TEST_ADAPTER"), lines[1]);

			// Negative controls: non-Fallbacks kinds and empty provider never mutate existing lines.
			std::vector<std::string> nonFallback{ "sentinel line" };
			shown.OnStatus(ctx, RE::StatusKind::Lines, nonFallback, nullptr, nullptr);
			shown.OnStatus(ctx, RE::StatusKind::WorkerFault, nonFallback, "x", "y");
			none.OnStatus(ctx, RE::StatusKind::Fallbacks, nonFallback, nullptr, nullptr);
			Assert::AreEqual<size_t>(1, nonFallback.size(), L"negative control: non-Fallbacks kinds and empty provider do not append");
			Assert::AreEqual(std::string("sentinel line"), nonFallback[0], L"negative control: existing lines untouched");

			// Inside this test host the default provider shows nothing (harness suppression).
			std::vector<std::string> hostLines;
			Vpv::Diagnostics::DiagnosticOverridesModule real;
			real.OnStatus(ctx, RE::StatusKind::Fallbacks, hostLines, nullptr, nullptr);
			Assert::IsTrue(hostLines.empty(), L"default provider stays silent inside test harness");
		}

		// CF-D B (ADDENDUM 1): the module's Fallbacks row IS the catalog's "diagnostic override" decision (id + reason),
		// so the id is a live catalog id with its own one-time-notice sentence. The text is unchanged from 953515e85, so
		// this is a guard of the wiring; the red for the dead row is tools/test_fallback_catalog_callers.py.
		TEST_METHOD(FallbacksRowIsTheCatalogDecisionAndReleasesWithoutOverrides)
		{
			namespace RE = RendererExtension;
			const std::vector<std::string> names{ "VP_DISABLE_AVX2" };
			Vpv::Diagnostics::DiagnosticOverridesModule shown([names] { return names; });
			RE::Context ctx;
			std::vector<std::string> lines;
			shown.OnStatus(ctx, RE::StatusKind::Fallbacks, lines, nullptr, nullptr);
			const FallbackCatalog::Decision d = FallbackCatalog::DiagnosticOverrides(names);
			Assert::IsTrue(d.engaged, L"an override set: engaged");
			Assert::AreEqual<size_t>(1, lines.size());
			Assert::AreEqual(d.id + ": " + d.reason, lines[0], L"the row is the catalog decision");
			const std::vector<std::string> ids = FallbackCatalog::AllIds();
			Assert::IsTrue(std::find(ids.begin(), ids.end(), d.id) != ids.end(), L"a live catalog id");
			Assert::IsFalse(std::string(FallbackPlainText::Sentence(d.id)).empty(), L"the one-time notice has its sentence");

			// Negative control: no override set -> the decision is released and the module adds no row.
			Vpv::Diagnostics::DiagnosticOverridesModule none([] { return std::vector<std::string>(); });
			std::vector<std::string> empty;
			none.OnStatus(ctx, RE::StatusKind::Fallbacks, empty, nullptr, nullptr);
			Assert::IsFalse(FallbackCatalog::DiagnosticOverrides({}).engaged);
			Assert::IsTrue(empty.empty(), L"released: no row");
		}
	};
}
