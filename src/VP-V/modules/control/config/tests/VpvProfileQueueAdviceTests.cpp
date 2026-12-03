// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/modules/control/config/VpvProfileQueueAdvice.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>   // the expected depths (the advice header declares only)
#include <VP-V/modules/input/queue_timing/QueueLatency.h>
#include <ConfigFile.h>
#include <RendererProfileConfig.h>
#include <UnifiedProfileRuntime.h>
#include <VP-V/tests/SettingsTestSupport.h>

#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <windows.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// P14: the look-ahead queue rule moved out of UnifiedProfileRuntime.cpp (same rule, same defaults).
namespace
{
	Vpv::ProfileQueueAdvice::Advice Run(const std::map<std::string, std::string>& values, double sourceHz)
	{
		return Vpv::ProfileQueueAdvice::Compute(
			[&](const char* key, const std::string& fallback) {
				const auto found = values.find(key);
				return found == values.end() ? fallback : found->second;
			},
			sourceHz);
	}

	Vpv::ProfileQueueAdvice::Advice RunOn(const std::map<std::string, std::string>& values, double sourceHz, bool originalPathway)
	{
		return Vpv::ProfileQueueAdvice::Compute(
			[&](const char* key, const std::string& fallback) {
				const auto found = values.find(key);
				return found == values.end() ? fallback : found->second;
			},
			sourceHz, originalPathway);
	}

	// An isolated split configuration directory in %TEMP% (pure-Bill VideoProcessor.cfg + sibling vpv.cfg),
	// removed afterwards. Kept alive alongside returned snapshots so ForSnapshot reads the real sibling vpv.cfg.
	struct TempConfig
	{
		SettingsTestSupport::ScopedSplitConfigDir split;
		std::string path;
		explicit TempConfig(const char* text)
			: split("vpq", text ? std::string(text) : std::string())
			, path(split.hostPath)
		{
		}
	};

	// GEM-032 (Gemini's test, config-schema MUST-2): target_frames 3, target_latency_ms 267, the look-ahead unset.
	const char* kQueueText =
		"[general]\nrenderer: VP Renderer\n"
		"[queue]\ntarget_frames: 3\ntarget_latency_ms: 267\nlow_latency_path: on\n";

	// CC W4 B2: the snapshot builder latches the process's running pathway (Vpv::RunningPathway) from the first
	// configuration it sees; the latch is process-wide in the test DLL, so each snapshot test starts and ends unlatched.
	struct LatchReset
	{
		LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
		~LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
	};

	struct SnapshotFixture
	{
		std::unique_ptr<TempConfig> file;
		std::shared_ptr<const UnifiedProfileRuntime::Snapshot> snapshot;
		const UnifiedProfileRuntime::Snapshot& operator*() const { return *snapshot; }
		const UnifiedProfileRuntime::Snapshot* operator->() const { return snapshot.get(); }
	};

