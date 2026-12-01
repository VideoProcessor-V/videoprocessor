// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// W6-1 (S-3a Scheduler Default ON + P-11 Demand-Raising + L-03 Bundle Rebuild ClearHost):
//   1. DefaultOn1080pAnd4kSteadyStateNeverDropsAndShedsOptionalFillFirst:
//      Exercises default config ("": no analysis_lane=on, no resync_event=on, no frame_analysis_store=on)
//      at 1080p (1920x1080 @ 23.976 Hz) and 4K (3840x2160 @ 59.94 Hz):
//      - Verifies P-11 demand-raises BOTH SourceFrameTap::StoreDemanded ("analysis_lane") and
//        ResyncExtension::SealDemanded (shadow.Driving() == true) without flipping [vpv] config defaults.
//      - Verifies P1/P4 core products are produced at full 1080p and 4K dimensions with 0 faults.
//      - Drives sustained overload through SkeletonModule::OnAfterPresent + OverloadArbiter + Presenter:
//        verifies strict IC-2 R7 shedding order None -> FillOff -> TdStepDown -> ExtrasStepDown,
//        core work never dropped, managedDrops == 0, and clean recovery back to None after 5 s/step under budget.
//      - Mandatory same-input negative control: identical workload trace with overload arbitration disabled
//        (optional fill + TD + extras never shed) suffers sustained frame deadline misses (unmanagedDrops > 0).
//   2. OriginalPathwayStartsZeroThreadsAndZeroDemand:
//      Verifies Original pathway stays 100% inert even with analysis_lane defaulting ON (0 HostStates,
//      0 worker threads, 0 store/seal demand, 0 status/fallback lines), including SettingsApplied(1) -> GpuCreated,
//      live Original -> VP-V -> Original round-trip, explicit analysis_lane=off override, explicit resync_event=shadow
//      preservation, and hard default-OFF boundaries (camera_link, skeleton_gpu_gap).
//   3. RapidCreateDestroyJoinsCleanlyTenTimes:
//      10x rapid SkeletonModule create -> real worker threads active -> frames -> GpuReleased -> destroy
//      with zero hangs, zero contained faults, and clean demand withdrawal.
//   4. BundleRebuildClearsCodingEvidenceGpuRegistryL03:
//      Verifies Wave 5 carry-forward L-03: dimension-driven Bundle rebuild calls CodingEvidence::GpuRegistry::ClearHost
//      for the rebuilt host while preserving another host's entries (K#9 isolation).
// CPU only; every test method tagged Category = Cpu.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

