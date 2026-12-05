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
//
// Added by spec 5b (integrator ruling):
//   Contract::matcherSignature   // matcher settings that change shader text (uint64_t or std::string)
//   struct Presentation { bool hold; std::string status; FallbackCatalog::Decision fallback; };
//   Presentation Present(bool engagementRequested, const Step& step);
//     The visible side of one frame: a hold, the status line and an engaged "motion warm-up" entry appear
//     ONLY on a frame where the de-judder / estimate policy asked to engage; background submission
//     (Step::submit) is silent. No false fallback.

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

	// matcherSignature may be an integer signature or a text one (spec 5b): set a distinct value either way.
	inline void SetMatcherSignature(unsigned long long& field, int value) { field = 0x9E3779B97F4A7C15ULL + static_cast<unsigned>(value); }
	inline void SetMatcherSignature(unsigned long& field, int value) { field = 0x7F4A7C15UL + static_cast<unsigned>(value); }
	inline void SetMatcherSignature(std::string& field, int value) { field = "matcher-settings-" + std::to_string(value); }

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

		// Spec 5b risk 1: the key takes the hooks in the live chain's real order; the twin applies that order.
		TEST_METHOD(HookOrderAloneChangesTheKey)
		{
			VpMotionWarmup::Contract base = YuvContract();
			base.hooks = { "occlusion_mask", "dejudder_6d_warp", "output_encoding_repair" };
			const std::string key = VpMotionWarmup::MakeKey(base);
			Assert::IsFalse(key.empty());
			const std::vector<std::vector<std::string>> orders = {
				{ "dejudder_6d_warp", "occlusion_mask", "output_encoding_repair" },
				{ "occlusion_mask", "output_encoding_repair", "dejudder_6d_warp" },
				{ "output_encoding_repair", "dejudder_6d_warp", "occlusion_mask" },
			};
			for (const auto& order : orders)
			{
				VpMotionWarmup::Contract permuted = base;
				permuted.hooks = order;
				const std::string other = VpMotionWarmup::MakeKey(permuted);
				Assert::IsFalse(other.empty());
				Assert::AreNotEqual(key, other, L"the same hook set in another order is another render variant");
			}

			// Not a concatenation artefact: the boundaries between hook names are keyed too.
			VpMotionWarmup::Contract joined = base;
			joined.hooks = { "occlusion_maskdejudder_6d_warp", "output_encoding_repair" };
			Assert::AreNotEqual(key, VpMotionWarmup::MakeKey(joined), L"hook boundaries must be part of the key");
		}

		// Spec 5b: matcher settings that change shader text are an extra Contract field.
		TEST_METHOD(MatcherSignatureChangesTheKey)
		{
			VpMotionWarmup::Contract a = YuvContract();
			VpMotionWarmup::Contract b = YuvContract();
			SetMatcherSignature(a.matcherSignature, 1);
			SetMatcherSignature(b.matcherSignature, 2);
			const std::string keyA = VpMotionWarmup::MakeKey(a);
			const std::string keyB = VpMotionWarmup::MakeKey(b);
			Assert::IsFalse(keyA.empty());
			Assert::IsFalse(keyB.empty());
			Assert::AreNotEqual(keyA, keyB, L"matcher settings that change shader text must change the key");
			Assert::AreNotEqual(VpMotionWarmup::MakeKey(YuvContract()), keyA, L"a set matcher signature differs from the default");

			VpMotionWarmup::Contract again = YuvContract();
			SetMatcherSignature(again.matcherSignature, 1);
			Assert::AreEqual(keyA, VpMotionWarmup::MakeKey(again), L"same matcher settings, same key");
		}

		// Extra fields must not mask the per-axis sensitivity: every axis still changes the key when the
		// matcher signature is set (non-default) on both sides.
		TEST_METHOD(EveryAxisStillChangesTheKeyWithMatcherSignatureSet)
		{
			VpMotionWarmup::Contract base = RgbLumaContract();
			SetMatcherSignature(base.matcherSignature, 7);
			const std::string key = VpMotionWarmup::MakeKey(base);
			Assert::IsFalse(key.empty());
			std::vector<std::pair<std::string, VpMotionWarmup::Contract>> variants;
			{
				VpMotionWarmup::Contract c = base;
				c.path = VpMotionWarmup::LumaPath::NativeRgb;
				variants.push_back({ "luma path", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.planeFormats = { "rgb10a2" };
				variants.push_back({ "plane formats", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.chromaShiftX = -0.5;
				variants.push_back({ "chroma shift", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.matchHeight = base.matchHeight + 2;
				variants.push_back({ "matcher pyramid height", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.warp = !base.warp;
				variants.push_back({ "extras / warp", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.occlusionMask = !base.occlusionMask;
				variants.push_back({ "occlusion mask", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.nlsMapping = !base.nlsMapping;
				variants.push_back({ "NLS mapping", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.targetFormat = "rgba16f";
				variants.push_back({ "target format", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.hooks = { "output_encoding_repair", "dejudder_6d_warp" };
				variants.push_back({ "hook order", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				c.revision = base.revision + 1;
				variants.push_back({ "revision", c });
			}
			{
				VpMotionWarmup::Contract c = base;
				SetMatcherSignature(c.matcherSignature, 8);
				variants.push_back({ "matcher signature", c });
			}
			for (const auto& variant : variants)
			{
				const std::string other = VpMotionWarmup::MakeKey(variant.second);
				Assert::IsFalse(other.empty(), W(variant.first + ": a valid contract must give a key").c_str());
				Assert::AreNotEqual(key, other, W(variant.first + " must change the key").c_str());
			}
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

		// Spec 5b risk 3: the motion engine MAY be used (background warm-up submitted) but the policy did not
		// ask to engage this frame: no hold, no status, no engaged fallback. Same gate step, same object.
		TEST_METHOD(NoFalseFallbackWithoutEngagementRequest)
		{
			const std::string key = VpMotionWarmup::MakeKey(NativeRgbContract());
			VpMotionWarmup::Gate gate;
			const VpMotionWarmup::Step step = gate.Evaluate(true, key, "native-rgb", VpMotionWarmup::Status::Missing, 3.0);
			Assert::IsTrue(step.submit, L"precondition: the warm-up is submitted in the background");
			Assert::IsFalse(step.allow, L"precondition: the gate would hold an engagement now");

			const VpMotionWarmup::Presentation quiet = VpMotionWarmup::Present(false, step);
			Assert::IsFalse(quiet.hold, L"nothing asked to engage: nothing is held");
			Assert::IsTrue(quiet.status.empty(), L"no engagement requested: no status line");
			Assert::IsFalse(quiet.fallback.engaged, L"no engagement requested: no false fallback");
			Assert::AreEqual(std::string("motion warm-up"), quiet.fallback.id);

			// Positive control on the very same step: an engagement request makes it visible.
			const VpMotionWarmup::Presentation shown = VpMotionWarmup::Present(true, step);
			Assert::IsTrue(shown.hold, L"engagement requested and held");
			Assert::IsFalse(shown.status.empty(), L"engagement requested and held: visible status");
			Assert::IsTrue(shown.fallback.engaged, L"engagement requested and held: fallback engaged");
			Assert::AreEqual(std::string("motion warm-up"), shown.fallback.id);

			// Released on Ready even when engagement is requested.
			const VpMotionWarmup::Step ready = gate.Evaluate(true, key, "native-rgb", VpMotionWarmup::Status::Ready, 4.0);
			const VpMotionWarmup::Presentation released = VpMotionWarmup::Present(true, ready);
			Assert::IsFalse(released.hold);
			Assert::IsTrue(released.status.empty());
			Assert::IsFalse(released.fallback.engaged, L"Ready releases the fallback entry");
		}

		// Spec 5b risk 5: the very first Evaluate of a source is a held frame and starts the hold budget; there is
		// no hold path outside the gate, so budget expiry lets de-judder through visibly. t = 0 is a real time.
		TEST_METHOD(FirstEverEvaluateHeldThenBudgetExpiryBypassesVisibly)
		{
			VpMotionWarmup::Gate gate;
			const double budget = VpMotionWarmup::Gate::kHoldBudgetSeconds;
			const double step = 0.5;
			VpMotionWarmup::Step first = gate.Evaluate(true, "src", "rgb-luma", VpMotionWarmup::Status::Missing, 0.0);
			Assert::IsFalse(first.allow, L"the first-ever frame of a source is held, not allowed cold");
			Assert::IsTrue(VpMotionWarmup::Present(true, first).fallback.engaged, L"the first hold is visible");
			VpMotionWarmup::Step last = first;
			double t = step;
			for (; t <= budget - step; t += step)
			{
				last = gate.Evaluate(true, "src", "rgb-luma", VpMotionWarmup::Status::Pending, t);
				Assert::IsFalse(last.allow && !last.bypass, L"never allowed as warm before Ready");
			}
			bool bypassed = false;
			for (int i = 0; i < 8 && !bypassed; ++i, t += step)
			{
				last = gate.Evaluate(true, "src", "rgb-luma", VpMotionWarmup::Status::Pending, t);
				bypassed = last.allow && last.bypass;
			}
			Assert::IsTrue(bypassed, L"the hold budget, started at the first-ever frame, expires into a bypass");
			Assert::IsTrue(t <= budget + 5.0, L"the bypass comes at the budget, not later");
			Assert::IsFalse(last.status.empty(), L"the bypass is visible");
			const VpMotionWarmup::Presentation shown = VpMotionWarmup::Present(true, last);
			Assert::IsFalse(shown.hold, L"a bypass is not a hold");
			Assert::IsTrue(shown.fallback.engaged, L"the bypass keeps the fallback entry engaged");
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

// soak-shader train-2 review S2 (spec 5d): the warm-up key holds the hooks de-judder WILL submit once engaged,
// not the previous frame's chain. Contract (blue c5d6181a8, ruled by the integrator):
//   struct EngagedFacts { extrasConfigured, warpRendered, interpolationOff, nlsMapped, repairNeeded };
//   std::vector<std::string> EngagedHooks(const std::vector<std::string>& live, const EngagedFacts&);
// cache = extrasConfigured && warpRendered && interpolationOff && nlsMapped (DejudderCacheStage::Register);
// the repair is added when cache && repairNeeded (the caller asks OutputEncodingRepair::Needed). The engaged
// chain is in OutputHookOrder order: encoding repair (rank 100) < de-judder cache (248) < OUTPUT-stage hooks
// (300); nothing is duplicated.
namespace MotionWarmupEngagedHooksTest
{
	inline VpMotionWarmup::EngagedFacts Engageable(bool repairNeeded)
	{
		VpMotionWarmup::EngagedFacts facts;
		facts.extrasConfigured = true;
		facts.warpRendered = true;
		facts.interpolationOff = true;
		facts.nlsMapped = true;
		facts.repairNeeded = repairNeeded;
		return facts;
	}

	inline std::wstring Join(const std::vector<std::string>& hooks)
	{
		std::string text;
		for (const std::string& h : hooks)
			text += (text.empty() ? "" : ",") + h;
		return std::wstring(text.begin(), text.end());
	}

	using List = std::vector<std::string>;
}

namespace MotionWarmupTest
{
	TEST_CLASS(MotionWarmupEngagedHooksTests)
	{
	public:
		TEST_METHOD(EngageableChainGetsTheRepairThenTheCacheBeforeOutputHooks)
		{
			using namespace MotionWarmupEngagedHooksTest;
			const VpMotionWarmup::EngagedFacts facts = Engageable(true);
			const List fromEmpty = VpMotionWarmup::EngagedHooks({}, facts);
			Assert::IsTrue(fromEmpty == List{ "encoding_repair", "dejudder_cache" }, (L"no live hooks: got " + Join(fromEmpty)).c_str());
			const List withMask = VpMotionWarmup::EngagedHooks({ "occlusion_mask" }, facts);
			Assert::IsTrue(withMask == List{ "encoding_repair", "dejudder_cache", "occlusion_mask" },
				(L"live occlusion mask (OUTPUT stage) stays after the cache: got " + Join(withMask)).c_str());
		}

		TEST_METHOD(RepairNotNeededGivesTheCacheOnly)
		{
			using namespace MotionWarmupEngagedHooksTest;
			const VpMotionWarmup::EngagedFacts facts = Engageable(false);
			const List fromEmpty = VpMotionWarmup::EngagedHooks({}, facts);
			Assert::IsTrue(fromEmpty == List{ "dejudder_cache" }, (L"repairNeeded=false: got " + Join(fromEmpty)).c_str());
			const List withMask = VpMotionWarmup::EngagedHooks({ "occlusion_mask" }, facts);
			Assert::IsTrue(withMask == List{ "dejudder_cache", "occlusion_mask" }, (L"repairNeeded=false, mask: got " + Join(withMask)).c_str());
		}

		TEST_METHOD(NoCacheUnlessEveryCacheConditionHolds)
		{
			using namespace MotionWarmupEngagedHooksTest;
			std::vector<std::pair<std::wstring, VpMotionWarmup::EngagedFacts>> cases;
			{
				VpMotionWarmup::EngagedFacts f = Engageable(true);
				f.extrasConfigured = false;
				cases.push_back({ L"extras not configured", f });
			}
			{
				VpMotionWarmup::EngagedFacts f = Engageable(true);
				f.warpRendered = false;
				cases.push_back({ L"warp_rendered off", f });
			}
			{
				VpMotionWarmup::EngagedFacts f = Engageable(true);
				f.interpolationOff = false;
				cases.push_back({ L"interpolating", f });
			}
			{
				VpMotionWarmup::EngagedFacts f = Engageable(true);
				f.nlsMapped = false;
				cases.push_back({ L"NLS shader without a map", f });
			}
			for (const auto& c : cases)
			{
				const List empty = VpMotionWarmup::EngagedHooks({}, c.second);
				Assert::IsTrue(empty.empty(), (c.first + L": nothing added, got " + Join(empty)).c_str());
				const List live = VpMotionWarmup::EngagedHooks({ "occlusion_mask" }, c.second);
				Assert::IsTrue(live == List{ "occlusion_mask" }, (c.first + L": the live chain unchanged, got " + Join(live)).c_str());
			}
		}

		TEST_METHOD(NothingIsDuplicatedWhenAlreadyLive)
		{
			using namespace MotionWarmupEngagedHooksTest;
			const List live = { "encoding_repair", "dejudder_cache", "occlusion_mask" };
			const List out = VpMotionWarmup::EngagedHooks(live, Engageable(true));
			Assert::IsTrue(out == live, (L"an engaged live chain is returned as is: got " + Join(out)).c_str());
		}

		// No re-key at engagement: the list (and the key) from the chain before engagement equals the one from the
		// chain once engaged, where the repair (rank 100) and the cache (rank 248) are live in OutputHookOrder order.
		// Case 3: another PRE_OUTPUT hook (e.g. the LED measurement) already brought the repair before engagement.
		TEST_METHOD(SameListAndKeyBeforeAndAfterEngagement)
		{
			using namespace MotionWarmupEngagedHooksTest;
			const VpMotionWarmup::EngagedFacts facts = Engageable(true);
			const std::vector<std::pair<List, List>> chains = {
				{ {}, { "encoding_repair", "dejudder_cache" } },
				{ { "occlusion_mask" }, { "encoding_repair", "dejudder_cache", "occlusion_mask" } },
				{ { "encoding_repair", "occlusion_mask" }, { "encoding_repair", "dejudder_cache", "occlusion_mask" } },
			};
			for (const auto& chain : chains)
			{
				const List before = VpMotionWarmup::EngagedHooks(chain.first, facts);
				const List after = VpMotionWarmup::EngagedHooks(chain.second, facts);
				Assert::IsTrue(before == after, (L"before engagement " + Join(before) + L" vs once engaged " + Join(after)).c_str());
				VpMotionWarmup::Contract pre = YuvContract();
				pre.hooks = before;
				VpMotionWarmup::Contract post = YuvContract();
				post.hooks = after;
				Assert::AreEqual(VpMotionWarmup::MakeKey(pre), VpMotionWarmup::MakeKey(post),
					(L"the warm-up key must not change at engagement: " + Join(before)).c_str());
			}
		}
	};
}
