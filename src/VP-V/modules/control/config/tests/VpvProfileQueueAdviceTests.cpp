// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <VP-V/modules/control/config/VpvProfileQueueAdvice.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>   // the expected depths (the advice header declares only)
#include <VP-V/modules/input/queue_timing/QueueLatency.h>
#include <VP-V/core/DelayBudgetLadder.h>   // CFB-LAT: the standard delay and its plan (DelayBudget::Inputs().budgetMs)
#include <ConfigFile.h>
#include <RendererProfileConfig.h>
#include <UnifiedProfileRuntime.h>
#include <VP-V/tests/SettingsTestSupport.h>

#include <cmath>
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

// CFB-LAT (cf-b-spec.md Job 1; doc 91 C line 16; OD 11-11 ~15:40, OD 11-14 09:05, OD 12-05 10:18): on the VP-V pathway a
// queue with no target_latency_ms anywhere runs the STANDARD total delay (full strength, 250 ms tier), derived from
// DelayBudget::Inputs().budgetMs exactly as TdV2Scheduler.h derives kDefaultQueueBudgetMs; AVR-safe = 4/5 of it (a ceiling).
// An explicit value wins (0 = Off), a variant with its own target_frames switches the inherited delay off, the low-latency
// path sends no budget, and the Original pathway stays Bill's queue bit for bit.
// Old-code (953515e85) failure for every VP-V test here: an unset target_latency_ms resolves to Off
// (hasTargetLatencyMs false, targetLatencyMs 0), so the budget the sync sends is 0, not the standard.
namespace
{
	int StandardDelayMs() { return static_cast<int>(std::lround(DelayBudget::Inputs().budgetMs)); }
	int AvrSafeDelayMs() { return static_cast<int>(std::lround((4.0 / 5.0) * DelayBudget::Inputs().budgetMs)); }

	// The budget the GUI host's sync sends the renderer (VpvGuiHost.cpp, the SetQueueDelayBudget sync after ForSnapshot):
	// none on the Original pathway or the low-latency path, else the resolved delay when it is above 0. The sync itself
	// is GUI code outside this DLL; this states its rule so each test proves the inputs it reads.
	int BudgetTheSyncSends(const Vpv::ProfileQueueAdvice::QueueExtras& q, bool originalPathway)
	{
		if (originalPathway || q.lowLatencyPath || !q.hasTargetLatencyMs || q.targetLatencyMs <= 0)
			return 0;
		return q.targetLatencyMs;
	}

	bool ResolvesOff(const Vpv::ProfileQueueAdvice::QueueExtras& q)
	{
		return !q.hasTargetLatencyMs || q.targetLatencyMs == 0;
	}

	Vpv::ProfileQueueAdvice::QueueExtras ExtrasOf(const std::string& text, const char* profile)
	{
		TempConfig file(text.c_str());
		ConfigFile config;
		Assert::IsTrue(config.Load(file.path, ConfigFile::ReadPolicy::Fresh), L"the CFB-LAT fixture loads");
		return Vpv::ProfileQueueAdvice::ResolveQueueExtras(config, profile);
	}

	std::wstring Ms(const wchar_t* what, int got, int want)
	{
		return std::wstring(what) + L": got " + std::to_wstring(got) + L" ms, want " + std::to_wstring(want) + L" ms";
	}

	// Bill's default queue with his own target_frames (the shipped shape) and one without any target.
	const char* const kUnsetWithFrames = "[general]\nrenderer: VP Renderer\n[queue]\ntarget_frames: 3\n";
	const char* const kUnsetNoFrames = "[general]\nrenderer: VP Renderer\n[queue]\nqueue_size: 32\n";
	const char* const kOriginalOn = "[vpv]\npipeline_original_pathway: on\n";
}

