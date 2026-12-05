// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// CF-C DITHER (owner 2026-12-05 10:18): VP's temporal sigma-delta is the VP-V default "with a clear statement".
// Contract: p3-audit\cf-c-spec.md, Job DITHER (TemporalDitherDefault.h, header-only, no libplacebo).
// - LoadsSigmaDelta: "auto" and "sigma_delta" load VP's rule; every other mode does not.
// - StatusLine: the Ctrl+I dither line for the five cases. The auto line carries kReason by symbol (never retyped
//   here), so the statement shown to the owner and the one the Config shows cannot drift apart.

#include <VP-V/modules/output/dither/TemporalDitherDefault.h>

#include <cstring>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace TemporalDitherDefaultTestsNs
{
	TEST_CLASS(TemporalDitherDefaultTests)
	{
	public:
		TEST_METHOD(LoadsSigmaDeltaOnlyForAutoAndSigmaDelta)
		{
			struct Row { const char* mode; bool loads; };
			// The schema's four choices (VpvSchemaKeys.h temporal_dither) plus an empty and an unknown value.
			const Row rows[] = {
				{ "auto", true },
				{ "sigma_delta", true },
				{ "libplacebo", false },
				{ "off", false },
				{ "", false },
				{ "blue_noise", false },
			};
			for (const Row& r : rows)
			{
				const std::wstring message = L"LoadsSigmaDelta(\"" + std::wstring(r.mode, r.mode + std::strlen(r.mode)) + L"\")";
				Assert::AreEqual(r.loads, TemporalDitherDefault::LoadsSigmaDelta(r.mode), message.c_str());
			}
		}

		TEST_METHOD(StatusLineAutoLoadedStatesTheVpvDefaultReason)
		{
			const std::string reason = TemporalDitherDefault::kReason;
			Assert::IsFalse(reason.empty(), L"kReason is the stated reason; it must not be empty");
			const std::string expected = "Dither: VP temporal sigma-delta (" + reason + ")";
			Assert::AreEqual(expected, TemporalDitherDefault::StatusLine("auto", true),
				L"auto with the rule loaded names VP's sigma-delta and says why it is the default");
			// Negative control: the explicit choice does not carry the default's statement.
			Assert::AreNotEqual(expected, TemporalDitherDefault::StatusLine("sigma_delta", true),
				L"sigma_delta (an explicit choice) must not read as the VP-V default");
		}

		TEST_METHOD(StatusLineSigmaDeltaLoadedSaysChosen)
		{
			Assert::AreEqual(std::string("Dither: VP temporal sigma-delta (chosen)"),
				TemporalDitherDefault::StatusLine("sigma_delta", true));
		}

		TEST_METHOD(StatusLineNotLoadedIsVisibleForAutoAndSigmaDelta)
		{
			// No silent fallback: wanted but not loaded says so and points at the fallback list, for both modes.
			const std::string notLoaded = "Dither: VP temporal sigma-delta wanted but not loaded (see Fallbacks engaged)";
			Assert::AreEqual(notLoaded, TemporalDitherDefault::StatusLine("auto", false), L"auto, rule not loaded");
			Assert::AreEqual(notLoaded, TemporalDitherDefault::StatusLine("sigma_delta", false), L"sigma_delta, rule not loaded");
			// Negative control: the loaded state is not reported as not loaded.
			Assert::AreNotEqual(notLoaded, TemporalDitherDefault::StatusLine("auto", true), L"auto, rule loaded");
			Assert::AreNotEqual(notLoaded, TemporalDitherDefault::StatusLine("sigma_delta", true), L"sigma_delta, rule loaded");
		}

		TEST_METHOD(StatusLineLibplaceboAndOffSayChosen)
		{
			// The sigma-delta is stripped for these modes (TemporalDitherSelection), so the chain holds no loaded rule.
			Assert::AreEqual(std::string("Dither: libplacebo (chosen)"), TemporalDitherDefault::StatusLine("libplacebo", false));
			Assert::AreEqual(std::string("Dither: off (chosen)"), TemporalDitherDefault::StatusLine("off", false));
		}
	};
}
