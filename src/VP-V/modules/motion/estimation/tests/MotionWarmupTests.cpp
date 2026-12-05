// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// soak-shader (spec D:\codex\vp-handover\p3-audit\soak-shader-spec.md, section 4a and section 5
// items 1-2): the motion-engine / de-judder 6d shader warm-up key and gate. CPU only, no clock: the
// caller passes seconds. Contract under test (VP-V/modules/motion/estimation/MotionWarmup.h, pure,
// header-only, C++14, no libplacebo):
//
//   enum class LumaPath { Yuv, RgbLuma, NativeRgb };
//   struct Contract { path, planeFormats, chromaShiftX/Y, matchWidth/Height, warp, occlusionMask,
//                     nlsMapping, targetFormat, hooks (in real order), revision };
//   std::string MakeKey(const Contract&);                 // empty when the contract cannot be keyed
//   Gate / Step / Status: the VpRebaseWarmup::Gate policy (a reuse or a twin with equal constants)
//   FallbackCatalog::Decision FallbackDecision(const std::string& status);   // id "motion warm-up"

#include <VP-V/modules/motion/estimation/MotionWarmup.h>
#include <VP-V/modules/scaling/rebase/RebaseWarmup.h>

#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace MotionWarmupTest
{
	inline VpMotionWarmup::Contract YuvContract()
	{
		VpMotionWarmup::Contract c;
		c.path = VpMotionWarmup::LumaPath::Yuv;
		c.planeFormats = { "r16", "rg16" };
		c.chromaShiftX = -0.5;
		c.chromaShiftY = 0.0;
		c.matchWidth = 960;
		c.matchHeight = 540;
		c.warp = true;
		c.occlusionMask = false;
		c.nlsMapping = false;
		c.targetFormat = "rgb10a2";
		c.hooks = { "dejudder_6d_warp", "output_encoding_repair" };
		c.revision = 3;
		return c;
	}

	// The R12L case of the failing RUN 2: luma taken from the RGB unpack.
	inline VpMotionWarmup::Contract RgbLumaContract()
	{
		VpMotionWarmup::Contract c = YuvContract();
		c.path = VpMotionWarmup::LumaPath::RgbLuma;
		c.planeFormats = { "rgba16" };
		c.chromaShiftX = 0.0;
		return c;
	}

	inline VpMotionWarmup::Contract NativeRgbContract()
	{
		VpMotionWarmup::Contract c = RgbLumaContract();
		c.path = VpMotionWarmup::LumaPath::NativeRgb;
		return c;
	}

	inline std::wstring W(const std::string& text) { return std::wstring(text.begin(), text.end()); }

	TEST_CLASS(MotionWarmupKeyTests)
	{
	public:
		TEST_METHOD(LumaPathsGiveDistinctNonEmptyKeys)
		{
			const std::string yuv = VpMotionWarmup::MakeKey(YuvContract());
			const std::string rgbLuma = VpMotionWarmup::MakeKey(RgbLumaContract());
			const std::string nativeRgb = VpMotionWarmup::MakeKey(NativeRgbContract());
			Assert::IsFalse(yuv.empty(), L"YUV contract must give a key");
			Assert::IsFalse(rgbLuma.empty(), L"RGB-luma contract must give a key (RGB sources are warmed too)");
			Assert::IsFalse(nativeRgb.empty(), L"native-RGB contract must give a key (RGB sources are warmed too)");
			Assert::AreNotEqual(yuv, rgbLuma, L"YUV and RGB-luma compile different passes");
			Assert::AreNotEqual(yuv, nativeRgb, L"YUV and native RGB compile different passes");

			// Same planes, only the luma path differs: the path itself must be in the key.
			Assert::AreNotEqual(rgbLuma, nativeRgb, L"RGB-luma and native RGB differ by path alone");
		}

		TEST_METHOD(SameContractGivesSameKey)
		{
			Assert::AreEqual(VpMotionWarmup::MakeKey(YuvContract()), VpMotionWarmup::MakeKey(YuvContract()));
			Assert::AreEqual(VpMotionWarmup::MakeKey(RgbLumaContract()), VpMotionWarmup::MakeKey(RgbLumaContract()));
			Assert::AreEqual(VpMotionWarmup::MakeKey(NativeRgbContract()), VpMotionWarmup::MakeKey(NativeRgbContract()));
		}

		TEST_METHOD(ChangedSixDHookSetGivesDifferentKey)
		{
			const VpMotionWarmup::Contract base = YuvContract();
			const std::string key = VpMotionWarmup::MakeKey(base);

			VpMotionWarmup::Contract fewer = base;
			fewer.hooks = { "dejudder_6d_warp" };
			const std::string fewerKey = VpMotionWarmup::MakeKey(fewer);
			Assert::IsFalse(fewerKey.empty());
			Assert::AreNotEqual(key, fewerKey, L"dropping the encoding-repair hook changes the render variant");

			VpMotionWarmup::Contract more = base;
			more.hooks.push_back("led_compensation");
			Assert::AreNotEqual(key, VpMotionWarmup::MakeKey(more), L"an added hook changes the render variant");

			VpMotionWarmup::Contract reordered = base;
			reordered.hooks = { "output_encoding_repair", "dejudder_6d_warp" };
			Assert::AreNotEqual(key, VpMotionWarmup::MakeKey(reordered), L"the hook set is keyed in its real order");
		}

		TEST_METHOD(EveryShaderTextAxisChangesTheKey)
		{
			const VpMotionWarmup::Contract base = YuvContract();
			const std::string key = VpMotionWarmup::MakeKey(base);
			std::vector<std::pair<std::string, VpMotionWarmup::Contract>> variants;
			{
				VpMotionWarmup::Contract c = base;
				c.planeFormats = { "r8", "rg8" };
				variants.push_back({ "plane formats", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.chromaShiftY = -0.5;
				variants.push_back({ "chroma shift", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.matchWidth = 1920;
				c.matchHeight = 1080;
				variants.push_back({ "matcher pyramid size", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.warp = false;
				variants.push_back({ "extras / warp", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.occlusionMask = true;
				variants.push_back({ "occlusion mask", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.nlsMapping = true;
				variants.push_back({ "NLS mapping", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.targetFormat = "rgba16f";
				variants.push_back({ "target format", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.revision = base.revision + 1;
				variants.push_back({ "device / settings revision", c });
			}
			for (const auto& variant : variants)
			{
				const std::string other = VpMotionWarmup::MakeKey(variant.second);
				Assert::IsFalse(other.empty(), W(variant.first + ": a valid contract must give a key").c_str());
				Assert::AreNotEqual(key, other, W(variant.first + " must change the key").c_str());
			}
		}

		TEST_METHOD(UnkeyableContractGivesEmptyKey)
		{
			VpMotionWarmup::Contract noPlanes = YuvContract();
			noPlanes.planeFormats.clear();
			Assert::IsTrue(VpMotionWarmup::MakeKey(noPlanes).empty(), L"no source planes: nothing to warm, no key");
			VpMotionWarmup::Contract noSize = YuvContract();
			noSize.matchWidth = 0;
			Assert::IsTrue(VpMotionWarmup::MakeKey(noSize).empty(), L"no matcher size: nothing to warm, no key");
		}
	};

	TEST_CLASS(MotionWarmupGateTests)
	{
	public:
		TEST_METHOD(PolicyConstantsMatchTheRebaseGate)
		{
			using Motion = VpMotionWarmup::Gate;
			using Rebase = VpRebaseWarmup::Gate;
			Assert::AreEqual(Rebase::kTimeoutSeconds, Motion::kTimeoutSeconds);
			Assert::AreEqual(Rebase::kRetryFirstSeconds, Motion::kRetryFirstSeconds);
			Assert::AreEqual(Rebase::kRetryMaxSeconds, Motion::kRetryMaxSeconds);
			Assert::AreEqual(Rebase::kMaxFailures, Motion::kMaxFailures);
			Assert::AreEqual(Rebase::kHoldBudgetSeconds, Motion::kHoldBudgetSeconds);
			Assert::AreEqual(Rebase::kEpochGraceSeconds, Motion::kEpochGraceSeconds);
		}

		TEST_METHOD(NotWantedChangesNothing)
		{
			VpMotionWarmup::Gate gate;
			const VpMotionWarmup::Step step = gate.Evaluate(false, "k", "rgb-luma", VpMotionWarmup::Status::Missing, 1.0);
			Assert::IsTrue(step.allow);
			Assert::IsFalse(step.submit);
			Assert::IsFalse(step.pending);
			Assert::IsFalse(step.bypass);
			Assert::IsTrue(step.status.empty());
			Assert::IsFalse(VpMotionWarmup::FallbackDecision(step.status).engaged);
		}

		TEST_METHOD(PendingHoldsVisiblyAndReadyReleases)
		{
			const std::string key = VpMotionWarmup::MakeKey(RgbLumaContract());
			VpMotionWarmup::Gate gate;
			const VpMotionWarmup::Step held = gate.Evaluate(true, key, "rgb-luma", VpMotionWarmup::Status::Missing, 10.0);
			Assert::IsFalse(held.allow, L"first engagement waits for the worker (current non-warp path continues)");
			Assert::IsTrue(held.submit, L"the key is handed to the worker");
			Assert::IsTrue(held.pending);
			Assert::IsFalse(held.status.empty(), L"the hold is visible (status line)");
			const FallbackCatalog::Decision engaged = VpMotionWarmup::FallbackDecision(held.status);
			Assert::AreEqual(std::string("motion warm-up"), engaged.id, L"the fallback entry is the motion warm-up entry");
			Assert::IsTrue(engaged.engaged, L"the fallback entry is engaged while pending");
			Assert::AreEqual(held.status, engaged.reason);

			const VpMotionWarmup::Step stillHeld = gate.Evaluate(true, key, "rgb-luma", VpMotionWarmup::Status::Pending, 11.0);
			Assert::IsFalse(stillHeld.allow);
			Assert::IsFalse(stillHeld.submit, L"accepted by the worker: not submitted again");
			Assert::IsTrue(VpMotionWarmup::FallbackDecision(stillHeld.status).engaged);

			const VpMotionWarmup::Step ready = gate.Evaluate(true, key, "rgb-luma", VpMotionWarmup::Status::Ready, 12.0);
			Assert::IsTrue(ready.allow, L"Ready: de-judder engages");
			Assert::IsFalse(ready.bypass, L"Ready is a compiled warm-up, not a bypass");
			Assert::IsTrue(ready.status.empty());
			const FallbackCatalog::Decision released = VpMotionWarmup::FallbackDecision(ready.status);
			Assert::AreEqual(std::string("motion warm-up"), released.id);
			Assert::IsFalse(released.engaged, L"the fallback entry is released on Ready");

			// Remembered: the same key later allows at once, even if the worker no longer lists it.
			const VpMotionWarmup::Step again = gate.Evaluate(true, key, "rgb-luma", VpMotionWarmup::Status::Missing, 20.0);
			Assert::IsTrue(again.allow);
			Assert::IsFalse(again.submit);
		}

		TEST_METHOD(HoldBudgetExpiryAllowsWithVisibleBypass)
		{
			VpMotionWarmup::Gate gate;
			const double start = 100.0;
			const double budget = VpMotionWarmup::Gate::kHoldBudgetSeconds;
			VpMotionWarmup::Step step = gate.Evaluate(true, "k", "yuv", VpMotionWarmup::Status::Missing, start);
			Assert::IsFalse(step.allow);
			bool allowedEarly = false;
			for (double t = start + 1.0; t < start + budget; t += 1.0)
			{
				step = gate.Evaluate(true, "k", "yuv", VpMotionWarmup::Status::Pending, t);
				allowedEarly = allowedEarly || (step.allow && !step.bypass);
			}
			Assert::IsFalse(allowedEarly, L"never allowed as warm while the worker has not answered");
			step = gate.Evaluate(true, "k", "yuv", VpMotionWarmup::Status::Pending, start + budget + 1.0);
			Assert::IsTrue(step.allow, L"a hold is never open-ended: the budget lets de-judder through");
			Assert::IsTrue(step.bypass, L"let through WITHOUT a warm-up: a bypass");
			Assert::IsFalse(step.status.empty(), L"the bypass is visible");
			Assert::IsTrue(VpMotionWarmup::FallbackDecision(step.status).engaged, L"the fallback entry stays engaged on bypass");
		}

		TEST_METHOD(FailureIsVisibleRetriedAndNeverDisablesDejudder)
		{
			VpMotionWarmup::Gate gate;
			double t = 50.0;
			VpMotionWarmup::Step step = gate.Evaluate(true, "k", "native-rgb", VpMotionWarmup::Status::Missing, t);
			Assert::IsFalse(step.allow);

			t += 1.0;
			step = gate.Evaluate(true, "k", "native-rgb", VpMotionWarmup::Status::Failed, t);
			Assert::IsTrue(step.failed, L"a failed warm-up is visible");
			Assert::IsFalse(step.status.empty());
			Assert::IsTrue(VpMotionWarmup::FallbackDecision(step.status).engaged);
			Assert::IsTrue(step.submit, L"a failure is retried");

			// Keep failing: within the policy the gate ends up letting de-judder through, visibly.
			bool allowed = step.allow;
			for (int i = 0; i < 1000 && !allowed; ++i)
			{
				t += 1.0;
				step = gate.Evaluate(true, "k", "native-rgb", VpMotionWarmup::Status::Failed, t);
				allowed = step.allow;
			}
			Assert::IsTrue(allowed, L"a worker that keeps failing must not disable de-judder");
			Assert::IsTrue(step.bypass, L"let through on demand: a bypass");
			Assert::IsFalse(step.status.empty(), L"the bypass is visible");

			// Ready still wins for that key, and a new source's key is warmed normally (not disabled for good).
			t += 1.0;
			const VpMotionWarmup::Step lateReady = gate.Evaluate(true, "k", "native-rgb", VpMotionWarmup::Status::Ready, t);
			Assert::IsTrue(lateReady.allow);
			Assert::IsFalse(lateReady.bypass, L"a late Ready is a real warm-up");
			Assert::IsTrue(lateReady.status.empty());
		}

		TEST_METHOD(NewSourceAfterFailureBypassIsWarmedAgain)
		{
			VpMotionWarmup::Gate gate;
			double t = 0.0;
			VpMotionWarmup::Step step;
			for (int i = 0; i < 1000 && !step.bypass; ++i)
			{
				step = gate.Evaluate(true, "old", "yuv", VpMotionWarmup::Status::Failed, t);
				t += 1.0;
			}
			Assert::IsTrue(step.bypass, L"precondition: the old key ended on a failure bypass");

			// The source ends (not wanted beyond the epoch grace), a new one starts.
			gate.Evaluate(false, std::string(), std::string(), VpMotionWarmup::Status::Missing, t);
			t += VpMotionWarmup::Gate::kEpochGraceSeconds + 1.0;
			const VpMotionWarmup::Step fresh = gate.Evaluate(true, "new", "rgb-luma", VpMotionWarmup::Status::Missing, t);
			Assert::IsFalse(fresh.allow, L"the new source's key is held for its own warm-up");
			Assert::IsTrue(fresh.submit, L"and submitted to the worker");
			t += 1.0;
			const VpMotionWarmup::Step ready = gate.Evaluate(true, "new", "rgb-luma", VpMotionWarmup::Status::Ready, t);
			Assert::IsTrue(ready.allow);
			Assert::IsFalse(ready.bypass);
		}

		TEST_METHOD(UnkeyedContractIsLetThroughVisibly)
		{
			VpMotionWarmup::Gate gate;
			const VpMotionWarmup::Step step = gate.Evaluate(true, std::string(), "?", VpMotionWarmup::Status::Missing, 1.0);
			Assert::IsTrue(step.allow, L"a contract that cannot be keyed must not hold de-judder");
			Assert::IsTrue(step.bypass);
			Assert::IsFalse(step.status.empty(), L"visible, never silent");
			Assert::IsTrue(VpMotionWarmup::FallbackDecision(step.status).engaged);
		}
	};
}
