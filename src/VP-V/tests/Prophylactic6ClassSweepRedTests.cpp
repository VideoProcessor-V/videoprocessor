// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"

#include <CppUnitTest.h>

#include <ConfigFile.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/ProductSlots.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/colour/display_mapping/ContrastRecoveryWarmupJob.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/modules/control/config/VpvApplyPolicy.h>
#include <VP-V/modules/control/skeleton/RendererHostHelpers.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/capture/filesource/FileHostSettings.h>
#include <VP-V/modules/input/source_analysis/focus_map/FocusMapFill.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutHost.h>
#include <VP-V/modules/repair/grain_split/P10gCpu.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleCut.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvProphylactic6ClassSweepTests
{
	struct ScopedTempIniFile
	{
		std::string path;

		explicit ScopedTempIniFile(const char* text)
		{
			static std::atomic<uint32_t> s_seq{ 0 };
			char tmpDir[MAX_PATH] = {};
			const DWORD len = GetTempPathA(MAX_PATH, tmpDir);
			const std::string base = (len > 0 && len < MAX_PATH) ? std::string(tmpDir, len) : std::string(".\\");
			path = base + "vpv_sweep_red_" + std::to_string(GetCurrentProcessId()) + "_" +
				std::to_string(s_seq.fetch_add(1u) + 1u) + ".cfg";
			std::ofstream out(path.c_str(), std::ios::binary | std::ios::trunc);
			if (text)
				out << text;
		}

		~ScopedTempIniFile()
		{
			if (!path.empty())
				DeleteFileA(path.c_str());
		}
	};

	TEST_CLASS(Prophylactic6ClassSweepRedTests)
	{
	public:
		// SWEEP-01 + SWEEP-06 (Class 1): Calibration takeover teardown clears m_calibrationPatternActive
		// and resumes Dynamic Drive even after ImplState/Adapter detach, and ForgetVpNlsHost erases ABA host keys.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep01And06CalibrationTeardownAndNlsHostTableCleanup)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep01And06CalibrationTeardownAndNlsHostTableCleanup)
		{
			std::atomic_bool patternActive{ true };
			int queueGenerations = 0;
			int queueNotifies = 0;
			int driveResumes = 0;
			int patchReleases = 0;

			CalibrationLutHost::PatternLifecycle lifecycle{};
			lifecycle.suspendDrive = []() { return true; };
			lifecycle.beginQueueGeneration = [&](const char*) { ++queueGenerations; };
			lifecycle.notifyQueue = [&]() { ++queueNotifies; };
			lifecycle.resumeDrive = [&]() { ++driveResumes; };
			lifecycle.releasePatchFallback = [&]() { ++patchReleases; };

			// Same-input negative control: when teardown skips EndPatternsForTeardown on detached adapter,
			// patternActive stays latched true and Dynamic Drive remains suspended (0 resumes).
			Assert::IsTrue(CalibrationLutHost::IsTakingOver(patternActive),
				L"negative control precondition: calibration takeover starts latched active");
			Assert::AreEqual(0, driveResumes, L"negative control: Dynamic Drive stays suspended without teardown hook");

			// Fixed production path (detached adapter == nullptr on GpuReleased / BeforeStop / Original switch):
			CalibrationLutHost::EndPatternsForTeardown(nullptr, patternActive, lifecycle);
			Assert::IsFalse(CalibrationLutHost::IsTakingOver(patternActive),
				L"SWEEP-01: EndPatternsForTeardown must clear atomic takeover latch even when Adapter is detached");
			Assert::AreEqual(1, queueGenerations, L"SWEEP-01: queue generation advanced once");
			Assert::AreEqual(1, queueNotifies, L"SWEEP-01: waiting ingress/render threads notified");
			Assert::AreEqual(1, driveResumes, L"SWEEP-01: suspended Dynamic Drive resumed");
			Assert::AreEqual(1, patchReleases, L"SWEEP-01: calibration patch fallback released");

			// Idempotence check: second teardown call on already-inactive latch performs zero duplicate resumes.
			CalibrationLutHost::EndPatternsForTeardown(nullptr, patternActive, lifecycle);
			Assert::AreEqual(1, driveResumes, L"SWEEP-01: inactive teardown must not double-resume Dynamic Drive");

			// SWEEP-06: Seed VpNlsHostTable with latched safe-fit & failed signature first (proving non-vacuous
			// same-input negative control before ForgetVpNlsHost and preservation on an un-forgotten sibling host),
			// then verify ForgetVpNlsHost erases ABA state for the recycled ImplState* address.
			int recycledHostSlot = 42;
			int liveSiblingHostSlot = 99;
			struct ScopedVpNlsTableCleanup
			{
				const void* a;
				const void* b;
				~ScopedVpNlsTableCleanup()
				{
					Vpv::RendererHost::ForgetVpNlsHost(a);
					Vpv::RendererHost::ForgetVpNlsHost(b);
				}
			} nlsCleanup{ &recycledHostSlot, &liveSiblingHostSlot };

			pl_hook failedNlsHook{};
			failedNlsHook.signature = 0xDEADBEEFCAFE1234ULL;
			Vpv::RendererHost::RecordVpNlsSafeFitRetry(&recycledHostSlot, &failedNlsHook);
			Vpv::RendererHost::RecordVpNlsSafeFitRetry(&liveSiblingHostSlot, &failedNlsHook);

			Assert::IsTrue(Vpv::RendererHost::IsVpNlsSafeFitLatched(&recycledHostSlot),
				L"SWEEP-06 negative control: recycled host pointer starts latched before ForgetVpNlsHost");
			Assert::IsTrue(Vpv::RendererHost::HasFailedVpNlsSignature(&recycledHostSlot),
				L"SWEEP-06 negative control: recycled host pointer carries failed signature before ForgetVpNlsHost");

			Vpv::RendererHost::ForgetVpNlsHost(&recycledHostSlot);
			Assert::IsFalse(Vpv::RendererHost::IsVpNlsSafeFitLatched(&recycledHostSlot),
				L"SWEEP-06: ForgetVpNlsHost leaves zero latched safe-fit state for recycled host pointer");
			Assert::IsFalse(Vpv::RendererHost::HasFailedVpNlsSignature(&recycledHostSlot),
				L"SWEEP-06: ForgetVpNlsHost leaves zero failed signature state for recycled host pointer");
			Assert::IsTrue(Vpv::RendererHost::IsVpNlsSafeFitLatched(&liveSiblingHostSlot),
				L"SWEEP-06 negative control: un-forgotten sibling host retains safeFitLatched");
		}

		// SWEEP-02 (Class 2): SkeletonMemo::Decisions() and LastFallbackCause() strip per-frame ", frame <seq>"
		// suffixes so steady-state FallbackCatalog / RepeatRenderReuse signatures remain frame-invariant.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep02SkeletonMemoFallbackDecisionsStripPerFrameSequenceChurn)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep02SkeletonMemoFallbackDecisionsStripPerFrameSequenceChurn)
		{
			VpSkeleton::SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());

			VpSkeleton::OwnerFill decliningFill;
			decliningFill.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				out.declineReason = "readback unavailable for frame " + std::to_string(req.seq);
				return false;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(
				VpSkeleton::kEdgeMap, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kEdgeMap),
				std::move(decliningFill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

			memo.OnSeal(101u);
			(void)memo.Acquire(VpSkeleton::kEdgeMap, 101u, VpSkeleton::AcquireForm::Cpu);
			const std::string raw101 = memo.LastCause(VpSkeleton::kEdgeMap);
			const std::string steady101 = memo.LastFallbackCause(VpSkeleton::kEdgeMap);
			const std::vector<FallbackCatalog::Decision> dec101 = memo.Decisions();

			memo.OnSeal(102u);
			(void)memo.Acquire(VpSkeleton::kEdgeMap, 102u, VpSkeleton::AcquireForm::Cpu);
			const std::string raw102 = memo.LastCause(VpSkeleton::kEdgeMap);
			const std::string steady102 = memo.LastFallbackCause(VpSkeleton::kEdgeMap);
			const std::vector<FallbackCatalog::Decision> dec102 = memo.Decisions();

			// Same-input negative control: raw forensic LastCause() changes on every frame ("frame 101" vs "frame 102"),
			// which previously churned ImplState::fallbacksSignature on every frame and defeated RepeatRenderReuse.
			Assert::AreNotEqual(raw101, raw102,
				L"negative control: raw LastCause embeds per-frame sequence number and differs across steady frames");

			// Fixed production path: both LastFallbackCause() and Decisions() remain byte-identical across frames.
			Assert::IsFalse(steady101.empty());
			Assert::AreEqual(steady101, steady102,
				L"SWEEP-02: LastFallbackCause must remain invariant across steady-state frames");
			Assert::AreEqual(size_t(1), dec101.size());
			Assert::AreEqual(size_t(1), dec102.size());
			Assert::AreEqual(dec101[0].reason, dec102[0].reason,
				L"SWEEP-02: SkeletonMemo::Decisions() reason must remain invariant across steady-state frames");

			// Also enforce frame-invariance on real production SkeletonGpuDispatcher ("of frame <seq>") and
			// VectorEngine ("pair <from> -> <to>") decline templates (unmasking incomplete per-frame token removal):
			VpSkeleton::SkeletonMemo dispMemo;
			dispMemo.SetRenderThread(std::this_thread::get_id());
			VpSkeleton::OwnerFill tapDecline;
			tapDecline.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				out.declineReason = "the tap plane of frame " + std::to_string(req.seq) + " is not there";
				return false;
			};
			Assert::IsTrue(dispMemo.RegisterOwnerFill(
				VpSkeleton::kEdgeMap, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kEdgeMap),
				std::move(tapDecline)) == VpSkeleton::SkeletonMemo::Registration::Registered);
			dispMemo.OnSeal(201u);
			(void)dispMemo.Acquire(VpSkeleton::kEdgeMap, 201u, VpSkeleton::AcquireForm::Cpu);
			const std::string tapSteady201 = dispMemo.LastFallbackCause(VpSkeleton::kEdgeMap);
			dispMemo.OnSeal(202u);
			(void)dispMemo.Acquire(VpSkeleton::kEdgeMap, 202u, VpSkeleton::AcquireForm::Cpu);
			const std::string tapSteady202 = dispMemo.LastFallbackCause(VpSkeleton::kEdgeMap);
			Assert::AreEqual(tapSteady201, tapSteady202,
				L"SWEEP-02: 'of frame <seq>' production decline reason must remain frame-invariant");

			VpSkeleton::SkeletonMemo pairMemo;
			pairMemo.SetRenderThread(std::this_thread::get_id());
			VpSkeleton::OwnerFill pairDecline;
			pairDecline.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				out.declineReason = "p2 cpu form: pair " + std::to_string(req.seq - 1u) + " -> " +
					std::to_string(req.seq) + " refused (stamps or confirmed cut)";
				return false;
			};
			Assert::IsTrue(pairMemo.RegisterOwnerFill(
				VpSkeleton::kEdgeMap, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kEdgeMap),
				std::move(pairDecline)) == VpSkeleton::SkeletonMemo::Registration::Registered);
			pairMemo.OnSeal(201u);
			(void)pairMemo.Acquire(VpSkeleton::kEdgeMap, 201u, VpSkeleton::AcquireForm::Cpu);
			const std::string pairSteady201 = pairMemo.LastFallbackCause(VpSkeleton::kEdgeMap);
			pairMemo.OnSeal(202u);
			(void)pairMemo.Acquire(VpSkeleton::kEdgeMap, 202u, VpSkeleton::AcquireForm::Cpu);
			const std::string pairSteady202 = pairMemo.LastFallbackCause(VpSkeleton::kEdgeMap);
			Assert::AreEqual(pairSteady201, pairSteady202,
				L"SWEEP-02: 'pair <from> -> <to>' production decline reason must remain frame-invariant");
		}

		// SWEEP-04 (Class 2): SkeletonModule with analysis_lane=off preserves sealed memo entries across
		// cadenceRepeat FramePhase::Begin refreshes via activeMemoSealSeq and clears the guard on OnQueue flush/reset.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep04LaneOffCadenceRepeatPreservesSealedMemoAndOnQueueClearsGuard)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep04LaneOffCadenceRepeatPreservesSealedMemoAndOnQueueClearsGuard)
		{
			namespace RE = RendererExtension;
			ScopedTempIniFile laneOffFile("[vpv.skeleton]\nanalysis_lane: off\n");
			const std::string cfgPath = laneOffFile.path;
			Vpv::Skeleton::SkeletonModule sk([cfgPath](ConfigFile& c) {
				return c.Load(cfgPath, ConfigFile::ReadPolicy::Fresh);
			});
			int fakeHost = 7;
			struct ScopedHostRelease
			{
				Vpv::Skeleton::SkeletonModule& m;
				const void* h;
				~ScopedHostRelease()
				{
					RE::LifecycleFacts lf{};
					lf.host = h;
					lf.kind = RE::Lifecycle::GpuReleased;
					m.OnLifecycle(lf);
				}
			} releaseGuard{ sk, &fakeHost };

			int fillCalls = 0;
			VpSkeleton::OwnerFill countingFill;
			countingFill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				++fillCalls;
				out.bytes.resize(sizeof(uint64_t));
				std::memcpy(out.bytes.data(), &req.seq, sizeof(uint64_t));
				return true;
			};
			Assert::IsTrue(sk.RegisterOwnerFill(
				VpSkeleton::kEdgeMap, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kEdgeMap),
				std::move(countingFill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

			// Materialize MemoHost on fakeHost with analysis_lane=off:
			const Vpv::Skeleton::FrameMemo fmInit = sk.MemoFor(&fakeHost, 7u);
			Assert::IsTrue(fmInit.Valid() && fmInit.memo != nullptr);
			Assert::IsFalse(sk.Active(&fakeHost), L"SWEEP-04 precondition: analysis_lane=off keeps async lane inactive");

			RE::FrameContext begin7{};
			begin7.host = &fakeHost;
			begin7.phase = RE::FramePhase::Begin;
			begin7.seq = 7;
			(void)sk.OnFrame(begin7);
			const uint64_t sealsAfterFirstBegin = fmInit.memo->Seals();
			Assert::IsTrue(fmInit.memo->Acquire(VpSkeleton::kEdgeMap, 7u, VpSkeleton::AcquireForm::Cpu).Ok());
			Assert::AreEqual(1, fillCalls, L"SWEEP-04: initial Begin(seq=7) computes and caches memo entry once");

			// Cadence-repeat refresh on the same seq == 7 must NOT re-seal or evict the cached spot:
			(void)sk.OnFrame(begin7);
			Assert::AreEqual(sealsAfterFirstBegin, fmInit.memo->Seals(),
				L"SWEEP-04: repeated FramePhase::Begin on same seq must not re-run OnSeal when analysis_lane=off");
			Assert::IsTrue(fmInit.memo->Acquire(VpSkeleton::kEdgeMap, 7u, VpSkeleton::AcquireForm::Cpu).Ok());
			Assert::AreEqual(1, fillCalls, L"SWEEP-04: cadenceRepeat Acquire(seq=7) reuses cached spot without recomputing");

			// Queue flush clears activeMemoSealSeq and bumps epoch so post-flush seq == 7 re-seals cleanly:
			RE::QueueFacts flushFacts{};
			flushFacts.host = &fakeHost;
			flushFacts.kind = RE::QueueEvent::Flush;
			sk.OnQueue(flushFacts);
			(void)sk.OnFrame(begin7);
			Assert::AreEqual(sealsAfterFirstBegin + 1u, fmInit.memo->Seals(),
				L"SWEEP-04: OnQueue(Flush) must clear activeMemoSealSeq so post-flush seq=7 seals in new epoch");
			Assert::IsTrue(fmInit.memo->Acquire(VpSkeleton::kEdgeMap, 7u, VpSkeleton::AcquireForm::Cpu).Ok());
			Assert::AreEqual(2, fillCalls, L"SWEEP-04: post-flush seq=7 recomputes cleanly in new epoch");

			// Same-input negative control: calling SkeletonMemo::OnSeal(7) directly twice without activeMemoSealSeq increments Seals():
			VpSkeleton::SkeletonMemo rawMemo;
			rawMemo.SetRenderThread(std::this_thread::get_id());
			rawMemo.OnSeal(7u);
			const uint64_t rawSeals1 = rawMemo.Seals();
			rawMemo.OnSeal(7u);
			Assert::AreEqual(rawSeals1 + 1u, rawMemo.Seals(),
				L"SWEEP-04 negative control: unguarded OnSeal(7) on cadence repeat re-seals every refresh");
		}

		// SWEEP-04 + SWEEP-11 (Class 2 + Class 4): PrepareHdr10PlusDtmFallback holds OnePole envelope and cutSnaps
		// across cadenceRepeat refreshes while engaging a steady fallback reason that does not churn per nit step.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep04And11CadenceRepeatPreservesHdr10PlusEnvelopeAndSteadyFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep04And11CadenceRepeatPreservesHdr10PlusEnvelopeAndSteadyFallback)
		{
			std::vector<std::string> engagedReasons;
			CustomHookChain::Loader dummyShaders{};
			DvHostStage stage(
				dummyShaders,
				[&](const char* id, const std::string& reason) {
					if (std::strcmp(id, "HDR10+ DTM fallback") == 0)
						engagedReasons.push_back(reason);
				},
				[](const char*) {});

			// Frame 1 (initial refresh, cadenceRepeat = false): seed at 1000 nits.
			stage.PrepareHdr10PlusDtmFallback(true, false, 1000.0, 150.0, 24.0, false, true, false);
			const double peakAfterFrame1 = stage.Hdr10PlusFallbackState().trackedPeakNits;
			const uint64_t framesAfterFrame1 = stage.Hdr10PlusFallbackState().fallbackFrames;

			// Frame 1 refresh 2 (cadenceRepeat = true) even if called with a cut flag or new sample: must NOT re-step OnePole!
			stage.PrepareHdr10PlusDtmFallback(true, false, 200.0, 40.0, 24.0, true, true, true);
			Assert::AreEqual(peakAfterFrame1, stage.Hdr10PlusFallbackState().trackedPeakNits, 1e-12,
				L"SWEEP-11: cadenceRepeat refresh must not re-step OnePole envelope or snap cut twice");
			Assert::AreEqual(framesAfterFrame1, stage.Hdr10PlusFallbackState().fallbackFrames,
				L"SWEEP-11: cadenceRepeat refresh must not increment source fallbackFrames");
			Assert::AreEqual(uint64_t(0), stage.Hdr10PlusFallbackState().cutSnaps,
				L"SWEEP-11: cadenceRepeat refresh must not falsely increment cutSnaps");

			// Frame 2 (distinct source frame, cadenceRepeat = false): decays toward 400 nits; Ctrl+I status updates nits,
			// while engaged FallbackCatalog reason stays byte-identical across Frame 1 and Frame 2!
			stage.PrepareHdr10PlusDtmFallback(true, false, 400.0, 80.0, 24.0, false, true, false);
			Assert::IsTrue(stage.Hdr10PlusFallbackState().trackedPeakNits < peakAfterFrame1,
				L"distinct source frame steps OnePole envelope");
			Assert::IsTrue(engagedReasons.size() >= 3u);
			Assert::AreEqual(engagedReasons[0], engagedReasons.back(),
				L"SWEEP-11: engaged FallbackCatalog reason must not churn as trackedPeakNits decays");

			// Same-input negative control: passing cadenceRepeat = false on the repeated refresh steps the filter & snaps cut.
			DvHostStage unguardedStage(dummyShaders, [](const char*, const std::string&) {}, [](const char*) {});
			unguardedStage.PrepareHdr10PlusDtmFallback(true, false, 1000.0, 150.0, 24.0, false, true, false);
			unguardedStage.PrepareHdr10PlusDtmFallback(true, false, 200.0, 40.0, 24.0, true, true, false);
			Assert::AreEqual(200.0, unguardedStage.Hdr10PlusFallbackState().trackedPeakNits, 1e-12,
				L"negative control: without cadenceRepeat guard, repeated refresh snaps envelope to 200 nits");
			Assert::AreEqual(uint64_t(1), unguardedStage.Hdr10PlusFallbackState().cutSnaps,
				L"negative control: without cadenceRepeat guard, repeated refresh increments cutSnaps");
		}

		// SWEEP-10 + [RT-04] + SWEEP-20 (Class 2): Dialog rebuild policy includes all 7 IsVpvRestartKey keys
		// plus OD-05 rebuild keys (case-insensitively), aligns retirement_a..d to ApplyInterface,
		// and FileHostSettings parses documented [ambient] manual room preset for rule evaluation.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep10And20DialogRebuildPolicyAndFileHostAmbientRuleSettings)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep10And20DialogRebuildPolicyAndFileHostAmbientRuleSettings)
		{
			const char* const kSevenRestartKeys[7] = {
				"pipeline_original_pathway",
				"pipeline_order",
				"pipeline_entrance_once",
				"output_segments_merged",
				"frame_analysis_store",
				"resync_event",
				"entrance_gpu_drain"
			};

			// Same-input negative control: IsVpvRendererRebuildKey alone misses all 7 [vpv] global restart keys.
			for (size_t i = 0; i < 7u; ++i)
			{
				Assert::IsFalse(Vpv::ApplyPolicy::IsVpvRendererRebuildKey("vpv", kSevenRestartKeys[i]),
					L"negative control: IsVpvRendererRebuildKey alone returns false for [vpv] global restart key");
			}

			// Fixed dialog predicate (SWEEP-10 + [RT-04] Option 1): catches all 7 global restart keys (including mixed-case)
			// plus OD-05 profile rebuild keys (fbo_float32, dejudder_warp_stage), while excluding live-safe keys.
			for (size_t i = 0; i < 7u; ++i)
			{
				Assert::IsTrue(Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey("vpv", kSevenRestartKeys[i]),
					L"SWEEP-10/[RT-04]: IsVpvDialogRendererRebuildKey must flag every [vpv] restart key");
			}
			Assert::IsTrue(Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey("VPV", "Pipeline_Original_Pathway"),
				L"[RT-04]: IsVpvDialogRendererRebuildKey must normalize mixed-case section and key names");
			Assert::IsTrue(Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey("vprenderer", "fbo_float32"));
			Assert::IsTrue(Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey("vprenderer", "dejudder_warp_stage"));
			Assert::IsTrue(Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey("vprenderer.Default", "fbo_float32"));
			Assert::IsFalse(Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey("vprenderer.default", "saturation"),
				L"live-safe key must not flag dialog renderer rebuild");
			Assert::IsFalse(Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey("vpv", "retirement_a"),
				L"ApplyInterface retirement key must not flag dialog renderer rebuild");
			Assert::IsFalse(Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey("vpv", "activity_toast"),
				L"ApplyInterface toast key must not flag dialog renderer rebuild");

			enum class DummyAction { SaveOnly, ApplyInterface, ApplyProfiles, RestartRenderer };
			for (const char* retKey : { "retirement_a", "retirement_b", "retirement_c", "retirement_d" })
			{
				Assert::IsTrue(
					Vpv::ApplyPolicyDetail::ClassifyChangeFallback("vpv", retKey, DummyAction::ApplyProfiles) == DummyAction::ApplyInterface,
					L"[RT-04]: retirement_a..d must classify consistently as ApplyInterface");
			}

			// SWEEP-20: FileHostSettings reads [ambient] mode=manual + room=lit/dark, staying empty when mode=off.
			ScopedTempIniFile vpvLitFile("[ambient]\nmode: manual\nroom: Lit\n");
			ConfigFile vpvLit;
			Assert::IsTrue(vpvLit.Load(vpvLitFile.path, ConfigFile::ReadPolicy::Fresh));
			const FileSource::FileHostSettings litSettings = FileSource::ReadFileHostSettings(vpvLit);
			Assert::AreEqual(std::string("lit"), litSettings.ambient,
				L"SWEEP-20: manual ambient room=Lit must normalize to 'lit' for FileHost rule lookup");

			ScopedTempIniFile vpvOffFile("[ambient]\nmode: off\nroom: lit\n");
			ConfigFile vpvOff;
			Assert::IsTrue(vpvOff.Load(vpvOffFile.path, ConfigFile::ReadPolicy::Fresh));
			const FileSource::FileHostSettings offSettings = FileSource::ReadFileHostSettings(vpvOff);
			Assert::IsTrue(offSettings.ambient.empty(),
				L"negative control: ambient mode=off must not export a room preset into rule variables");

			ScopedTempIniFile vpvDefaultDarkFile("[ambient]\nmode: manual\n");
			ConfigFile vpvDefaultDark;
			Assert::IsTrue(vpvDefaultDark.Load(vpvDefaultDarkFile.path, ConfigFile::ReadPolicy::Fresh));
			Assert::AreEqual(std::string("dark"), FileSource::ReadFileHostSettings(vpvDefaultDark).ambient,
				L"SWEEP-20: manual ambient with omitted room must default to 'dark'");

			ScopedTempIniFile vpvSensorFile("[ambient]\nmode: sensor\nroom: lit\n");
			ConfigFile vpvSensor;
			Assert::IsTrue(vpvSensor.Load(vpvSensorFile.path, ConfigFile::ReadPolicy::Fresh));
			Assert::IsTrue(FileSource::ReadFileHostSettings(vpvSensor).ambient.empty(),
				L"SWEEP-20 negative control: sensor ambient mode must not export static manual room preset");
		}

		// SWEEP-12 + SWEEP-13 (Class 3 + Class 4): Guarded CPU reads avoid sticky NoOwnerFill latches,
		// and 1-based FocusMapFill Frame 1/2 bounds never acquire non-existent seq == 0.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep12And13UnguardedMemoReadsAndOneBasedFocusMapLagBounds)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep12And13UnguardedMemoReadsAndOneBasedFocusMapLagBounds)
		{
			// 1. SWEEP-12: GrainSplit::LevelCpu::Acquire & AdaptiveDownscale::ReadAplFromMemo on memo without CPU owner fill.
			{
				VpSkeleton::SkeletonMemo memo;
				memo.SetRenderThread(std::this_thread::get_id());
				memo.OnSeal(5u);

				std::vector<double> outNb, outRetained, outGate, outRho1;
				std::string why;
				Assert::IsFalse(GrainSplit::LevelCpu::Acquire(&memo, 5u, 4u, outNb, outRetained, outGate, outRho1, why));
				Assert::IsTrue(memo.LastCause(VpSkeleton::kP10gGrainLevel).empty(),
					L"SWEEP-12: guarded P10gCpu read without registered CPU owner fill must not latch NoOwnerFill");

				AdaptiveDownscale::CutVerdict verdict{};
				AdaptiveDownscale::ReadAplFromMemo(memo, 5u, verdict);
				Assert::IsTrue(memo.LastCause(VpSkeleton::kP4SourceStats).empty(),
					L"SWEEP-12: guarded ReadAplFromMemo without registered P4 fill must not latch NoOwnerFill");

				// Same-input negative control: raw unguarded memo.Acquire latches NoOwnerFill in LastCause & Decisions().
				(void)memo.Acquire(VpSkeleton::kP4SourceStats, 5u, VpSkeleton::AcquireForm::Cpu);
				Assert::IsFalse(memo.LastCause(VpSkeleton::kP4SourceStats).empty(),
					L"negative control: unguarded Acquire permanently latches NoOwnerFill on healthy stream");
			}

			// 2. SWEEP-13: FocusMapFill on 1-based Frame 1 (seq=1) and Frame 2 (seq=2) never queries seq == 0.
			{
				VpSkeleton::SkeletonMemo memo;
				memo.SetRenderThread(std::this_thread::get_id());
				std::atomic<int> zeroSeqCalls{ 0 };

				const FocusMap::Geometry g = FocusMap::Geometry::Make(64, 64);
				VpSkeleton::OwnerFill edgeFill;
				edgeFill.keepFrames = 2;
				edgeFill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					if (req.seq == 0u)
					{
						++zeroSeqCalls;
						out.declineReason = "seq 0 does not exist";
						return false;
					}
					out.bytes.assign(size_t(64) * size_t(64) * sizeof(float), uint8_t(0));
					out.gpu.width = 64u;
					out.gpu.height = 64u;
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(
					VpSkeleton::kEdgeMap, VpSkeleton::AcquireForm::Cpu,
					"input/source_analysis/regions", std::move(edgeFill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

				VpSkeleton::OwnerFill p11Fill;
				p11Fill.keepFrames = 2;
				p11Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					if (req.seq == 0u)
					{
						++zeroSeqCalls;
						out.declineReason = "seq 0 does not exist";
						return false;
					}
					out.bytes.assign(g.Blocks() * size_t(RegionEvidence::kPrecursorChannels) * sizeof(float), uint8_t(0));
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(
					VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Cpu,
					"input/source_analysis/regions", std::move(p11Fill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

				FocusMap::FillConfig cfg{};
				cfg.geometry = [](uint64_t s, int& w, int& h) {
					w = 64; h = 64;
					return s > 0u;
				};
				cfg.p2Expected = []() { return false; };
				Assert::IsTrue(memo.RegisterOwnerFill(
					VpSkeleton::kFocusMap, VpSkeleton::AcquireForm::Cpu,
					FocusMap::kUnitPath, FocusMap::MakeOwnerFill(cfg)) == VpSkeleton::SkeletonMemo::Registration::Registered);

				// Frame 1 (seq = 1): returns transient ReadbackPending (no sticky OwnerDeclined, 0 seq==0 reads).
				memo.OnSeal(1u);
				const VpSkeleton::AcquireResult r1 = memo.Acquire(VpSkeleton::kFocusMap, 1u, VpSkeleton::AcquireForm::Cpu);
				Assert::IsFalse(r1.Ok());
				Assert::IsTrue(r1.cause == VpSkeleton::AcquireCause::ReadbackPending,
					L"SWEEP-13: Frame 1 (seq=1) must return transient ReadbackPending rather than sticky OwnerDeclined");
				Assert::AreEqual(0, zeroSeqCalls.load(), L"SWEEP-13: Frame 1 must never acquire kEdgeMap or kP11 at seq=0");

				// Frame 2 (seq = 2): reads sampleSeq = 1 with havePrevSeq = false (0 seq==0 lag-2 reads) and succeeds!
				memo.OnSeal(2u);
				const VpSkeleton::AcquireResult r2 = memo.Acquire(VpSkeleton::kFocusMap, 2u, VpSkeleton::AcquireForm::Cpu);
				Assert::IsTrue(r2.Ok() && r2.cpuBytes == g.Blocks() * size_t(FocusMap::kBytesPerBlock),
					L"SWEEP-13: Frame 2 (seq=2) must succeed from sampleSeq=1 without querying lag-2 prevSeq=0");
				Assert::AreEqual(0, zeroSeqCalls.load(), L"SWEEP-13: Frame 2 must never acquire kEdgeMap or kP11 at seq=0");

				// Frame 3 (seq = 3): reads sampleSeq = 2 and lag-2 prevSeq = 1 (0 seq==0 reads) and succeeds!
				memo.OnSeal(3u);
				const VpSkeleton::AcquireResult r3 = memo.Acquire(VpSkeleton::kFocusMap, 3u, VpSkeleton::AcquireForm::Cpu);
				Assert::IsTrue(r3.Ok() && r3.cpuBytes == g.Blocks() * size_t(FocusMap::kBytesPerBlock),
					L"SWEEP-13: Frame 3 (seq=3) must succeed with sampleSeq=2 and lag-2 prevSeq=1");
				Assert::AreEqual(0, zeroSeqCalls.load(), L"SWEEP-13: Frame 3 must never acquire kEdgeMap or kP11 at seq=0");
			}
		}

		// SWEEP-16 (Class 6): ContrastRecoveryWarmup::BuildContract with SteadyHookFacts stays invariant across
		// transient per-refresh dejudderCache / occlusionMask / repair / PL_HOOK_SIG_NONE hook transitions.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep16ContrastRecoveryWarmupSteadyHooksPreventSignatureFlapping)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep16ContrastRecoveryWarmupSteadyHooksPreventSignatureFlapping)
		{
			pl_fmt_t stubFmt{};
			stubFmt.name = "rgba16f";
			stubFmt.num_components = 4;

			pl_tex_t stubSrcTex{};
			stubSrcTex.params.w = 1920;
			stubSrcTex.params.h = 1080;
			stubSrcTex.params.format = &stubFmt;

			pl_tex_t stubDstTex{};
			stubDstTex.params.w = 1920;
			stubDstTex.params.h = 1080;
			stubDstTex.params.format = &stubFmt;

			pl_frame src{};
			src.num_planes = 1;
			src.planes[0].texture = &stubSrcTex;
			src.planes[0].components = 4;
			src.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
			src.color.primaries = PL_COLOR_PRIM_BT_2020;
			src.color.transfer = PL_COLOR_TRC_PQ;

			pl_frame dst{};
			dst.num_planes = 1;
			dst.planes[0].texture = &stubDstTex;
			dst.planes[0].components = 4;
			dst.repr.sys = PL_COLOR_SYSTEM_RGB;
			dst.color.primaries = PL_COLOR_PRIM_BT_709;
			dst.color.transfer = PL_COLOR_TRC_GAMMA22;

			pl_color_map_params cmap = pl_color_map_default_params;
			cmap.contrast_recovery = 0.30f;
			pl_render_params rparams = pl_render_default_params;
			rparams.color_map_params = &cmap;

			pl_hook steadyUserHook{};
			steadyUserHook.stages = PL_HOOK_LINEAR;
			steadyUserHook.input = PL_HOOK_SIG_TEX;
			steadyUserHook.signature = 0x1111222233334444ULL;

			pl_hook dejudderCacheHook{};
			dejudderCacheHook.stages = PL_HOOK_PRE_OUTPUT;
			dejudderCacheHook.input = PL_HOOK_SIG_TEX;
			dejudderCacheHook.signature = 0xAAAABBBBCCCCDDDDULL;

			pl_hook occlusionHook{};
			occlusionHook.stages = PL_HOOK_OUTPUT;
			occlusionHook.input = PL_HOOK_SIG_TEX;
			occlusionHook.signature = 0x5555666677778888ULL;

			pl_hook repairHook{};
			repairHook.stages = PL_HOOK_PRE_OUTPUT;
			repairHook.input = PL_HOOK_SIG_COLOR;
			repairHook.signature = OutputEncodingRepair::kSignature;

			pl_hook timerNoneHook{};
			timerNoneHook.stages = PL_HOOK_LINEAR;
			timerNoneHook.input = PL_HOOK_SIG_NONE;
			timerNoneHook.signature = 0x9999ULL;

			const pl_hook* refresh1Hooks[] = { &steadyUserHook, &timerNoneHook };
			const pl_hook* refresh2Hooks[] = { &repairHook, &steadyUserHook, &dejudderCacheHook, &occlusionHook };

			// Same-input negative control: legacy BuildContract (steadyHooks == nullptr) flaps signature & key between refreshes!
			const auto rawC1 = VpContrastRecoveryWarmup::BuildContract(
				1ULL, src, dst, rparams, refresh1Hooks, 2, &repairHook, true, false, 0.30f, nullptr);
			const auto rawC2 = VpContrastRecoveryWarmup::BuildContract(
				1ULL, src, dst, rparams, refresh2Hooks, 4, &repairHook, true, false, 0.30f, nullptr);
			const unsigned long long rawSig1 = VpContrastRecoveryWarmup::Signature(rawC1);
			const unsigned long long rawSig2 = VpContrastRecoveryWarmup::Signature(rawC2);
			Assert::AreNotEqual(0ULL, rawSig1, L"SWEEP-16: rawC1 contract signature must be non-zero");
			Assert::AreNotEqual(0ULL, rawSig2, L"SWEEP-16: rawC2 contract signature must be non-zero");
			Assert::AreNotEqual(
				rawSig1,
				rawSig2,
				L"negative control: without SteadyHookFacts, transient per-refresh hooks flap warmup signature");

			// Fixed production path: SteadyHookFacts produces identical non-zero signature across refresh 1 and refresh 2.
			VpContrastRecoveryWarmup::SteadyHookFacts steady{};
			steady.dejudderCacheHook = &dejudderCacheHook;
			steady.occlusionMaskHook = &occlusionHook;
			steady.steadyDejudderCache = true;
			steady.steadyOcclusionMask = true;
			steady.steadyEncodingRepair = true;

			const auto fixedC1 = VpContrastRecoveryWarmup::BuildContract(
				1ULL, src, dst, rparams, refresh1Hooks, 2, &repairHook, true, false, 0.30f, &steady);
			const auto fixedC2 = VpContrastRecoveryWarmup::BuildContract(
				1ULL, src, dst, rparams, refresh2Hooks, 4, &repairHook, true, false, 0.30f, &steady);
			const unsigned long long fixedSig1 = VpContrastRecoveryWarmup::Signature(fixedC1);
			const unsigned long long fixedSig2 = VpContrastRecoveryWarmup::Signature(fixedC2);
			Assert::AreNotEqual(0ULL, fixedSig1, L"SWEEP-16: fixedC1 contract signature must be non-zero");
			Assert::AreEqual(
				fixedSig1,
				fixedSig2,
				L"SWEEP-16: SteadyHookFacts must keep ContrastRecoveryWarmup signature invariant across refresh hooks");
		}

		// SWEEP-17 (Class 6 + Class 5): Merging a 1-level fixed co-owner (e.g. P11CpuReadback) with a Tier::T0
		// lossless lane product preserves lossless = true in both registration orders so reverse-topological T0 shedding holds.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep17VramFixedCoOwnerPreservesTierZeroLosslessSheddingOrder)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep17VramFixedCoOwnerPreservesTierZeroLosslessSheddingOrder)
		{
			struct VramResetGuard
			{
				~VramResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
			} resetGuard;
			VpSkeleton::VramUsers& vr = VpSkeleton::VramUsers::Instance();
			vr.ResetForTesting();

			constexpr uint64_t kMB = 1024ULL * 1024ULL;
			const uint16_t p11Id = VpSkeleton::ProductVramUserId(VpSkeleton::kP11RegionBlockStats);

			VpSkeleton::VramUser laneP11{};
			laneP11.id = p11Id;
			laneP11.name = "p11_region_block_stats";
			laneP11.tier = VpSkeleton::Tier::T0;
			laneP11.lossless = true;
			laneP11.shedOrder = 10;   // downstream sheds first (lower shedOrder sheds first per VramGovernor.h:72)
			laneP11.levels = { 48 * kMB, 16 * kMB };

			VpSkeleton::VramUser fixedReadback{};
			fixedReadback.id = p11Id;
			fixedReadback.name = "P11 CPU readback";
			fixedReadback.tier = VpSkeleton::Tier::T1;
			fixedReadback.lossless = false;
			fixedReadback.levels = { 4 * kMB };   // 1-level fixed staging ring (0 reduction steps)

			int ownerA = 1, ownerB = 2;
			vr.Declare(&ownerA, laneP11, 48 * kMB);
			vr.Declare(&ownerB, fixedReadback, 4 * kMB);
			const VpSkeleton::VramUsers::Snapshot snapAB = vr.Take();
			vr.ResetForTesting();

			vr.Declare(&ownerB, fixedReadback, 4 * kMB);
			vr.Declare(&ownerA, laneP11, 48 * kMB);
			const VpSkeleton::VramUsers::Snapshot snapBA = vr.Take();
			vr.ResetForTesting();

			Assert::AreEqual(size_t(1), snapAB.users.size());
			Assert::AreEqual(size_t(1), snapBA.users.size());
			Assert::IsTrue(snapAB.users[0].lossless && snapBA.users[0].lossless,
				L"SWEEP-17: 1-level fixed co-owner must not clobber multi-level Tier::T0 lossless=true in either order");
			Assert::AreEqual(52 * kMB, snapAB.users[0].levels[0]);
			Assert::AreEqual(20 * kMB, snapAB.users[0].levels[1]);

			// Downstream topological shedding verification against upstream P10 (Tier::T0, lossless=true, shedOrder=20 > 10):
			VpSkeleton::VramUser upstreamP10{};
			upstreamP10.id = VpSkeleton::ProductVramUserId(VpSkeleton::kP10GrainSplit);
			upstreamP10.name = "p10_grain_split";
			upstreamP10.tier = VpSkeleton::Tier::T0;
			upstreamP10.lossless = true;
			upstreamP10.shedOrder = 20;
			upstreamP10.levels = { 64 * kMB, 32 * kMB };

			VpSkeleton::GovernorInput gi{};
			gi.card.vramBudgetBytes = 125 * kMB;   // 80% safe cap = 100 MB; full = 52 + 64 = 116 MB > 100 MB
			gi.users = { upstreamP10, snapAB.users[0] };
			const VpSkeleton::GovernorPlan fixedPlan = VpSkeleton::PlanVram(gi);
			const auto* fixedP11 = fixedPlan.Find(p11Id);
			const auto* fixedP10 = fixedPlan.Find(upstreamP10.id);
			Assert::IsNotNull(fixedP11, L"SWEEP-17: fixedPlan must contain P11 entry");
			Assert::IsNotNull(fixedP10, L"SWEEP-17: fixedPlan must contain upstream P10 entry");
			Assert::AreEqual(size_t(1), fixedP11->level,
				L"SWEEP-17: downstream P11 (shedOrder 10, lossless=true) must shed ring before upstream P10 (shedOrder 20)");
			Assert::AreEqual(size_t(0), fixedP10->level,
				L"SWEEP-17: upstream P10 stays at level 0 once downstream P11 ring reduction fits budget");

			// Same-input negative control: pre-fix clobbered lossless=false on P11 forces upstream P10 to shed first!
			VpSkeleton::VramUser clobberedP11 = snapAB.users[0];
			clobberedP11.lossless = false;
			gi.users = { upstreamP10, clobberedP11 };
			const VpSkeleton::GovernorPlan buggyPlan = VpSkeleton::PlanVram(gi);
			const auto* buggyP10 = buggyPlan.Find(upstreamP10.id);
			const auto* buggyP11 = buggyPlan.Find(p11Id);
			Assert::IsNotNull(buggyP10, L"negative control: buggyPlan must contain upstream P10 entry");
			Assert::IsNotNull(buggyP11, L"negative control: buggyPlan must contain P11 entry");
			Assert::AreEqual(size_t(1), buggyP10->level,
				L"negative control: clobbered lossless=false inverts T0 shedding and evicts upstream P10 before P11");
			Assert::AreEqual(size_t(0), buggyP11->level);
		}
	};
}