	SnapshotFixture SnapshotOf(const std::string& text)
	{
		SnapshotFixture out;
		out.file.reset(new TempConfig(text.c_str()));
		ConfigFile config;
		Assert::IsTrue(config.Load(out.file->path, ConfigFile::ReadPolicy::Fresh), L"the fixture loads");
		UnifiedProfileRuntime::Runtime runtime;
		std::string error;
		Assert::IsTrue(runtime.Initialize(config, {}, error), std::wstring(error.begin(), error.end()).c_str());
		out.snapshot = runtime.GetSnapshot();
		Assert::IsTrue(static_cast<bool>(out.snapshot), L"no snapshot");
		Assert::IsFalse(out.snapshot->queue.profile.empty(), L"the [queue] profile is not selected");
		return out;
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(VpvProfileQueueAdviceTests)
	{
	public:
		TEST_METHOD(NoConsumerMeansNoLookAheadAndGeneralFixesDefaultOn)
		{
			const auto advice = Run({}, 24.0);
			Assert::AreEqual(size_t(0), advice.lookAheadQueueFrames, L"no de-judder, no interpolation: no look-ahead");
			Assert::IsTrue(advice.generalRateFixes, L"general_rate_fixes defaults on");
		}

		TEST_METHOD(FlowOffOrAheadZeroOrDejudderZeroGiveZero)
		{
			Assert::AreEqual(size_t(0), Run({ { "optical_flow", "off" }, { "dejudder_strength", "0.5" } }, 24.0).lookAheadQueueFrames);
			Assert::AreEqual(size_t(0), Run({ { "motion_ahead_frames", "0" }, { "dejudder_strength", "0.5" } }, 24.0).lookAheadQueueFrames);
			Assert::AreEqual(size_t(0), Run({ { "dejudder_strength", "0" }, { "dejudder_strength_even", "0" } }, 24.0).lookAheadQueueFrames);
		}

		TEST_METHOD(DejudderOrInterpolationUsesTheEngineDepth)
		{
			for (const double hz : { 0.0, 24.0, 60.0, 120.0 })
			{
				const size_t expected = MotionAhead::QueueFramesFor(
					MotionAhead::DepthAt(MotionAhead::kDefaultDepth, hz, true));
				Assert::AreEqual(expected, Run({ { "dejudder_strength", "0.5" } }, hz).lookAheadQueueFrames);
				Assert::AreEqual(expected, Run({ { "dejudder_strength_even", "0.2" } }, hz).lookAheadQueueFrames);
				Assert::AreEqual(expected, Run({ { "interpolation", "smooth" } }, hz).lookAheadQueueFrames);
			}
		}

		TEST_METHOD(GeneralRateFixesOffUsesTheConfiguredDepth)
		{
			const auto advice = Run({ { "dejudder_strength", "1" }, { "general_rate_fixes", "off" } }, 120.0);
			Assert::IsFalse(advice.generalRateFixes);
			Assert::AreEqual(MotionAhead::QueueFramesFor(MotionAhead::kDefaultDepth), advice.lookAheadQueueFrames);
		}

		// GEM-034 (config-schema MUST-4): vector_demand off computes nothing ahead.
		TEST_METHOD(VectorDemandOffGivesZeroLookAhead)
		{
			const auto on = Run({ { "dejudder_strength", "0.5" } }, 24.0);
			Assert::IsTrue(on.lookAheadQueueFrames > 0, L"the control case has a look-ahead");
			const auto off = Run({ { "dejudder_strength", "0.5" }, { "vector_demand", "off" } }, 24.0);
			Assert::AreEqual(size_t(0), off.lookAheadQueueFrames, L"vector_demand off still asks for a look-ahead");
			Assert::IsTrue(off.generalRateFixes, L"vector_demand does not switch general_rate_fixes");
			Assert::AreEqual(on.lookAheadQueueFrames,
				Run({ { "dejudder_strength", "0.5" }, { "vector_demand", "on" } }, 24.0).lookAheadQueueFrames, L"vector_demand on changed the depth");
		}

		// GEM-034: the Original pathway is Bill's queue: no look-ahead, no general-rate fixes, whatever the profile says.
		TEST_METHOD(OriginalPathwayDisablesLookAheadAndGeneralRateFixes)
		{
			for (const double hz : { 0.0, 24.0, 120.0 })
			{
				const auto advice = RunOn({ { "dejudder_strength", "1" }, { "interpolation", "smooth" }, { "general_rate_fixes", "on" } }, hz, true);
				Assert::AreEqual(size_t(0), advice.lookAheadQueueFrames, L"a look-ahead on the Original pathway");
				Assert::IsFalse(advice.generalRateFixes, L"general-rate fixes on the Original pathway");
			}
			const auto vp = RunOn({ { "dejudder_strength", "1" } }, 24.0, false);
			Assert::IsTrue(vp.lookAheadQueueFrames > 0 && vp.generalRateFixes, L"the VP pathway lost its look-ahead");
		}

		// GEM-032 (Gemini's test): through the real snapshot builder, the Original pathway resolves to Bill's
		// queue: 3 frames (target_latency_ms ignored), look-ahead 0 (not Auto), no low-latency path, no rate fixes.
		TEST_METHOD(OriginalPathwaySnapshotIsBillsQueue)
		{
			LatchReset unlatched;   // CC W4 B2: this configuration is the first the (fresh) runtime latches
			const auto original = SnapshotOf(std::string(kQueueText) + "[vpv]\npipeline_original_pathway: on\n");
			const auto adv = Vpv::ProfileQueueAdvice::ForSnapshot(*original);
			const auto& q = original->queue;
			Assert::IsTrue(q.hasTargetFrames && q.targetFrames == 3, L"Bill's target_frames changed");
			Assert::IsTrue(adv.queue.hasTargetLatencyMs && adv.queue.targetLatencyMs == 0, L"target_latency_ms reaches the Original pathway");
			Assert::IsFalse(adv.queue.lowLatencyPath, L"the low-latency path reaches the Original pathway");
			Assert::IsTrue(adv.hasActivePictureLookaheadFrames && adv.activePictureLookaheadFrames == 0, L"the unset look-ahead is not Bill's 0");
			Assert::AreEqual(size_t(0), adv.lookAheadQueueFrames, L"motion look-ahead depth on the Original pathway");
			Assert::IsFalse(adv.generalRateFixes, L"general-rate fixes on the Original pathway");
			// The host's resolve (VideoProcessorDlg) on these values: Bill's 3 frames at every rate, base latency ignored.
			for (const double hz : { 23.976, 60.0 })
			{
				const QueueLatency::TargetDecision d = QueueLatency::ResolveTargetFrames(adv.queue.hasTargetLatencyMs, adv.queue.targetLatencyMs,
					q.hasTargetFrames, q.targetFrames, 267, 5, hz, adv.generalRateFixes);
				Assert::AreEqual(size_t(3), d.frames, L"the Original pathway's target is not Bill's 3 frames");
				Assert::IsFalse(d.fromLatency, L"the Original pathway's target came from a time");
			}
		}

		// The VP pathway keeps every VP queue key as configured (the neutralising is Original-only).
		TEST_METHOD(VpPathwaySnapshotKeepsTheVpQueueKeys)
		{
			for (const char* pathway : { "", "[vpv]\npipeline_original_pathway: off\n" })
			{
				LatchReset unlatched;   // CC W4 B2: this configuration is the first the (fresh) runtime latches
				const auto vp = SnapshotOf(std::string(kQueueText) + pathway);
				const auto adv = Vpv::ProfileQueueAdvice::ForSnapshot(*vp);
				Assert::IsTrue(adv.queue.hasTargetLatencyMs && adv.queue.targetLatencyMs == 267, L"target_latency_ms lost on the VP pathway");
				Assert::IsTrue(adv.queue.lowLatencyPath, L"low_latency_path lost on the VP pathway");
				Assert::IsFalse(adv.hasActivePictureLookaheadFrames, L"the VP pathway's Auto look-ahead was replaced");
				Assert::IsTrue(adv.generalRateFixes, L"general-rate fixes lost on the VP pathway");
			}
		}

		// Owner Option A live pathway switch (44fc33fcd, 2026-11-24_owner-rulings-w23-w46.md #1, WAIVER-W23-POSTSEAL-REDTEAM):
		// BillQueueOnOriginal updates RunningPathway::Store atomically on every committed configuration snapshot so live
		// Original -> VP-V switches restore VP queue keys, Auto look-ahead, general-rate fixes, and RunningPathway::kVpv.
		TEST_METHOD(LiveOriginalToVpSwitchRestoresVpQueueAndRunningPathway)
		{
			LatchReset unlatched;
			const auto firstOrig = SnapshotOf(std::string(kQueueText) + "[vpv]\npipeline_original_pathway: on\n");
			const auto origAdv = Vpv::ProfileQueueAdvice::ForSnapshot(*firstOrig);
			Assert::IsTrue(Vpv::RunningPathway::Original(), L"the first (Original) snapshot sets RunningPathway::Original()");
			Assert::IsTrue(origAdv.queue.hasTargetLatencyMs && origAdv.queue.targetLatencyMs == 0, L"negative control: Original neutralises target_latency_ms");
			const auto later = SnapshotOf(std::string(kQueueText) + "[vpv]\npipeline_original_pathway: off\n");
			const auto adv = Vpv::ProfileQueueAdvice::ForSnapshot(*later);
			Assert::IsTrue(adv.queue.hasTargetLatencyMs && adv.queue.targetLatencyMs == 267, L"Owner Option A: live Original -> VP-V switch restores target_latency_ms");
			Assert::IsTrue(adv.queue.lowLatencyPath, L"Owner Option A: live Original -> VP-V switch restores low_latency_path");
			Assert::IsFalse(adv.hasActivePictureLookaheadFrames, L"Owner Option A: live Original -> VP-V switch restores Auto look-ahead");
			Assert::IsTrue(adv.generalRateFixes, L"Owner Option A: live Original -> VP-V switch restores general-rate fixes");
			Assert::IsFalse(Vpv::RunningPathway::Original(), L"Owner Option A: live Original -> VP-V switch updates RunningPathway to VP-V");
			Assert::AreEqual(int(Vpv::RunningPathway::kVpv), Vpv::RunningPathway::Value().load());
		}

		// Owner Option A live pathway switch, the other way (44fc33fcd, WAIVER-W23-POSTSEAL-REDTEAM): a live VP-V -> Original
		// configuration switch neutralises the queue to Bill's 3-frame/0-lookahead contract and flips RunningPathway::Original()
		// atomically across UnifiedProfileRuntime snapshots ([vpv] on VP-0079 [queue], plus legacy [display] on pre-VP-0079
		// [profile_groups.queue] where ReadTarget's VP-0079 legacy-section ban does not apply) and across all four
		// OriginalPathwayForConfig sections ([vpv], [vprenderer], [vpvr.display], [display]) in BillQueueOnOriginal,
		// while explicit [vpv] off overrides legacy [vpvr.display] / [display] on (S5-M4 + S5-L2).
		TEST_METHOD(LiveVpToOriginalSwitchNeutralisesQueueToBillAndUpdatesRunningPathway)
		{
			LatchReset unlatched;
			const auto firstVp = SnapshotOf(std::string(kQueueText));
			const auto firstAdv = Vpv::ProfileQueueAdvice::ForSnapshot(*firstVp);
			Assert::IsFalse(Vpv::RunningPathway::Original(), L"the first (VP-V) snapshot sets VP-V");
			Assert::AreEqual(int(Vpv::RunningPathway::kVpv), Vpv::RunningPathway::Value().load(), L"the first snapshot sets kVpv");
			Assert::IsTrue(firstAdv.queue.hasTargetLatencyMs && firstAdv.queue.targetLatencyMs == 267, L"negative control: VP-V keeps target_latency_ms");

			// 1. Full UnifiedProfileRuntime::Initialize snapshot switching on VP-0079 [queue] + [vpv] and on pre-VP-0079
			//    unified [profile_groups.queue] + legacy [display] (RendererProfileConfig::ReadTarget forbids mixing VP-0079
			//    [queue] with legacy [vpvr.display]/[display]).
			const char* const kPreVp0079QueueText =
				"[general]\npersist_profile_selection: false\n"
				"[profile_groups.queue]\nprofiles: standard\ndefault: standard\n"
				"[profiles.queue.standard]\ntarget_frames: 3\ntarget_latency_ms: 267\nlow_latency_path: on\n";
			for (const std::string& origSnapshotCfg : {
				std::string(kQueueText) + "[vpv]\npipeline_original_pathway: on\n",
				std::string(kPreVp0079QueueText) + "[display]\npipeline_original_pathway: on\n" })
			{
				const auto later = SnapshotOf(origSnapshotCfg);
				const auto adv = Vpv::ProfileQueueAdvice::ForSnapshot(*later);
				Assert::IsTrue(adv.queue.hasTargetLatencyMs && adv.queue.targetLatencyMs == 0, L"Owner Option A: live VP-V -> Original switch neutralises target_latency_ms");
				Assert::IsFalse(adv.queue.lowLatencyPath, L"Owner Option A: live VP-V -> Original switch disables low_latency_path");
				Assert::IsTrue(adv.hasActivePictureLookaheadFrames && adv.activePictureLookaheadFrames == 0, L"Owner Option A: live VP-V -> Original switch sets Bill's 0 look-ahead");
				Assert::IsFalse(adv.generalRateFixes, L"Owner Option A: live VP-V -> Original switch disables general-rate fixes");
				Assert::IsTrue(Vpv::RunningPathway::Original(), L"Owner Option A: live VP-V -> Original switch sets RunningPathway::Original()");
				// Switch back to VP-V before the next variant.
				const auto backToVp = SnapshotOf(std::string(kQueueText) + "[vpv]\npipeline_original_pathway: off\n");
				const auto backAdv = Vpv::ProfileQueueAdvice::ForSnapshot(*backToVp);
				Assert::IsFalse(Vpv::RunningPathway::Original(), L"Owner Option A: live switch back to VP-V clears Original");
				Assert::IsTrue(backAdv.queue.targetLatencyMs == 267 && backAdv.generalRateFixes);
			}

			// Snapshot precedence negative control: explicit [vpv] off overrides legacy [display] on through UnifiedProfileRuntime.
			const auto precedenceSnapshotVp = SnapshotOf(
				std::string(kPreVp0079QueueText) +
				"[vpv]\npipeline_original_pathway: off\n"
				"[display]\npipeline_original_pathway: on\n");
			const auto precAdv = Vpv::ProfileQueueAdvice::ForSnapshot(*precedenceSnapshotVp);
			Assert::IsFalse(Vpv::RunningPathway::Original(),
				L"precedence negative control: [vpv] off must override legacy [display] on");
			Assert::IsTrue(precAdv.queue.hasTargetLatencyMs && precAdv.queue.targetLatencyMs == 267,
				L"precedence negative control: VP-V queue latency stays active when [vpv] overrides [display]");
			Assert::IsTrue(precAdv.generalRateFixes);

			// 2. Direct BillQueueOnOriginal live switching across all four OriginalPathwayForConfig sections
			//    ([vpv], [vprenderer], [vpvr.display], [display]) + [vpv] off precedence over [vpvr.display] on.
			auto evalBillQueue = [](const char* cfgText, RendererProfileConfig::ResolvedQueue& outQueue,
				Vpv::ProfileQueueAdvice::QueueExtras& outExtras) -> bool
			{
				TempConfig file(cfgText);
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(file.path, ConfigFile::ReadPolicy::Fresh), L"BillQueueOnOriginal fixture loads");
				outQueue = {};
				outQueue.profile = "default";
				outQueue.hasTargetFrames = true;
				outQueue.targetFrames = 3;
				outExtras = {};
				outExtras.hasTargetLatencyMs = true;
				outExtras.targetLatencyMs = 267;
				outExtras.hasLowLatencyPath = true;
				outExtras.lowLatencyPath = true;
				return Vpv::ProfileQueueAdvice::BillQueueOnOriginal(&cfg, outQueue, &outExtras);
			};

			for (const char* origSection : {
				"[vpv]\npipeline_original_pathway: on\n",
				"[vprenderer]\npipeline_original_pathway: On\n",
				"[vpvr.display]\npipeline_original_pathway: on\n",
				"[display]\npipeline_original_pathway: on\n" })
			{
				RendererProfileConfig::ResolvedQueue q{};
				Vpv::ProfileQueueAdvice::QueueExtras ex{};
				Assert::IsTrue(evalBillQueue(origSection, q, ex), L"BillQueueOnOriginal must activate across all 4 pathway sections");
				Assert::IsTrue(ex.hasTargetLatencyMs && ex.targetLatencyMs == 0);
				Assert::IsFalse(ex.lowLatencyPath);
				Assert::IsTrue(q.hasActivePictureLookaheadFrames && q.activePictureLookaheadFrames == 0);
				Assert::IsTrue(Vpv::RunningPathway::Original());

				RendererProfileConfig::ResolvedQueue qBack{};
				Vpv::ProfileQueueAdvice::QueueExtras exBack{};
				Assert::IsFalse(evalBillQueue("[vpv]\npipeline_original_pathway: off\n", qBack, exBack));
				Assert::IsFalse(Vpv::RunningPathway::Original());
				Assert::IsTrue(exBack.hasTargetLatencyMs && exBack.targetLatencyMs == 267 && exBack.lowLatencyPath);
			}

			RendererProfileConfig::ResolvedQueue qPrecedence{};
			Vpv::ProfileQueueAdvice::QueueExtras exPrecedence{};
			Assert::IsFalse(evalBillQueue(
				"[vpv]\npipeline_original_pathway: off\n"
				"[vpvr.display]\npipeline_original_pathway: on\n"
				"[display]\npipeline_original_pathway: on\n", qPrecedence, exPrecedence),
				L"precedence negative control: [vpv] off must override legacy [vpvr.display]/[display] on");
			Assert::IsFalse(Vpv::RunningPathway::Original());
			Assert::IsTrue(exPrecedence.hasTargetLatencyMs && exPrecedence.targetLatencyMs == 267 && exPrecedence.lowLatencyPath);
		}
	};
}
