// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// SW-OUTPUT SCO-O-1 (spec p3-audit\sw-output-spec.md, pinned contract): a libplacebo-disabled
// output-encoding repair is surfaced through the catalog and never re-inserted.
//   bool OutputEncodingRepair::DisabledBy(const pl_render_errors& errors)
//       = the repair hook's signature (0x56504F5554524550, "VPOUTREP") is in errors.disabled_hooks;
//   class OutputEncodingRepair::DisableLatch { Note(errors); Disabled(); Reset(); } (latched until Reset);
//   Needed(hooks, errors, targetLut, const DisableLatch* latch = nullptr) is false when latch->Disabled();
//   FallbackCatalog::OutputEncodingRepairDisabled(bool disabled): id "output.encoding_repair", engaged reason
//       "output encoding repair disabled by libplacebo"; the id is listed by AllIds().
// Why this fails on the base (e25669215): the seam does not exist. OutputEncodingRepair has no DisabledBy, no
// DisableLatch and Needed() takes no latch; FallbackCatalog has no OutputEncodingRepairDisabled and AllIds() has no
// "output.encoding_repair". ReportRenderErrors (segments/CoreSegments.inl) engages an off-catalog ad-hoc id
// ("output encoding repair", EngageFallback) instead: the ReportRenderErrors path has no catalog entry. So this file
// does not compile on the base: the red phase EXCLUDES it. OutputEncodingRepairDisableSourceTests.cpp holds the
// run-time red checks that compile on the base.
// API note: the test project builds against libplacebo API 388, where Needed() is always false (the 7.360.1 bug it
// works around is fixed upstream). The "Needed is false with an engaged latch" row is therefore only non-vacuous in an
// API < 377 build; at 388 the weight is carried by DisabledBy, the latch and the catalog entry. The test asserts the
// per-API expectation explicitly so it is never silently vacuous.

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace OutputEncodingRepairDisableApiTest
{
	namespace
	{
		const char* const kId = "output.encoding_repair";
		const char* const kReason = "output encoding repair disabled by libplacebo";

		// The repair's signature from its ASCII name, big-endian ("VPOUTREP" = 0x56 0x50 0x4F 0x55 0x54 0x52 0x45 0x50),
		// derived here rather than copied from the production constant.
		uint64_t SignatureOf(const char* eightChars)
		{
			uint64_t value = 0;
			for (int i = 0; i < 8; ++i)
				value = (value << 8) | static_cast<unsigned char>(eightChars[i]);
			return value;
		}

		pl_render_errors ErrorsWith(const std::vector<uint64_t>& signatures)
		{
			pl_render_errors errors{};
			errors.errors = signatures.empty() ? PL_RENDER_ERR_NONE : PL_RENDER_ERR_HOOKS;
			errors.disabled_hooks = signatures.empty() ? nullptr : signatures.data();
			errors.num_disabled_hooks = static_cast<int>(signatures.size());
			return errors;
		}

		// A hook that triggers the 7.360.1 bug: PRE_OUTPUT with a texture input (OutputEncodingRepair.h).
		pl_hook TriggeringHook(uint64_t signature)
		{
			pl_hook hook{};
			hook.stages = PL_HOOK_PRE_OUTPUT;
			hook.input = PL_HOOK_SIG_TEX;
			hook.signature = signature;
			return hook;
		}

		// What Needed() returns for a triggering chain with no latch, per libplacebo API (OutputEncodingRepair.cpp):
		// true below 377 (the bug), false from 377 on (fixed upstream: the repair would encode twice).
		constexpr bool kNeededWithoutLatch = PL_API_VER < 377;
	}

	TEST_CLASS(OutputEncodingRepairDisableApiTests)
	{
	public:
		// The repair hook's signature is the one the contract pins (DisabledBy keys on it).
		TEST_METHOD(RepairHookSignatureIsVpoutrep)
		{
			const OutputEncodingRepair::Hook repair;
			Assert::AreEqual(SignatureOf("VPOUTREP"), static_cast<uint64_t>(repair.Get()->signature));
			// Negative control: the derivation distinguishes a neighbouring name.
			Assert::AreNotEqual(SignatureOf("VPOUTREQ"), static_cast<uint64_t>(repair.Get()->signature));
		}

		// DisabledBy: true exactly when the repair's signature is in disabled_hooks.
		TEST_METHOD(DisabledByIsTrueOnlyWithTheRepairSignature)
		{
			const uint64_t repair = SignatureOf("VPOUTREP");
			const uint64_t other = SignatureOf("VPOCCMSK");
			const std::vector<uint64_t> withRepair = { other, repair };
			Assert::IsTrue(OutputEncodingRepair::DisabledBy(ErrorsWith(withRepair)), L"repair signature listed (second)");
			const std::vector<uint64_t> onlyRepair = { repair };
			Assert::IsTrue(OutputEncodingRepair::DisabledBy(ErrorsWith(onlyRepair)), L"repair signature listed (only)");

			// Negative controls: other signatures, an empty list and a near-miss signature are not the repair.
			const std::vector<uint64_t> others = { other, repair + 1, repair - 1 };
			Assert::IsFalse(OutputEncodingRepair::DisabledBy(ErrorsWith(others)), L"other signatures only");
			Assert::IsFalse(OutputEncodingRepair::DisabledBy(ErrorsWith({})), L"no disabled hook");
		}

		// The latch: engaged by a Note() whose errors list the repair, kept until Reset() (a later frame without the
		// signature does not release it: libplacebo does not re-enable a disabled hook within the renderer instance).
		TEST_METHOD(DisableLatchHoldsUntilReset)
		{
			const uint64_t repair = SignatureOf("VPOUTREP");
			const std::vector<uint64_t> withRepair = { repair };
			const std::vector<uint64_t> others = { SignatureOf("VPOCCMSK") };
			OutputEncodingRepair::DisableLatch latch;
			Assert::IsFalse(latch.Disabled(), L"a new latch is not engaged");
			latch.Note(ErrorsWith(others));
			Assert::IsFalse(latch.Disabled(), L"negative control: another hook disabled does not engage it");
			latch.Note(ErrorsWith({}));
			Assert::IsFalse(latch.Disabled(), L"negative control: no error does not engage it");

			latch.Note(ErrorsWith(withRepair));
			Assert::IsTrue(latch.Disabled(), L"the repair disabled engages it");
			latch.Note(ErrorsWith({}));
			latch.Note(ErrorsWith(others));
			Assert::IsTrue(latch.Disabled(), L"latched: later frames without the signature keep it");

			latch.Reset();
			Assert::IsFalse(latch.Disabled(), L"Reset (renderer / hook rebuild) releases it");
			latch.Note(ErrorsWith(withRepair));
			Assert::IsTrue(latch.Disabled(), L"engages again after a Reset");
		}

		// Needed() with the latch: false once the repair is disabled; with no latch or a released latch it answers as
		// before (the negative control is the same chain with the latch absent / released).
		TEST_METHOD(NeededIsFalseWithAnEngagedLatchAndUnchangedOtherwise)
		{
			const pl_hook trigger = TriggeringHook(SignatureOf("VPLEDMSR"));
			const std::vector<const pl_hook*> hooks = { &trigger };

			// Negative controls: no latch, and a released latch, keep the per-API answer.
			Assert::AreEqual(kNeededWithoutLatch, OutputEncodingRepair::Needed(hooks, nullptr, PL_LUT_UNKNOWN),
				L"no latch: as before");
			OutputEncodingRepair::DisableLatch latch;
			Assert::AreEqual(kNeededWithoutLatch, OutputEncodingRepair::Needed(hooks, nullptr, PL_LUT_UNKNOWN, &latch),
				L"released latch: as before");
			Assert::AreEqual(kNeededWithoutLatch, OutputEncodingRepair::Needed(hooks, nullptr, PL_LUT_UNKNOWN, nullptr),
				L"null latch: as before");

			const std::vector<uint64_t> withRepair = { SignatureOf("VPOUTREP") };
			latch.Note(ErrorsWith(withRepair));
			Assert::IsTrue(latch.Disabled());
			Assert::IsFalse(OutputEncodingRepair::Needed(hooks, nullptr, PL_LUT_UNKNOWN, &latch),
				L"an engaged latch: never re-inserted");
			const pl_render_errors errors = ErrorsWith(withRepair);
			Assert::IsFalse(OutputEncodingRepair::Needed(hooks, &errors, PL_LUT_UNKNOWN, &latch),
				L"an engaged latch with this frame's errors: never re-inserted");

			latch.Reset();
			Assert::AreEqual(kNeededWithoutLatch, OutputEncodingRepair::Needed(hooks, nullptr, PL_LUT_UNKNOWN, &latch),
				L"after Reset: as before");
		}

		// The catalog entry: pinned id and engaged text; released under the same id.
		TEST_METHOD(CatalogEntryHasThePinnedIdAndText)
		{
			const FallbackCatalog::Decision on = FallbackCatalog::OutputEncodingRepairDisabled(true);
			Assert::AreEqual(std::string(kId), on.id);
			Assert::IsTrue(on.engaged);
			Assert::AreEqual(std::string(kReason), on.reason);

			// Negative control: not disabled -> released, same id, no reason.
			const FallbackCatalog::Decision off = FallbackCatalog::OutputEncodingRepairDisabled(false);
			Assert::AreEqual(std::string(kId), off.id);
			Assert::IsFalse(off.engaged);
			Assert::IsTrue(off.reason.empty());

			const std::vector<std::string> ids = FallbackCatalog::AllIds();
			Assert::IsTrue(std::find(ids.begin(), ids.end(), std::string(kId)) != ids.end(), L"AllIds lists the id");
			// The one-time notice keys on the id: it needs its own plain sentence (FallbackPlainTextTests rule).
			const std::string sentence = FallbackPlainText::Sentence(kId);
			Assert::IsFalse(sentence.empty(), L"plain sentence for output.encoding_repair");
		}

		// The ReportRenderErrors flow on the registry: errors -> latch -> catalog decision -> Sync. The disable engages
		// the entry once and it stays engaged on later clean frames; Reset (rebuild) releases it.
		TEST_METHOD(SeamEngagesTheEntryOnDisableAndReleasesOnReset)
		{
			FallbackStatus::Registry registry;
			OutputEncodingRepair::DisableLatch latch;
			auto frame = [&](const std::vector<uint64_t>& disabled) {
				latch.Note(ErrorsWith(disabled));
				return FallbackCatalog::Sync(registry, FallbackCatalog::OutputEncodingRepairDisabled(latch.Disabled()));
			};
			const std::vector<uint64_t> others = { SignatureOf("VPOCCMSK") };
			const std::vector<uint64_t> withRepair = { SignatureOf("VPOUTREP") };

			// Negative control: frames with no error or with another hook disabled never engage the entry.
			Assert::IsFalse(frame({}));
			Assert::IsFalse(frame(others));
			Assert::IsFalse(registry.Engaged(kId));

			Assert::IsTrue(frame(withRepair), L"the disable engages the entry");
			Assert::IsTrue(registry.Engaged(kId));
			Assert::IsTrue(registry.Heading().find(kReason) != std::string::npos, L"the heading carries the pinned text");
			Assert::IsFalse(frame({}), L"latched: a clean frame changes nothing");
			Assert::IsTrue(registry.Engaged(kId));

			latch.Reset();
			Assert::IsTrue(FallbackCatalog::Sync(registry, FallbackCatalog::OutputEncodingRepairDisabled(latch.Disabled())),
				L"the rebuild releases it");
			Assert::IsFalse(registry.Engaged(kId));
		}
	};
}
