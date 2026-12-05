// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-REPAIR DB-3 / DB-4 red tests on the real VpDebander::Module (WARP; prepair-spec.md API CONTRACT):
//   R-DB3  one failing Apply then N successful Applies: LastApplyFailed() false, PlanDeband yields again and the "vp deband"
//          fallback is released; Release() clears the flag; the lifetime Failures() still counts 1. Negative control: the
//          c9a7edae8 host expression (Failures() > 0) keeps libplacebo's deband on forever after the single failure.
//   DB-4   ProductFallbackReason() = the non-empty ones of LastGrainGuardFallback, LastBandMemoFallback, LastJndFallback,
//          LastEdgeMapFallback, in that order, joined by "; " ("" when none, and after Release). Negative control: the reversed
//          join differs from it (the order is observable on these inputs).
// RED at c9a7edae8 by construction (LastApplyFailed / ProductFallbackReason do not exist there).
#include "pch.h"
#include <VP-V/tests/support/DebandSharedProductsRig.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <libplacebo/dispatch.h>

#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		struct StatusRig
		{
			TargetLutGpuFixture fixture;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			pl_tex luma = nullptr;
			static constexpr int kW = 128;
			static constexpr int kH = 64;

			bool Create()
			{
				if (!fixture.Create())
					return false;
				gpu = fixture.Gpu();
				dispatch = pl_dispatch_create(fixture.Log(), gpu);
				// A banded 10-bit ramp (4-code steps every 16 px) in a P010-style r16 plane: something to deband.
				std::vector<uint16_t> data(static_cast<size_t>(kW) * kH);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
						data[static_cast<size_t>(y) * kW + x] = static_cast<uint16_t>((400 + 4 * (x / 16)) << 6);
				pl_tex_params p{};
				p.w = kW;
				p.h = kH;
				p.format = pl_find_named_fmt(gpu, "r16");
				p.sampleable = true;
				p.initial_data = data.data();
				luma = pl_tex_create(gpu, &p);
				return dispatch != nullptr && luma != nullptr;
			}
			~StatusRig()
			{
				if (luma)
					pl_tex_destroy(gpu, &luma);
				if (dispatch)
					pl_dispatch_destroy(&dispatch);
			}
			pl_frame Frame() const
			{
				pl_frame f{};
				f.num_planes = 1;
				f.planes[0].texture = luma;
				f.planes[0].components = 1;
				f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16;
				f.repr.bits.color_depth = 10;
				f.repr.bits.bit_shift = 6;
				f.color = pl_color_space_bt709;
				return f;
			}
			// A frame the module must refuse as a failure (no luma texture): counted in Failures(), a real failing return.
			pl_frame BrokenFrame() const
			{
				pl_frame f = Frame();
				f.planes[0].texture = nullptr;
				return f;
			}
		};

		VpDebander::Params DebandParams()
		{
			VpDebander::Params p;
			p.thresholdCodes = VpDebander::Strength(8.0, 10, 1.0, true);
			p.colorDepth = 10;
			p.radiusScale = 1.0;
			return p;
		}

		std::string JoinNonEmpty(const std::vector<std::string>& parts)
		{
			std::string out;
			for (const std::string& s : parts)
			{
				if (s.empty())
					continue;
				if (!out.empty())
					out += "; ";
				out += s;
			}
			return out;
		}

		std::vector<std::string> SingleReasons(const VpDebander::Module& m)
		{
			return { m.LastGrainGuardFallback(), m.LastBandMemoFallback(), m.LastJndFallback(), m.LastEdgeMapFallback() };
		}
	}

	TEST_CLASS(VpDebanderPRepairStatusTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(LastApplyFailedClearsOnTheNextGoodApplyAndOnRelease)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LastApplyFailedClearsOnTheNextGoodApplyAndOnRelease)
		{
			StatusRig rig;
			Assert::IsTrue(rig.Create(), L"WARP libplacebo test device");
			VpDebander::Module mod;
			const VpDebander::Params params = DebandParams();
			pl_frame out{};
			Assert::IsFalse(mod.LastApplyFailed(), L"a fresh module has not failed");
			Assert::IsTrue(mod.Apply(rig.gpu, rig.dispatch, rig.Frame(), params, out), ExtendedRangeGpuProbe::ToWide(mod.LastError()).c_str());
			Assert::IsFalse(mod.LastApplyFailed(), L"a good Apply");

			Assert::IsFalse(mod.Apply(rig.gpu, rig.dispatch, rig.BrokenFrame(), params, out), L"the broken frame fails");
			Assert::AreEqual(1ull, mod.Failures(), L"the failure is counted (lifetime)");
			Assert::IsTrue(mod.LastApplyFailed(), L"LastApplyFailed() true right after the failing Apply");
			const FallbackCatalog::DebandPlan failedPlan = FallbackCatalog::PlanDeband(true, true, mod.LastApplyFailed(), false);
			Assert::IsFalse(failedPlan.libplaceboYields, L"the failed frame gets libplacebo's deband back");
			Assert::IsTrue(failedPlan.fallback.engaged, L"... visibly");

			constexpr int kGoodFrames = 3;
			for (int i = 0; i < kGoodFrames; ++i)
			{
				pl_frame good{};
				Assert::IsTrue(mod.Apply(rig.gpu, rig.dispatch, rig.Frame(), params, good), ExtendedRangeGpuProbe::ToWide(mod.LastError()).c_str());
				Assert::IsFalse(mod.LastApplyFailed(), L"cleared by the next successful Apply");
			}
			Assert::AreEqual(1ull, mod.Failures(), L"Failures() stays the lifetime diagnostic counter");
			const FallbackCatalog::DebandPlan plan = FallbackCatalog::PlanDeband(true, true, mod.LastApplyFailed(), false);
			Assert::IsTrue(plan.libplaceboYields, L"PlanDeband yields to VP again");
			Assert::IsFalse(plan.fallback.engaged, L"the \"deband\" fallback is released");
			const FallbackCatalog::Decision vp = FallbackCatalog::VpDeband(true, false, true, mod.LastApplyFailed(), false);
			Assert::IsFalse(vp.engaged, L"the \"vp deband\" fallback is released");

			// Negative control: the c9a7edae8 host read the lifetime counter, so the double deband never ends.
			const FallbackCatalog::DebandPlan lifetime = FallbackCatalog::PlanDeband(true, true, mod.Failures() > 0, false);
			Assert::IsFalse(lifetime.libplaceboYields, L"control: Failures() > 0 keeps libplacebo's deband on after recovery");
			Assert::IsTrue(FallbackCatalog::VpDeband(true, false, true, mod.Failures() > 0, false).engaged,
				L"control: the lifetime counter keeps \"vp deband\" engaged");

			// Release clears the flag (a failure then a device release: the next device starts clean).
			Assert::IsFalse(mod.Apply(rig.gpu, rig.dispatch, rig.BrokenFrame(), params, out), L"fails again");
			Assert::IsTrue(mod.LastApplyFailed());
			mod.Release(rig.gpu);
			Assert::IsFalse(mod.LastApplyFailed(), L"Release() clears LastApplyFailed()");
			Assert::AreEqual(2ull, mod.Failures(), L"the lifetime counter is not reset by Release");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ProductFallbackReasonJoinsTheFourReasonsInOrder)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ProductFallbackReasonJoinsTheFourReasonsInOrder)
		{
			StatusRig rig;
			Assert::IsTrue(rig.Create(), L"WARP libplacebo test device");
			// A bound but empty memo with a keyed frame: every shared product is unavailable for its own reason, so the four
			// single reasons are distinct (P10/P11 grain guard, kBandMemo, P12, kEdgeMap).
			VpSkeleton::SkeletonMemo emptyMemo;
			emptyMemo.SetRenderThread(std::this_thread::get_id());
			VpDebander::Module mod;
			VpDebander::Params params = DebandParams();
			params.grainGuard = true;
			params.grainSplit = true;
			params.memo = &emptyMemo;
			params.sequence = 17u;
			pl_frame out{};
			Assert::IsTrue(mod.Apply(rig.gpu, rig.dispatch, rig.Frame(), params, out), ExtendedRangeGpuProbe::ToWide(mod.LastError()).c_str());
			// CF-D A: without the shared grain products the plane is paused (returned unchanged), and still says why per product.
			Assert::IsFalse(VpvTestSupport::PauseReason(mod).empty(), L"CF-D A: the plane is paused for want of the shared grain products");
			Assert::IsTrue(out.planes[0].texture == rig.Frame().planes[0].texture, L"CF-D A: the paused plane is the input plane");
			const std::vector<std::string> parts = SingleReasons(mod);
			const std::string expected = JoinNonEmpty(parts);
			Logger::WriteMessage(("ProductFallbackReason: " + mod.ProductFallbackReason()).c_str());
			Assert::AreEqual(expected, mod.ProductFallbackReason(), L"the non-empty reasons, in contract order, joined by \"; \"");
			int nonEmpty = 0;
			for (const std::string& s : parts)
				nonEmpty += s.empty() ? 0 : 1;
			Assert::IsTrue(nonEmpty >= 3, L"setup: at least three reasons engaged (the order is observable)");
			Assert::IsFalse(mod.LastJndFallback() == mod.LastEdgeMapFallback(), L"setup: distinct JND and edge-map reasons");

			// Negative control: the reversed join is a different string, so the order assertion above is not vacuous.
			const std::vector<std::string> reversed(parts.rbegin(), parts.rend());
			Assert::AreNotEqual(JoinNonEmpty(reversed), mod.ProductFallbackReason(), L"control: the reversed order differs");

			// Empty reasons are skipped: without the grain guard there is no guard / band-memo reason on this plane.
			VpDebander::Module noGuard;
			VpDebander::Params plain = params;
			plain.grainGuard = false;
			Assert::IsTrue(noGuard.Apply(rig.gpu, rig.dispatch, rig.Frame(), plain, out), ExtendedRangeGpuProbe::ToWide(noGuard.LastError()).c_str());
			Assert::AreEqual(JoinNonEmpty(SingleReasons(noGuard)), noGuard.ProductFallbackReason(), L"empties skipped, no stray separator");
			const std::string text = noGuard.ProductFallbackReason();
			Assert::IsTrue(text.empty() || (text.rfind("; ", 0) != 0 && text.find("; ; ") == std::string::npos), L"no empty field");

			mod.Release(rig.gpu);
			noGuard.Release(rig.gpu);
			Assert::AreEqual(std::string(), mod.ProductFallbackReason(), L"\"\" after Release (all four cleared)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ProductFallbackReasonIsEmptyWhenEveryProductIsServedOrNotAsked)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ProductFallbackReasonIsEmptyWhenEveryProductIsServedOrNotAsked)
		{
			// Before any Apply nothing is engaged: "" (the host releases product.debander on it).
			VpDebander::Module fresh;
			Assert::AreEqual(std::string(), fresh.ProductFallbackReason(), L"\"\" on a fresh module");
			Assert::IsTrue(JoinNonEmpty(SingleReasons(fresh)).empty(), L"control: the single reasons are empty too");
		}
	};
}