#include <VP-V/core/AnalysisLane.h>
#include <VP-V/core/OverloadOrder.h>
#include <VP-V/core/PostPresentSpare.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/control/skeleton/SkeletonSettings.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <VP-V/modules/output/presentation/RenderAheadPolicy.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SchedulerNeverDropsTestsNs
{
	namespace RE = RendererExtension;
	namespace Tap = VpFrameAnalysis::SourceFrameTap;
	using Vpv::Resync::ResyncExtension;
	using Vpv::Skeleton::SkeletonModule;
	using VpSkeleton::SourceFrameView;

	// OD 11-29 (1): analysis_lane is off by default; these tests exercise the lane, so each states analysis_lane=on.
	const char* const kLaneOn = "[vpv.skeleton]\nanalysis_lane=on\n";

	struct TempCfg
	{
		std::string path;
		explicit TempCfg(const std::string& text)
		{
			static std::atomic<int> counter{ 0 };
			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			path = std::string(dir) + "vp-sched-never-drops-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(counter++) + ".cfg";
			std::ofstream out(path, std::ios::binary | std::ios::trunc);
			out << text;
		}
		~TempCfg() { std::remove(path.c_str()); }
		Vpv::Skeleton::ConfigLoader Loader() const
		{
			const std::string p = path;
			return [p](ConfigFile& c) { return c.Load(p, ConfigFile::ReadPolicy::Fresh); };
		}
	};

	struct FakeRenderer
	{
		VpResync::Shadow resync;
		VpResync::Drive resyncDrive;
		Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
	};

	struct HostTeardownGuard
	{
		SkeletonModule& sk;
		std::vector<const void*> hosts;
		~HostTeardownGuard()
		{
			RE::LifecycleFacts f;
			f.kind = RE::Lifecycle::GpuReleased;
			for (const void* h : hosts)
			{
				if (h)
				{
					f.host = h;
					sk.OnLifecycle(f);
				}
			}
		}
	};

	bool HasSubstring(const std::vector<std::string>& lines, const char* needle)
	{
		for (const std::string& line : lines)
			if (line.find(needle) != std::string::npos)
				return true;
		return false;
	}

	bool HasReasonId(const std::vector<std::string>& lines, const char* id)
	{
		const std::string prefix = std::string(id) + ": ";
		for (const std::string& line : lines)
			if (line.compare(0, prefix.size(), prefix) == 0)
				return true;
		return false;
	}

	void SendLife(SkeletonModule& sk, const void* host, RE::Lifecycle kind, int code = 0, double value = 0.0)
	{
		RE::LifecycleFacts f;
		f.host = host;
		f.kind = kind;
		f.code = code;
		f.value = value;
		sk.OnLifecycle(f);
	}

	void SendResyncSettings(ResyncExtension& resync, const void* host, const char* mode, int originalCode = 0)
	{
		RE::LifecycleFacts f;
		f.host = host;
		f.kind = RE::Lifecycle::SettingsApplied;
		f.subject = mode;
		f.code = originalCode;
		f.value = 0.0;
		resync.OnLifecycle(f);
	}

	void SendFlush(ResyncExtension& resync, SkeletonModule& sk, const void* host, uint64_t generation = 1)
	{
		RE::QueueFacts q;
		q.host = host;
		q.kind = RE::QueueEvent::Flush;
		q.generation = generation;
		q.frames = 8;
		q.text = "start";
		resync.OnQueue(q);
		sk.OnQueue(q);
	}

	TEST_CLASS(SchedulerNeverDropsTests)
	{
	public:
		// W6-1: 1080p (23.976 Hz) + 4K (59.94 Hz) steady-state never-drops under default-ON scheduler
		// with P-11 auto-demand-raising, OverloadArbiter shedding order, recovery, and same-input negative control.
		BEGIN_TEST_METHOD_ATTRIBUTE(DefaultOn1080pAnd4kSteadyStateNeverDropsAndShedsOptionalFillFirst)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DefaultOn1080pAnd4kSteadyStateNeverDropsAndShedsOptionalFillFirst)
		{
			struct FormatCase
			{
				const wchar_t* label;
				uint32_t width;
				uint32_t height;
				double hz;
				int64_t ticksPerSec;
			};
			const FormatCase cases[] = {
				{ L"1080p23.976", 1920u, 1080u, 24000.0 / 1001.0, 24000 },
				{ L"4K59.94",     3840u, 2160u, 60000.0 / 1001.0, 60000 },
			};

			const unsigned long long faultsBefore = SkeletonModule::ContainedFaults();

			for (const FormatCase& fc : cases)
			{
				const double periodMs = 1000.0 / fc.hz;
				const uint64_t periodUs = static_cast<uint64_t>(std::llround(periodMs * 1000.0));
				uint64_t clockUs = 1000000ull;

				// OD 11-29 (1): analysis_lane is off by default, so the lane is switched on explicitly; still NO
				// resync_event=on and NO frame_analysis_store=on (P-11 raises both demands from the lane alone).
				TempCfg cfg("[vpv.skeleton]\nanalysis_lane=on\n");
				SkeletonModule sk(cfg.Loader(), [&clockUs]() { return clockUs; });
				VpSkeleton::CardProfile card;   // unit test has no render device: supply a card profile with room for the lane (cf. SkeletonModuleTests)
				card.vramBudgetBytes = 1ull << 30;
				card.systemRamFreeBytes = 1ull << 30;
				card.uploadGBps = 10.0;
				sk.SetCardForTesting(card);
				sk.SetWorkerThreadsForTesting(false);
				ResyncExtension resync;
				FakeRenderer rend;
				const void* host = &rend;
				HostTeardownGuard guard{ sk, { host } };

				// Default resync_event=off on VP-V pathway; P-11 must demand-raise it automatically.
				SendResyncSettings(resync, host, "off", 0);
				Assert::IsFalse(rend.resync.Driving(), L"resync starts off before skeleton activates");

				SendLife(sk, host, RE::Lifecycle::GpuCreated);
				SendLife(sk, host, RE::Lifecycle::SettingsApplied, 0);
				SendFlush(resync, sk, host, 1);

				// P-11 invariants: default analysis_lane=on demand-raises BOTH store and FrameSeal.
				Assert::IsTrue(sk.Active(host), fc.label);
				std::string storeReason;
				Assert::IsTrue(Tap::StoreDemanded(host, &storeReason), L"P-11: default ON raises source store demand");
				Assert::AreEqual(std::string("analysis_lane"), storeReason);
				Assert::IsTrue(ResyncExtension::SealDemanded(host), L"P-11: default ON raises ResyncExtension seal demand");
				const auto resyncState = ResyncExtension::LookupFor(host);
				Assert::IsTrue(resyncState != nullptr && resyncState->Sealing(), L"P-11 / BLK-01: ResyncExtension seals FrameSeal without resync_event=on cfg");
				Assert::IsFalse(rend.resync.Driving(), L"BLK-01: seal demand must NOT drive ResyncDrive readers while resync_event=off");

				// Single-frame luma buffer at the real format dimensions (1080p or 4K), 10-bit studio gradient.
				std::vector<uint16_t> luma(size_t(fc.width) * size_t(fc.height), 512u);
				for (uint32_t y = 0; y < fc.height; ++y)
					luma[size_t(y) * fc.width + (y % fc.width)] = static_cast<uint16_t>(64u + ((y * 7u) & 511u));

				auto deliver = [&](uint64_t seq)
				{
					SourceFrameView v;
					v.seq = seq;
					v.luma = luma.data();
					v.width = fc.width;
					v.height = fc.height;
					v.strideSamples = fc.width;
					v.msbShift = 6;
					Tap::Deliver(host, v);
				};

				sk.SetTdFullTier(host, 1);
				RenderAhead::Presenter presenter;
				for (int i = 0; i < 12; ++i)
				{
					const double t = 0.2 + i * 0.02;
					presenter.newFrameCost.Add(t, periodMs * 0.70);
					presenter.extraCostOwn.Add(t, periodMs * 0.020);
					presenter.estimateCost.Add(t, periodMs * 0.005);
				}

				// Budget law fractions derived from RenderBudget's 10% headroom (usable = 0.90 * period):
				// Optional workloads sum to 0.070 * period (fill 0.030 + TD 0.025 + extras 0.015).
				const double fillCostMs = periodMs * 0.030;
				const double tdCostMs = periodMs * 0.025;
				const double extrasCostMs = periodMs * 0.015;

				const int healthyFrames = 24;
				const int overloadFrames = static_cast<int>(std::ceil(7.8 * fc.hz));   // 7.8 s -> FillOff, TdStepDown, ExtrasStepDown (before CoreDeferred)
				const int recoveryFrames = static_cast<int>(std::ceil(16.5 * fc.hz));  // 16.5 s -> 3 steps x 5.0 s back to None
				const int totalFrames = healthyFrames + overloadFrames + recoveryFrames;

				std::vector<VpSkeleton::OverloadStep> stepSequence;
				int managedDrops = 0;
				int unmanagedDrops = 0;
				int coreServed = 0;
				int coreP1PublishedDuringOverload = 0;
				int optionalFillJobsExecutedHealthy = 0;
				int optionalFillJobsExecutedDuringFillOff = 0;
				int optionalFillJobsDeclinedDuringFillOff = 0;
				int optionalFillJobsExecutedAfterRecovery = 0;
				int coreStepsExecutedDuringOverload = 0;
				bool fillShedObserved = false;
				bool tdShedObserved = false;
				bool extrasShedObserved = false;
				bool lastFrameRanOptionalFill = true;
				uint8_t lastFrameTdTier = 1u;
				bool lastFrameRanExtras = true;

				for (int i = 0; i < totalFrames; ++i)
				{
					const int64_t seq = int64_t(i) + 1;
					const uint64_t beginUs = 1000000ull + uint64_t(i) * periodUs;

					// Pure time-indexed external core render load (identical for managed scheduler and unmanaged negative control).
					double baseCoreMs = periodMs * 0.70;
					if (i >= healthyFrames && i < healthyFrames + overloadFrames)
					{
						const double tOvSec = static_cast<double>(i - healthyFrames) / fc.hz;
						if (tOvSec < 3.0)
							baseCoreMs = periodMs * 0.925;   // > 0.90*P usable, 0.925+0.070 = 0.995*P < P (FillOff engages ~2.1-2.3 s)
						else if (tOvSec < 5.2)
							baseCoreMs = periodMs * 0.950;   // FillOff shed -> 0.990*P < P; unmanaged -> 1.020*P > P (DROP)
						else if (tOvSec < 7.2)
							baseCoreMs = periodMs * 0.970;   // FillOff + TdStepDown -> 0.985*P < P; unmanaged -> 1.040*P > P (DROP)
						else
							baseCoreMs = periodMs * 0.985;   // FillOff + TdStepDown + ExtrasStepDown -> 0.985*P < P; unmanaged -> 1.055*P > P (DROP)
					}
					else if (i >= healthyFrames + overloadFrames)
					{
						baseCoreMs = periodMs * 0.40;        // well below 0.81*P (u < 0.90) -> recovery
					}

					// Closed-loop frame cost driven from ACTUAL previous-frame lane/consumer execution outcomes
					// (never test-local re-evaluation of OverloadState flags):
					const double activeFillMs = lastFrameRanOptionalFill ? fillCostMs : 0.0;
					const double activeTdMs = (lastFrameTdTier > 0u) ? tdCostMs : 0.0;
					const double closedLoopNewFrameMs = baseCoreMs + activeFillMs + activeTdMs;
					const uint64_t renderUs = static_cast<uint64_t>(std::llround(closedLoopNewFrameMs * 1000.0));

					RE::IngressContext ic;
					ic.host = host;
					ic.seq = seq;
					ic.queueGeneration = 1;
					ic.stateKey = 0x1000;
					ic.formatKey = 7;
					ic.frameCounter = seq;
					ic.timestamp = seq * 1001;
					ic.ticksPerSecond = fc.ticksPerSec;
					ic.measuredRateHz = fc.hz;
					resync.OnIngress(ic);

					if (seq == 1)
						deliver(1);
					deliver(uint64_t(seq) + 1u);

					clockUs = beginUs;
					RE::FrameContext ec;
					ec.host = host;
					ec.phase = RE::FramePhase::Entrance;
					ec.seq = seq;
					ec.captureRateHz = fc.hz;
					resync.OnFrame(ec);
					sk.OnFrame(ec);

					RE::FrameContext bc;
					bc.host = host;
					bc.phase = RE::FramePhase::Begin;
					bc.seq = seq;
					resync.OnFrame(bc);
					Assert::IsFalse(sk.OnFrame(bc));

					VpSkeleton::AnalysisLane* lane = sk.LaneOf(host);
					Assert::IsNotNull(lane, fc.label);

					// Keep CPU product kP4SourceStats in the live lane's optional Fill-class list across any
					// EnsureGraph rebuilds (e.g. TdStepDown), while SkeletonModule::OnAfterPresent remains the
					// sole controller of optionalFillsAllowed_, so both ApplyRegulator (shedOptional) and
					// RunAheadNowAt (FillOff decline) are exercised by real CPU job execution on every frame
					// while core kP1HalfLuma keeps running.
					lane->SetOptionalFillProducts({
						VpSkeleton::kP10GrainSplit,
						VpSkeleton::kP11RegionBlockStats,
						VpSkeleton::kP12LightLevel,
						VpSkeleton::kP4SourceStats
					});

					if (seq == 1)
					{
						// Verify real Bundle at full 1080p / 4K dimensions.
						const VpSkeleton::Dims d = sk.DimsOf(host);
						Assert::AreEqual(fc.width, d.width, fc.label);
						Assert::AreEqual(fc.height, d.height, fc.label);

						std::vector<std::string> lines, fallbacks;
						RE::Context sc; sc.host = host;
						sk.OnStatus(sc, RE::StatusKind::Lines, lines, nullptr, nullptr);
						sk.OnStatus(sc, RE::StatusKind::Fallbacks, fallbacks, nullptr, nullptr);
						Assert::IsFalse(HasSubstring(lines, "waiting: resync_event=on required") || HasSubstring(fallbacks, "waiting: resync_event=on required"),
							L"P-11 must eliminate waiting: resync_event=on required under default config");
						Assert::IsFalse(HasSubstring(lines, "no source frames") || HasSubstring(fallbacks, "no source frames"),
							L"P-11 must deliver source frames under default config");
					}

					clockUs = beginUs + renderUs;
					RE::FrameContext ac;
					ac.host = host;
					ac.phase = RE::FramePhase::AfterRender;
					ac.seq = seq;
					Assert::IsFalse(sk.OnFrame(ac));

					const double nowSec = static_cast<double>(clockUs) / 1e6;
					presenter.newFrameCost.Add(nowSec, closedLoopNewFrameMs);
					presenter.extraCostOwn.Add(nowSec, extrasCostMs);
					presenter.estimateCost.Add(nowSec, periodMs * 0.005);

					RenderAhead::PresenterGateFrame gf;
					gf.sourcePeriod = 1.0 / fc.hz;
					gf.displayPeriod = 1.0 / 120.0;
					gf.maxExtras = 2;
					presenter.UpdateGate(nowSec, gf);

					RE::FrameContext apc;
					apc.host = host;
					apc.seq = seq;
					apc.phase = RE::FramePhase::AfterPresent;
					RE::PresentContext pc;
					pc.kind = RE::AfterPresentKind::AfterLastExtra;
					pc.rendered = true;
					pc.submitted = true;
					pc.presenter = &presenter;
					pc.now = nowSec;
					sk.OnAfterPresent(apc, pc);

					const VpSkeleton::OverloadState* ov = sk.OverloadStateOf(host);
					Assert::IsNotNull(ov, fc.label);
					if (stepSequence.empty() || stepSequence.back() != ov->step)
						stepSequence.push_back(ov->step);

					if (ov->step == VpSkeleton::OverloadStep::FillOff)
					{
						fillShedObserved = true;
						Assert::IsFalse(VpSkeleton::FillAllowed(*ov), L"FillOff sheds optional fill");
						Assert::IsTrue(VpSkeleton::ExtrasAllowed(*ov), L"FillOff keeps extras allowed");
						Assert::IsTrue(sk.OverloadFillNoticeOf(host).find("grain split") != std::string::npos,
							L"FillOff names admitted optional fill product visibly");
					}
					else if (ov->step == VpSkeleton::OverloadStep::TdStepDown)
					{
						tdShedObserved = true;
						Assert::AreEqual(uint8_t(0), ov->tdTier, L"TdStepDown reduces TD tier before extras");
						Assert::IsTrue(VpSkeleton::ExtrasAllowed(*ov), L"TdStepDown keeps extras allowed");
					}
					else if (ov->step == VpSkeleton::OverloadStep::ExtrasStepDown)
					{
						extrasShedObserved = true;
						Assert::IsFalse(VpSkeleton::ExtrasAllowed(*ov), L"ExtrasStepDown sheds extras");
						Assert::IsFalse(presenter.overloadExtrasAllowed, L"Presenter receives overloadExtrasAllowed=false");
					}

					// Execute real AnalysisLane CPU worker jobs AFTER SkeletonModule::OnAfterPresent has updated
					// lane's live SetOptionalFillsAllowed state, then verify real SlotTable publication for core P1
					// and real worker/RunAheadNow execution vs FillOff decline for optional Fill-class P4.
					int frameCoreSteps = 0;
					while (lane->StepWorker(VpSkeleton::Backend::Cpu, 0) && ++frameCoreSteps < 64) {}
					if (seq == 1)
						Assert::IsTrue(frameCoreSteps > 0, L"core P1/P4 worker jobs must execute at full format dims");
					if (i >= healthyFrames && i < healthyFrames + overloadFrames)
						coreStepsExecutedDuringOverload += frameCoreSteps;

					const std::shared_ptr<VpSkeleton::LaneState> ls = lane->State();
					Assert::IsNotNull(ls.get(), fc.label);
					const int p1Idx = ls->IndexOf(VpSkeleton::kP1HalfLuma);
					const int p4Idx = ls->IndexOf(VpSkeleton::kP4SourceStats);
					Assert::IsTrue(p1Idx >= 0 && p4Idx >= 0, L"lane graph must contain core P1 and optional Fill P4");
					const uint64_t nextSeq = static_cast<uint64_t>(seq) + 1u;
					const bool coreP1Published = ls->table->At(size_t(p1Idx)).StateOf(nextSeq) == VpSkeleton::SlotState::Published;
					if (i >= healthyFrames && i < healthyFrames + overloadFrames && coreP1Published)
						++coreP1PublishedDuringOverload;

					bool optionalFillJobExecuted = ls->table->At(size_t(p4Idx)).StateOf(nextSeq) == VpSkeleton::SlotState::Published;
					bool optionalFillJobDeclined = false;
					if (!optionalFillJobExecuted)
					{
						// Also exercise RunAheadNow on the live lane so deleting the FillOff check in
						// AnalysisLane::RunAheadNowAt deterministically runs P4 and fails the test.
						const VpSkeleton::AnalysisLane::AheadRunResult aheadRes = lane->RunAheadNow(VpSkeleton::kP4SourceStats, nextSeq);
						if (aheadRes.kind == VpSkeleton::AnalysisLane::AheadRun::Ran)
						{
							optionalFillJobExecuted = true;
						}
						else if (aheadRes.kind == VpSkeleton::AnalysisLane::AheadRun::Declined && !aheadRes.ownerMayFill)
						{
							optionalFillJobDeclined = true;
							if (ov->step >= VpSkeleton::OverloadStep::FillOff)
								Assert::IsTrue(aheadRes.why != nullptr && std::string(aheadRes.why).find("FillOff") != std::string::npos,
									L"RunAheadNow must decline specifically due to FillOff");
						}
					}

					if (i < healthyFrames)
						optionalFillJobsExecutedHealthy += optionalFillJobExecuted ? 1 : 0;
					else if (ov->step >= VpSkeleton::OverloadStep::FillOff)
					{
						optionalFillJobsExecutedDuringFillOff += optionalFillJobExecuted ? 1 : 0;
						optionalFillJobsDeclinedDuringFillOff += optionalFillJobDeclined ? 1 : 0;
					}
					else if (i >= healthyFrames + overloadFrames && ov->step == VpSkeleton::OverloadStep::None)
						optionalFillJobsExecutedAfterRecovery += optionalFillJobExecuted ? 1 : 0;

					lastFrameRanOptionalFill = optionalFillJobExecuted;
					lastFrameTdTier = ov->tdTier;
					lastFrameRanExtras = presenter.overloadExtrasAllowed;

					++coreServed;
					const double managedFrameMs = baseCoreMs
						+ (optionalFillJobExecuted ? fillCostMs : 0.0)
						+ (lastFrameTdTier > 0u ? tdCostMs : 0.0)
						+ (lastFrameRanExtras ? extrasCostMs : 0.0);
					if (managedFrameMs > periodMs)
						++managedDrops;

					// Same-input negative control: overload arbitration disabled (optional fills + TD + extras never shed).
					const double unmanagedFrameMs = baseCoreMs + fillCostMs + tdCostMs + extrasCostMs;
					if (unmanagedFrameMs > periodMs)
						++unmanagedDrops;
				}

				Assert::AreEqual(totalFrames, coreServed, L"core work must never be dropped");
				Assert::IsTrue(coreStepsExecutedDuringOverload > 0, L"real AnalysisLane core jobs must keep executing during overload");
				Assert::AreEqual(overloadFrames, coreP1PublishedDuringOverload, L"real AnalysisLane CPU worker must publish core P1 on every overload frame");
				Assert::AreEqual(healthyFrames, optionalFillJobsExecutedHealthy, L"real AnalysisLane must execute optional Fill jobs during healthy frames");
				Assert::AreEqual(0, optionalFillJobsExecutedDuringFillOff, L"real AnalysisLane must execute 0 optional Fill jobs while FillOff+ is active");
				Assert::IsTrue(optionalFillJobsDeclinedDuringFillOff > 0, L"real AnalysisLane::RunAheadNow must visibly decline optional Fill jobs during FillOff+");
				Assert::IsTrue(optionalFillJobsExecutedAfterRecovery > 0, L"real AnalysisLane must resume executing optional Fill jobs after recovery to None");
				Assert::AreEqual(0, managedDrops, L"managed scheduler must shed optional work before dropping any frame");
				Assert::IsTrue(unmanagedDrops > 50,
					L"negative control: same workload without overload arbitration must suffer sustained frame drops");
				Assert::IsTrue(fillShedObserved && tdShedObserved && extrasShedObserved,
					L"overload arbiter must shed FillOff, TdStepDown, and ExtrasStepDown in order");

				// Verify strict IC-2 R7 progression down and recovery back to None.
				Assert::IsTrue(stepSequence.size() >= 7u, L"expected None->FillOff->TdStepDown->ExtrasStepDown->TdStepDown->FillOff->None");
				Assert::IsTrue(stepSequence[0] == VpSkeleton::OverloadStep::None);
				Assert::IsTrue(stepSequence[1] == VpSkeleton::OverloadStep::FillOff);
				Assert::IsTrue(stepSequence[2] == VpSkeleton::OverloadStep::TdStepDown);
				Assert::IsTrue(stepSequence[3] == VpSkeleton::OverloadStep::ExtrasStepDown);
				Assert::IsTrue(stepSequence.back() == VpSkeleton::OverloadStep::None, L"arbiter must recover cleanly to None");
				Assert::IsTrue(presenter.overloadExtrasAllowed, L"recovery restores presenter extras");

				std::vector<std::string> fbAfter;
				RE::Context fbc; fbc.host = host;
				sk.OnStatus(fbc, RE::StatusKind::Fallbacks, fbAfter, nullptr, nullptr);
				Assert::IsFalse(HasReasonId(fbAfter, "skeleton_overload"), L"recovery clears skeleton_overload fallback");
			}

			Assert::AreEqual(faultsBefore, SkeletonModule::ContainedFaults(), L"zero contained faults across 1080p and 4K runs");
		}

		// W6-1: OriginalPathway isolation (0 threads, 0 store/seal demand, 0 status lines), live switch round-trip,
		// explicit analysis_lane=off override, explicit resync_event=shadow preservation, and default-OFF boundaries.
		BEGIN_TEST_METHOD_ATTRIBUTE(OriginalPathwayStartsZeroThreadsAndZeroDemand)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OriginalPathwayStartsZeroThreadsAndZeroDemand)
		{
			// Verify hard default boundaries on Settings (analysis_lane=Off per OD 11-29 (1); camera_link=Off; skeleton_gpu_gap=Off).
			{
				const Vpv::Skeleton::Settings defaults;
				Assert::IsTrue(defaults.lane.mode == VpSkeleton::LaneSettings::Mode::Off, L"OD 11-29 (1): analysis_lane defaults OFF");
				Assert::IsTrue(defaults.camera == Vpv::Skeleton::CameraLinkMode::Off, L"hard boundary: camera_link stays OFF");
				Assert::IsTrue(defaults.gpuGap == Vpv::Skeleton::GpuGapMode::Off, L"hard boundary: skeleton_gpu_gap stays OFF");
			}

			// Case A: SettingsApplied(code=1 Original) BEFORE GpuCreated (regression pin for raiseBlocked).
			{
				TempCfg cfg(kLaneOn);
				SkeletonModule sk(cfg.Loader());
				ResyncExtension resync;
				FakeRenderer rend;
				const void* host = &rend;
				HostTeardownGuard guard{ sk, { host } };

				SendResyncSettings(resync, host, "off", 1);
				SendLife(sk, host, RE::Lifecycle::SettingsApplied, 1);
				SendLife(sk, host, RE::Lifecycle::GpuCreated);
				SendFlush(resync, sk, host, 1);

				std::vector<uint16_t> luma(64u * 48u, 512u);
				SourceFrameView v;
				v.seq = 1; v.luma = luma.data(); v.width = 64; v.height = 48; v.strideSamples = 64; v.msbShift = 6;
				Tap::Deliver(host, v);

				RE::FrameContext bc; bc.host = host; bc.phase = RE::FramePhase::Begin; bc.seq = 1;
				resync.OnFrame(bc);
				Assert::IsFalse(sk.OnFrame(bc));

				Assert::IsFalse(sk.Active(host), L"Original pathway must stay inactive even with default ON");
				Assert::AreEqual<size_t>(0u, sk.HostStates(), L"Original pathway creates zero HostStates");
				Assert::IsFalse(sk.WorkersRunning(host), L"Original pathway starts zero worker threads");
				Assert::IsNull(sk.LaneOf(host), L"Original pathway allocates no AnalysisLane");
				Assert::IsFalse(Tap::StoreDemanded(host), L"Original pathway raises zero source-store demand");
				Assert::IsFalse(ResyncExtension::SealDemanded(host), L"Original pathway raises zero seal demand");
				Assert::IsFalse(rend.resync.Driving(), L"Original pathway leaves resync off");

				std::vector<std::string> lines, fallbacks;
				RE::Context sc; sc.host = host;
				sk.OnStatus(sc, RE::StatusKind::Lines, lines, nullptr, nullptr);
				sk.OnStatus(sc, RE::StatusKind::Fallbacks, fallbacks, nullptr, nullptr);
				Assert::AreEqual<size_t>(0u, lines.size(), L"Original pathway emits zero Status Lines");
				Assert::AreEqual<size_t>(0u, fallbacks.size(), L"Original pathway emits zero Fallback lines");

				// Case B: Live switch Original -> VP-V -> Original with real worker threads.
				SendResyncSettings(resync, host, "off", 0);
				SendLife(sk, host, RE::Lifecycle::SettingsApplied, 0);
				Assert::IsTrue(sk.Active(host), L"switching to VP-V activates default-ON lane");
				Assert::IsTrue(Tap::StoreDemanded(host), L"VP-V raises store demand");
				Assert::IsTrue(ResyncExtension::SealDemanded(host), L"VP-V raises seal demand");
				Assert::IsTrue(ResyncExtension::LookupFor(host) && ResyncExtension::LookupFor(host)->Sealing(), L"VP-V seals FrameSeal for analysis_lane");
				Assert::IsFalse(rend.resync.Driving(), L"BLK-01: resync_event=off must NOT drive resync readers");

				RE::IngressContext ic;
				ic.host = host; ic.seq = 2; ic.queueGeneration = 1; ic.stateKey = 0x1000; ic.formatKey = 7;
				ic.frameCounter = 2; ic.timestamp = 2000; ic.ticksPerSecond = 24000; ic.measuredRateHz = 24.0;
				resync.OnIngress(ic);
				v.seq = 2; Tap::Deliver(host, v);
				v.seq = 3; Tap::Deliver(host, v);
				bc.seq = 2;
				resync.OnFrame(bc);
				Assert::IsFalse(sk.OnFrame(bc));
				Assert::IsTrue(sk.WorkersRunning(host), L"VP-V starts real lane worker threads");

				// Switch back to Original: tears down threads + withdraws both demands cleanly.
				SendResyncSettings(resync, host, "off", 1);
				SendLife(sk, host, RE::Lifecycle::SettingsApplied, 1);
				Assert::IsFalse(sk.Active(host), L"switching back to Original deactivates lane");
				Assert::IsFalse(sk.WorkersRunning(host), L"switching back to Original stops all worker threads");
				Assert::IsNull(sk.LaneOf(host));
				Assert::IsFalse(Tap::StoreDemanded(host), L"switching back to Original withdraws store demand");
				Assert::IsFalse(ResyncExtension::SealDemanded(host), L"switching back to Original withdraws seal demand");
				Assert::IsFalse(rend.resync.Driving(), L"switching back to Original stops FrameSeal driving");
			}

			// Case C: Explicit analysis_lane=off stays inert; explicit resync_event=shadow is NOT overridden to On.
			{
				TempCfg offCfg("[vpv.skeleton]\nanalysis_lane=off\n");
				SkeletonModule skOff(offCfg.Loader());
				ResyncExtension resync;
				FakeRenderer rend;
				const void* host = &rend;
				HostTeardownGuard guard{ skOff, { host } };

				SendResyncSettings(resync, host, "off", 0);
				SendLife(skOff, host, RE::Lifecycle::GpuCreated);
				SendLife(skOff, host, RE::Lifecycle::SettingsApplied, 0);
				Assert::IsFalse(skOff.Active(host), L"explicit analysis_lane=off stays inactive");
				Assert::IsFalse(Tap::StoreDemanded(host), L"explicit analysis_lane=off raises zero store demand");
				Assert::IsFalse(ResyncExtension::SealDemanded(host), L"explicit analysis_lane=off raises zero seal demand");
				Assert::IsFalse(rend.resync.Driving());
			}
			{
				TempCfg onCfg(kLaneOn);
				SkeletonModule skOn(onCfg.Loader());
				ResyncExtension resync;
				FakeRenderer rend;
				const void* host = &rend;
				HostTeardownGuard guard{ skOn, { host } };

				SendResyncSettings(resync, host, "shadow", 0);
				SendLife(skOn, host, RE::Lifecycle::GpuCreated);
				SendLife(skOn, host, RE::Lifecycle::SettingsApplied, 0);
				Assert::IsTrue(ResyncExtension::SealDemanded(host));
				Assert::IsTrue(ResyncExtension::LookupFor(host) && ResyncExtension::LookupFor(host)->Sealing(), L"BLK-01: resync_event=shadow seals for shipping analysis_lane=on");
				Assert::IsFalse(rend.resync.Driving(), L"explicit resync_event=shadow must NOT be silently forced to On");
			}
		}

		// W6-1: 10x quiet + 10x under-load rapid create/destroy with REAL worker threads running joins cleanly (Rule 3).
		BEGIN_TEST_METHOD_ATTRIBUTE(RapidCreateDestroyJoinsCleanlyTenTimes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RapidCreateDestroyJoinsCleanlyTenTimes)
		{
			const unsigned long long faultsBefore = SkeletonModule::ContainedFaults();
			std::vector<uint16_t> luma(64u * 48u, 512u);

			auto runCycle = [&](int cycle, bool underLoad)
			{
				TempCfg cfg(kLaneOn);
				SkeletonModule sk(cfg.Loader());
				ResyncExtension resync;
				FakeRenderer rend;
				const void* host = &rend;
				HostTeardownGuard guard{ sk, { host } };

				std::atomic<bool> stopLoad{ false };
				std::atomic<uint64_t> loadSink{ 0 };
				std::vector<std::thread> contenders;
				struct ContenderJoinGuard
				{
					std::atomic<bool>& stop;
					std::vector<std::thread>& threads;
					~ContenderJoinGuard()
					{
						stop.store(true, std::memory_order_release);
						for (std::thread& t : threads)
							if (t.joinable())
								t.join();
					}
				} contenderGuard{ stopLoad, contenders };

				SendResyncSettings(resync, host, "off", 0);
				SendLife(sk, host, RE::Lifecycle::GpuCreated);
				SendLife(sk, host, RE::Lifecycle::SettingsApplied, 0);
				SendFlush(resync, sk, host, static_cast<uint64_t>(cycle + 1));

				if (underLoad)
				{
					// Background CPU contenders + concurrent any-thread Tap::Deliver / SceneOf / SealDemanded readers
					// racing frame execution and GpuReleased teardown (joined before sk/rend destruct).
					for (int w = 0; w < 2; ++w)
					{
						contenders.emplace_back([&stopLoad, &loadSink, w]()
						{
							uint64_t acc = static_cast<uint64_t>(w + 1);
							while (!stopLoad.load(std::memory_order_acquire))
							{
								for (int k = 0; k < 256; ++k)
									acc = acc * 6364136223846793005ull + 1442695040888963407ull;
								std::this_thread::yield();
							}
							loadSink.fetch_add(acc, std::memory_order_relaxed);
						});
					}
					contenders.emplace_back([&stopLoad, &sk, &luma, host]()
					{
						uint64_t s = 1u;
						while (!stopLoad.load(std::memory_order_acquire))
						{
							SourceFrameView v;
							v.seq = (s % 8u) + 1u;
							v.luma = luma.data();
							v.width = 64;
							v.height = 48;
							v.strideSamples = 64;
							v.msbShift = 6;
							Tap::Deliver(host, v);
							(void)sk.SceneOf(host, v.seq);
							(void)ResyncExtension::SealDemanded(host);
							++s;
							std::this_thread::yield();
						}
					});
				}

				for (int64_t seq = 1; seq <= 8; ++seq)
				{
					RE::IngressContext ic;
					ic.host = host; ic.seq = seq; ic.queueGeneration = static_cast<uint64_t>(cycle + 1);
					ic.stateKey = 0x1000; ic.formatKey = 7; ic.frameCounter = seq;
					ic.timestamp = seq * 1000; ic.ticksPerSecond = 24000; ic.measuredRateHz = 24.0;
					resync.OnIngress(ic);

					SourceFrameView v;
					v.luma = luma.data(); v.width = 64; v.height = 48; v.strideSamples = 64; v.msbShift = 6;
					if (seq == 1) { v.seq = 1; Tap::Deliver(host, v); }
					v.seq = uint64_t(seq) + 1u; Tap::Deliver(host, v);

					RE::FrameContext bc; bc.host = host; bc.phase = RE::FramePhase::Begin; bc.seq = seq;
					resync.OnFrame(bc);
					Assert::IsFalse(sk.OnFrame(bc));

					RE::FrameContext ac; ac.host = host; ac.phase = RE::FramePhase::AfterRender; ac.seq = seq;
					Assert::IsFalse(sk.OnFrame(ac));
				}

				Assert::IsTrue(sk.Active(host), L"default-ON lane must be active on every cycle");
				Assert::IsTrue(sk.WorkersRunning(host), L"real worker threads must be running before teardown");

				SendLife(sk, host, RE::Lifecycle::GpuReleased);
				guard.hosts.clear();

				// Join concurrent contenders before verifying post-teardown quiescent invariants and destructing sk/rend.
				stopLoad.store(true, std::memory_order_release);
				for (std::thread& t : contenders)
					if (t.joinable())
						t.join();
				contenders.clear();

				Assert::IsFalse(sk.WorkersRunning(host), L"GpuReleased must join all worker threads cleanly");
				Assert::IsFalse(Tap::StoreDemanded(host), L"GpuReleased must withdraw store demand");
				Assert::IsFalse(ResyncExtension::SealDemanded(host), L"GpuReleased must withdraw seal demand");
			};

			// 10x quiet + 10x under concurrent CPU & any-thread reader load.
			for (int cycle = 0; cycle < 10; ++cycle)
				runCycle(cycle, false);
			for (int cycle = 0; cycle < 10; ++cycle)
				runCycle(10 + cycle, true);

			Assert::AreEqual(faultsBefore, SkeletonModule::ContainedFaults(),
				L"zero contained faults across 10x quiet + 10x under-load rapid create/destroy cycles");
		}

		// W6-1 / Wave 5 carry-forward L-03: Bundle rebuild on dimension change clears CodingEvidence::GpuRegistry
		// for that host (matching resync-era ClearHost) while leaving another host's entries untouched.
		BEGIN_TEST_METHOD_ATTRIBUTE(BundleRebuildClearsCodingEvidenceGpuRegistryL03)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BundleRebuildClearsCodingEvidenceGpuRegistryL03)
		{
			uint64_t clockUs = 1000000ull;
			TempCfg cfg(kLaneOn);
			SkeletonModule sk(cfg.Loader(), [&clockUs]() { return clockUs; });
			sk.SetWorkerThreadsForTesting(false);
			ResyncExtension resync;
			FakeRenderer rendA, rendB;
			const void* hostA = &rendA;
			const void* hostB = &rendB;
			HostTeardownGuard guard{ sk, { hostA, hostB } };

			struct RegistryCleanup
			{
				const void* a;
				const void* b;
				~RegistryCleanup()
				{
					VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(a);
					VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(b);
				}
			} regGuard{ hostA, hostB };

			SendResyncSettings(resync, hostA, "off", 0);
			SendLife(sk, hostA, RE::Lifecycle::GpuCreated);
			SendLife(sk, hostA, RE::Lifecycle::SettingsApplied, 0);
			SendFlush(resync, sk, hostA, 1);

			std::vector<uint16_t> lumaSmall(64u * 48u, 512u);
			std::vector<uint16_t> lumaBig(96u * 64u, 512u);

			auto runFrame = [&](int64_t seq, uint32_t w, uint32_t h, const uint16_t* buf)
			{
				RE::IngressContext ic;
				ic.host = hostA; ic.seq = seq; ic.queueGeneration = 1; ic.stateKey = 0x1000; ic.formatKey = 7;
				ic.frameCounter = seq; ic.timestamp = seq * 1000; ic.ticksPerSecond = 24000; ic.measuredRateHz = 24.0;
				resync.OnIngress(ic);

				SourceFrameView v;
				v.luma = buf; v.width = w; v.height = h; v.strideSamples = w; v.msbShift = 6;
				v.seq = uint64_t(seq); Tap::Deliver(hostA, v);
				v.seq = uint64_t(seq) + 1u; Tap::Deliver(hostA, v);

				clockUs += 41667ull;
				RE::FrameContext bc; bc.host = hostA; bc.phase = RE::FramePhase::Begin; bc.seq = seq;
				resync.OnFrame(bc);
				Assert::IsFalse(sk.OnFrame(bc));

				clockUs += 5000ull;
				RE::FrameContext ac; ac.host = hostA; ac.phase = RE::FramePhase::AfterRender; ac.seq = seq;
				Assert::IsFalse(sk.OnFrame(ac));
			};

			// Build initial Bundle at 64x48.
			runFrame(1, 64u, 48u, lumaSmall.data());
			runFrame(2, 64u, 48u, lumaSmall.data());
			Assert::AreEqual(64u, sk.DimsOf(hostA).width);
			Assert::AreEqual(48u, sk.DimsOf(hostA).height);

			// Publish sentinel GpuRegistry entries for hostA and hostB.
			VpUnit::CodingEvidence::GpuBlockOutput sentinelA;
			sentinelA.blockTex = reinterpret_cast<void*>(uintptr_t(0x1111));
			sentinelA.periodTex = reinterpret_cast<void*>(uintptr_t(0x2222));
			sentinelA.seq = 2u;
			sentinelA.epoch = 1u;
			sentinelA.width = 64u;
			sentinelA.height = 48u;
			VpUnit::CodingEvidence::GpuBlockOutput sentinelB = sentinelA;
			sentinelB.blockTex = reinterpret_cast<void*>(uintptr_t(0x3333));

			auto& reg = VpUnit::CodingEvidence::GpuRegistry::Instance();
			reg.Publish(hostA, sentinelA);
			reg.Publish(hostB, sentinelB);
			VpUnit::CodingEvidence::GpuBlockOutput probe;
			Assert::IsTrue(reg.Find(hostA, 2u, 1u, &probe), L"hostA sentinel published before rebuild");
			Assert::IsTrue(reg.Find(hostB, 2u, 1u, &probe), L"hostB sentinel published before rebuild");

			// Trigger Bundle rebuild on hostA via dimension change (64x48 -> 96x64).
			runFrame(3, 96u, 64u, lumaBig.data());
			Assert::AreEqual(96u, sk.DimsOf(hostA).width);
			Assert::AreEqual(64u, sk.DimsOf(hostA).height);

			// L-03: hostA's stale GpuRegistry entry MUST be cleared on Bundle rebuild; hostB MUST remain intact.
			Assert::IsFalse(reg.Find(hostA, 2u, 1u, &probe),
				L"L-03: Bundle rebuild must clear stale CodingEvidence::GpuRegistry entries for the rebuilt host");
			Assert::IsTrue(reg.Find(hostB, 2u, 1u, &probe),
				L"K#9 isolation: hostA Bundle rebuild must never clear hostB GpuRegistry entries");
		}

		// W6-1 (821a54b8d / TEST-H-01): FrameSeal Era 1 (initial provider bind) MUST preserve frame-1
		// SkeletonMemo entries (keepFrames >= 1) and CodingEvidence::GpuRegistry entries, whereas Era >= 2
		// (a genuine resync Indicator era transition) MUST clear both for that host while leaving a second host untouched.
		BEGIN_TEST_METHOD_ATTRIBUTE(FrameSealEra1PreservesMemoAndGpuRegistryWhileEra2ClearsHost)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FrameSealEra1PreservesMemoAndGpuRegistryWhileEra2ClearsHost)
		{
			uint64_t clockUs = 1000000ull;
			TempCfg cfg(kLaneOn);
			SkeletonModule sk(cfg.Loader(), [&clockUs]() { return clockUs; });
			sk.SetWorkerThreadsForTesting(false);
			ResyncExtension resync;
			FakeRenderer rendA, rendB;
			const void* hostA = &rendA;
			const void* hostB = &rendB;
			HostTeardownGuard guard{ sk, { hostA, hostB } };

			struct RegistryCleanup
			{
				const void* a;
				const void* b;
				~RegistryCleanup()
				{
					VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(a);
					VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(b);
				}
			} regGuard{ hostA, hostB };

			SendResyncSettings(resync, hostA, "off", 0);
			SendLife(sk, hostA, RE::Lifecycle::GpuCreated);
			SendLife(sk, hostA, RE::Lifecycle::SettingsApplied, 0);
			SendFlush(resync, sk, hostA, 1);

			// Before the first resync.OnFrame(Begin), FrameSeal has not yet sealed Era 1 (Eras() == 0).
			VpSeal::FrameSeal* sealA = ResyncExtension::SealFor(hostA);
			Assert::IsNotNull(sealA, L"hostA FrameSeal must exist");
			Assert::AreEqual(0u, sealA->Eras(), L"precondition: Era 1 has not sealed yet");

			// Populate hostA's SkeletonMemo (with keepFrames >= 1) AND GpuRegistry for hostA & hostB BEFORE Era 1 seals.
			const Vpv::Skeleton::FrameMemo fmA = sk.MemoFor(hostA, 1u);
			Assert::IsTrue(fmA.Valid(), L"hostA SkeletonMemo must be ready");
			int p0Fills = 0;
			VpSkeleton::OwnerFill fill;
			fill.historyFrames = 2;
			fill.fill = [&p0Fills](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool
			{
				++p0Fills;
				out.bytes = { 0x11, 0x22, 0x33, 0x44 };
				return true;
			};
			Assert::IsTrue(fmA.memo->RegisterOwnerFill(VpSkeleton::kP0RebaseDecision, VpSkeleton::AcquireForm::Cpu,
				"scaling/rebase", fill) == VpSkeleton::SkeletonMemo::Registration::Registered);
			VpSkeleton::QueueWindow w;
			w.back = 2;
			w.ahead = 1;
			w.current = 1;
			fmA.memo->SetWindow(w);
			const VpSkeleton::AcquireResult fill1 = fmA.memo->Acquire(VpSkeleton::kP0RebaseDecision, 1u, VpSkeleton::AcquireForm::Cpu);
			Assert::IsTrue(fill1.Ok() && fill1.status == VpSkeleton::AcquireStatus::FilledAtRead);
			Assert::AreEqual(1, p0Fills);

			VpUnit::CodingEvidence::GpuBlockOutput sentinelA;
			sentinelA.blockTex = reinterpret_cast<void*>(uintptr_t(0x4444));
			sentinelA.periodTex = reinterpret_cast<void*>(uintptr_t(0x5555));
			sentinelA.seq = 1u;
			sentinelA.epoch = 1u;
			sentinelA.width = 64u;
			sentinelA.height = 48u;
			VpUnit::CodingEvidence::GpuBlockOutput sentinelB = sentinelA;
			sentinelB.blockTex = reinterpret_cast<void*>(uintptr_t(0x6666));
			auto& reg = VpUnit::CodingEvidence::GpuRegistry::Instance();
			reg.Publish(hostA, sentinelA);
			reg.Publish(hostB, sentinelB);
			VpUnit::CodingEvidence::GpuBlockOutput probe;
			Assert::IsTrue(reg.Find(hostA, 1u, 1u, &probe));
			Assert::IsTrue(reg.Find(hostB, 1u, 1u, &probe));

			// 1. Seal Era 1 on frame 2: FrameSeal invokes providers with Eras() == 1.
			//    Both SkeletonMemo entry (seq 1) and hostA GpuRegistry entry MUST survive Era 1!
			std::vector<uint16_t> luma(64u * 48u, 512u);
			SourceFrameView sv;
			sv.seq = 2u; sv.luma = luma.data(); sv.width = 64u; sv.height = 48u; sv.strideSamples = 64u; sv.msbShift = 6;
			Tap::Deliver(hostA, sv);
			RE::FrameContext bc;
			bc.host = hostA;
			bc.phase = RE::FramePhase::Begin;
			bc.seq = 2;
			resync.OnFrame(bc);
			Assert::AreEqual(1u, sealA->Eras(), L"first FrameSeal::Seal must advance to Era 1");
			const VpSkeleton::AcquireResult afterEra1 = fmA.memo->Acquire(VpSkeleton::kP0RebaseDecision, 1u, VpSkeleton::AcquireForm::Cpu);
			Assert::IsTrue(afterEra1.Ok() && afterEra1.status == VpSkeleton::AcquireStatus::Reused,
				L"821a54b8d: Era 1 provider bind must preserve frame-1 SkeletonMemo entry");
			Assert::AreEqual(1, p0Fills, L"Era 1 must not trigger a second fill");
			Assert::IsTrue(reg.Find(hostA, 1u, 1u, &probe),
				L"821a54b8d: Era 1 provider bind must preserve hostA CodingEvidence::GpuRegistry entry");
			Assert::IsTrue(reg.Find(hostB, 1u, 1u, &probe));

			// 2. Negative control (Era 2 true discontinuity): grow queue capacity so VpResync::Shadow builds a
			//    brand-new Indicator era; FrameSeal::Seal invokes providers with Eras() == 2 (> 1u), which MUST
			//    clear BOTH SkeletonMemo and CodingEvidence::GpuRegistry for hostA while leaving hostB untouched!
			RE::QueueFacts growFlush;
			growFlush.host = hostA;
			growFlush.kind = RE::QueueEvent::Flush;
			growFlush.generation = 2;
			growFlush.frames = 128;
			growFlush.text = "era2-test";
			resync.OnQueue(growFlush);

			bc.seq = 3;
			resync.OnFrame(bc);
			Assert::AreEqual(2u, sealA->Eras(), L"new Indicator era must advance FrameSeal to Era 2");
			Assert::IsFalse(reg.Find(hostA, 1u, 1u, &probe),
				L"negative control: Era 2 discontinuity MUST clear hostA CodingEvidence::GpuRegistry");
			Assert::IsTrue(reg.Find(hostB, 1u, 1u, &probe),
				L"negative control: Era 2 discontinuity on hostA must leave hostB GpuRegistry untouched");
			const VpSkeleton::AcquireResult afterEra2 = fmA.memo->Acquire(VpSkeleton::kP0RebaseDecision, 1u, VpSkeleton::AcquireForm::Cpu);
			Assert::IsTrue(afterEra2.Ok() && afterEra2.status == VpSkeleton::AcquireStatus::FilledAtRead,
				L"negative control: Era 2 discontinuity MUST clear hostA SkeletonMemo so seq 1 is no longer Reused");
			Assert::AreEqual(2, p0Fills, L"negative control: seq 1 must refill after Era 2 cleared SkeletonMemo");
		}
	};
}