namespace VideoProcessorTest
{
	TEST_CLASS(VpvQueueStandardDelayTests)
	{
	public:
		// (a) VP-V, nothing set: the snapshot advice (the production route) resolves the standard delay and the sync sends it.
		// Old code: hasTargetLatencyMs false / 0 ms, budget sent 0.
		TEST_METHOD(UnsetDelayOnVpvResolvesToTheStandard)
		{
			const int standard = StandardDelayMs();
			Assert::IsTrue(standard > 0, L"the standard delay derived from DelayBudget::Inputs() is not positive");
			for (const char* text : { kUnsetWithFrames, kUnsetNoFrames })
			{
				LatchReset unlatched;
				const auto vp = SnapshotOf(text);
				const auto adv = Vpv::ProfileQueueAdvice::ForSnapshot(*vp);
				Assert::IsFalse(adv.originalPathway, L"the fixture is not on the VP-V pathway");
				Assert::IsTrue(adv.queue.hasTargetLatencyMs, L"unset target_latency_ms on VP-V resolved to no delay (Off)");
				Assert::AreEqual(standard, adv.queue.targetLatencyMs, Ms(L"unset delay on VP-V", adv.queue.targetLatencyMs, standard).c_str());
				Assert::IsFalse(adv.queue.lowLatencyPath, L"the default queue took the low-latency path");
				Assert::AreEqual(standard, BudgetTheSyncSends(adv.queue, adv.originalPathway), L"the budget sent is not the standard");
				// One rule for every reader: the profile resolver agrees with the snapshot.
				const auto direct = ExtrasOf(text, vp->queue.profile.c_str());
				Assert::IsTrue(direct.hasTargetLatencyMs && direct.targetLatencyMs == standard,
					Ms(L"ResolveQueueExtras disagrees with ForSnapshot", direct.targetLatencyMs, standard).c_str());
			}
			// Negative control (passes on old and new code): the same fixture with a value reaches the resolver.
			LatchReset unlatched;
			const auto set = SnapshotOf(std::string(kUnsetWithFrames) + "target_latency_ms: 120\n");
			const auto setAdv = Vpv::ProfileQueueAdvice::ForSnapshot(*set);
			Assert::IsTrue(setAdv.queue.hasTargetLatencyMs && setAdv.queue.targetLatencyMs == 120, L"control: an explicit value was not read");
		}

		// (a) The budget sent plans the DelayBudget queue of the standard at 23.976 / 25 / 29.97 / 50 / 59.94 on a 60 Hz
		// display (the budget path, which floors: IN-L2 closed by default). Old code: budget 0 -> no feasible plan.
		TEST_METHOD(StandardBudgetPlansTheDelayBudgetQueueAtEveryRate)
		{
			LatchReset unlatched;
			const auto vp = SnapshotOf(kUnsetWithFrames);
			const auto adv = Vpv::ProfileQueueAdvice::ForSnapshot(*vp);
			const int sent = BudgetTheSyncSends(adv.queue, adv.originalPathway);
			DelayBudget::Model display;
			display.refreshHz = 60.0;
			for (const double fps : { 24000.0 / 1001.0, 25.0, 30000.0 / 1001.0, 50.0, 60000.0 / 1001.0 })
			{
				const DelayBudget::Plan want = DelayBudget::Compute(DelayBudget::InputsFor(DelayBudget::Inputs().budgetMs, fps, display));
				// Control: the expectation is a real queue (not 0 == 0), at least the ladder floor.
				Assert::IsTrue(want.feasible && want.queueFrames >= DelayBudget::kMinimumDepth, L"control: the standard is infeasible here");
				const DelayBudget::Plan got = DelayBudget::Compute(DelayBudget::InputsFor(static_cast<double>(sent), fps, display));
				const std::wstring at = L" at " + std::to_wstring(fps) + L" fps: got " + std::to_wstring(got.queueFrames) +
					L" frames, want " + std::to_wstring(want.queueFrames);
				Assert::IsTrue(got.feasible, (L"no feasible plan from the budget sent" + at).c_str());
				Assert::AreEqual(want.queueFrames, got.queueFrames, (L"queue frames" + at).c_str());
				Assert::AreEqual(want.queueTargetFrames, got.queueTargetFrames, (L"queue target frames" + at).c_str());
				Assert::AreEqual(want.holdMs, got.holdMs, 1e-9, (L"hold" + at).c_str());
			}
		}

		// (b) An explicit value wins: 0 = Off, the AVR-safe value is kept as written. Old code fails the unset control only.
		TEST_METHOD(ExplicitDelayWinsOverTheStandard)
		{
			const int standard = StandardDelayMs();
			const int avrSafe = AvrSafeDelayMs();
			Assert::IsTrue(avrSafe > 0 && avrSafe < standard, L"AVR-safe is not below the standard");
			LatchReset unlatched;
			{
				const auto unset = Vpv::ProfileQueueAdvice::ForSnapshot(*SnapshotOf(kUnsetWithFrames));
				Assert::AreEqual(standard, BudgetTheSyncSends(unset.queue, unset.originalPathway), L"control: unset is not the standard");
			}
			{
				const auto off = Vpv::ProfileQueueAdvice::ForSnapshot(*SnapshotOf(std::string(kUnsetWithFrames) + "target_latency_ms: 0\n"));
				Assert::IsTrue(off.queue.hasTargetLatencyMs && off.queue.targetLatencyMs == 0, L"explicit 0 is not Off");
				Assert::AreEqual(0, BudgetTheSyncSends(off.queue, off.originalPathway), L"explicit 0 still sends a budget");
			}
			{
				const auto safe = Vpv::ProfileQueueAdvice::ForSnapshot(
					*SnapshotOf(std::string(kUnsetWithFrames) + "target_latency_ms: " + std::to_string(avrSafe) + "\n"));
				Assert::IsTrue(safe.queue.hasTargetLatencyMs, L"the explicit AVR-safe value was dropped");
				Assert::AreEqual(avrSafe, safe.queue.targetLatencyMs, Ms(L"explicit AVR-safe", safe.queue.targetLatencyMs, avrSafe).c_str());
				Assert::AreEqual(avrSafe, BudgetTheSyncSends(safe.queue, safe.originalPathway), L"the explicit value is not the budget sent");
			}
		}

		// (b) F100 (AUDIT-3-8-A §5 granted): non-low-latency variants (Game, Legacy, Hdr) inherit the standard delay
		// even when setting target_frames / steady_reserve_frames; a low-latency variant sends 0.
		TEST_METHOD(VariantWithOwnTargetFramesSwitchesTheStandardOff)
		{
			const int standard = StandardDelayMs();
			const std::string text = std::string(kUnsetWithFrames) +
				"[queue.Game]\nqueue_size: 2\ntarget_frames: 1\n[queue.Legacy]\nqueue_size: 4\nsteady_reserve_frames: 2\n"
				"[queue.Hdr]\nqueue_size: 8\n[queue.LowLat]\nqueue_size: 2\ntarget_frames: 1\nlow_latency_path: on\n";
			const auto game = ExtrasOf(text, "game");
			Assert::IsTrue(game.hasTargetLatencyMs && game.targetLatencyMs == standard,
				Ms(L"Game variant keeps standard delay", game.targetLatencyMs, standard).c_str());
			Assert::AreEqual(standard, BudgetTheSyncSends(game, false), L"Game variant sends standard delay");
			const auto legacy = ExtrasOf(text, "legacy");
			Assert::IsTrue(legacy.hasTargetLatencyMs && legacy.targetLatencyMs == standard,
				Ms(L"Legacy variant keeps standard delay", legacy.targetLatencyMs, standard).c_str());
			Assert::AreEqual(standard, BudgetTheSyncSends(legacy, false), L"Legacy variant sends standard delay");
			const auto hdr = ExtrasOf(text, "hdr");
			Assert::IsTrue(hdr.hasTargetLatencyMs && hdr.targetLatencyMs == standard,
				Ms(L"a variant without its own target did not inherit the standard", hdr.targetLatencyMs, standard).c_str());
			Assert::AreEqual(standard, BudgetTheSyncSends(hdr, false), L"the inheriting variant does not send the standard");
			const auto lowLat = ExtrasOf(text, "lowlat");
			Assert::IsTrue(lowLat.lowLatencyPath, L"low_latency_path: on variant activates low-latency path");
			Assert::AreEqual(0, BudgetTheSyncSends(lowLat, false), L"low-latency variant sends 0");
		}

		// (b) The low-latency path keeps budget 0 (explicit on, and the Low_Latency name default); the same shape without
		// it sends the standard. Old code fails the control (0 sent).
		TEST_METHOD(LowLatencyPathSendsNoBudget)
		{
			const int standard = StandardDelayMs();
			const std::string text = std::string(kUnsetWithFrames) +
				"[queue.Fast]\nqueue_size: 2\nlow_latency_path: on\n[queue.Low_Latency]\nqueue_size: 2\n[queue.Slow]\nqueue_size: 2\n";
			for (const char* name : { "fast", "low_latency" })
			{
				const auto low = ExtrasOf(text, name);
				Assert::IsTrue(low.hasLowLatencyPath && low.lowLatencyPath, L"the low-latency path is not on");
				Assert::AreEqual(0, BudgetTheSyncSends(low, false), L"the low-latency path sends a budget");
			}
			const auto slow = ExtrasOf(text, "slow");
			Assert::IsFalse(slow.lowLatencyPath, L"control: the regular variant took the low-latency path");
			Assert::AreEqual(standard, BudgetTheSyncSends(slow, false), L"control: the same queue off the low-latency path does not send the standard");
		}

		// (c) GUARD (passes on old and new code): the Original pathway with nothing set is Bill's queue - target 0,
		// no low-latency path, look-ahead 0, no motion depth, no rate fixes, no budget, Bill's 3 frames at every rate.
		TEST_METHOD(OriginalPathwayUnsetDelayStaysBillsQueue)
		{
			LatchReset unlatched;
			const auto original = SnapshotOf(std::string(kUnsetWithFrames) + kOriginalOn);
			const auto adv = Vpv::ProfileQueueAdvice::ForSnapshot(*original);
			const auto& q = original->queue;
			Assert::IsTrue(adv.originalPathway, L"the fixture is not on the Original pathway");
			Assert::IsTrue(q.hasTargetFrames && q.targetFrames == 3, L"Bill's target_frames changed");
			Assert::IsTrue(adv.queue.hasTargetLatencyMs && adv.queue.targetLatencyMs == 0, L"a delay reaches the Original pathway");
			Assert::IsTrue(adv.queue.hasLowLatencyPath && !adv.queue.lowLatencyPath, L"the low-latency path reaches the Original pathway");
			Assert::IsTrue(adv.hasActivePictureLookaheadFrames && adv.activePictureLookaheadFrames == 0, L"the look-ahead is not Bill's 0");
			Assert::AreEqual(size_t(0), adv.lookAheadQueueFrames, L"motion look-ahead depth on the Original pathway");
			Assert::IsFalse(adv.generalRateFixes, L"general-rate fixes on the Original pathway");
			Assert::AreEqual(0, BudgetTheSyncSends(adv.queue, adv.originalPathway), L"a budget is sent on the Original pathway");
			for (const double hz : { 24000.0 / 1001.0, 25.0, 30000.0 / 1001.0, 50.0, 60000.0 / 1001.0 })
			{
				// Even a standard base latency (the startup state on VP-V) cannot leak through the neutralised extras.
				const QueueLatency::TargetDecision d = QueueLatency::ResolveTargetFrames(adv.queue.hasTargetLatencyMs, adv.queue.targetLatencyMs,
					q.hasTargetFrames, q.targetFrames, StandardDelayMs(), q.targetFrames, hz, adv.generalRateFixes);
				Assert::AreEqual(size_t(3), d.frames, L"the Original pathway's target is not Bill's 3 frames");
				Assert::IsFalse(d.fromLatency, L"the Original pathway's target came from a time");
			}
			// Direct BillQueueOnOriginal on the same unset file: neutralised the same way.
			TempConfig file((std::string(kUnsetWithFrames) + kOriginalOn).c_str());
			ConfigFile cfg;
			Assert::IsTrue(cfg.Load(file.path, ConfigFile::ReadPolicy::Fresh), L"the Original fixture loads");
			RendererProfileConfig::ResolvedQueue bq{};
			bq.hasTargetFrames = true;
			bq.targetFrames = 3;
			Vpv::ProfileQueueAdvice::QueueExtras ex{};
			Assert::IsTrue(Vpv::ProfileQueueAdvice::BillQueueOnOriginal(&cfg, bq, &ex), L"BillQueueOnOriginal did not see the Original pathway");
			Assert::IsTrue(ex.hasTargetLatencyMs && ex.targetLatencyMs == 0 && !ex.lowLatencyPath, L"BillQueueOnOriginal left a VP-V queue key");
			Assert::IsTrue(bq.hasTargetFrames && bq.targetFrames == 3, L"BillQueueOnOriginal changed Bill's target_frames");
			Assert::IsTrue(bq.hasActivePictureLookaheadFrames && bq.activePictureLookaheadFrames == 0, L"BillQueueOnOriginal look-ahead is not 0");
			// Negative control: the neutralising is what zeroes it - an explicit VP-V value is read on the VP-V pathway.
			const auto vp = Vpv::ProfileQueueAdvice::ForSnapshot(*SnapshotOf(std::string(kUnsetWithFrames) + "target_latency_ms: 120\n"));
			Assert::IsTrue(!vp.originalPathway && vp.queue.targetLatencyMs == 120, L"control: the VP-V pathway lost its explicit value");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InvalidLookaheadReportsInvalidChoiceAndValidateLoadedSidecarQueueSurvivesReload)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InvalidLookaheadReportsInvalidChoiceAndValidateLoadedSidecarQueueSurvivesReload)
		{
			struct SessionResetGuard
			{
				~SessionResetGuard() { InvalidChoice::ResetSessionForTests(); }
			} resetGuard;
			InvalidChoice::ResetSessionForTests();

			// 1. Negative control: valid active_picture_lookahead_frames (3 and auto) emit zero InvalidChoice notices.
			{
				const auto validSnap = SnapshotOf(
					"[general]\nrenderer: VP Renderer\n"
					"[queue.normal]\nqueue_size: 32\ntarget_frames: 4\nactive_picture_lookahead_frames: 3\n");
				const auto advValid = Vpv::ProfileQueueAdvice::ForSnapshot(*validSnap);
				Assert::IsTrue(advValid.hasActivePictureLookaheadFrames && advValid.activePictureLookaheadFrames == 3u);
				Assert::AreEqual(size_t(0), InvalidChoice::SessionCount(),
					L"negative control: valid active_picture_lookahead_frames must emit zero InvalidChoice notices");
			}

			// 2. Out-of-range / malformed active_picture_lookahead_frames in vpv.cfg sidecar emits InvalidChoice::Report naming retained fallback.
			{
				const char* billHost =
					"[general]\nrenderer: VP Renderer\n"
					"[queue.normal]\nqueue_size: 32\ntarget_frames: 4\n";
				const char* vpvBad =
					"[queue.normal]\nactive_picture_lookahead_frames: 99\n";
				SettingsTestSupport::ScopedSplitConfigDir badDir("vpq_bad_la", billHost, vpvBad);
				ConfigFile badHostCfg;
				Assert::IsTrue(badHostCfg.Load(badDir.hostPath, ConfigFile::ReadPolicy::Fresh), L"bad host fixture loads");
				UnifiedProfileRuntime::Runtime badRuntime;
				std::string badErr;
				Assert::IsTrue(badRuntime.Initialize(badHostCfg, {}, badErr), std::wstring(badErr.begin(), badErr.end()).c_str());
				const auto badSnap = badRuntime.GetSnapshot();
				Assert::IsTrue(static_cast<bool>(badSnap), L"no bad snapshot");
				const auto advBad = Vpv::ProfileQueueAdvice::ForSnapshot(*badSnap);
				Assert::IsFalse(advBad.hasActivePictureLookaheadFrames);
				Assert::AreEqual(size_t(1), InvalidChoice::SessionCount(),
					L"invalid active_picture_lookahead_frames must report visibly via InvalidChoice::Report");
				const std::string text = InvalidChoice::SessionText();
				Assert::IsTrue(text.find("active_picture_lookahead_frames") != std::string::npos &&
					text.find("'99'") != std::string::npos &&
					text.find("using 'auto'") != std::string::npos,
					L"InvalidChoice text must name active_picture_lookahead_frames, '99', and retained 'auto'");

				// 3. Simulating OnSettingsLoaded ResetSession() + ValidateLoadedSidecarQueue re-populates [queue.*] InvalidChoice.
				ConfigFile vpvCfg;
				bool usedLegacy = false;
				Assert::IsTrue(Vpv::SidecarConfig::LoadEffective(*badSnap->configuration, vpvCfg, &usedLegacy));
				InvalidChoice::ResetSessionForTests();
				Assert::AreEqual(size_t(0), InvalidChoice::SessionCount());
				Vpv::ProfileQueueAdvice::ValidateLoadedSidecarQueue(
					vpvCfg, *badSnap->configuration, usedLegacy, badSnap->queue.profile,
					badSnap->variables.ExpressionLookup());
				Assert::AreEqual(size_t(1), InvalidChoice::SessionCount(),
					L"ValidateLoadedSidecarQueue must re-report [queue.*] InvalidChoice after OnSettingsLoaded ResetSession");
			}
		}
	};
}
