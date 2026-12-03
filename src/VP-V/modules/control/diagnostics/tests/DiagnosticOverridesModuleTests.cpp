// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Plan 58 T1 (B5): the diagnostic override line reaches the Fallbacks status through the hub.
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/control/diagnostics/DiagnosticOverridesModule.h>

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
			Assert::AreEqual(std::string("diagnostic override active: VP_DISABLE_AVX2, VP_TEST_ADAPTER"), lines[1]);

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
	};
}
