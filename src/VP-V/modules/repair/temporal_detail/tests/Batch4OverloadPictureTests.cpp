// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// New standalone test file — register in VideoProcessor-Test.vcxproj.items.props (NOT a Bill file).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/core/OverloadOrder.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvBatch4Tests
{
	namespace
	{
		class FakeOverloadDemand : public Vpv::Skeleton::IExternalDemand
		{
		public:
			VpSkeleton::OverloadState overloadState{};
			bool hasOverload = false;

			void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
				const std::vector<VpSkeleton::ProductId>&) override {}
			void ClearExternalDemand(const void*, const void*) override {}
			const VpSkeleton::OverloadState* OverloadStateOf(const void*) const override
			{
				return hasOverload ? &overloadState : nullptr;
			}
		};
	}

	TEST_CLASS(Batch4OverloadPictureTests)
	{
	public:
		TEST_METHOD(LastingOverloadWeakensTdNeverOffAndResetsSceneCut)
		{
			// 1. Route 2 (UnifiedHorizonLadder): lasting overload weakens to BackwardOnlyH3 (never passthroughZero),
			//    and scene cut resets lateStreak to 0 cleanly without disabling TD or contradicting LateCarryExpired.
			TdV2::UnifiedHorizonLadder ladder;
			TdV2::StandInRegistry standIns;
			TdV2::HorizonInput in;
			in.tdEnabled = true;
			in.renderBudgetExceeded = true;
			in.sceneCut = false;
			in.latencyMode = VpSkeleton::Admission::LatencyMode::Standard;
			in.targetLeadE = 2;

			TdV2::HorizonDecision last;
			for (int i = 0; i < TdV2::kMaxLateCarryFrames + 3; ++i)
				last = ladder.Step(in, &standIns);

			Assert::IsFalse(last.passthroughZero, L"F25: Temporal Detail must stay weakened (>0), never passthrough delta=0");
			Assert::IsTrue(last.level == TdV2::HorizonLevel::BackwardOnlyH3, L"F25: lasting overload uses BackwardOnlyH3");
			Assert::IsTrue(last.backwardOnly, L"F25: reduced backward-only mode active");
			Assert::IsTrue(last.forceLowestTier, L"Audit C S5: over budget past late carry must force lowest tier immediately");
			Assert::IsTrue(TdV2::ResolveEffectiveHorizonTier(TdV2::TdTier::Full, last) == TdV2::TdTier::LocalPeaksOnly,
				L"Audit C S5: ResolveEffectiveHorizonTier drops Full -> LocalPeaksOnly immediately");
			Assert::IsTrue(last.statusNote.find("overload reduced strength (backward-only, E=0") != std::string::npos,
				L"F25: reduced-strength status text must name backward-only overload");
			Assert::IsTrue(standIns.IsActive(TdV2::StandInKind::TierSteppedDown));
			Assert::IsTrue(standIns.IsActive(TdV2::StandInKind::LateCarryExpired),
				L"Lasting overload past kMaxLateCarryFrames marks LateCarryExpired consistently with lateStreak");

			// Scene cut during overload resets lateStreak to 0 and clears LateCarryExpired while keeping H3 active.
			in.sceneCut = true;
			const TdV2::HorizonDecision cut = ladder.Step(in, &standIns);
			Assert::IsFalse(cut.passthroughZero, L"F25: scene cut during overload keeps reduced backward-only active");
			Assert::IsTrue(cut.level == TdV2::HorizonLevel::BackwardOnlyH3, L"F25: scene cut stays BackwardOnlyH3");
			Assert::AreEqual(0, cut.lateStreak, L"Scene-cut history reset must zero lateStreak cleanly");
			Assert::IsFalse(standIns.IsActive(TdV2::StandInKind::LateCarryExpired),
				L"Scene-cut lateStreak=0 must agree with cleared LateCarryExpired stand-in");
			Assert::IsTrue(cut.statusNote.find("scene cut during overload (reduced backward-only, E=0)") != std::string::npos);

			// Negative control: explicitly disabling TD still yields PassthroughOff / passthroughZero.
			TdV2::HorizonInput offIn = in;
			offIn.tdEnabled = false;
			const TdV2::HorizonDecision offDec = ladder.Step(offIn, &standIns);
			Assert::IsTrue(offDec.passthroughZero, L"Negative control: tdEnabled=false produces passthroughZero");
			Assert::IsTrue(offDec.level == TdV2::HorizonLevel::PassthroughOff);

			// 2. Route 1 (TdHostConnection::OnFrame -> ResolveEffectiveOverloadTier): even if OverloadState reports
			//    FeatureOff + tdTier=0, active TD weakens to LocalPeaksOnly (tier 1), NEVER OffBudget (tier 0).
			{
				FakeOverloadDemand demand;
				demand.hasOverload = true;
				demand.overloadState.step = VpSkeleton::OverloadStep::FeatureOff;
				demand.overloadState.tdTier = 0u;

				VpvRenderer::Fields settings;
				settings.temporalDetail = "on";
				int hostTag = 0;

				TdV2::TdHostConnection conn;
				TdV2::TdHostConnection::Frame frame;
				frame.host = &hostTag;
				frame.settings = &settings;
				frame.demand = &demand;
				frame.width = 1920;
				frame.height = 1080;
				frame.renderBudgetExceeded = true;
				frame.sceneCut = true;
				frame.seq = 1;
				conn.OnFrame(frame);

				Assert::IsTrue(conn.EffectiveTier() == TdV2::TdTier::LocalPeaksOnly,
					L"F25 Route 1: ResolveEffectiveOverloadTier must weaken to LocalPeaksOnly (tier 1), never OffBudget");
				Assert::IsTrue(conn.StatusLine().find("local peaks only (tier 1)") != std::string::npos,
					L"F25 Route 1: Ctrl+I status must visibly report reduced tier");
				Assert::IsTrue(conn.StatusLine().find("H3-bwd") != std::string::npos,
					L"F25 Route 1: Ctrl+I status must report H3-bwd horizon");

				// Negative control: clearing overload returns TD to Full (tier 3).
				demand.hasOverload = false;
				frame.renderBudgetExceeded = false;
				frame.sceneCut = false;
				frame.seq = 2;
				conn.OnFrame(frame);
				Assert::IsTrue(conn.EffectiveTier() == TdV2::TdTier::Full,
					L"Negative control: without overload TD runs at Full tier");
				conn.Release(nullptr);
			}

			// 2b. Audit C S5 live host check: even with NO OverloadArbiter state (before 6 s hysteresis),
			//     exceeding render budget past kMaxLateCarryFrames immediately drops TdHostConnection::EffectiveTier() to LocalPeaksOnly!
			{
				VpvRenderer::Fields settings;
				settings.temporalDetail = "on";
				int hostTag = 0;
				TdV2::TdHostConnection conn;
				TdV2::TdHostConnection::Frame frame;
				frame.host = &hostTag;
				frame.settings = &settings;
				frame.width = 1920;
				frame.height = 1080;
				frame.renderBudgetExceeded = true;
				for (uint64_t s = 1; s <= static_cast<uint64_t>(TdV2::kMaxLateCarryFrames + 1); ++s)
				{
					frame.seq = s;
					conn.OnFrame(frame);
				}
				Assert::IsTrue(conn.EffectiveTier() == TdV2::TdTier::LocalPeaksOnly,
					L"Audit C S5: host must drop immediately to LocalPeaksOnly past kMaxLateCarryFrames without waiting 6 s");
				Assert::IsTrue(conn.StandIns().IsActive(TdV2::StandInKind::LateCarryExpired));
				Assert::IsTrue(conn.StandIns().IsActive(TdV2::StandInKind::TierSteppedDown));
				conn.Release(nullptr);
			}

			// 3. OverloadArbiter & TdV2TierController never reach CoreDeferred, FeatureOff, or tier 0,
			//    and Audit C S9 surfaces "still over budget, nothing left to reduce" at the lowest step.
			VpSkeleton::SlotBudget overBudget{};
			overBudget.measured = true;
			overBudget.periodMs = 16.6;
			overBudget.renderMs = 30.0;
			VpSkeleton::SlotBudget healthyBudget{};
			healthyBudget.measured = true;
			healthyBudget.periodMs = 16.6;
			healthyBudget.renderMs = 8.0;
			for (int extrasMode = 0; extrasMode < 2; ++extrasMode)
			{
				const bool extrasActive = (extrasMode == 1);
				VpSkeleton::OverloadArbiter arbiter;
				VpSkeleton::OverloadState st{};
				double nowMs = 0.0;
				for (int i = 0; i < 10; ++i)
				{
					nowMs += VpSkeleton::kOverloadDownAfterMs + 10.0;
					st = arbiter.Step(nowMs, overBudget, extrasActive, 3);
				}
				Assert::IsTrue(static_cast<uint8_t>(st.step) < static_cast<uint8_t>(VpSkeleton::OverloadStep::CoreDeferred),
					L"F25/F66: OverloadArbiter must stop at or before ExtrasStepDown and never shed core or turn off");
				Assert::IsTrue(st.tdTier >= 1u, L"F25: active TD tier must never drop to 0 under overload");
				Assert::IsTrue(arbiter.ExhaustedOverBudget(), L"Audit C S9: exhausted flag set at lowest step while still over budget");
				Assert::IsTrue(st.line != nullptr &&
					std::string(st.line).find("still over budget, nothing left to reduce") != std::string::npos,
					L"Audit C S9: lowest step while over budget must visibly report 'still over budget, nothing left to reduce'");

				// Negative control: dropping back within budget clears the exhausted suffix cleanly.
				nowMs += 16.6;
				st = arbiter.Step(nowMs, healthyBudget, extrasActive, 3);
				Assert::IsFalse(arbiter.ExhaustedOverBudget(), L"Audit C S9 negative control: within budget clears exhausted flag");
				Assert::IsTrue(st.line != nullptr &&
					std::string(st.line).find("still over budget, nothing left to reduce") == std::string::npos);
			}

			TdV2::TdV2TierController tierCtrl(TdV2::TdTier::Full);
			double tMs = 0.0;
			TdV2::TdTier finalTier = TdV2::TdTier::Full;
			for (int i = 0; i < 10; ++i)
			{
				tMs += VpSkeleton::kOverloadDownAfterMs + 10.0;
				finalTier = tierCtrl.Step(tMs, overBudget, true, &standIns);
			}
			Assert::IsTrue(finalTier == TdV2::TdTier::LocalPeaksOnly, L"F25: TdV2TierController weakens to LocalPeaksOnly, never OffBudget");
		}
	};
}
