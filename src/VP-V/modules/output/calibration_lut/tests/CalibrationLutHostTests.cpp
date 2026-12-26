// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutHostPolicy.h>
#if defined(_WIN64)
#include <VP-V/modules/drive/led_compensation/LedRawTransfer.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutHost.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutStage.h>
#include <VP-V/modules/output/calibration_lut/calibration/HdrVerify.h>
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/renderer.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// WP-12: the decisions of the calibration host adapter (CalibrationLutHostPolicy.h). The adapter
// itself (libplacebo, D3D11) is exercised by the renderer; these pin what it decides.
namespace CalibrationLutHostTests
{
	using namespace CalibrationLutHost;

	TEST_CLASS(CalibrationLutHostPolicyTests)
	{
	public:
		TEST_METHOD(VpStageNeedsTheSettingTheSlotAndNoOriginalPathway)
		{
			StageFacts f;
			f.vpStageWanted = true;
			f.slotRuns = true;
			Assert::IsTrue(UseVpStage(f, false));
			Assert::IsFalse(UseVpStage(f, true), L"a failed stage stays on libplacebo's target LUT");
			StageFacts original = f;
			original.originalPathway = true;
			Assert::IsFalse(UseVpStage(original, false), L"the Original pathway keeps libplacebo's target LUT");
			StageFacts slotOff = f;
			slotOff.slotRuns = false;
			Assert::IsFalse(UseVpStage(slotOff, false));
			StageFacts libplacebo = f;
			libplacebo.vpStageWanted = false;
			Assert::IsFalse(UseVpStage(libplacebo, false));
		}

		TEST_METHOD(VpStageStatusIsWrittenOnlyWhenItChanges)
		{
			std::string status = "Loaded";
			Assert::IsTrue(VpStageStatus(status, "cal_bt709.cube"));
			Assert::AreEqual(std::string("Active (VP stage): cal_bt709.cube"), status);
			Assert::IsFalse(VpStageStatus(status, "cal_bt709.cube"), L"unchanged: no rewrite every frame");
			Assert::IsTrue(VpStageStatus(status, "cal_p3.cube"));
			Assert::AreEqual(std::string("Active (VP stage): cal_p3.cube"), status);
		}

		// Module findings 2026-10-24 part 3: the VP stage overwrote "Active (reload rejected: ...)"
		// every frame, so a rejected reload was never shown in the VP stage.
		TEST_METHOD(VpStageKeepsAReloadRejection)
		{
			std::string status = "Active (reload rejected: invalid cube)";
			Assert::IsTrue(VpStageStatus(status, "a.cube"));
			Assert::AreEqual(std::string("Active (VP stage; reload rejected: invalid cube)"), status);
			Assert::IsFalse(VpStageStatus(status, "a.cube"), L"kept on the next frames");
			Assert::AreEqual(std::string("Active (VP stage; reload rejected: invalid cube)"), status);
			// Back on libplacebo's target LUT: Bill's text again (his branch keeps it).
			Assert::IsTrue(LibplaceboStageStatus(status));
			Assert::AreEqual(std::string("Active (reload rejected: invalid cube)"), status);
			Assert::IsFalse(LibplaceboStageStatus(status));
			// A successful (re)load writes "Loaded": the VP stage text returns.
			status = "Loaded";
			Assert::IsTrue(VpStageStatus(status, "a.cube"));
			Assert::AreEqual(std::string("Active (VP stage): a.cube"), status);
			std::string plain = "Active: a.cube (33^3)";
			Assert::IsFalse(LibplaceboStageStatus(plain));
		}

		// Module findings 2026-10-24 part 3: "attached" read only libplacebo's target.lut, which the
		// VP stage leaves empty on purpose.
		TEST_METHOD(AttachedCountsTheVpStage)
		{
			Assert::IsTrue(LutAttached(true, true, false), L"libplacebo's target LUT");
			Assert::IsTrue(LutAttached(true, false, true), L"the VP stage");
			Assert::IsFalse(LutAttached(true, false, false));
			Assert::IsFalse(LutAttached(false, true, true), L"nothing rendered");
		}

		// Module README "Cost" item 1: while patterns show, a filled cache answers the output query
		// (the format cannot change with video paused); otherwise the renderer is asked.
		TEST_METHOD(OutputQueryUsesTheCacheWhilePatternsShow)
		{
			Assert::AreEqual(100, FreshOutputAttempts(false, 10));
			Assert::AreEqual(100, FreshOutputAttempts(true, 0), L"nothing cached yet");
			Assert::AreEqual(1, FreshOutputAttempts(true, 10), L"one try-lock, no sleep: a free lock still refreshes");
		}

		// ADR-0001: the two calibration downgrades the adapter reports (the renderer engages them).
		TEST_METHOD(CalibrationFallbackEntriesNameWhatRunsInstead)
		{
			const FallbackCatalog::Decision dropped = FallbackCatalog::CalibrationLutDropped(true, FileName("C:/vp/a.cube"));
			Assert::IsTrue(dropped.engaged);
			Assert::AreEqual(std::string("calibration LUT"), dropped.id);
			Assert::AreEqual(std::string("dropped after a render error: a.cube; no projector LUT for this renderer"), dropped.reason);
			const FallbackCatalog::Decision patch = FallbackCatalog::CalibrationPatchFullField(true, "the surface takes no blit");
			Assert::IsTrue(patch.engaged);
			Assert::AreEqual(std::string("calibration patch"), patch.id);
			Assert::IsTrue(patch.reason.find("full field") == 0);
		}

		TEST_METHOD(FileNameTakesTheLastComponent)
		{
			Assert::AreEqual(std::string("a.cube"), FileName("C:\\vp\\luts\\a.cube"));
			Assert::AreEqual(std::string("a.cube"), FileName("luts/a.cube"));
			Assert::AreEqual(std::string("a.cube"), FileName("a.cube"));
		}

		// VP's automatic reload (today's default) is the probe once a second of the LUT file the
		// renderer loaded; byte-for-byte the renderer's old MaybeReloadDisplayLut schedule.
		TEST_METHOD(AutoReloadProbesOnceASecondAndReloadsOnAChangedFile)
		{
			ReloadPolicy policy;
			Assert::IsTrue(policy.Mode() == ReloadMode::Auto);
			policy.NoteLoaded(true, 100, 5, 10000);
			Assert::IsFalse(policy.ProbeDue(true, true, 10500), L"not before a second");
			Assert::IsTrue(policy.ProbeDue(true, true, 11000));
			Assert::IsFalse(policy.ProbeDue(true, true, 11500));
			Assert::IsTrue(policy.ProbeDue(true, true, 12000));
			Assert::IsFalse(policy.ProbeDue(false, true, 99999), L"no file selected");
			Assert::IsFalse(policy.ProbeDue(true, false, 99999), L"the LUT is disabled");
			Assert::IsFalse(policy.Changed(true, 100, 5));
			Assert::IsTrue(policy.Changed(true, 101, 5));
			Assert::IsTrue(policy.Changed(true, 100, 6));
			Assert::IsTrue(policy.Changed(false, 0, 0), L"the file disappeared");
		}

		// Bill's explicit Apply (the other choice, either/or): the file is never probed; only VP's own
		// calibration may load its finished LUT without a Config Apply, once per request, with a notice.
		TEST_METHOD(ExplicitApplyNeverProbesButTakesACalibrationReloadOnce)
		{
			ReloadPolicy policy;
			policy.SetMode(ReloadMode::ExplicitApply);
			policy.NoteLoaded(true, 100, 5, 0);
			Assert::IsFalse(policy.ProbeDue(true, true, 100000));
			Assert::IsFalse(policy.TakeCalibrationReload());
			policy.RequestCalibrationReload();
			Assert::IsTrue(policy.TakeCalibrationReload());
			Assert::IsFalse(policy.TakeCalibrationReload(), L"once per request");
			Assert::IsTrue(std::string(ReloadPolicy::CalibrationReloadNotice()).find("no Config Apply") != std::string::npos);
		}

		TEST_METHOD(OutputFactsMatchTheSwapchainFormat)
		{
			Assert::AreEqual(10u, ContainerBits(DXGI_FORMAT_R10G10B10A2_UNORM));
			Assert::AreEqual(16u, ContainerBits(DXGI_FORMAT_R16G16B16A16_FLOAT));
			Assert::AreEqual(8u, ContainerBits(DXGI_FORMAT_B8G8R8A8_UNORM));
			Assert::AreEqual(8u, ContainerBits(DXGI_FORMAT_R8G8B8A8_UNORM));
			Assert::AreEqual(0u, ContainerBits(DXGI_FORMAT_UNKNOWN));
			Assert::AreEqual(8u, CodeBits(10, "8"), L"8-in-10");
			Assert::AreEqual(10u, CodeBits(10, "10"));
			Assert::AreEqual(8u, CodeBits(8, "10"));
			Assert::AreEqual(10u, CodeBits(10, "auto"));
			Assert::AreEqual(16u, CodeBits(16, "8"), L"float containers are not limited (patterns refuse them)");
			Assert::AreEqual(1023.0, PatchMaxCode(DXGI_FORMAT_R10G10B10A2_UNORM));
			Assert::AreEqual(255.0, PatchMaxCode(DXGI_FORMAT_B8G8R8A8_UNORM));
			Assert::AreEqual(0.0, PatchMaxCode(DXGI_FORMAT_R16G16B16A16_FLOAT));
		}

		// GEM-188: RequestCalibrationReload() (any thread) and TakeCalibrationReload() (render thread)
		// must synchronize atomically so every single request is consumed by exactly one racing consumer
		// (never 0, never 2 via a non-atomic read-then-write race).
		TEST_METHOD(CalibrationReloadFlagIsAtomicAcrossThreadsAndConsumedExactlyOnce)
		{
			struct ConsumersJoinGuard
			{
				std::atomic<int>& epoch;
				std::vector<std::thread>& threads;
				ConsumersJoinGuard(std::atomic<int>& epochIn, std::vector<std::thread>& threadsIn)
					: epoch(epochIn), threads(threadsIn)
				{
				}
				ConsumersJoinGuard(const ConsumersJoinGuard&) = delete;
				ConsumersJoinGuard& operator=(const ConsumersJoinGuard&) = delete;
				~ConsumersJoinGuard()
				{
					epoch.store(-1, std::memory_order_release);
					for (std::thread& t : threads)
					{
						if (t.joinable())
							t.join();
					}
				}
			};

			ReloadPolicy policy;
			constexpr int kNegativeControlRounds = 64;
			constexpr int kStressRounds = 10000;

			std::atomic<int> roundEpoch{ 0 };
			std::atomic<int> roundDone{ 0 };
			std::atomic<int> consumersReady{ 0 };
			std::atomic<int> consumerResult0{ 0 };
			std::atomic<int> consumerResult1{ 0 };
			std::atomic<bool> consumerThrew{ false };

			std::vector<std::thread> consumers;
			consumers.reserve(2);
			ConsumersJoinGuard joinGuard(roundEpoch, consumers);

			for (int idx = 0; idx < 2; ++idx)
			{
				consumers.emplace_back([&, idx]()
				{
					std::atomic<int>* const resultSlot = (idx == 0) ? &consumerResult0 : &consumerResult1;
					try
					{
						int lastRound = 0;
						consumersReady.fetch_add(1, std::memory_order_acq_rel);
						for (;;)
						{
							int r = roundEpoch.load(std::memory_order_acquire);
							int spins = 0;
							while (r == lastRound)
							{
								if (++spins >= 1024)
								{
									std::this_thread::yield();
									spins = 0;
								}
								r = roundEpoch.load(std::memory_order_acquire);
							}
							if (r < 0)
								break;
							lastRound = r;
							const bool taken = policy.TakeCalibrationReload();
							resultSlot->store(taken ? 1 : 0, std::memory_order_release);
							roundDone.fetch_add(1, std::memory_order_acq_rel);
						}
					}
					catch (...)
					{
						consumerThrew.store(true, std::memory_order_release);
						roundDone.fetch_add(1, std::memory_order_acq_rel);
					}
				});
			}

			while (consumersReady.load(std::memory_order_acquire) < 2 &&
				!consumerThrew.load(std::memory_order_acquire))
				std::this_thread::yield();

			int currentEpoch = 0;
			auto runRound = [&](bool requestReload) -> int
			{
				roundDone.store(0, std::memory_order_relaxed);
				consumerResult0.store(0, std::memory_order_relaxed);
				consumerResult1.store(0, std::memory_order_relaxed);
				if (requestReload)
					policy.RequestCalibrationReload();
				++currentEpoch;
				roundEpoch.store(currentEpoch, std::memory_order_release);
				int spins = 0;
				while (roundDone.load(std::memory_order_acquire) < 2 &&
					!consumerThrew.load(std::memory_order_acquire))
				{
					if (++spins >= 1024)
					{
						std::this_thread::yield();
						spins = 0;
					}
				}
				return consumerResult0.load(std::memory_order_acquire) +
					consumerResult1.load(std::memory_order_acquire);
			};

			// Negative control: with no RequestCalibrationReload() call, both racing consumers must return false.
			int negativeControlTrueCount = 0;
			for (int i = 0; i < kNegativeControlRounds; ++i)
				negativeControlTrueCount += runRound(false);
			Assert::AreEqual(0, negativeControlTrueCount,
				L"negative control: without RequestCalibrationReload(), both racing consumers must return false");

			// Synchronized 10,000-round stress: producer calls RequestCalibrationReload() once per round and
			// two consumer threads race on TakeCalibrationReload() -> strictly 1 consumer must return true.
			int zeroTakenRounds = 0;
			int doubleTakenRounds = 0;
			int exactOnceRounds = 0;
			for (int i = 0; i < kStressRounds; ++i)
			{
				const int taken = runRound(true);
				if (taken == 0)
					++zeroTakenRounds;
				else if (taken == 1)
					++exactOnceRounds;
				else
					++doubleTakenRounds;
			}

			// Trailing negative control: after the final round is consumed, no stale reload flag remains.
			Assert::AreEqual(0, runRound(false),
				L"no stale reload flag may remain after synchronized consumption");

			roundEpoch.store(-1, std::memory_order_release);
			for (std::thread& t : consumers)
			{
				if (t.joinable())
					t.join();
			}

			Assert::IsFalse(consumerThrew.load(std::memory_order_acquire),
				L"consumer threads must not throw during concurrent TakeCalibrationReload() stress");
			Assert::AreEqual(0, zeroTakenRounds,
				L"every RequestCalibrationReload() round must be observed by a consumer (never 0)");
			Assert::AreEqual(0, doubleTakenRounds,
				L"each RequestCalibrationReload() round must be consumed by at most one consumer (never 2)");
			Assert::AreEqual(kStressRounds, exactOnceRounds,
				L"all 10,000 rounds must be consumed by exactly 1 of the 2 racing consumers");
		}

		// GEM-197: SlopeFallbackDecision must be strictly zero-gated on CalibrationLutStage::SlopeFallbacks()
		// so "BTB/WTW carried at slope 1" is never surfaced when edge-slope extrapolation succeeded (count == 0),
		// engages visibly when slopeFallbacks > 0, stays idempotent without heading churn, and releases cleanly at 0.
		TEST_METHOD(SlopeFallbackDecisionIsZeroGatedAndSurfacesOnlyWhenSlopeFallbacksOccur)
		{
			FallbackStatus::Registry registry;

			// 1. Negative control (slopeFallbacks == 0): decision must remain released and leave heading at none.
			const FallbackCatalog::Decision zero = SlopeFallbackDecision(0);
			Assert::IsFalse(zero.engaged,
				L"negative control: SlopeFallbackDecision(0) must NOT be engaged");
			Assert::AreEqual(std::string("calibration LUT BTB/WTW"), zero.id,
				L"negative control: SlopeFallbackDecision(0) must carry stable id");
			Assert::IsTrue(zero.reason.empty(),
				L"negative control: released SlopeFallbackDecision(0) must have empty reason");
			Assert::IsFalse(FallbackCatalog::Sync(registry, zero),
				L"negative control: syncing released decision into clean registry changes nothing");
			Assert::IsFalse(registry.Engaged("calibration LUT BTB/WTW"),
				L"negative control: registry must not engage calibration LUT BTB/WTW at 0");
			Assert::IsTrue(registry.Entries().empty(),
				L"negative control: registry entries must remain empty at 0");
			Assert::AreEqual(std::string("Fallbacks engaged: none"), registry.Heading(),
				L"negative control: heading must remain \"Fallbacks engaged: none\" at 0");
			Assert::IsTrue(registry.Heading().find("BTB/WTW carried at slope 1") == std::string::npos,
				L"negative control: heading must not mention slope 1 at 0");

			// 2. Fix proof (slopeFallbacks == 1 and 42): decision must engage with slope-1 reason and surface in Heading().
			const FallbackCatalog::Decision one = SlopeFallbackDecision(1);
			Assert::IsTrue(one.engaged,
				L"SlopeFallbackDecision(1) must be engaged");
			Assert::AreEqual(std::string("calibration LUT BTB/WTW"), one.id,
				L"SlopeFallbackDecision(1) must carry stable id");
			Assert::IsTrue(one.reason.find("BTB/WTW carried at slope 1") != std::string::npos,
				L"SlopeFallbackDecision(1) reason must contain \"BTB/WTW carried at slope 1\"");
			Assert::IsTrue(FallbackCatalog::Sync(registry, one),
				L"syncing engaged decision into clean registry must report heading change");
			Assert::IsTrue(registry.Engaged("calibration LUT BTB/WTW"),
				L"registry must engage calibration LUT BTB/WTW when slopeFallbacks == 1");
			Assert::IsTrue(registry.Heading().find("calibration LUT BTB/WTW") != std::string::npos,
				L"registry.Heading() must surface \"calibration LUT BTB/WTW\"");
			Assert::IsTrue(registry.Heading().find("BTB/WTW carried at slope 1") != std::string::npos,
				L"registry.Heading() must include \"BTB/WTW carried at slope 1\"");

			const FallbackCatalog::Decision many = SlopeFallbackDecision(42);
			Assert::IsTrue(many.engaged,
				L"SlopeFallbackDecision(42) must be engaged");
			Assert::AreEqual(std::string("calibration LUT BTB/WTW"), many.id,
				L"SlopeFallbackDecision(42) must carry stable id");
			Assert::IsTrue(many.reason.find("BTB/WTW carried at slope 1") != std::string::npos,
				L"SlopeFallbackDecision(42) reason must contain \"BTB/WTW carried at slope 1\"");
			Assert::IsFalse(FallbackCatalog::Sync(registry, many),
				L"subsequent non-zero counts must not churn the heading");
			Assert::IsTrue(registry.Engaged("calibration LUT BTB/WTW"),
				L"registry must remain engaged at slopeFallbacks == 42");

			// 3. Release round-trip: syncing SlopeFallbackDecision(0) must release back to "Fallbacks engaged: none".
			Assert::IsTrue(FallbackCatalog::Sync(registry, SlopeFallbackDecision(0)),
				L"syncing SlopeFallbackDecision(0) after engagement must release and report heading change");
			Assert::IsFalse(registry.Engaged("calibration LUT BTB/WTW"),
				L"calibration LUT BTB/WTW must be released when count returns to 0");
			Assert::IsTrue(registry.Entries().empty(),
				L"registry entries must be empty after release");
			Assert::AreEqual(std::string("Fallbacks engaged: none"), registry.Heading(),
				L"heading must return to \"Fallbacks engaged: none\" after release");
			Assert::IsFalse(FallbackCatalog::Sync(registry, SlopeFallbackDecision(0)),
				L"releasing twice changes nothing");
		}

		// S4-B2: Behavioral verification of SlopeFallbackDecision active-gating (vs lifetime monotonic counter
		// negative control) and Original-pathway calibration fallback release (replacing brittle source-file greps).
		TEST_METHOD(SlopeFallbackLifecycleReleasesOnRecoveryAndOriginalPathway)
		{
			const FallbackCatalog::Decision engagedDecision = SlopeFallbackDecision(1);
			Assert::IsTrue(engagedDecision.engaged,
				L"SlopeFallbackDecision(1) must be engaged");
			Assert::AreEqual(std::string("calibration LUT BTB/WTW"), engagedDecision.id,
				L"SlopeFallbackDecision(1).id must be \"calibration LUT BTB/WTW\"");

			FallbackStatus::Registry registry;
			Assert::IsTrue(FallbackCatalog::Sync(registry, engagedDecision),
				L"engaging slope fallback must surface in registry");
			Assert::IsTrue(registry.Engaged(engagedDecision.id.c_str()),
				L"engaged slope fallback remains active while non-carryable LUT runs");

			// Negative control: feeding a lifetime monotonic count (> 0) after recovery leaves the fallback stuck.
			const FallbackCatalog::Decision staleLifetime = SlopeFallbackDecision(7);
			Assert::IsTrue(staleLifetime.engaged,
				L"negative control: lifetime monotonic count > 0 keeps SlopeFallbackDecision engaged");
			(void)FallbackCatalog::Sync(registry, staleLifetime);
			Assert::IsTrue(registry.Engaged(engagedDecision.id.c_str()),
				L"negative control: syncing lifetime count > 0 fails to clear fallback after recovery");

			// Active-gated 0 releases cleanly.
			Assert::IsTrue(FallbackCatalog::Sync(registry, SlopeFallbackDecision(0)),
				L"active-gated 0 must release the slope fallback");
			Assert::IsFalse(registry.Engaged(engagedDecision.id.c_str()),
				L"registry must be clear after active-gated release");

			// Original-pathway transition: UseVpStage switches off and releasing the calibration & pathway
			// fallback IDs leaves zero stuck calibration entries.
			StageFacts origFacts;
			origFacts.vpStageWanted = true;
			origFacts.slotRuns = true;
			origFacts.originalPathway = true;
			Assert::IsFalse(UseVpStage(origFacts, false),
				L"Original pathway must disable UseVpStage");

			registry.Engage("calibration LUT BTB/WTW", engagedDecision.reason);
			registry.Engage("calibration LUT stage", "VP calibration LUT stage disabled");
			registry.Engage("calibration LUT slope", "edge slope unavailable");
			registry.Engage("queue analysis floor", "raised to 6 frames");
			Assert::IsTrue(registry.Engaged("calibration LUT BTB/WTW"));
			for (const char* id : { "calibration LUT BTB/WTW", "calibration LUT stage", "calibration LUT slope", "queue analysis floor" })
				(void)registry.Release(id);
			Assert::IsFalse(registry.Engaged("calibration LUT BTB/WTW"),
				L"Original-pathway release must clear calibration LUT BTB/WTW");
			Assert::AreEqual(std::string("Fallbacks engaged: none"), registry.Heading(),
				L"registry must return to 'Fallbacks engaged: none' after Original-pathway release");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LibplaceboStageStatusFrameStageFactsAndSinglePassWireUnescape)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LibplaceboStageStatusFrameStageFactsAndSinglePassWireUnescape)
		{
			std::string vpActive = std::string(kVpStagePrefix) + "cal_bt709.cube";
			Assert::IsTrue(LibplaceboStageStatus(vpActive));
			Assert::AreEqual(std::string("Active: cal_bt709.cube"), vpActive);
			Assert::IsFalse(LibplaceboStageStatus(vpActive));

			const StageFacts explicitVp = FrameStageFacts("vp", "vp", false, true);
			Assert::IsTrue(explicitVp.vpStageWanted);
			Assert::IsFalse(explicitVp.configuredAuto);
			const StageFacts autoFacts = FrameStageFacts("auto", "libplacebo", false, true);
			Assert::IsTrue(autoFacts.vpStageWanted);
			Assert::IsTrue(autoFacts.configuredAuto);

			Assert::AreEqual(
				std::string("cannot open path\\new\\lut.cube\ntry again"),
				UnescapeWireText("cannot open path\\\\new\\\\lut.cube\\ntry again"));
		}

#if defined(_WIN64)
		// S4-B2 + S4-H4: Real D3D11 WARP execution of CalibrationLutStage::Hook + SlopeFallbackDecision
		// across (a) carryable 3D LUT (edge-slope BTB/WTW extrapolation, fallback clear),
		// (b) non-carryable pl_custom_lut with shaper_in matrix (slope-1 excess carry, SlopeFallbacks() == 1,
		//     SlopeFallbackActive() == true, "calibration LUT BTB/WTW" engaged), and
		// (c) recovery to carryable LUT / SetLut(nullptr) / Release() (SlopeFallbackActive() resets to false
		//     even though lifetime SlopeFallbacks() remains > 0).
		BEGIN_TEST_METHOD_ATTRIBUTE(CalibrationLutStageWarpSlopeCarryVsUncarryableSlope1FallbackLifecycle)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CalibrationLutStageWarpSlopeCarryVsUncarryableSlope1FallbackLifecycle)
		{
			pl_log_params logParams{};
			logParams.log_level = PL_LOG_NONE;
			pl_log log = pl_log_create(PL_API_VER, &logParams);
			pl_d3d11 d3d = nullptr;
			pl_renderer renderer = nullptr;
			struct ScopedCalibPlEnv
			{
				pl_log& log;
				pl_d3d11& d3d;
				pl_renderer& renderer;
				~ScopedCalibPlEnv()
				{
					if (renderer)
						pl_renderer_destroy(&renderer);
					if (d3d)
						pl_d3d11_destroy(&d3d);
					if (log)
						pl_log_destroy(&log);
				}
			} plEnvGuard{ log, d3d, renderer };
			const ExtendedRangeGpuProbe::ScopedLimitedRangeBtbWtw btbWtwGuard(true);
			std::string deviceName;
			const pl_d3d11_params deviceParams = ExtendedRangeGpuProbe::TestDeviceParams(&deviceName);
			d3d = pl_d3d11_create(log, &deviceParams);
			Assert::IsNotNull(d3d, L"Could not create libplacebo D3D11 test device");
			pl_gpu gpu = d3d->gpu;
			renderer = pl_renderer_create(log, gpu);
			Assert::IsNotNull(renderer, L"Could not create libplacebo renderer");
			{
				// Build a 17^3 affine 3D LUT: out(x) = 0.10 + 0.50 * x (edge slope = 0.50, distinct from slope 1.0).
				constexpr int kSide = 17;
				std::vector<float> lutData(static_cast<size_t>(kSide * kSide * kSide * 3), 0.0f);
				for (int b = 0; b < kSide; ++b)
					for (int g = 0; g < kSide; ++g)
						for (int r = 0; r < kSide; ++r)
						{
							const size_t idx = (static_cast<size_t>(b * kSide + g) * static_cast<size_t>(kSide) + static_cast<size_t>(r)) * 3u;
							lutData[idx + 0] = 0.10f + 0.50f * (static_cast<float>(r) / static_cast<float>(kSide - 1));
							lutData[idx + 1] = 0.10f + 0.50f * (static_cast<float>(g) / static_cast<float>(kSide - 1));
							lutData[idx + 2] = 0.10f + 0.50f * (static_cast<float>(b) / static_cast<float>(kSide - 1));
						}

				pl_custom_lut carryLut{};
				carryLut.signature = 0xCA11B001ull;
				carryLut.size[0] = carryLut.size[1] = carryLut.size[2] = kSide;
				carryLut.data = lutData.data();
				Assert::IsTrue(ExtendedRange::LutCarryable(&carryLut), L"plain 17^3 LUT must be carryable");

				// Non-carryable LUT: identity shaper_in matrix leaves [0..1] colors unchanged inside pl_shader_custom_lut
				// while ExtendedRange::LutCarryable rejects non-zero shaper_in -> forces slope-1 BTB/WTW fallback.
				pl_custom_lut uncarryLut = carryLut;
				uncarryLut.signature = 0xCA11B002ull;
				uncarryLut.shaper_in.m[0][0] = 1.0f;
				uncarryLut.shaper_in.m[1][1] = 1.0f;
				uncarryLut.shaper_in.m[2][2] = 1.0f;
				Assert::IsFalse(ExtendedRange::LutCarryable(&uncarryLut),
					L"LUT with non-zero shaper_in matrix must NOT be carryable");

				const std::vector<int> codes = { 16, 64, 502, 940, 1000 };
				const ExtendedRangeGpuProbe::Planes planes = ExtendedRangeGpuProbe::Greys(codes, 32, 16);

				CalibrationLutStage::Hook hook;
				struct ScopedHookRelease
				{
					CalibrationLutStage::Hook& h;
					pl_gpu g;
					~ScopedHookRelease() { h.Release(g); }
				} hookGuard{ hook, gpu };
				OutputEncodingRepair::Hook repair;
				pl_color_repr target{};
				target.sys = PL_COLOR_SYSTEM_RGB;
				target.levels = PL_COLOR_LEVELS_LIMITED;
				target.bits.sample_depth = 10;
				target.bits.color_depth = 10;
				repair.SetTarget(target);

				ExtendedRangeGpuProbe::Case c;
				c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				const ExtendedRangeGpuProbe::Result base = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
				Assert::IsTrue(base.ok);
				const std::vector<int> baseCols = ExtendedRangeGpuProbe::Columns(base, static_cast<int>(codes.size()), 1.0);
				Assert::IsTrue(baseCols.front() < 64 && baseCols.back() > 940, L"BTB/WTW probes must reach hook");

				c.extraHooks = { hook.Get() };
				if (OutputEncodingRepair::Needed(c.extraHooks))
					c.firstHook = repair.Get();
				FallbackStatus::Registry registry;

				// 1. Carryable LUT: edge slope 0.50 extrapolates BTB/WTW, fallback stays disengaged.
				hook.SetLut(&carryLut);
				const ExtendedRangeGpuProbe::Result resCarry = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
				Assert::IsTrue(resCarry.ok);
				Assert::AreEqual(1ull, hook.Applied());
				Assert::AreEqual(1ull, hook.SlopeApplied());
				Assert::AreEqual(0ull, hook.SlopeFallbacks());
				Assert::IsFalse(hook.SlopeFallbackActive());
				(void)FallbackCatalog::Sync(registry, SlopeFallbackDecision(hook.SlopeFallbackActive() ? 1 : 0));
				Assert::IsFalse(registry.Engaged("calibration LUT BTB/WTW"));

				const std::vector<int> colsCarry = ExtendedRangeGpuProbe::Columns(resCarry, static_cast<int>(codes.size()), 1.0);
				for (size_t i = 0; i < baseCols.size(); ++i)
				{
					const double x = (static_cast<double>(baseCols[i]) - 64.0) / 876.0;
					const int expSlopeHalf = static_cast<int>(std::lround(64.0 + 876.0 * (0.10 + 0.50 * x)));
					Assert::IsTrue(std::abs(colsCarry[i] - expSlopeHalf) <= 2,
						L"carryable LUT must extrapolate BTB/WTW at edge slope 0.50");
				}

				// 2. Non-carryable LUT: falls back to slope 1.0 outside [0..1] and engages "calibration LUT BTB/WTW".
				hook.SetLut(&uncarryLut);
				const ExtendedRangeGpuProbe::Result resUncarry = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
				Assert::IsTrue(resUncarry.ok);
				Assert::AreEqual(2ull, hook.Applied());
				Assert::AreEqual(1ull, hook.SlopeApplied());
				Assert::AreEqual(1ull, hook.SlopeFallbacks());
				Assert::IsTrue(hook.SlopeFallbackActive(),
					L"non-carryable LUT render must set SlopeFallbackActive() == true");
				(void)FallbackCatalog::Sync(registry, SlopeFallbackDecision(hook.SlopeFallbackActive() ? 1 : 0));
				Assert::IsTrue(registry.Engaged("calibration LUT BTB/WTW"),
					L"non-carryable LUT must engage 'calibration LUT BTB/WTW' fallback");

				const std::vector<int> colsUncarry = ExtendedRangeGpuProbe::Columns(resUncarry, static_cast<int>(codes.size()), 1.0);
				for (size_t i = 0; i < baseCols.size(); ++i)
				{
					const double x = (static_cast<double>(baseCols[i]) - 64.0) / 876.0;
					const double clamped = (std::min)(1.0, (std::max)(0.0, x));
					const double excess = x - clamped;
					const int expSlopeOne = static_cast<int>(std::lround(64.0 + 876.0 * ((0.10 + 0.50 * clamped) + 1.0 * excess)));
					Assert::IsTrue(std::abs(colsUncarry[i] - expSlopeOne) <= 2,
						L"non-carryable LUT must carry BTB/WTW excess at slope 1.0");
				}
				Assert::IsTrue(std::abs(colsUncarry.front() - colsCarry.front()) >= 15 &&
					std::abs(colsUncarry.back() - colsCarry.back()) >= 15,
					L"slope-1 fallback output must measurably differ from slope-0.50 extrapolation on BTB and WTW");

				// 3. Recovery to carryable LUT resets SlopeFallbackActive() even though lifetime SlopeFallbacks() == 1.
				hook.SetLut(&carryLut);
				Assert::IsFalse(hook.SlopeFallbackActive(),
					L"SetLut with changed LUT pointer must clear SlopeFallbackActive()");
				const ExtendedRangeGpuProbe::Result resRecover = ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
				Assert::IsTrue(resRecover.ok);
				Assert::AreEqual(2ull, hook.SlopeApplied());
				Assert::AreEqual(1ull, hook.SlopeFallbacks(), L"lifetime SlopeFallbacks() remains 1");
				Assert::IsFalse(hook.SlopeFallbackActive(), L"per-frame SlopeFallbackActive() stays false after recovery");
				Assert::IsTrue(FallbackCatalog::Sync(registry, SlopeFallbackDecision(hook.SlopeFallbackActive() ? 1 : 0)),
					L"syncing active-gated decision after recovery must release 'calibration LUT BTB/WTW'");
				Assert::IsFalse(registry.Engaged("calibration LUT BTB/WTW"));

				// 4. Re-engage then clear via SetLut(nullptr) / Release() (Original-pathway teardown).
				hook.SetLut(&uncarryLut);
				(void)ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
				Assert::IsTrue(hook.SlopeFallbackActive());
				hook.SetLut(nullptr);
				Assert::IsFalse(hook.SlopeFallbackActive(), L"SetLut(nullptr) must clear SlopeFallbackActive()");
				hook.SetLut(&uncarryLut);
				(void)ExtendedRangeGpuProbe::Render(gpu, renderer, planes, c);
				Assert::IsTrue(hook.SlopeFallbackActive());
				hook.Release(gpu);
				Assert::IsFalse(hook.SlopeFallbackActive(), L"Release() must clear SlopeFallbackActive()");
			}
			pl_renderer_destroy(&renderer);
			pl_d3d11_destroy(&d3d);
			pl_log_destroy(&log);
		}

		// W6-3b (CALIB-TONECURVE-HDR-LEG / TEST-H-03): hardware-free verification driving the real
		// CalibrationLutHost::Adapter PQ tone-curve reporting path (NoteVideoTarget -> NoteToneCurve ->
		// PublishOutputFacts -> FillOutputInfo) + cache invalidation + SDR leak negative control + HdrVerify.
		TEST_METHOD(SyntheticPqToneCurveReportingMatchesHdrVerifyContract)
		{
			pl_color_space src = pl_color_space_hdr10;
			src.hdr.max_luma = 1000.0f;
			src.hdr.min_luma = 0.005f;
			pl_color_space dst = pl_color_space_hdr10;
			dst.hdr.max_luma = 300.0f;
			dst.hdr.min_luma = 0.005f;
			dst.hdr.max_cll = 1000.0f;
			dst.hdr.max_fall = 250.0f;
			pl_color_space dstSame = pl_color_space_hdr10;
			dstSame.hdr.max_luma = 1000.0f;
			dstSame.hdr.min_luma = 0.005f;

			CalibrationLutHost::Adapter adapter;
			CalibrationLutHost::OutputFacts facts;
			facts.format = DXGI_FORMAT_R10G10B10A2_UNORM;
			facts.displayBitDepth = "10";
			facts.limitedRange = true;
			facts.bt2020 = true;
			facts.refreshHz = 60.0;
			facts.available = true;

			// 1. Active PQ tone mapping (1000 nits -> 300 nits) through real CalibrationLutHost::Adapter.
			adapter.NoteVideoTarget(PL_COLOR_TRC_PQ);
			adapter.NoteToneCurve(src, dst, &pl_color_map_default_params);
			adapter.PublishOutputFacts(facts);

			Calibration::PatternOutputInfo info;
			Assert::IsTrue(adapter.FillOutputInfo(info, true), L"Adapter::FillOutputInfo must report available PQ output");
			Assert::IsTrue(info.transfer == Calibration::SignalTransfer::Pq);
			Assert::AreEqual(64u, info.toneCurveCount, L"Adapter must publish all 64 PQ tone-curve samples");
			Assert::IsTrue(info.toneMappingActive, L"1000-nit source to 300-nit PQ target must activate tone mapping");
			Assert::IsTrue(info.toneFunction[0] != '\0', L"active PQ tone map must report a function name");
			Assert::IsTrue(std::fabs(info.sourcePeakNits - 1000.0f) < 1.0f);
			Assert::IsTrue(std::fabs(info.targetPeakNits - 300.0f) < 1.0f);
			Assert::IsTrue(std::fabs(info.sentMaxLuma - 300.0f) < 1.0f, L"Adapter must publish target sentMaxLuma");
			Assert::IsTrue(std::fabs(info.sentMinLuma - 0.005f) < 1e-4f, L"Adapter must publish target sentMinLuma");
			Assert::IsTrue(std::fabs(info.sentMaxCll - 1000.0f) < 1.0f, L"Adapter must publish target sentMaxCll");
			Assert::IsTrue(std::fabs(info.sentMaxFall - 250.0f) < 1.0f, L"Adapter must publish target sentMaxFall");
			for (uint32_t i = 1; i < info.toneCurveCount; ++i)
			{
				Assert::IsTrue(info.toneCurveSourceNits[i] > info.toneCurveSourceNits[i - 1],
					L"PQ sample source nits must strictly increase");
				Assert::IsTrue(info.toneCurveOutputNits[i] >= info.toneCurveOutputNits[i - 1],
					L"PQ sample output nits must be monotonic");
				Assert::IsTrue(info.toneCurveOutputNits[i] <= info.targetPeakNits * 1.01f + 0.01f,
					L"PQ sample output nits must remain bounded by target peak");
			}
			Assert::IsTrue(info.toneCurveOutputNits[info.toneCurveCount - 1] < info.toneCurveSourceNits[info.toneCurveCount - 1] * 0.5f,
				L"1000->300 nit tone map must compress highlight peak below half of source peak");

			Calibration::CalibrationSettings settings;
			settings.hdrVerifyToneCurve = "vp";
			const Calibration::ToneCurve chosen = Calibration::ChooseToneCurve(info, settings, 0.0);
			Assert::IsTrue(chosen.kind == Calibration::ToneCurve::Kind::Samples,
				L"HdrVerify must consume Adapter's reported PQ samples when tone mapping is active");
			Assert::IsTrue(chosen.Map(1000.0) <= 305.0 && chosen.Map(1000.0) > 150.0,
				L"ChooseToneCurve highlight mapping must track the 300-nit target shoulder");

			// 2. Cache invalidation + negative control: changing target peak to 1000 -> 1000 invalidates
			// Adapter::toneSignature and reports an inactive identity curve with updated sentMaxLuma.
			Assert::AreNotEqual(
				LedDrive::RawTransferSignature(src, dst, &pl_color_map_default_params),
				LedDrive::RawTransferSignature(src, dstSame, &pl_color_map_default_params),
				L"RawTransferSignature must change when target peak changes");
			adapter.NoteToneCurve(src, dstSame, &pl_color_map_default_params);
			Calibration::PatternOutputInfo noopInfo;
			Assert::IsTrue(adapter.FillOutputInfo(noopInfo, true));
			Assert::AreEqual(64u, noopInfo.toneCurveCount);
			Assert::IsFalse(noopInfo.toneMappingActive, L"matched 1000->1000 PQ peaks must invalidate cache and report active == false");
			Assert::IsTrue(std::fabs(noopInfo.targetPeakNits - 1000.0f) < 1.0f);
			Assert::IsTrue(std::fabs(noopInfo.sentMaxLuma - 1000.0f) < 1.0f);
			for (uint32_t i = 0; i < noopInfo.toneCurveCount; ++i)
			{
				Assert::IsTrue(std::fabs(noopInfo.toneCurveOutputNits[i] - noopInfo.toneCurveSourceNits[i]) < 1e-3f,
					L"no-op PQ curve must preserve source nits identically");
			}
			Assert::IsTrue(Calibration::ChooseToneCurve(noopInfo, settings, 0.0).kind == Calibration::ToneCurve::Kind::Identity,
				L"HdrVerify must treat inactive no-op PQ curve as Identity");

			// 3. Negative control: switching the SAME adapter to SDR output must NOT leak cached PQ samples.
			adapter.NoteVideoTarget(PL_COLOR_TRC_BT_1886);
			facts.bt2020 = false;
			adapter.PublishOutputFacts(facts);
			Calibration::PatternOutputInfo sdrInfo;
			Assert::IsTrue(adapter.FillOutputInfo(sdrInfo, true));
			Assert::IsTrue(sdrInfo.transfer == Calibration::SignalTransfer::Sdr);
			Assert::AreEqual(0u, sdrInfo.toneCurveCount,
				L"Adapter must not leak cached PQ tone-curve samples onto SDR output");
			Assert::IsFalse(sdrInfo.toneMappingActive);
		}
#endif
	};

	TEST_CLASS(CalibrationLutTwelveBitPolicyAndReleaseTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(CodeBitsHonoursTwelveBitAndPreservesFloatSixteenContainer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CodeBitsHonoursTwelveBitAndPreservesFloatSixteenContainer)
		{
			Assert::AreEqual(12u, CodeBits(12, "12"));
			Assert::AreEqual(10u, CodeBits(10, "12"), L"12-bit request clamps to 10-bit integer container");
			Assert::AreEqual(8u, CodeBits(8, "12"), L"12-bit request clamps to 8-bit integer container");
			Assert::AreEqual(16u, CodeBits(16, "12"), L"float 16-bit swapchain container remains 16");
			Assert::AreEqual(16u, CodeBits(16, "8"), L"float 16-bit swapchain container invariance preserved");
		}
	};
}
