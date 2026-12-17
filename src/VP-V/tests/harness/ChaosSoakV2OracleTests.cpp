// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave-A Chaos Soak Overhaul (Track 4 — Pure-CPU Unit & Negative-Control Suite for Oracles 1-6):
// Target destination: src/VP-V/tests/harness/ChaosSoakV2OracleTests.cpp
//
// Design guarantees:
//   - Strictly Category=Cpu on EVERY TEST_METHOD: zero RequireOrSkip, zero GPU/DXGI/D3D11 device needed.
//   - Rule 3 Mandatory Same-Input Negative Controls: every positive passing trace/frame/snapshot is
//     cloned and mutated with ONLY the single target fault to prove each oracle deterministically
//     fails closed with an actionable diagnostic message and failureCode.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include "ChaosSoakV2Oracles.h"
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/vprenderer/EdgeBlanking.h>
#include <VP-V/modules/output/presentation/RepeatReusePolicy.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace ChaosSoakV2OracleTest
{
	namespace
	{
		std::wstring WideMsg(const std::string& s)
		{
			return std::wstring(s.begin(), s.end());
		}

		ChaosSoakV2::Oracle1LegTrace MakeValidOracle1Trace()
		{
			ChaosSoakV2::Oracle1LegTrace t;
			t.legName = "Valid4k60LeanLeg";
			ChaosSoakV2::ExecuteLegFailClosed(t, [](ChaosSoakV2::ScopedLegExecutionGuard& guard) {
				guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::Opened);
				guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::Built);
				guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::Started);
				guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::MainLoopCompleted);
				guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::StoppedAndDestroyed);
				guard.CommitTeardownVerified(142.5);
			});
			t.expectedFramesSubmitted = 120;
			t.actualFramesSubmitted = 120;
			return t;
		}

		ChaosSoakV2::Oracle2ScratchSnapshot MakeValidOracle2Snapshot()
		{
			ChaosSoakV2::Oracle2ScratchSnapshot s;
			s.legName = "ValidTdV2ScratchLeg";
			s.intentionalOverloadLeg = false;
			s.gpuScratchShortageCount = 0;
			s.standInGpuScratchShortageActive = false;
			s.scratchArenaFallbackEngaged = false;
			s.arenaExhaustedDelta = 0;
			s.arenaShedDelta = 0;
			s.arenaOutsideScopeDelta = 0;
			s.arenaCrossThreadDelta = 0;
			s.arenaNestedScopesDelta = 0;
			s.arenaCreateFailuresDelta = 0;
			s.scopeAcquireCount = 240;
			s.scopeReleaseCount = 240;
			s.openScopesAtBoundary = 0;
			s.inUseBytesAtBoundary = 0;
			s.expectPoolReleasedAtBoundary = true;
			s.reservedBytesAtBoundary = 0;
			return s;
		}

		ChaosSoakV2::Oracle3VramTrace MakeValidOracle3EnduranceTrace()
		{
			ChaosSoakV2::Oracle3VramTrace tr;
			tr.traceName = "Rtx3050Ti_4K60Lean_Transitions";
			tr.hardwareRequired = true;
			tr.warmupEndFrame = 20;
			tr.minSteadySamples = 5u;
			tr.geometry.sourceWidth = ChaosSoakV2::kUhd4kWidth;
			tr.geometry.sourceHeight = ChaosSoakV2::kUhd4kHeight;
			tr.geometry.targetWidth = ChaosSoakV2::kUhd4kWidth;
			tr.geometry.targetHeight = ChaosSoakV2::kUhd4kHeight;
			tr.geometry.sourceBytesPerPixelNumerator = 3u; // 4K P010
			tr.geometry.sourceRingSlots = 16u;
			tr.geometry.fboFloat32Active = true;
			tr.geometry.temporalDetailActive = true;
			tr.geometry.adapterWddmBudgetBytes = ChaosSoakV2::kRtx3050TiWddmLocalBudgetBytes;

			// Warmup epoch (frames 0..15): shader cache compile & ring allocation climb from 320 -> 1180 MiB.
			tr.samples.push_back({ 0, 320.0, true, ChaosSoakV2::VramTransitionKind::Warmup });
			tr.samples.push_back({ 10, 890.0, true, ChaosSoakV2::VramTransitionKind::Warmup });

			// Steady-state epoch (frames 20..3220): bounded around 1180 MiB across Live, Rebuild, LUT,
			// pipeline_slots_off, and D3D11 device-recreate cycles with +-64 KiB (0.0625 MiB) WDDM page jitter.
			static constexpr ChaosSoakV2::VramTransitionKind kPhases[6] = {
				ChaosSoakV2::VramTransitionKind::PostCycleQuiescent,
				ChaosSoakV2::VramTransitionKind::SteadyLive,
				ChaosSoakV2::VramTransitionKind::LutHotReload,
				ChaosSoakV2::VramTransitionKind::PipelineSlotsOffToggle,
				ChaosSoakV2::VramTransitionKind::RendererRebuild,
				ChaosSoakV2::VramTransitionKind::DeviceRecreate
			};
			for (int i = 0; i <= 32; ++i)
			{
				const int frame = 20 + i * 100;
				const ChaosSoakV2::VramTransitionKind kind =
					(i == 32) ? ChaosSoakV2::VramTransitionKind::PostCycleQuiescent : kPhases[static_cast<size_t>(i) % 6u];
				const double pageJitter = ((i % 2) == 0) ? 0.0625 : -0.0625;
				const double transientBump = (kind == ChaosSoakV2::VramTransitionKind::RendererRebuild) ? 12.0 : 0.0;
				tr.samples.push_back({ frame, 1180.0 + transientBump + pageJitter, true, kind });
			}
			return tr;
		}

		SoakInvariants::CapturedImage10 MakeCleanLetterboxImage10(int w, int h, int barH, uint16_t barBlackCode)
		{
			SoakInvariants::CapturedImage10 img;
			img.width = w;
			img.height = h;
			img.rgb.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u, barBlackCode);
			for (int y = barH; y < h - barH; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const uint16_t r = static_cast<uint16_t>(128 + ((x * 5 + y * 3) % 700));
					const uint16_t g = static_cast<uint16_t>(140 + ((x * 3 + y * 7) % 680));
					const uint16_t b = static_cast<uint16_t>(110 + ((x * 7 + y * 2) % 720));
					img.Set(x, y, r, g, b);
				}
			}
			return img;
		}

		ChaosSoakV2::Oracle5ProgressAndLatencyTrace MakeValidOracle5Trace()
		{
			ChaosSoakV2::Oracle5ProgressAndLatencyTrace tr;
			tr.legName = "Valid60pLatencyAndReuseLeg";
			tr.rateNum = 60000;
			tr.rateDen = 1001;
			tr.maxQueuedFrames = 6;
			tr.minLatencySamples = 4u;

			uint64_t prevCounter = 4u;
			double prevGauge = 78.0;
			for (int i = 0; i < 5; ++i)
			{
				SoakInvariants::LatencyGaugeSample s;
				s.frameIndex = i * 20;
				s.elapsedMs = 150.0 + static_cast<double>(i) * 333.6;
				s.counterAvailable = true;
				s.submissionCounter = prevCounter + 20u;
				s.exitLatencyMs = 82.0 + static_cast<double>(i % 3) * 1.25 + static_cast<double>(i) * 0.02;
				s.queueDepth = 4u;
				SoakInvariants::ClassifyLatencyGaugeSample(s, prevCounter, prevGauge);
				prevCounter = s.submissionCounter;
				prevGauge = s.exitLatencyMs;
				tr.latencySamples.push_back(s);
			}

			tr.segments.push_back({ "pre-pause-active", false, 1u, 60u, 2 });
			tr.segments.push_back({ "slots-off-paused", true, 60u, 60u, 0 });
			tr.segments.push_back({ "post-device-recreate", false, 60u, 120u, 3 });

			ChaosSoakV2::RepeatReuseInvalidationCheck rc;
			rc.transitionLabel = "live-lut-and-param-hot-reload";
			rc.cachedKey.sourceSequence = 42u;
			rc.cachedKey.cadenceRepeat = false;
			rc.cachedKey.nextIsRepeat = true;
			rc.cachedKey.frameGeneration = 1u;
			rc.cachedKey.settingsGeneration = 7u;
			rc.cachedKey.geometry = 0x1111ULL;
			rc.cachedKey.colour = 0x2222ULL;
			rc.cachedKey.hookState = 0x3333ULL;
			rc.cachedKey.extension = 0x4444ULL;

			rc.postMutationRepeatKey = rc.cachedKey;
			rc.postMutationRepeatKey.cadenceRepeat = true;
			rc.postMutationRepeatKey.settingsGeneration = 8u; // Live param_* / LUT stage edit bumped settingsGeneration & colour
			rc.postMutationRepeatKey.colour = 0x9999ULL;
			rc.runtimeServedCachedFrame = false;
			rc.expectVisualOutputChange = true;
			rc.preMutationFrameSha256 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
			rc.postMutationFrameSha256 = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
			tr.reuseChecks.push_back(rc);
			return tr;
		}

		ChaosSoakV2::Oracle6ParityTrace MakeValidOracle6Trace()
		{
			ChaosSoakV2::Oracle6ParityTrace tr;
			tr.traceName = "ValidFaultRecoveryOriginalAndTeardownParity";

			// Build headings using production FallbackStatus::Registry + FallbackStatus::Format!
			FallbackStatus::Registry faultReg;
			faultReg.Engage("calibration LUT", "failed to parse malformed .cube header; bypassed");
			faultReg.Engage("invalid settings", "dejudder_warp_stage 'cached' refused; kept 'rendered'");

			FallbackStatus::Registry recoveryReg; // Empty -> "Fallbacks engaged: none"

			ChaosSoakV2::FaultFallbackTransition ft;
			ft.faultLabel = "adversarial-invalid-lut-and-choice";
			ft.expectedFaultFallbackIds = { "calibration LUT", "invalid settings" };
			ft.faultFallbacksHeading = faultReg.Heading();
			ft.recoveryFallbacksHeading = recoveryReg.Heading();
			tr.faultTransitions.push_back(ft);

			tr.originalPathway.checked = true;
			tr.originalPathway.legLabel = "pipeline_original_pathway=on";
			tr.originalPathway.vpvComputePassDispatches = 0;
			tr.originalPathway.tdPassDispatches = 0;
			tr.originalPathway.tdAllocatedGpuBytes = 0;
			tr.originalPathway.computeOnceSummaryLogged = false;
			tr.originalPathway.postWarmupVpvShaderCompiles = 0;

			ChaosSoakV2::TeardownAndRecreateAudit ta;
			ta.eventLabel = "pipeline_slots_off+d3d11_device_recreate";
			ta.disabledSlotsPassDispatches = 0;
			ta.disabledSlotsRetainedGpuBytes = 0;
			ta.liveGpuAllocationsAfterTeardown = 0;
			ta.vramUsersBytesAfterTeardown = 0;
			ta.hungWorkerThreads = 0;
			tr.teardownAudits.push_back(ta);
			return tr;
		}
	}

	TEST_CLASS(ChaosSoakV2OracleTests)
	{
	public:
		// =====================================================================
		// ORACLE 1: Valid Complete Leg + Same-Input Negative Controls (Rule 3)
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Oracle1_CompleteLegPassesAndExceptionUafOrIncompleteTeardownNegativeControlsFail)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Oracle1_CompleteLegPassesAndExceptionUafOrIncompleteTeardownNegativeControlsFail)
		{
			const ChaosSoakV2::Oracle1LegTrace valid = MakeValidOracle1Trace();
			const ChaosSoakV2::OracleVerdict ok = ChaosSoakV2::EvaluateOracle1LegSafetyAndTeardown(valid);
			Assert::IsTrue(ok.passed, WideMsg(ok.message).c_str());
			Assert::AreEqual(1, ok.oracleId);
			Assert::IsTrue(ok.failureCode.empty());

			// Negative Control 1A (Rule 3): Early exit before CommitTeardownVerified() fails closed!
			{
				ChaosSoakV2::Oracle1LegTrace earlyExitTrace;
				earlyExitTrace.legName = "EarlyReturnLeg";
				ChaosSoakV2::ExecuteLegFailClosed(earlyExitTrace, [](ChaosSoakV2::ScopedLegExecutionGuard& guard) {
					guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::Started);
					// Intentionally return early without CommitTeardownVerified!
				});
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle1LegSafetyAndTeardown(earlyExitTrace);
				Assert::IsFalse(bad.passed, L"Oracle 1 negative control 1A: early exit skipping teardown must fail closed");
				Assert::AreEqual(std::string("INCOMPLETE_LEG_TEARDOWN"), bad.failureCode);
				Assert::IsTrue(bad.message.find("incomplete leg execution") != std::string::npos);
			}

			// Negative Control 1B (Rule 3): Thrown C++ exception caught by ExecuteLegFailClosed fails closed!
			{
				ChaosSoakV2::Oracle1LegTrace thrownTrace;
				thrownTrace.legName = "ThrownExceptionLeg";
				ChaosSoakV2::ExecuteLegFailClosed(thrownTrace, [](ChaosSoakV2::ScopedLegExecutionGuard& guard) {
					guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::Started);
					throw std::runtime_error("simulated mid-leg invariant exception");
				});
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle1LegSafetyAndTeardown(thrownTrace);
				Assert::IsFalse(bad.passed, L"Oracle 1 negative control 1B: thrown C++ exception must fail closed");
				Assert::AreEqual(std::string("UNHANDLED_CPP_EXCEPTION"), bad.failureCode);
				Assert::IsTrue(bad.message.find("simulated mid-leg invariant exception") != std::string::npos);
			}

			// Negative Control 1C (Rule 3): Single-field SEH access violation (0xC0000005) on same passing trace fails!
			{
				ChaosSoakV2::Oracle1LegTrace sehFault = valid;
				sehFault.sehExceptionCode = 0xC0000005u;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle1LegSafetyAndTeardown(sehFault);
				Assert::IsFalse(bad.passed, L"Oracle 1 negative control 1C: SEH 0xC0000005 must fail closed");
				Assert::AreEqual(std::string("SEH_HARDWARE_FAULT"), bad.failureCode);
				Assert::IsTrue(bad.message.find("C0000005") != std::string::npos);
			}

			// Negative Control 1D (Rule 3): Single-field SourceBuffer post-destruction UAF (+1) on same passing trace fails!
			{
				ChaosSoakV2::Oracle1LegTrace uafFault = valid;
				uafFault.sourceBufferUafCount = 1;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle1LegSafetyAndTeardown(uafFault);
				Assert::IsFalse(bad.passed, L"Oracle 1 negative control 1D: +1 SourceBuffer UAF must fail closed");
				Assert::AreEqual(std::string("SOURCE_BUFFER_UAF"), bad.failureCode);
			}

			// Negative Control 1E (Rule 3): Single-field teardown join exceeding derived 3000.0 ms ceiling fails!
			{
				ChaosSoakV2::Oracle1LegTrace slowTeardown = valid;
				slowTeardown.stopAndDestroyMs = ChaosSoakV2::kDerivedMaxTeardownJoinMs + 25.0;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle1LegSafetyAndTeardown(slowTeardown);
				Assert::IsFalse(bad.passed, L"Oracle 1 negative control 1E: Stop()+Destroy() > 3000 ms must fail");
				Assert::AreEqual(std::string("TEARDOWN_JOIN_TIMEOUT"), bad.failureCode);
			}

			// Negative Control 1F (Rule 3, MED-1): Live refcount + aliveMagic SourceBuffer tracker catches both
			// retained post-Destroy() references (refs > 1) and post-destruction Release() UAF!
			{
				struct RefTrackedBuffer
				{
					std::atomic<uint32_t> aliveMagic{ ChaosSoakV2::kSourceBufferAliveMagic };
					std::atomic<long> references{ 1 };
					std::atomic<int>* uafCount = nullptr;
					void AddRef() noexcept { references.fetch_add(1, std::memory_order_relaxed); }
					void Release() noexcept
					{
						if (aliveMagic.load(std::memory_order_acquire) != ChaosSoakV2::kSourceBufferAliveMagic)
						{
							if (uafCount)
								uafCount->fetch_add(1, std::memory_order_relaxed);
							return;
						}
						references.fetch_sub(1, std::memory_order_acq_rel);
					}
					void MarkDestroyed() noexcept { aliveMagic.store(0xDEADDEADu, std::memory_order_release); }
				};

				std::atomic<int> uafCount{ 0 };
				RefTrackedBuffer balancedBuf;
				balancedBuf.uafCount = &uafCount;
				balancedBuf.AddRef();
				balancedBuf.Release();
				ChaosSoakV2::Oracle1LegTrace balancedTrace = valid;
				balancedTrace.liveSourceBufferRefsAtTeardown =
					static_cast<int>((std::max)(0L, balancedBuf.references.load(std::memory_order_acquire) - 1L));
				balancedBuf.MarkDestroyed();
				balancedTrace.sourceBufferUafCount = uafCount.load(std::memory_order_acquire);
				Assert::IsTrue(ChaosSoakV2::EvaluateOracle1LegSafetyAndTeardown(balancedTrace).passed);

				// Leaked refcount after teardown fails closed with RETAINED_SOURCE_BUFFER_REFS:
				RefTrackedBuffer leakedBuf;
				leakedBuf.uafCount = &uafCount;
				leakedBuf.AddRef(); // Renderer retained +1 ref across Destroy()!
				ChaosSoakV2::Oracle1LegTrace retainedTrace = valid;
				retainedTrace.liveSourceBufferRefsAtTeardown =
					static_cast<int>((std::max)(0L, leakedBuf.references.load(std::memory_order_acquire) - 1L));
				const ChaosSoakV2::OracleVerdict badRetained = ChaosSoakV2::EvaluateOracle1LegSafetyAndTeardown(retainedTrace);
				Assert::IsFalse(badRetained.passed, L"Oracle 1 negative control 1F-1: retained SourceBuffer ref must fail");
				Assert::AreEqual(std::string("RETAINED_SOURCE_BUFFER_REFS"), badRetained.failureCode);

				// Late Release() after harness destroys buffer increments uafCount via aliveMagic sentinel:
				leakedBuf.MarkDestroyed();
				leakedBuf.Release();
				ChaosSoakV2::Oracle1LegTrace lateReleaseTrace = valid;
				lateReleaseTrace.sourceBufferUafCount = uafCount.load(std::memory_order_acquire);
				const ChaosSoakV2::OracleVerdict badUaf = ChaosSoakV2::EvaluateOracle1LegSafetyAndTeardown(lateReleaseTrace);
				Assert::IsFalse(badUaf.passed, L"Oracle 1 negative control 1F-2: post-destruction Release() must fail as UAF");
				Assert::AreEqual(std::string("SOURCE_BUFFER_UAF"), badUaf.failureCode);
			}
		}

		// =====================================================================
		// ORACLE 2: Scratch Balance, Overload Recovery + Negative Controls
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Oracle2_ZeroScratchShortageBalanceAndOverloadRecoveryWithNegativeControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Oracle2_ZeroScratchShortageBalanceAndOverloadRecoveryWithNegativeControls)
		{
			const ChaosSoakV2::Oracle2ScratchSnapshot valid = MakeValidOracle2Snapshot();
			const ChaosSoakV2::OracleVerdict ok = ChaosSoakV2::EvaluateOracle2ScratchShortageAndBalance(valid);
			Assert::IsTrue(ok.passed, WideMsg(ok.message).c_str());
			Assert::AreEqual(2, ok.oracleId);

			// Positive Overload -> Immediate Steady Recovery trace:
			ChaosSoakV2::Oracle2ScratchSnapshot overloadLeg = valid;
			overloadLeg.legName = "Intentional4k60OverloadStressLeg";
			overloadLeg.intentionalOverloadLeg = true;
			overloadLeg.gpuScratchShortageCount = 3;
			overloadLeg.standInGpuScratchShortageActive = true;
			overloadLeg.scratchArenaFallbackEngaged = true;
			overloadLeg.arenaExhaustedDelta = 3;

			ChaosSoakV2::Oracle2ScratchSnapshot steadyRecoveryLeg = valid;
			steadyRecoveryLeg.legName = "SubsequentSteadyValidLeg";
			const ChaosSoakV2::OracleVerdict recOk =
				ChaosSoakV2::EvaluateOracle2OverloadToSteadyRecovery(overloadLeg, steadyRecoveryLeg);
			Assert::IsTrue(recOk.passed, WideMsg(recOk.message).c_str());

			// Negative Control 2A (Rule 3): +1 GpuScratchShortage in valid-budget regime fails!
			{
				ChaosSoakV2::Oracle2ScratchSnapshot fault = valid;
				fault.gpuScratchShortageCount = 1;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle2ScratchShortageAndBalance(fault);
				Assert::IsFalse(bad.passed, L"Oracle 2 negative control 2A: +1 GpuScratchShortage in valid leg must fail");
				Assert::AreEqual(std::string("GPU_SCRATCH_SHORTAGE_IN_VALID_REGIME"), bad.failureCode);
				Assert::IsTrue(bad.message.find("td.gpu.scratch_shortage") != std::string::npos);
			}

			// Negative Control 2B (Rule 3): +1 unrecovered GpuScratchShortage persisting on steady leg after overload fails!
			{
				ChaosSoakV2::Oracle2ScratchSnapshot stickySteady = steadyRecoveryLeg;
				stickySteady.standInGpuScratchShortageActive = true;
				const ChaosSoakV2::OracleVerdict bad =
					ChaosSoakV2::EvaluateOracle2OverloadToSteadyRecovery(overloadLeg, stickySteady);
				Assert::IsFalse(bad.passed, L"Oracle 2 negative control 2B: unrecovered shortage on steady leg must fail");
				Assert::AreEqual(std::string("UNRECOVERED_SCRATCH_SHORTAGE_AFTER_OVERLOAD"), bad.failureCode);
			}

			// Negative Control 2C (Rule 3): Retained non-zero inUseBytes at leg teardown fails!
			{
				ChaosSoakV2::Oracle2ScratchSnapshot retained = valid;
				retained.inUseBytesAtBoundary = 4096ULL;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle2ScratchShortageAndBalance(retained);
				Assert::IsFalse(bad.passed, L"Oracle 2 negative control 2C: retained inUseBytes > 0 must fail");
				Assert::AreEqual(std::string("RETAINED_SCRATCH_IN_USE_BYTES"), bad.failureCode);
			}

			// Negative Control 2D (Rule 3): Unbalanced scope acquire vs release count fails!
			{
				ChaosSoakV2::Oracle2ScratchSnapshot unclosed = valid;
				unclosed.scopeReleaseCount = unclosed.scopeAcquireCount - 1u;
				unclosed.openScopesAtBoundary = 1u;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle2ScratchShortageAndBalance(unclosed);
				Assert::IsFalse(bad.passed, L"Oracle 2 negative control 2D: unclosed ScratchArena scope must fail");
				Assert::AreEqual(std::string("UNBALANCED_SCRATCH_SCOPES"), bad.failureCode);
			}

			// Negative Control 2E (Rule 3 & Rule 4): Silent overload leg (0 visible shortage/fallback) fails closed!
			{
				ChaosSoakV2::Oracle2ScratchSnapshot silentOverload = valid;
				silentOverload.intentionalOverloadLeg = true;
				const ChaosSoakV2::OracleVerdict bad =
					ChaosSoakV2::EvaluateOracle2OverloadToSteadyRecovery(silentOverload, steadyRecoveryLeg);
				Assert::IsFalse(bad.passed, L"Oracle 2 negative control 2E: silent overload shortage must fail Rule 4");
				Assert::AreEqual(std::string("OVERLOAD_SHORTAGE_NOT_VISIBLE"), bad.failureCode);
			}
		}

		// =====================================================================
		// ORACLE 3: Bounded 4 GB RTX 3050 Ti VRAM + Leak/Spoof Negative Controls
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Oracle3_BoundedRtx3050TiVramPassesAndDriftCeilingOrUnreadableNegativeControlsFail)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Oracle3_BoundedRtx3050TiVramPassesAndDriftCeilingOrUnreadableNegativeControlsFail)
		{
			const ChaosSoakV2::Oracle3VramTrace valid = MakeValidOracle3EnduranceTrace();
			const ChaosSoakV2::DerivedVramBudget derived = ChaosSoakV2::DeriveRtx3050TiVramBudget(valid.geometry);
			// Verify 4 GB RTX 3050 Ti physical budget derivation is strictly below 3584 MiB WDDM budget & 3328 MiB safe limit!
			Assert::IsTrue(derived.effectiveHardCeilingMiB > 1200.0 && derived.effectiveHardCeilingMiB <= 3225.6,
				L"Derived 4K RGBA32F ceiling must fit comfortably inside 4 GB RTX 3050 Ti VramGovernor max budget");

			const ChaosSoakV2::OracleVerdict ok = ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(valid);
			Assert::IsTrue(ok.passed, WideMsg(ok.message).c_str());
			Assert::AreEqual(3, ok.oracleId);

			// Negative Control 3A (Rule 3): Inject monotonic steady-state endurance leak (+0.02 MiB/100f > 0.005 MiB/100f)!
			{
				ChaosSoakV2::Oracle3VramTrace leaky = valid;
				for (ChaosSoakV2::VramTelemetrySample& s : leaky.samples)
				{
					if (s.frameIndex >= leaky.warmupEndFrame)
					{
						s.vramMiB += (static_cast<double>(s.frameIndex - leaky.warmupEndFrame) / 100.0) * 0.02;
						// Keep final quiescent sample within 8 MiB only by making it SteadyLive so OLS alone is isolated!
						if (s.phase == ChaosSoakV2::VramTransitionKind::PostCycleQuiescent)
							s.phase = ChaosSoakV2::VramTransitionKind::SteadyLive;
					}
				}
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(leaky);
				Assert::IsFalse(bad.passed, L"Oracle 3 negative control 3A: +0.02 MiB/100f endurance VRAM leak must fail");
				Assert::AreEqual(std::string("ENDURANCE_VRAM_OLS_LEAK"), bad.failureCode);
			}

			// Negative Control 3B (Rule 3): Quiescent transition-cycle retained leak (+12 MiB > 8 MiB 2x4MiB D3D11 quantum)!
			{
				ChaosSoakV2::Oracle3VramTrace retainedLeak = valid;
				retainedLeak.samples.back().vramMiB += 12.0; // Final PostCycleQuiescent retains +12 MiB
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(retainedLeak);
				Assert::IsFalse(bad.passed, L"Oracle 3 negative control 3B: +12 MiB retained quiescent leak must fail");
				Assert::AreEqual(std::string("QUIESCENT_VRAM_RETAINED_LEAK"), bad.failureCode);
			}

			// Negative Control 3C (Rule 3): Steady-state VRAM spike exceeding derived 4 GB RTX 3050 Ti ceiling fails!
			{
				ChaosSoakV2::Oracle3VramTrace spike = valid;
				spike.samples[10].vramMiB = derived.effectiveHardCeilingMiB + 25.0;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(spike);
				Assert::IsFalse(bad.passed, L"Oracle 3 negative control 3C: VRAM spike above derived ceiling must fail");
				Assert::AreEqual(std::string("STEADY_VRAM_CEILING_EXCEEDED"), bad.failureCode);
			}

			// Negative Control 3D (Rule 3): Unreadable counter (readable=false) fails closed!
			{
				ChaosSoakV2::Oracle3VramTrace unreadable = valid;
				unreadable.samples[5].readable = false;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(unreadable);
				Assert::IsFalse(bad.passed, L"Oracle 3 negative control 3D: unreadable VRAM counter must fail closed");
				Assert::AreEqual(std::string("VRAM_TELEMETRY_UNREADABLE_OR_NAN"), bad.failureCode);
			}

			// Negative Control 3E (Rule 3): NaN counter and 0.0 MiB zero-spoofed counter when hardwareRequired=true fail closed!
			{
				ChaosSoakV2::Oracle3VramTrace nanSample = valid;
				nanSample.samples[6].vramMiB = std::numeric_limits<double>::quiet_NaN();
				const ChaosSoakV2::OracleVerdict badNan = ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(nanSample);
				Assert::IsFalse(badNan.passed, L"Oracle 3 negative control 3E-1: NaN VRAM reading must fail closed");
				Assert::AreEqual(std::string("VRAM_TELEMETRY_UNREADABLE_OR_NAN"), badNan.failureCode);

				ChaosSoakV2::Oracle3VramTrace zeroSpoof = valid;
				zeroSpoof.samples[6].vramMiB = 0.0;
				const ChaosSoakV2::OracleVerdict badZero = ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(zeroSpoof);
				Assert::IsFalse(badZero.passed, L"Oracle 3 negative control 3E-2: 0.0 MiB spoof on hardware must fail closed");
				Assert::AreEqual(std::string("VRAM_TELEMETRY_ZERO_SPOOFED"), badZero.failureCode);
			}

			// Negative Control 3F (Rule 3, HIGH-4): Frame-0 Warmup spike exceeding 4 GB RTX 3050 Ti hard ceiling AND
			// 0.0 MiB zero-clamped WARP PrivateBytes (hardwareRequired=false) must BOTH fail closed!
			{
				ChaosSoakV2::Oracle3VramTrace warmupSpike = valid;
				warmupSpike.samples[0].frameIndex = 0;
				warmupSpike.samples[0].phase = ChaosSoakV2::VramTransitionKind::Warmup;
				warmupSpike.samples[0].vramMiB = derived.effectiveHardCeilingMiB + 10.0;
				const ChaosSoakV2::OracleVerdict badWarmup = ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(warmupSpike);
				Assert::IsFalse(badWarmup.passed, L"Oracle 3 negative control 3F-1: frame-0 Warmup spike above 4 GB ceiling must fail");
				Assert::AreEqual(std::string("STEADY_VRAM_CEILING_EXCEEDED"), badWarmup.failureCode);

				ChaosSoakV2::Oracle3VramTrace warpZero = valid;
				warpZero.hardwareRequired = false;
				warpZero.samples[6].vramMiB = 0.0;
				const ChaosSoakV2::OracleVerdict badWarpZero = ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(warpZero);
				Assert::IsFalse(badWarpZero.passed, L"Oracle 3 negative control 3F-2: 0.0 MiB WARP PrivateBytes must fail closed");
				Assert::AreEqual(std::string("VRAM_TELEMETRY_ZERO_SPOOFED"), badWarpZero.failureCode);
			}
		}

		// =====================================================================
		// ORACLE 4: Zero FP32/FP16 NaN/Inf & Zero Black-Bar Spill + Negative Controls
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Oracle4_CleanFramesPassAndSingleFp16Fp32NanInfOrBarSpillPixelNegativeControlsFail)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Oracle4_CleanFramesPassAndSingleFp16Fp32NanInfOrBarSpillPixelNegativeControlsFail)
		{
			const int w = 64, h = 48, barH = 6;
			ChaosSoakV2::CropBarMaskPolicy floatCrop;
			floatCrop.checkActiveCropBars = true;
			floatCrop.activeRect = { 0, barH, w, h - barH };
			floatCrop.referenceBlackFloat = 0.0;
			floatCrop.allowedFloatBarEpsilon = 0.0;

			// 1. Clean FP32 RGBA32F (fbo_float32 / TD Stage-4 float bridge) frame passes:
			std::vector<float> fp32Clean(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0.0f);
			for (int y = 0; y < h; ++y)
			{
				const bool active = (y >= barH && y < h - barH);
				for (int x = 0; x < w; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
					fp32Clean[idx + 0u] = active ? 0.42f : 0.0f;
					fp32Clean[idx + 1u] = active ? 0.51f : 0.0f;
					fp32Clean[idx + 2u] = active ? 0.37f : 0.0f;
					fp32Clean[idx + 3u] = 1.0f; // Alpha = 1.0 even in black bars must NOT false-trigger RGB bar spill!
				}
			}
			const ChaosSoakV2::OracleVerdict ok32 = ChaosSoakV2::EvaluateOracle4Float32Frame(
				"CleanRgba32fBridge", fp32Clean.data(), w, h, 4, floatCrop);
			Assert::IsTrue(ok32.passed, WideMsg(ok32.message).c_str());

			// Negative Control 4A-1 (Rule 3): Single FP32 quiet NaN pixel (0x7FC00000) & signaling NaN (0x7F800001) fail!
			for (uint32_t nanBits : { 0x7FC00000u, 0x7F800001u })
			{
				std::vector<float> fp32Nan = fp32Clean;
				const size_t target = (static_cast<size_t>(20) * static_cast<size_t>(w) + 33u) * 4u + 1u;
				std::memcpy(&fp32Nan[target], &nanBits, sizeof(uint32_t));
				ChaosSoakV2::PixelIntegrityStats st;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle4Float32Frame(
					"SingleFp32Nan", fp32Nan.data(), w, h, 4, floatCrop,
					ChaosSoakV2::SignalTransferDomain::Float32Bridge, &st);
				Assert::IsFalse(bad.passed, L"Oracle 4 negative control 4A-1: single FP32 NaN pixel must fail");
				Assert::AreEqual(std::string("FP32_NAN_PIXEL_LEAK"), bad.failureCode);
				Assert::AreEqual(size_t{ 1 }, st.nanPixels);
				Assert::AreEqual(33, st.firstBadX);
				Assert::AreEqual(20, st.firstBadY);
			}

			// Negative Control 4B-1 (Rule 3): Single FP32 +Inf (0x7F800000) & -Inf (0xFF800000) pixel fail!
			for (uint32_t infBits : { 0x7F800000u, 0xFF800000u })
			{
				std::vector<float> fp32Inf = fp32Clean;
				const size_t target = (static_cast<size_t>(18) * static_cast<size_t>(w) + 11u) * 4u + 2u;
				std::memcpy(&fp32Inf[target], &infBits, sizeof(uint32_t));
				ChaosSoakV2::PixelIntegrityStats st;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle4Float32Frame(
					"SingleFp32Inf", fp32Inf.data(), w, h, 4, floatCrop,
					ChaosSoakV2::SignalTransferDomain::Float32Bridge, &st);
				Assert::IsFalse(bad.passed, L"Oracle 4 negative control 4B-1: single FP32 Inf pixel must fail");
				Assert::AreEqual(std::string("FP32_INF_PIXEL_LEAK"), bad.failureCode);
				Assert::AreEqual(size_t{ 1 }, st.infPixels);
			}

			// Negative Control 4C-1 (Rule 3): Single FP32 black-bar crop spill pixel fails!
			{
				std::vector<float> fp32Spill = fp32Clean;
				const size_t barTarget = (static_cast<size_t>(barH - 1) * static_cast<size_t>(w) + 15u) * 4u + 0u;
				fp32Spill[barTarget] = 0.004f; // 1 pixel of active processing spill into top letterbox bar
				ChaosSoakV2::PixelIntegrityStats st;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle4Float32Frame(
					"SingleFp32BarSpill", fp32Spill.data(), w, h, 4, floatCrop,
					ChaosSoakV2::SignalTransferDomain::Float32Bridge, &st);
				Assert::IsFalse(bad.passed, L"Oracle 4 negative control 4C-1: single FP32 bar spill pixel must fail");
				Assert::AreEqual(std::string("FP32_CROP_BAR_SPILL"), bad.failureCode);
				Assert::AreEqual(size_t{ 1 }, st.barSpillPixels);
			}

			// 2. Clean FP16 half-float RGBA16F frame passes, and single FP16 NaN / Inf / bar-spill pixels fail:
			std::vector<uint16_t> fp16Clean(fp32Clean.size(), 0u);
			for (size_t i = 0; i < fp32Clean.size(); ++i)
				fp16Clean[i] = ChaosSoakV2::EncodeFloatToFp16Bits(fp32Clean[i]);
			const ChaosSoakV2::OracleVerdict ok16 = ChaosSoakV2::EvaluateOracle4Float16Frame(
				"CleanRgba16fFrame", fp16Clean.data(), w, h, 4, floatCrop);
			Assert::IsTrue(ok16.passed, WideMsg(ok16.message).c_str());

			// Negative Control 4A-2 (Rule 3): Single FP16 NaN bit-patterns (0x7E00 qNaN, 0xFE01 negative sNaN) fail!
			for (uint16_t nan16 : { static_cast<uint16_t>(0x7E00u), static_cast<uint16_t>(0xFE01u) })
			{
				std::vector<uint16_t> fp16Nan = fp16Clean;
				fp16Nan[(static_cast<size_t>(14) * static_cast<size_t>(w) + 9u) * 4u + 0u] = nan16;
				ChaosSoakV2::PixelIntegrityStats st;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle4Float16Frame(
					"SingleFp16Nan", fp16Nan.data(), w, h, 4, floatCrop,
					ChaosSoakV2::SignalTransferDomain::Float16Bridge, &st);
				Assert::IsFalse(bad.passed, L"Oracle 4 negative control 4A-2: single FP16 NaN pixel must fail");
				Assert::AreEqual(std::string("FP16_NAN_PIXEL_LEAK"), bad.failureCode);
				Assert::AreEqual(size_t{ 1 }, st.nanPixels);
			}

			// Negative Control 4B-2 (Rule 3): Single FP16 +Inf (0x7C00) & -Inf (0xFC00) fail!
			for (uint16_t inf16 : { static_cast<uint16_t>(0x7C00u), static_cast<uint16_t>(0xFC00u) })
			{
				std::vector<uint16_t> fp16Inf = fp16Clean;
				fp16Inf[(static_cast<size_t>(22) * static_cast<size_t>(w) + 7u) * 4u + 2u] = inf16;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle4Float16Frame(
					"SingleFp16Inf", fp16Inf.data(), w, h, 4, floatCrop);
				Assert::IsFalse(bad.passed, L"Oracle 4 negative control 4B-2: single FP16 Inf pixel must fail");
				Assert::AreEqual(std::string("FP16_INF_PIXEL_LEAK"), bad.failureCode);
			}

			// 3. Clean 10-bit CapturedImage10 across SDR/HDR10/HLG/DV (studio limited black = 64 & full black = 0)
			//    passes, and single +1-code letterbox/pillarbox spill pixel fails!
			for (bool limited : { false, true })
			{
				const uint16_t black10 = ChaosSoakV2::DeriveReferenceBlackCodeInt(10, limited);
				Assert::AreEqual(limited ? uint16_t{ 64 } : uint16_t{ 0 }, black10);
				const SoakInvariants::CapturedImage10 cleanImg = MakeCleanLetterboxImage10(w, h, barH, black10);
				ChaosSoakV2::CropBarMaskPolicy intCrop;
				intCrop.checkActiveCropBars = true;
				intCrop.activeRect = { 0, barH, w, h - barH };
				intCrop.studioLimitedRange = limited;
				intCrop.integerBitDepth = 10;
				intCrop.allowedIntegerBarLsb = 0u;

				const ChaosSoakV2::OracleVerdict okImg = ChaosSoakV2::EvaluateOracle4CapturedImage10(
					"CleanHdrDvScopeCapture", cleanImg, ChaosSoakV2::SignalTransferDomain::Hdr10Pq, intCrop);
				Assert::IsTrue(okImg.passed, WideMsg(okImg.message).c_str());

				// Negative Control 4C-2 (Rule 3): +1 code spill on a single pixel in the bottom black bar fails!
				SoakInvariants::CapturedImage10 spillImg = cleanImg;
				spillImg.Set(w / 2, h - barH, black10, static_cast<uint16_t>(black10 + 1u), black10);
				ChaosSoakV2::PixelIntegrityStats st;
				const ChaosSoakV2::OracleVerdict badSpill = ChaosSoakV2::EvaluateOracle4CapturedImage10(
					"SinglePixelScopeBarSpill", spillImg, ChaosSoakV2::SignalTransferDomain::Hdr10Pq, intCrop, 0, &st);
				Assert::IsFalse(badSpill.passed, L"Oracle 4 negative control 4C-2: +1 code bar spill pixel must fail");
				Assert::AreEqual(std::string("CAPTURED_CROP_BAR_SPILL"), badSpill.failureCode);
				Assert::AreEqual(size_t{ 1 }, st.barSpillPixels);
				Assert::AreEqual(w / 2, st.firstBadX);
				Assert::AreEqual(h - barH, st.firstBadY);
			}
		}

		// =====================================================================
		// ORACLE 5: Stall-Free Latency, Progress & RepeatReuse + Negative Controls
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Oracle5_StallFreeProgressPassesAndStallLatencyOrStaleReuseNegativeControlsFail)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Oracle5_StallFreeProgressPassesAndStallLatencyOrStaleReuseNegativeControlsFail)
		{
			const ChaosSoakV2::Oracle5ProgressAndLatencyTrace valid = MakeValidOracle5Trace();
			const ChaosSoakV2::OracleVerdict ok = ChaosSoakV2::EvaluateOracle5StallFreeProgressAndReuse(valid);
			Assert::IsTrue(ok.passed, WideMsg(ok.message).c_str());
			Assert::AreEqual(5, ok.oracleId);

			// Negative Control 5A (Rule 3): Single stale ExitLatencyMs sample (render stall) fails!
			{
				ChaosSoakV2::Oracle5ProgressAndLatencyTrace stalled = valid;
				stalled.latencySamples[2].counterAdvanced = false;
				stalled.latencySamples[2].fresh = false;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle5StallFreeProgressAndReuse(stalled);
				Assert::IsFalse(bad.passed, L"Oracle 5 negative control 5A: stale latency sample must fail as render stall");
				Assert::AreEqual(std::string("RENDER_FRAME_STALL_DEADLOCK"), bad.failureCode);
			}

			// Negative Control 5B (Rule 3): Fresh median ExitLatencyMs breaching RateAwareMaxMedianLatencyMs fails!
			{
				ChaosSoakV2::Oracle5ProgressAndLatencyTrace highLat = valid;
				for (size_t i = 0; i < highLat.latencySamples.size(); ++i)
					highLat.latencySamples[i].exitLatencyMs = 240.0 + static_cast<double>(i); // > ~160 ms 59.94p ceiling
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle5StallFreeProgressAndReuse(highLat);
				Assert::IsFalse(bad.passed, L"Oracle 5 negative control 5B: median ExitLatencyMs above ceiling must fail");
				Assert::AreEqual(std::string("MEDIAN_EXIT_LATENCY_BREACH"), bad.failureCode);
			}

			// Negative Control 5C (Rule 3): Stalled GPU sequence progress on active segment fails!
			{
				ChaosSoakV2::Oracle5ProgressAndLatencyTrace noProgress = valid;
				noProgress.segments[2].finalGpuSourceSeq = noProgress.segments[2].initialGpuSourceSeq;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle5StallFreeProgressAndReuse(noProgress);
				Assert::IsFalse(bad.passed, L"Oracle 5 negative control 5C: stalled GPU sequence progress must fail");
				Assert::AreEqual(std::string("GPU_SEQUENCE_FORWARD_PROGRESS_DEADLOCK"), bad.failureCode);
			}

			// Negative Control 5D (Rule 3): Runtime serving cached repeat_render_reuse frame after live toggle fails!
			{
				ChaosSoakV2::Oracle5ProgressAndLatencyTrace servedStale = valid;
				servedStale.reuseChecks[0].runtimeServedCachedFrame = true;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle5StallFreeProgressAndReuse(servedStale);
				Assert::IsFalse(bad.passed, L"Oracle 5 negative control 5D: serving cached frame after invalidation must fail");
				Assert::AreEqual(std::string("STALE_REPEAT_REUSE_FRAME_SERVED"), bad.failureCode);
			}

			// Negative Control 5E (Rule 3): Identical output frame SHA-256 after visual LUT/settings/pathway toggle fails!
			{
				ChaosSoakV2::Oracle5ProgressAndLatencyTrace staleHash = valid;
				staleHash.reuseChecks[0].postMutationFrameSha256 = staleHash.reuseChecks[0].preMutationFrameSha256;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle5StallFreeProgressAndReuse(staleHash);
				Assert::IsFalse(bad.passed, L"Oracle 5 negative control 5E: unchanged output SHA-256 after visual toggle must fail");
				Assert::AreEqual(std::string("STALE_OUTPUT_HASH_AFTER_REUSE_INVALIDATION"), bad.failureCode);
			}
		}

		// =====================================================================
		// ORACLE 6: FallbackCatalog Parity, Original 0-Pass & Teardown Negative Controls
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Oracle6_CleanFallbackParityPassesAndZombieFallbackOriginalDispatchOrLeakNegativeControlsFail)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Oracle6_CleanFallbackParityPassesAndZombieFallbackOriginalDispatchOrLeakNegativeControlsFail)
		{
			const ChaosSoakV2::Oracle6ParityTrace valid = MakeValidOracle6Trace();
			const ChaosSoakV2::OracleVerdict ok = ChaosSoakV2::EvaluateOracle6TeardownRecreateAndFallbackParity(valid);
			Assert::IsTrue(ok.passed, WideMsg(ok.message).c_str());
			Assert::AreEqual(6, ok.oracleId);

			// Verify nested-parentheses & embedded "; " FallbackStatus::Format parsing round-trips cleanly:
			{
				FallbackStatus::Registry nestedReg;
				nestedReg.Engage("output scaling", "libplacebo main scaler alone (adaptive failed; retry (later))");
				const std::vector<ChaosSoakV2::ParsedFallbackEntry> parsed =
					ChaosSoakV2::ParseFallbacksHeading(nestedReg.Heading());
				Assert::AreEqual(size_t{ 1 }, parsed.size());
				Assert::AreEqual(std::string("output scaling"), parsed[0].id);
				Assert::AreEqual(std::string("libplacebo main scaler alone (adaptive failed; retry (later))"), parsed[0].reason);
			}

			// Negative Control 6A (Rule 3): Zombie un-cleared FallbackCatalog ID after recovery fails!
			{
				FallbackStatus::Registry zombieReg;
				zombieReg.Engage("calibration LUT", "stale LUT drop entry never released");
				ChaosSoakV2::Oracle6ParityTrace zombieTrace = valid;
				zombieTrace.faultTransitions[0].recoveryFallbacksHeading = zombieReg.Heading();
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle6TeardownRecreateAndFallbackParity(zombieTrace);
				Assert::IsFalse(bad.passed, L"Oracle 6 negative control 6A: zombie fallback after recovery must fail");
				Assert::AreEqual(std::string("ZOMBIE_FALLBACK_AFTER_RECOVERY"), bad.failureCode);
				Assert::IsTrue(bad.message.find("calibration LUT") != std::string::npos);
			}

			// Negative Control 6B (Rule 3 & Rule 4): Silent fault (expected FallbackCatalog ID absent during fault leg) fails!
			{
				FallbackStatus::Registry partialFaultReg;
				partialFaultReg.Engage("calibration LUT", "failed to parse .cube"); // "invalid settings" missing!
				ChaosSoakV2::Oracle6ParityTrace silentFault = valid;
				silentFault.faultTransitions[0].faultFallbacksHeading = partialFaultReg.Heading();
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle6TeardownRecreateAndFallbackParity(silentFault);
				Assert::IsFalse(bad.passed, L"Oracle 6 negative control 6B: missing expected fault fallback must fail Rule 4");
				Assert::AreEqual(std::string("MISSING_EXPECTED_FAULT_FALLBACK"), bad.failureCode);
				Assert::IsTrue(bad.message.find("invalid settings") != std::string::npos);
			}

			// Negative Control 6C (Rule 3): Non-zero (+1) VP-V compute or TD pass dispatch during pipeline_original_pathway fails!
			{
				ChaosSoakV2::Oracle6ParityTrace origDispatch = valid;
				origDispatch.originalPathway.tdPassDispatches = 1;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle6TeardownRecreateAndFallbackParity(origDispatch);
				Assert::IsFalse(bad.passed, L"Oracle 6 negative control 6C: +1 TD pass on Original pathway must fail");
				Assert::AreEqual(std::string("ORIGINAL_PATHWAY_NONZERO_VPV_WORK"), bad.failureCode);
			}

			// Negative Control 6D (Rule 3): Non-zero disabled-slot pass/bytes during pipeline_slots_off fails!
			{
				ChaosSoakV2::Oracle6ParityTrace slotLeak = valid;
				slotLeak.teardownAudits[0].disabledSlotsPassDispatches = 1;
				const ChaosSoakV2::OracleVerdict bad = ChaosSoakV2::EvaluateOracle6TeardownRecreateAndFallbackParity(slotLeak);
				Assert::IsFalse(bad.passed, L"Oracle 6 negative control 6D: +1 disabled slot pass must fail");
				Assert::AreEqual(std::string("PIPELINE_SLOTS_OFF_RESIDUAL_ACTIVITY"), bad.failureCode);
			}

			// Negative Control 6E (Rule 3): +1 leaked GPU allocation or +1 hung worker thread after teardown/device-recreate fails!
			{
				ChaosSoakV2::Oracle6ParityTrace gpuLeak = valid;
				gpuLeak.teardownAudits[0].liveGpuAllocationsAfterTeardown = 1;
				const ChaosSoakV2::OracleVerdict badAlloc = ChaosSoakV2::EvaluateOracle6TeardownRecreateAndFallbackParity(gpuLeak);
				Assert::IsFalse(badAlloc.passed, L"Oracle 6 negative control 6E-1: +1 leaked GPU allocation after recreate must fail");
				Assert::AreEqual(std::string("LEAKED_GPU_ALLOCATIONS_AFTER_TEARDOWN_OR_RECREATE"), badAlloc.failureCode);

				ChaosSoakV2::Oracle6ParityTrace hungThread = valid;
				hungThread.teardownAudits[0].hungWorkerThreads = 1;
				const ChaosSoakV2::OracleVerdict badHung = ChaosSoakV2::EvaluateOracle6TeardownRecreateAndFallbackParity(hungThread);
				Assert::IsFalse(badHung.passed, L"Oracle 6 negative control 6E-2: +1 hung worker thread after teardown must fail");
				Assert::AreEqual(std::string("HUNG_WORKER_THREADS"), badHung.failureCode);
			}

			// Negative Control 6F (Rule 3, HIGH-2): Exact (id, reason) standing observation matches ONLY that exact
			// reason and rejects same-ID functional faults (no blanket ID allowlisting)!
			{
				FallbackStatus::Registry exactObserveReg;
				exactObserveReg.Engage("skeleton_regulator", "regulator input: observe only; shedding off");
				ChaosSoakV2::Oracle6ParityTrace exactPass = valid;
				exactPass.faultTransitions[0].exemptExactReasonEntries.push_back(
					{ "skeleton_regulator", "regulator input: observe only; shedding off" });
				exactPass.faultTransitions[0].recoveryFallbacksHeading = exactObserveReg.Heading();
				Assert::IsTrue(ChaosSoakV2::EvaluateOracle6TeardownRecreateAndFallbackParity(exactPass).passed,
					L"Exact non-fault standing observation reason must pass");

				FallbackStatus::Registry faultSameIdReg;
				faultSameIdReg.Engage("skeleton_regulator", "shedding active: budget exceeded");
				ChaosSoakV2::Oracle6ParityTrace sameIdFault = exactPass;
				sameIdFault.faultTransitions[0].recoveryFallbacksHeading = faultSameIdReg.Heading();
				const ChaosSoakV2::OracleVerdict badSameId =
					ChaosSoakV2::EvaluateOracle6TeardownRecreateAndFallbackParity(sameIdFault);
				Assert::IsFalse(badSameId.passed, L"Oracle 6 negative control 6F: same-ID fault reason must fail closed");
				Assert::AreEqual(std::string("ZOMBIE_FALLBACK_AFTER_RECOVERY"), badSameId.failureCode);
			}
		}

		// =====================================================================
		// Aggregate 6-Oracle Bundle Gate + Single-Fault Pinpoint Negative Control
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(AllSixOraclesBundle_PassesWhenAllValidAndPinpointsSingleInjectedOracleFault)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AllSixOraclesBundle_PassesWhenAllValidAndPinpointsSingleInjectedOracleFault)
		{
			const ChaosSoakV2::Oracle1LegTrace o1 = MakeValidOracle1Trace();
			const ChaosSoakV2::Oracle2ScratchSnapshot o2 = MakeValidOracle2Snapshot();
			const ChaosSoakV2::Oracle3VramTrace o3 = MakeValidOracle3EnduranceTrace();
			ChaosSoakV2::CropBarMaskPolicy crop;
			crop.checkActiveCropBars = true;
			crop.activeRect = { 0, 6, 64, 42 };
			crop.studioLimitedRange = true;
			crop.integerBitDepth = 10;
			const SoakInvariants::CapturedImage10 cleanImg = MakeCleanLetterboxImage10(64, 48, 6, 64u);
			const ChaosSoakV2::OracleVerdict o4 = ChaosSoakV2::EvaluateOracle4CapturedImage10(
				"BundleCleanCapture", cleanImg, ChaosSoakV2::SignalTransferDomain::DolbyVision, crop);
			const ChaosSoakV2::Oracle5ProgressAndLatencyTrace o5 = MakeValidOracle5Trace();
			const ChaosSoakV2::Oracle6ParityTrace o6 = MakeValidOracle6Trace();

			const ChaosSoakV2::AllOraclesBundleResult allOk =
				ChaosSoakV2::EvaluateAllSixOracles(o1, o2, o3, o4, o5, o6);
			Assert::IsTrue(allOk.allPassed, WideMsg(allOk.combinedFailureReport).c_str());
			Assert::IsTrue(allOk.combinedFailureReport.empty());

			// Same-input negative control (Rule 3): corrupt ONLY Oracle 4 (1 pixel bar spill in DV capture) ->
			// bundle fails and reports ONLY ORACLE-4 while Oracles 1, 2, 3, 5, 6 remain passed!
			SoakInvariants::CapturedImage10 badImg = cleanImg;
			badImg.Set(10, 2, 64u, 64u, 65u);
			const ChaosSoakV2::OracleVerdict o4Bad = ChaosSoakV2::EvaluateOracle4CapturedImage10(
				"BundleSpillCapture", badImg, ChaosSoakV2::SignalTransferDomain::DolbyVision, crop);
			const ChaosSoakV2::AllOraclesBundleResult oneBad =
				ChaosSoakV2::EvaluateAllSixOracles(o1, o2, o3, o4Bad, o5, o6);
			Assert::IsFalse(oneBad.allPassed);
			Assert::IsTrue(oneBad.verdicts[0].passed);
			Assert::IsTrue(oneBad.verdicts[1].passed);
			Assert::IsTrue(oneBad.verdicts[2].passed);
			Assert::IsFalse(oneBad.verdicts[3].passed);
			Assert::IsTrue(oneBad.verdicts[4].passed);
			Assert::IsTrue(oneBad.verdicts[5].passed);
			Assert::IsTrue(oneBad.combinedFailureReport.find("ORACLE-4 FAIL CAPTURED_CROP_BAR_SPILL") != std::string::npos);
		}

		// =====================================================================
		// Production Bug Fix Regression: PROD-BUG-RR-ENTRANCE (RepeatReusePolicy)
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ProdBugRrEntrance_EntranceEpochChangeRefusesStaleRepeatReuseWithNegativeControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ProdBugRrEntrance_EntranceEpochChangeRefusesStaleRepeatReuseWithNegativeControl)
		{
			// Verifies that VpRepeatReuse::VpExtension includes S1 entranceEpoch (PlannedStageEpoch)
			// so mid-repeat async updates to TD EpochSignature(), SRM bitrate quality, vector fields,
			// or 4K route parameters refuse stale PRE_OUTPUT repeat reuse with Refusal::ExtensionChanged,
			// while unchanged cadence repeats still reuse cleanly (Refusal::None).
			VpRepeatReuse::VpExtension present1Ext;
			present1Ext.rebaseFactor = 1.0;
			present1Ext.rebaseFactorX = 1.0;
			present1Ext.rebaseKernel = 2;
			present1Ext.lutSignature = 0x10203040ULL;
			present1Ext.fallbacksSignature = 0x55AAULL;
			present1Ext.registryFingerprint = 0x99887766ULL;
			present1Ext.entranceEpoch = 0x7D2A1001ULL;

			RepeatRenderReuse::RepeatFrameKey cached{};
			cached.sourceSequence = 42ULL;
			cached.cadenceRepeat = false;
			cached.nextIsRepeat = true;
			cached.frameGeneration = 1ULL;
			cached.settingsGeneration = 7ULL;
			cached.geometry = 0xAAA1ULL;
			cached.colour = 0xBBB2ULL;
			cached.hookState = 0xCCC3ULL;
			cached.extension = present1Ext.Signature();

			// 1. Positive control A (unchanged cadence repeat): identical entranceEpoch reuses cleanly.
			RepeatRenderReuse::RepeatFrameKey unchangedRepeat = cached;
			unchangedRepeat.cadenceRepeat = true;
			unchangedRepeat.extension = present1Ext.Signature();
			const RepeatRenderReuse::Decision okReuse =
				RepeatRenderReuse::RepeatReuseRules::Compare(cached, /*cacheValid=*/true, unchangedRepeat);
			Assert::IsTrue(okReuse.reuse, L"Unchanged entranceEpoch on a cadence repeat must reuse PRE_OUTPUT cache");
			Assert::IsTrue(okReuse.refusal == RepeatRenderReuse::Refusal::None);

			// 2. Positive control B (PROD-BUG-RR-ENTRANCE fix): async S1 entranceEpoch change at same
			//    settingsGeneration immediately invalidates repeat reuse with Refusal::ExtensionChanged!
			VpRepeatReuse::VpExtension asyncUpdatedExt = present1Ext;
			asyncUpdatedExt.entranceEpoch = 0x7D2A2002ULL;
			Assert::AreNotEqual(present1Ext.Signature(), asyncUpdatedExt.Signature(),
				L"VpExtension::Signature() must change when entranceEpoch changes");

			RepeatRenderReuse::RepeatFrameKey mutatedRepeat = unchangedRepeat;
			mutatedRepeat.extension = asyncUpdatedExt.Signature();
			const RepeatRenderReuse::Decision refused =
				RepeatRenderReuse::RepeatReuseRules::Compare(cached, /*cacheValid=*/true, mutatedRepeat);
			Assert::IsFalse(refused.reuse, L"Changed entranceEpoch must refuse stale PRE_OUTPUT repeat reuse");
			Assert::IsTrue(refused.refusal == RepeatRenderReuse::Refusal::ExtensionChanged);

			// 3. Same-input negative control (Rule 3): pre-fix signature omitting entranceEpoch stays blind
			//    to the async S1 mutation and falsely serves the stale cached frame!
			auto legacyPreFixSignature = [](const VpRepeatReuse::VpExtension& e) -> uint64_t {
				return RepeatRenderReuse::Signature()
					.Add(e.rebaseFactor).Add(e.rebaseFactorX).Add(e.rebaseKernel).Add(e.lutSignature)
					.Add(e.subtitleSignature).Add(e.fallbacksSignature).Add(e.registryFingerprint).Value();
			};
			Assert::AreEqual(legacyPreFixSignature(present1Ext), legacyPreFixSignature(asyncUpdatedExt),
				L"Pre-fix negative control: omitting entranceEpoch leaves VpExtension hash unchanged");
			RepeatRenderReuse::RepeatFrameKey legacyCached = cached;
			legacyCached.extension = legacyPreFixSignature(present1Ext);
			RepeatRenderReuse::RepeatFrameKey legacyMutated = unchangedRepeat;
			legacyMutated.extension = legacyPreFixSignature(asyncUpdatedExt);
			const RepeatRenderReuse::Decision staleBug =
				RepeatRenderReuse::RepeatReuseRules::Compare(legacyCached, /*cacheValid=*/true, legacyMutated);
			Assert::IsTrue(staleBug.reuse, L"Negative control proves pre-fix blindness would falsely reuse stale cache");
		}

		// =====================================================================
		// PROD-BUG-EDGE-BLANKING-UNAPPLIED: Red->Green Geometry & Negative Control
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ProdBugEdgeBlanking_FitPictureIntoLitAreaPreventsBarSpillAndPreservesAspect)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ProdBugEdgeBlanking_FitPictureIntoLitAreaPreventsBarSpillAndPreservesAspect)
		{
			const AlphaSourceCrop::PresentationRect panel{ 0.0, 0.0, 1920.0, 1080.0 };
			const EdgeBlanking::Insets insets{ 16, 0, 0, 12 }; // blank_left=16, blank_bottom=12

			// 1. Anamorphic 1.3333 picture [240, 0, 1680, 1080] (exact 4:3 aspect on 1920x1080 panel):
			const AlphaSourceCrop::PresentationRect anamorphicPic{ 240.0, 0.0, 1680.0, 1080.0 };
			// Same-input negative control (pre-fix un-applied blanking): raw picture spills into y=[1068..1080)!
			Assert::IsTrue(anamorphicPic.bottom > panel.bottom - insets.bottom,
				L"Negative control: un-blanked picture must spill into bottom 12 px blanked strip");

			EdgeBlanking::Result litRes{};
			const AlphaSourceCrop::PresentationRect fittedAna =
				EdgeBlanking::FitPictureIntoLitArea(anamorphicPic, panel, insets, &litRes);
			Assert::IsTrue(litRes.applied, L"Valid insets {16,0,0,12} must apply");
			Assert::IsFalse(litRes.rejected);
			Assert::IsTrue(fittedAna.left >= 16.0 && fittedAna.right <= 1920.0,
				L"Fitted picture must stay strictly inside lit horizontal bounds [16, 1920]");
			Assert::IsTrue(fittedAna.top >= 0.0 && fittedAna.bottom <= 1068.0,
				L"Fitted picture must stay strictly inside lit vertical bounds [0, 1068]");
			const double origAspect = (anamorphicPic.right - anamorphicPic.left) / (anamorphicPic.bottom - anamorphicPic.top);
			const double newAspect = (fittedAna.right - fittedAna.left) / (fittedAna.bottom - fittedAna.top);
			Assert::IsTrue(std::fabs(newAspect - origAspect) < 1e-9,
				L"EdgeBlanking::FitPictureIntoLitArea must preserve exact anamorphic picture aspect ratio");

			// 2. Full-frame 16:9 picture [0, 0, 1920, 1080] with blank_left=48, blank_bottom=24:
			const EdgeBlanking::Insets baseBlank{ 48, 0, 0, 24 };
			const AlphaSourceCrop::PresentationRect fittedFull =
				EdgeBlanking::FitPictureIntoLitArea(panel, panel, baseBlank, &litRes);
			Assert::IsTrue(litRes.applied);
			Assert::IsTrue(fittedFull.left >= 48.0 && fittedFull.right <= 1920.0);
			Assert::IsTrue(fittedFull.top >= 0.0 && fittedFull.bottom <= 1056.0);
			Assert::IsTrue(std::fabs(((fittedFull.right - fittedFull.left) / (fittedFull.bottom - fittedFull.top)) - (16.0 / 9.0)) < 1e-9);

			// 3. Rejected excessive insets (>= half of axis) & degenerate empty picture leave applied == false:
			EdgeBlanking::Result rejRes{};
			const AlphaSourceCrop::PresentationRect rejPic =
				EdgeBlanking::FitPictureIntoLitArea(anamorphicPic, panel, EdgeBlanking::Insets{ 1000, 0, 0, 0 }, &rejRes);
			Assert::IsTrue(rejRes.rejected && !rejRes.applied);
			Assert::AreEqual(anamorphicPic.left, rejPic.left);
			Assert::AreEqual(anamorphicPic.bottom, rejPic.bottom);

			EdgeBlanking::Result degRes{};
			const AlphaSourceCrop::PresentationRect emptyPic{ 0.0, 0.0, 0.0, 0.0 };
			const AlphaSourceCrop::PresentationRect fittedEmpty =
				EdgeBlanking::FitPictureIntoLitArea(emptyPic, panel, insets, &degRes);
			Assert::IsFalse(degRes.applied, L"Degenerate empty picture must report applied == false");
			Assert::AreEqual(0.0, fittedEmpty.right);
		}

		// =====================================================================
		// PROD-BUG-DEQUEUE-EPOCH-ORDERING: Red->Green Same-Frame Epoch Reuse
		// (Pure-CPU SkeletonMemo invariant companion to live DLL integration proof
		//  WaveSeal-DolbyVisionTunnelR210OnSurvivingHwnd in VirtualHdmiChaosSoakV2Tests.cpp,
		//  which invokes VpvHostAccess::OnFrameDequeued under VP_DEBUG_COMPUTE_ONCE=1.)
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ProdBugDequeueEpochOrdering_QueueInvalidationBeforeBeginPreventsDuplicateEntranceCompute)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ProdBugDequeueEpochOrdering_QueueInvalidationBeforeBeginPreventsDuplicateEntranceCompute)
		{
			auto runOrder = [](bool bumpBeforeBegin, uint64_t& outFills, uint64_t& outReuses) {
				VpSkeleton::SkeletonMemo memo;
				memo.SetRenderThread(std::this_thread::get_id());
				uint64_t fillCalls = 0;
				VpSkeleton::OwnerFill p4Fill;
				p4Fill.renderThreadOnly = true;
				p4Fill.fill = [&](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					++fillCalls;
					out.bytes.assign(64u, 0x2Au);
					return true;
				};
				const std::string p4Unit = VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP4SourceStats);
				Assert::IsTrue(
					memo.RegisterOwnerFill(VpSkeleton::kP4SourceStats, VpSkeleton::AcquireForm::Cpu, p4Unit, std::move(p4Fill))
					== VpSkeleton::SkeletonMemo::Registration::Registered);

				if (bumpBeforeBegin)
					memo.BumpEpoch(VpSkeleton::SkeletonMemo::InvalidateCause::Gap);

				// FramePhase::Begin acquires P4(seq-1)
				const VpSkeleton::AcquireResult rBegin =
					memo.Acquire(VpSkeleton::kP4SourceStats, 2u, VpSkeleton::AcquireForm::Cpu);
				Assert::IsTrue(rBegin.Ok());

				if (!bumpBeforeBegin)
					memo.BumpEpoch(VpSkeleton::SkeletonMemo::InvalidateCause::Gap);

				// FramePhase::Entrance on the same frame acquires P4(seq-1)
				const VpSkeleton::AcquireResult rEntrance =
					memo.Acquire(VpSkeleton::kP4SourceStats, 2u, VpSkeleton::AcquireForm::Cpu);
				Assert::IsTrue(rEntrance.Ok());

				outFills = fillCalls;
				outReuses = memo.CountersOf(VpSkeleton::kP4SourceStats).reusedMemo;
			};

			// Fixed order (Gap / Discontinuity / FormatChange BEFORE FramePhase::Begin):
			// Begin computes once and Entrance gets an exact cache hit in the same epoch!
			uint64_t fixedFills = 0, fixedReuses = 0;
			runOrder(/*bumpBeforeBegin=*/true, fixedFills, fixedReuses);
			Assert::AreEqual(uint64_t{ 1u }, fixedFills,
				L"Fixed dequeue order must compute P4 strictly once across Begin + Entrance");
			Assert::AreEqual(uint64_t{ 1u }, fixedReuses,
				L"Fixed dequeue order must reuse Begin's cached P4 entry on Entrance");

			// Same-input negative control (pre-fix LvrHostIngressAndQueue order: Gap AFTER Begin, BEFORE Entrance):
			// deterministically evicts Begin's spot and triggers duplicate computation on Entrance!
			uint64_t brokenFills = 0, brokenReuses = 0;
			runOrder(/*bumpBeforeBegin=*/false, brokenFills, brokenReuses);
			Assert::AreEqual(uint64_t{ 2u }, brokenFills,
				L"Negative control: pre-fix Gap-after-Begin order must reproduce duplicate fill on Entrance");
			Assert::AreEqual(uint64_t{ 0u }, brokenReuses,
				L"Negative control: pre-fix Gap-after-Begin order gets zero cache reuse on Entrance");
		}
	};
}
