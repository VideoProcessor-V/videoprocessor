// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// PHASE 1 of the host seams plan (refs/107 s2.4 items 1 and 3; owner E3 2026-11-11: a VP-V call site in a Bill file does
// NOTHING in the Original pathway). Module side, CPU only, table-driven over both pathways: the hub's per-host pathway
// fact; IngressPolicy R15 / R19; VectorEngineExtension::OnQueue (+ the one invalidation when the settings leave
// Original); DejudderExtension::OnQueue / OnPlanOutputs; RenderAhead::Presenter reporting (+ the hand-over on entering
// Original); the capture-thread fix switches synced from the active settings at the first arrival (the FIRST-FRAMES
// defect); ReleaseVpTimeline at the settings seam. The Impl bodies in PhaseTimeline.inl (VpStageBFrame,
// DrawVpPhasePicture, PlanVpOutputs, RegisterDejudderCacheFrame, NoteTimelinePlanned) need the real renderer:
// OriginalPathwayByteIdenticalToBill (RendererCaptureHarnessTests, GPU) covers them.
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include "../SettingsTestSupport.h"
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/input/queue_timing/IngressPolicy.h>
#include <VP-V/modules/input/queue_timing/IngressState.h>
#include <VP-V/modules/motion/consumers/DejudderExtension.h>
#include <VP-V/modules/motion/consumers/TimelinePlanner.h>
#include <VP-V/modules/motion/estimation/MotionValidity.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/VectorEngineExtension.h>
#include <VP-V/modules/output/presentation/PresentationOwner.h>
#include <VP-V/modules/output/presentation/RenderAheadPolicy.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/core/StatusText.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/abi/VpvPluginGuard.h>
#include <VP-V/modules/control/config/VpvProfileQueueAdvice.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/skeleton/SkeletonSettings.h>
#include <VP-V/modules/control/skeleton/SlotBudgetFeedHost.h>
#include <VP-V/modules/input/queue_timing/VpFixedBudgetPolicy.h>
#include <VP-V/modules/input/signal/HdrInferenceChoice.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>
#include <VP-V/segments/OutputSegments.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/UniqueTempPath.h>
#include <ConfigFile.h>
#include <DisplayMode.h>
#include <IRenderer.h>
#include <ITimingClock.h>
#include <P210FrameLayout.h>
#include <VP-V/core/lib/ShortcutDefaults.h>
#include <UnifiedProfileRuntime.h>
#include <VideoFrame.h>
#include <VideoState.h>
#include <vprenderer/LibplaceboRendererPluginApi.h>
#include <VP-V/core/vprenderer/QueueTimingPolicy.h>

#include <atlbase.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#pragma comment(lib, "user32.lib")

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		namespace RE = RendererExtension;

		std::mutex g_origGateLogMutex;
		std::vector<std::string> g_origGateLogLines;
		void __cdecl OrigGateCaptureLog(const char* msg)
		{
			std::lock_guard<std::mutex> lk(g_origGateLogMutex);
			g_origGateLogLines.emplace_back(msg ? msg : "");
		}

		Vpv::Hub::ExtensionHub& Hub() { return Vpv::Hub::ExtensionHub::Instance(); }

		// The hook layer forwarding to the hub, as the renderer has it; a clean registry before and after.
		struct HubScope
		{
			struct Fwd : RE::IRendererExtension
			{
				void OnLifecycle(RE::LifecycleFacts& f) override { Hub().OnLifecycle(f); }
				void OnQueue(const RE::QueueFacts& f) override { Hub().OnQueue(f); }
				bool OnFrame(RE::FrameContext& c) override { return Hub().OnFrame(c); }
			};
			HubScope()
			{
				RE::ResetForTesting();
				Hub().ResetModulesForTesting();
				RE::Register(std::unique_ptr<RE::IRendererExtension>(new Fwd()));
			}
			~HubScope()
			{
				RE::ResetForTesting();
				Hub().ResetModulesForTesting();
			}
		};

		struct Row { bool originalPathway; bool acts; const wchar_t* name; };
		const Row kRows[] = {
			{ true, false, L"Original pathway: the call site does nothing" },
			{ false, true, L"VP-V pathway: the module acts" },
			{ true, false, L"Original pathway again: nothing" },
		};

		struct FakeRenderer
		{
			int calls = 0;
			static bool Decide(void* self, RE::IngressContext& ic)
			{
				++static_cast<FakeRenderer*>(self)->calls;
				ic.drop = false;
				ic.filmHz = 23.976;
				ic.gapBefore = true;
				ic.gapCause = "pulldown lock change";
				ic.arrivalQpc = 1234;
				return true;
			}
			static void TargetFive(const void*, RE::QueueTargetContext& qc) { qc.target = 5; }
		};

		void SettingsApplied(const void* host, bool original)
		{
			RE::NotifyLifecycle(RE::Lifecycle::SettingsApplied, host, nullptr, nullptr, nullptr, nullptr, original ? 1 : 0);
		}
	}

	TEST_CLASS(OriginalPathwayGateTests)
	{
	public:
		// GEM-031 (Gemini's test, config-schema MUST-1, owner Q4): on the Original pathway a saved one of Bill's five
		// chroma filters stays (no override); unset "auto" and the VP-only values become bicubic; no host value = bicubic.
		TEST_METHOD(OriginalChromaKeepsBillsFiltersAndForcesBicubicOtherwise)
		{
			for (const char* bill : { "ewa_lanczossharp", "ewa_lanczos", "lanczos", "bicubic", "bilinear" })
			{
				const std::string value = bill;
				Assert::IsTrue(OriginalPathway::IsBillChromaFilter(value), L"one of Bill's filters is not recognised");
				Assert::IsNull(OriginalPathway::ChromaOverride(&value), L"Bill's saved chroma filter is overridden");
			}
			for (const char* vp : { "auto", "catmull_rom", "upscaler", "" })
			{
				const std::string value = vp;
				Assert::IsFalse(OriginalPathway::IsBillChromaFilter(value), L"a VP-only chroma value counted as Bill's");
				const char* forced = OriginalPathway::ChromaOverride(&value);
				Assert::IsNotNull(forced, L"a VP-only chroma value reaches the Original pathway");
				Assert::AreEqual(std::string("bicubic"), std::string(forced));
			}
			Assert::AreEqual(std::string("bicubic"), std::string(OriginalPathway::ChromaOverride(nullptr)), L"no host value: bicubic");
			// The table still names bicubic as the Original value (the override and the table agree).
			std::string tableValue;
			for (const OriginalPathway::Override& o : OriginalPathway::Overrides())
				if (std::string(o.key) == "chroma_upscaler") tableValue = o.value;
			Assert::AreEqual(std::string("bicubic"), tableValue);
		}

		// The hub keeps one pathway fact per host: set at SettingsApplied (code != 0) after the modules saw the call (a
		// module's own handler reads the PREVIOUS fact), dropped with the host; no fact = VP-V.
		TEST_METHOD(TheHubRecordsThePathwayAtSettingsAppliedAfterTheModulesSawIt)
		{
			HubScope scope;
			struct Probe : Vpv::Hub::ISkeletonModule
			{
				std::vector<bool> seen;
				const char* Name() const override { return "probe"; }
				void OnLifecycle(RE::LifecycleFacts& f) override
				{
					if (f.kind == RE::Lifecycle::SettingsApplied)
						seen.push_back(Hub().OriginalPathway(f.host));
				}
			};
			Probe* probe = new Probe();
			Hub().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(probe));
			int host = 0, other = 0;
			Assert::IsFalse(Hub().OriginalPathway(&host), L"no fact: VP-V");
			SettingsApplied(&host, true);
			Assert::IsTrue(Hub().OriginalPathway(&host));
			Assert::IsFalse(Hub().OriginalPathway(&other), L"another host keeps its own fact");
			SettingsApplied(&host, false);
			Assert::IsFalse(Hub().OriginalPathway(&host));
			SettingsApplied(&host, true);
			Assert::IsTrue(Hub().OriginalPathway(&host));
			Assert::AreEqual<size_t>(3, probe->seen.size());
			Assert::IsTrue(!probe->seen[0] && probe->seen[1] && !probe->seen[2], L"a module sees the previous fact during SettingsApplied");
			RE::NotifyLifecycle(RE::Lifecycle::GpuReleased, &host);
			Assert::IsFalse(Hub().OriginalPathway(&host), L"dropped with the host");
			Assert::IsFalse(Hub().NoteOriginalPathway(nullptr, true), L"no host, no fact");
		}

		// R15 DecideIngress: Original = not handled (Bill's pre-filled facts stand, the renderer's decision never runs);
		// R19 ResolveQueueTarget: Original = Bill's own target stands.
		TEST_METHOD(IngressDecideAndQueueTargetDoNothingInTheOriginalPathway)
		{
			HubScope scope;
			Hub().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new Vpv::Ingress::IngressPolicy()));
			FakeRenderer a;
			Vpv::Ingress::HostBinding bind(&a, &FakeRenderer::Decide, &a, &FakeRenderer::TargetFive);
			Assert::IsTrue(bind.Registered());
			Assert::IsFalse(Vpv::Ingress::OriginalPathwayOf(&a), L"a fresh binding: VP-V until the renderer says otherwise");
			for (const Row& row : kRows)
			{
				Vpv::Ingress::NoteOriginalPathway(&a, row.originalPathway);
				Assert::AreEqual(row.originalPathway, Vpv::Ingress::OriginalPathwayOf(&a), row.name);
				const int callsBefore = a.calls;
				RE::IngressContext ic;
				ic.host = &a;
				ic.gapBefore = true;
				ic.gapCause = "missed frames";
				ic.arrivalQpc = 77;
				Assert::AreEqual(row.acts, RE::DecideIngress(ic), row.name);
				Assert::AreEqual(callsBefore + (row.acts ? 1 : 0), a.calls, row.name);
				if (row.acts)
				{
					Assert::AreEqual<int64_t>(1234, ic.arrivalQpc, row.name);
					Assert::AreEqual(23.976, ic.filmHz, row.name);
				}
				else
				{
					Assert::IsFalse(ic.drop, row.name);
					Assert::IsTrue(ic.gapBefore, row.name);
					Assert::AreEqual(std::string("missed frames"), std::string(ic.gapCause), row.name);
					Assert::AreEqual<int64_t>(77, ic.arrivalQpc, L"Original: the host's arrival stands");
					Assert::AreEqual(0.0, ic.filmHz, L"Original: no film clock");
				}
				RE::QueueTargetContext qc;
				qc.capacity = 8;
				Assert::AreEqual<size_t>(row.acts ? 5 : 4, RE::ResolveQueueTarget(&a, qc, 4), row.name);
			}
			int unbound = 0;
			Assert::IsFalse(Vpv::Ingress::OriginalPathwayOf(&unbound), L"no binding: VP-V (as before)");
		}

		// FIRST-FRAMES defect (refs/107 s2.4 item 3): as built, every fix switch starts TRUE and only the render loop
		// refreshed it. The first arrival now syncs them from the active settings before any reader: in the Original
		// pathway the five switches are Bill's (off, the OriginalPathway.h rows) from frame one, and the pathway fact
		// changes exactly when the settings do (the binding is told then).
		TEST_METHOD(TheCaptureThreadSwitchesFollowTheActiveSettingsFromTheFirstArrival)
		{
			struct Settings
			{
				bool pulldownFixes, timingContinuityFixes, cadenceClassFixes, queueTimingFixes, motionHistoryFixes;
				bool pipelineOriginalPathway;
			};
			const char* const keys[] = { "queue_timing_fixes", "pulldown_fixes", "timing_continuity_fixes", "cadence_class_fixes",
				"motion_history_fixes" };
			for (const char* key : keys)
			{
				bool found = false;
				for (const OriginalPathway::Override& o : OriginalPathway::Overrides())
					if (std::strcmp(o.key, key) == 0)
					{
						found = true;
						Assert::AreEqual(std::string("off"), std::string(o.value), L"the Original table forces the switch off");
					}
				Assert::IsTrue(found, L"every fix switch is an Original table row");
			}
			const Settings original = { false, false, false, false, false, true };   // the table applied (ApplyOriginal)
			const Settings vpv = { true, true, true, true, true, false };             // the defaults on the VP-V pathway
			Vpv::Ingress::IngressState st;
			std::atomic<bool> queueTimingFixes{ true }, motionHistoryFixes{ true };   // the renderer's two, as declared
			Assert::IsTrue(st.m_pulldownFixes.load() && st.m_timingContinuityFixes.load() && st.m_cadenceClassFixes.load(),
				L"as built: on before any arrival");
			Assert::IsFalse(st.m_originalPathway.load());
			Assert::IsTrue(st.SyncIngressSwitches(Vpv::Ingress::IngressState::FixSwitchesOf(original), queueTimingFixes, motionHistoryFixes),
				L"the first Original arrival: the pathway fact changed");
			Assert::IsFalse(st.m_pulldownFixes.load() || st.m_timingContinuityFixes.load() || st.m_cadenceClassFixes.load() ||
				queueTimingFixes.load() || motionHistoryFixes.load(), L"Original: Bill's switches from the first frame");
			Assert::IsTrue(st.m_originalPathway.load());
			Assert::IsFalse(st.SyncIngressSwitches(Vpv::Ingress::IngressState::FixSwitchesOf(original), queueTimingFixes, motionHistoryFixes),
				L"the next arrival: unchanged, the binding is not told again");
			Assert::IsTrue(st.SyncIngressSwitches(Vpv::Ingress::IngressState::FixSwitchesOf(vpv), queueTimingFixes, motionHistoryFixes),
				L"back on VP-V: changed");
			Assert::IsTrue(st.m_pulldownFixes.load() && st.m_timingContinuityFixes.load() && st.m_cadenceClassFixes.load() &&
				queueTimingFixes.load() && motionHistoryFixes.load(), L"VP-V: the user's switches");
			Assert::IsFalse(st.m_originalPathway.load());
		}

		// T-AR3-N2 (AUDIT-R 1fa78cdb9 N2): the capture / file threads read the six switches from a word the settings seam
		// published into the hub's per-host fact, never from the Impl's activeSettings. Round trip, per-host, dropped with
		// the host, unpublished = the caller leaves its switches alone.
		TEST_METHOD(IngressFixSwitchesArePublishedPerHostAndReadAsOneWord)
		{
			HubScope scope;
			using Vpv::Ingress::IngressState;
			struct Settings
			{
				bool pulldownFixes, timingContinuityFixes, cadenceClassFixes, queueTimingFixes, motionHistoryFixes, pipelineOriginalPathway;
			};
			const Settings original = { false, false, false, false, false, true };
			const Settings vpv = { true, true, true, true, true, false };
			const Settings mixed = { true, false, true, false, true, false };
			int host = 0, other = 0;
			uint32_t bits = 123;
			Assert::IsFalse(Hub().FixSwitchBits(&host, bits), L"nothing published yet");
			Assert::AreEqual<uint32_t>(123, bits, L"an unpublished read leaves the caller's word alone");
			Assert::IsTrue(Hub().NoteFixSwitches(&host, IngressState::FixSwitchBitsOf(IngressState::FixSwitchesOf(original))));
			Assert::IsTrue(Hub().FixSwitchBits(&host, bits));
			IngressState::FixSwitches f = IngressState::FixSwitchesFromBits(bits);
			Assert::IsTrue(f.originalPathway && !f.pulldownFixes && !f.timingContinuityFixes && !f.cadenceClassFixes &&
				!f.queueTimingFixes && !f.motionHistoryFixes, L"Original: all five off, pathway set");
			Assert::IsFalse(Hub().FixSwitchBits(&other, bits), L"another host has no word");
			Assert::IsTrue(Hub().NoteFixSwitches(&host, IngressState::FixSwitchBitsOf(IngressState::FixSwitchesOf(mixed))));
			Assert::IsTrue(Hub().FixSwitchBits(&host, bits));
			f = IngressState::FixSwitchesFromBits(bits);
			Assert::IsTrue(f.pulldownFixes && !f.timingContinuityFixes && f.cadenceClassFixes && !f.queueTimingFixes &&
				f.motionHistoryFixes && !f.originalPathway, L"each of the six bits is its own switch");
			Assert::IsFalse(Hub().OriginalPathway(&host), L"publishing the switches does not record the pathway fact");
			SettingsApplied(&host, true);
			Assert::IsTrue(Hub().OriginalPathway(&host));
			Assert::IsTrue(Hub().FixSwitchBits(&host, bits), L"the SettingsApplied fact keeps the published word");
			Assert::AreEqual<uint32_t>(IngressState::FixSwitchBitsOf(IngressState::FixSwitchesOf(mixed)), bits);
			Assert::IsTrue(Hub().NoteFixSwitches(&host, IngressState::FixSwitchBitsOf(IngressState::FixSwitchesOf(vpv))));
			Assert::IsTrue(Hub().FixSwitchBits(&host, bits));
			Assert::IsTrue(IngressState::FixSwitchBitsOf(IngressState::FixSwitchesOf(vpv)) == bits);
			Assert::IsFalse(Hub().NoteFixSwitches(nullptr, 1), L"no host, no word");
			RE::NotifyLifecycle(RE::Lifecycle::GpuReleased, &host);
			Assert::IsFalse(Hub().FixSwitchBits(&host, bits), L"dropped with the host");
		}

		// T-AR3-N4 (AUDIT-R 1fa78cdb9 N4): a SettingsApplied pathway fact the hub cannot record (slot table full) is counted
		// and a WorkerFault status line is emitted (the visible display is the host's "ingress switches" fallback), not ignored.
		TEST_METHOD(AnUnrecordablePathwayFactIsCountedAndReportedVisibly)
		{
			HubScope scope;
			struct Probe : Vpv::Hub::ISkeletonModule
			{
				std::vector<std::string> faults;
				const char* Name() const override { return "probe"; }
				void OnStatus(const RE::Context&, RE::StatusKind k, std::vector<std::string>&, const char* worker, const char* what) override
				{
					if (k == RE::StatusKind::WorkerFault)
						faults.push_back(std::string(worker ? worker : "") + "|" + (what ? what : ""));
				}
			};
			Probe* probe = new Probe();
			Hub().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(probe));
			std::vector<int> hosts(64);
			size_t filled = 0;
			while (filled < hosts.size() && Hub().NoteOriginalPathway(&hosts[filled], false))
				++filled;
			Assert::IsTrue(filled > 0 && filled < hosts.size(), L"the per-host table is bounded");
			Assert::AreEqual<uint32_t>(0, Hub().PathwayRefusals());
			SettingsApplied(&hosts[filled], true);
			Assert::AreEqual<uint32_t>(1, Hub().PathwayRefusals(), L"counted");
			Assert::AreEqual<size_t>(1, probe->faults.size(), L"and reported, once");
			Assert::IsTrue(probe->faults[0].find("hub|pathway table full") == 0, L"with the worker and the reason");
			SettingsApplied(&hosts[0], true);   // a recorded host: no refusal
			Assert::AreEqual<uint32_t>(1, Hub().PathwayRefusals());
			Assert::AreEqual<size_t>(1, probe->faults.size());
		}

		// T-AR3-N2 audit SHOULD 1: an unpublishable fix-switch word (table full) is a counted refusal the caller can surface.
		TEST_METHOD(AnUnpublishableFixSwitchWordIsRefusedAndCounted)
		{
			HubScope scope;
			std::vector<int> hosts(64);
			size_t filled = 0;
			while (filled < hosts.size() && Hub().NoteFixSwitches(&hosts[filled], 1))
				++filled;
			Assert::IsTrue(filled > 0 && filled < hosts.size(), L"the per-host table is bounded");
			Assert::AreEqual<uint32_t>(1, Hub().PathwayRefusals(), L"the refused publish is counted");
			uint32_t bits = 0;
			Assert::IsFalse(Hub().FixSwitchBits(&hosts[filled], bits), L"nothing published for the refused host");
			Assert::IsTrue(Hub().FixSwitchBits(&hosts[0], bits) && bits == 1, L"the recorded hosts keep their word");
			Assert::IsTrue(Hub().NoteFixSwitches(&hosts[0], 3), L"a recorded host still updates");
			Assert::AreEqual<uint32_t>(1, Hub().PathwayRefusals());
		}

		// The renderer's queue events are not motion invalidations in Bill's pathway; leaving Original at SettingsApplied
		// requests ONE Resync invalidation (the events of the Original stretch were ignored); other applies request none.
		TEST_METHOD(QueueEventsDoNothingInTheOriginalPathwayAndLeavingItInvalidatesOnce)
		{
			HubScope scope;
			Hub().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new VpMotion::VectorEngineExtension()));
			int host = 0;
			VpMotion::VectorEngine engine(&host);
			MotionValidity::Pending pending;
			for (const Row& row : kRows)
			{
				Hub().NoteOriginalPathway(&host, row.originalPathway);
				const uint64_t before = engine.motionValidity.Epoch();
				RE::NotifyQueue(RE::QueueEvent::Reset, &host);
				RE::NotifyQueue(RE::QueueEvent::Gap, &host, -1, 0, 0, 0, "missed frames");
				RE::NotifyQueue(RE::QueueEvent::FormatChange, &host);
				Assert::AreEqual(row.acts, engine.motionValidity.Epoch() != before, row.name);
				Assert::AreEqual(row.acts, engine.TakeInvalidation(pending), row.name);
				for (int i = 0; i < 4 && engine.TakeInvalidation(pending); ++i) {}
			}
			// Original -> VP-V: one Resync invalidation.
			Assert::IsTrue(Hub().OriginalPathway(&host));
			uint64_t before = engine.motionValidity.Epoch();
			SettingsApplied(&host, false);
			Assert::IsTrue(engine.motionValidity.Epoch() != before, L"leaving Original moves the epoch once");
			Assert::IsTrue(engine.TakeInvalidation(pending));
			Assert::IsTrue(pending.cause == MotionValidity::Cause::Resync);
			Assert::IsFalse(Hub().OriginalPathway(&host));
			// VP-V -> VP-V and VP-V -> Original: nothing.
			before = engine.motionValidity.Epoch();
			SettingsApplied(&host, false);
			SettingsApplied(&host, true);
			Assert::IsTrue(engine.motionValidity.Epoch() == before, L"other applies request nothing");
			Assert::IsFalse(engine.TakeInvalidation(pending));
			Assert::IsTrue(Hub().OriginalPathway(&host));
		}

		// The backlog flush steers no VP timeline and the frame is not planned (Bill's list is drawn) in Original.
		TEST_METHOD(DejudderQueueFlushAndPlanOutputsDoNothingInTheOriginalPathway)
		{
			HubScope scope;
			Hub().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new VpMotion::DejudderExtension()));
			struct FakeImpl { int flushes = 0, plans = 0; } impl;
			VpMotion::DejudderBindingSpec spec;
			spec.self = &impl;
			spec.queueFlush = [](void* self) { ++static_cast<FakeImpl*>(self)->flushes; };
			spec.planOutputs = [](void* self, RE::OutputPlan& plan)
			{
				++static_cast<FakeImpl*>(self)->plans;
				plan.skip = true;
				return true;
			};
			VpMotion::DejudderHostBinding binding(&impl, spec);
			Assert::IsTrue(binding.Registered());
			int flushes = 0, plans = 0;
			for (const Row& row : kRows)
			{
				Hub().NoteOriginalPathway(&impl, row.originalPathway);
				RE::NotifyQueue(RE::QueueEvent::BacklogFlush, &impl);
				flushes += row.acts ? 1 : 0;
				Assert::AreEqual(flushes, impl.flushes, row.name);
				RE::OutputPlan plan;
				plan.seq = 7;
				Assert::AreEqual(row.acts, RE::PlanOutputs(&impl, plan), row.name);
				plans += row.acts ? 1 : 0;
				Assert::AreEqual(plans, impl.plans, row.name);
				Assert::AreEqual(row.acts, plan.skip, row.name);
			}
		}

		// The Presenter's reports (Break / ResetGate / UpdateGate / TakeMainInterval) return at once in Original; entering
		// Original hands over once (chain broken, credit returned, gate reset); leaving it, the reports act again.
		TEST_METHOD(PresenterReportingDoesNothingInTheOriginalPathwayAndEnteringItHandsOver)
		{
			RenderAhead::Presenter p;
			p.creditFrames.store(p.credit.CommitFrames(1, 2.5));
			p.mainInterval = 3;
			p.targetLeadMs = 12.0;
			p.estimatedLeadMs.store(9.0);
			for (int i = 0; i < 20; ++i)
				p.newFrameCost.Add(i * 0.01, 30.0);
			Assert::IsTrue(p.creditFrames.load() > 0, L"a VP-V plan in flight");
			const unsigned long long resets = p.gateResets;
			Assert::IsTrue(p.SetOriginalPathway(true, 10.0), L"entered");
			Assert::AreEqual<size_t>(0, p.creditFrames.load(), L"hand-over: the credit is returned at once");
			Assert::AreEqual(1, p.mainInterval);
			Assert::AreEqual(0.0, p.targetLeadMs);
			Assert::AreEqual(0.0, p.estimatedLeadMs.load());
			Assert::IsFalse(p.schedule.Active());
			Assert::AreEqual(resets + 1, p.gateResets, L"hand-over: the gate epoch starts again");
			Assert::AreEqual<size_t>(0, p.newFrameCost.Count());
			Assert::IsFalse(p.SetOriginalPathway(true, 11.0), L"already in: no second hand-over");
			Assert::AreEqual(resets + 1, p.gateResets);
			// In Original every report does nothing.
			p.mainInterval = 3;
			p.Break(12.0);
			Assert::AreEqual(3, p.mainInterval, L"Break: nothing");
			Assert::AreEqual(0, p.ResetGate(), L"ResetGate: nothing, level 0");
			Assert::AreEqual(resets + 1, p.gateResets);
			for (int i = 0; i < 20; ++i)
				p.newFrameCost.Add(i * 0.01, 30.0);
			RenderAhead::PresenterGateFrame frame;
			frame.sourcePeriod = 1.0 / 24.0;
			frame.displayPeriod = 1.0 / 60.0;
			frame.late = true;
			frame.maxExtras = 2;
			const RenderAhead::PresenterGateResult gate = p.UpdateGate(13.0, frame);
			Assert::IsFalse(gate.evaluated, L"UpdateGate: not evaluated");
			Assert::AreEqual(0, gate.level);
			Assert::AreEqual<size_t>(20, p.newFrameCost.Count(), L"UpdateGate: the windows are not even trimmed");
			Assert::AreEqual(1, p.TakeMainInterval(3), L"TakeMainInterval: Bill's SyncInterval 1");
			Assert::AreEqual(1, p.lastMainInterval);
			Assert::AreEqual(0ull, p.intervalPresents);
			// Leaving Original: the reports act again.
			Assert::IsFalse(p.SetOriginalPathway(false, 14.0));
			Assert::AreEqual(3, p.TakeMainInterval(3));
			Assert::AreEqual(1ull, p.intervalPresents);
			p.mainInterval = 3;
			p.Break(15.0);
			Assert::AreEqual(1, p.mainInterval);
			Assert::AreEqual(0, p.ResetGate());
			Assert::AreEqual(resets + 2, p.gateResets);
			Assert::AreEqual<size_t>(0, p.newFrameCost.Count());
		}

		// The settings seam releases the per-vsync timeline once when Original is entered (the gated plan never runs again
		// to release it): flags cleared, the "released" line once, idempotent afterwards.
		TEST_METHOD(ReleaseVpTimelineReleasesTheTimelineOnceAtTheSettingsSeam)
		{
			VpMotion::DejudderPolicyState st;
			st.vpTimelineActive = true;
			st.vpSkipOutput = true;
			st.vpSkipIsUpdate = true;
			st.vpOutputPhase = 0.5;
			st.vpTimelineLogged = true;
			std::vector<std::string> log;
			auto take = [&](const char* what) { log.push_back(what); };
			VpMotion::ReleaseVpTimeline(st, take);
			Assert::IsFalse(st.vpTimelineActive || st.vpSkipOutput || st.vpSkipIsUpdate);
			Assert::AreEqual(0.0, st.vpOutputPhase);
			Assert::IsFalse(st.vpTimelineLogged);
			Assert::AreEqual<size_t>(1, log.size());
			Assert::AreEqual(std::string("released"), log[0]);
			VpMotion::ReleaseVpTimeline(st, take);
			Assert::AreEqual<size_t>(1, log.size(), L"idempotent: no second line");
		}

		// GEM-173: Bill has no source_geometry_detect, so the Original pathway forces it to the built-in default "all"
		// (the renderer's own loader, no device). The control arm proves the configured value reaches the field.
		TEST_METHOD(SourceGeometryDetectIsForcedToTheDefaultInTheOriginalPathway)
		{
			SettingsTestSupport::Renderer renderer;
			Assert::IsTrue(renderer.Ready(), L"the renderer DLL and its settings exports");
			const std::string profile = "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n"
				"source_geometry_detect: zzz_unknown, 1920x1080\n";
			const SettingsTestSupport::Evaluation off = renderer.Evaluate(profile);
			Assert::IsTrue(off.ok, L"the control configuration loads");
			Assert::AreEqual(std::string("zzz_unknown, 1920x1080"),
				SettingsTestSupport::DescribeValue(off.describe, "source_geometry_detect"),
				L"control arm (pathway off): the configured value reaches the field");
			const SettingsTestSupport::Evaluation on = renderer.Evaluate(profile + "[vpv]\npipeline_original_pathway: on\n");
			Assert::IsTrue(on.ok, L"the Original configuration loads");
			Assert::AreEqual(std::string("all"),
				SettingsTestSupport::DescribeValue(on.describe, "source_geometry_detect"),
				L"Original pathway: forced to the built-in default after PostLoad");
		}

		// Entering the Original pathway releases the "source geometry detect" line a VP-V value engaged: the forced value
		// parses with no unknown id, and the monitor reports the change so the settings seam syncs the line away.
		TEST_METHOD(EnteringTheOriginalPathwayReleasesTheUnknownGeometryLine)
		{
			SettingsTestSupport::Renderer renderer;
			Assert::IsTrue(renderer.Ready(), L"the renderer DLL and its settings exports");
			const SettingsTestSupport::Evaluation on = renderer.Evaluate(
				"[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n"
				"source_geometry_detect: zzz_unknown\n[vpv]\npipeline_original_pathway: on\n");
			Assert::IsTrue(on.ok);
			const std::string originalValue = SettingsTestSupport::DescribeValue(on.describe, "source_geometry_detect");

			SourceResolutionMonitor::Monitor monitor;
			Assert::IsTrue(monitor.SetGeometryDetect("zzz_unknown"));
			const FallbackCatalog::Decision engaged = monitor.GeometryDetectFallback();
			Assert::IsTrue(engaged.engaged, L"control: an unknown id engages the line");
			Assert::AreEqual(std::string("source geometry detect"), engaged.id);
			Assert::IsTrue(engaged.reason.find("zzz_unknown") != std::string::npos);

			Assert::IsTrue(monitor.SetGeometryDetect(originalValue), L"the Original value is a change: the seam re-syncs the line");
			const FallbackCatalog::Decision released = monitor.GeometryDetectFallback();
			Assert::IsFalse(released.engaged, L"released in the Original pathway");
			Assert::IsTrue(released.reason.empty());
		}

		// W23-C2-S1-H2 / S1-H3 / S5-H1 / S5-M2 (bff541a87 + 24d188643):
		// (1) Legacy section precedence [vpv] -> [vprenderer] -> [vpvr.display] -> [display] agrees across
		//     OriginalPathwayForConfig, HdrInferenceChoice::FromConfig, and Skeleton::Parse (with explicit [vpv] off
		//     overriding legacy [vpvr.display] / [display] on).
		// (2) QueueDelayHold cleanup on live VP-V -> Original switch: passing budgetMs = 0 when original == true
		//     clears an active HoldDecision and clears a "too short" delay-budget fallback note, whereas the pre-fix
		//     early-return negative control left stale m_queueHold.active == true and stale "delay budget" engaged.
		// (3) PipelineSlots / FallbackStatus cleanup on live VP-V -> Original (and RepairDeband off): all gated VP-V
		//     fallback ids ("delay budget", "look-ahead", "dither need", "product.debander", "product.detail_pulse",
		//     "product.texture_restore", "queue analysis floor") are released cleanly.
		TEST_METHOD(LiveSwitchToOriginalClearsQueueDelayHoldGatedFallbacksAndHonoursLegacySectionPrecedence)
		{
			// 1. Legacy section precedence [vpv] -> [vprenderer] -> [vpvr.display] -> [display].
			char tempDir[MAX_PATH] = {}, tempFile[MAX_PATH] = {};
			Assert::IsTrue(GetTempPathA(MAX_PATH, tempDir) != 0);
			Assert::IsTrue(GetTempFileNameA(tempDir, "opg", 0, tempFile) != 0);
			struct TempGuard { std::string p; ~TempGuard() { DeleteFileA(p.c_str()); } } tg{ tempFile };

			auto loadCfg = [&](const std::string& text, ConfigFile& out) {
				{
					std::ofstream f(tg.p, std::ios::trunc | std::ios::binary);
					f << text;
				}
				Assert::IsTrue(out.Load(tg.p));
			};

			for (const char* sec : { "vpv", "vprenderer", "vpvr.display", "display" })
			{
				ConfigFile cfg;
				loadCfg(std::string("[") + sec + "]\npipeline_original_pathway: on\n", cfg);
				const bool shortcutOrig = OriginalPathwayForConfig(
					[&cfg](const char* s, const char* k, std::string& v) { return cfg.TryGetString(s, k, v); });
				const HdrInferenceChoice::Resolved hdr = HdrInferenceChoice::FromConfig(cfg);
				const Vpv::Skeleton::Settings sk = Vpv::Skeleton::Parse(cfg);
				Assert::IsTrue(shortcutOrig && hdr.originalPathway && sk.originalPathway,
					L"S5-M2: all pathway readers honour [vpv]/[vprenderer]/[vpvr.display]/[display] = on");
				Assert::IsTrue(hdr.effective == HdrInferenceChoice::Mode::Original,
					L"S5-H1/S5-M2: Original pathway forces HdrInferenceChoice::Mode::Original");
			}
			// Precedence negative control: explicit [vpv] off overrides [vpvr.display] on and [display] on!
			{
				ConfigFile cfg;
				loadCfg("[vpv]\npipeline_original_pathway: off\n[vpvr.display]\npipeline_original_pathway: on\n[display]\npipeline_original_pathway: on\n", cfg);
				const bool shortcutOrig = OriginalPathwayForConfig(
					[&cfg](const char* s, const char* k, std::string& v) { return cfg.TryGetString(s, k, v); });
				const HdrInferenceChoice::Resolved hdr = HdrInferenceChoice::FromConfig(cfg);
				const Vpv::Skeleton::Settings sk = Vpv::Skeleton::Parse(cfg);
				Assert::IsFalse(shortcutOrig || hdr.originalPathway || sk.originalPathway,
					L"negative control: [vpv] off must override legacy [vpvr.display]/[display] on");
			}

			// 2. S1-H2 / S6-H1 QueueDelayHold policy routing via real VpQueueTiming::Select + BillQueuePolicy vs VpFixedBudgetPolicy
			//    (keeping HoldContext.budgetMs UNMODIFIED across pathways — zero self-satisfied test-body budgetMs=0!).
			{
				VpQueueTiming::VpFixedBudgetPolicy vpPolicy;
				QueueTimingPolicy::BillQueuePolicy upstreamPolicy;

				QueueTimingPolicy::HoldContext vpHoldCtx{};
				vpHoldCtx.budgetMs = 267;
				vpHoldCtx.sourceRateHz = 23.976;
				vpHoldCtx.signalRateHz = 60.0;
				vpHoldCtx.displayHz = 60.0;
				vpHoldCtx.queueCapacity = 16;

				QueueTimingPolicy::HoldContext tightCtx = vpHoldCtx;
				tightCtx.budgetMs = 80; // F8: 80 ms holds with 0 queued frames, degraded, empty note
				QueueTimingPolicy::HoldContext tooTightCtx = vpHoldCtx;
				tooTightCtx.budgetMs = 60; // 60 ms is infeasible: inactive with non-empty note

				auto selectQueuePolicy = [&](bool slotOff, bool original) -> const QueueTimingPolicy::IQueueTimingPolicy& {
					if (VpQueueTiming::Select(slotOff, original, /*originalUsesUpstream=*/true) == VpQueueTiming::Selection::Upstream)
						return upstreamPolicy;
					vpPolicy.SetOptions({ original, true, false, 0.0 });
					return vpPolicy;
				};

				// VP-V active negative control (slotOff=false, original=false):
				// 267 ms activates hold; 80 ms holds with 0 queued frames, degraded, note empty; 60 ms is inactive with note not empty
				// (AUDIT-3-8-R2-A §5 granted waiver).
				const QueueTimingPolicy::IQueueTimingPolicy& activePol = selectQueuePolicy(false, false);
				Assert::AreEqual(std::string("vp fixed delay"), std::string(activePol.Name()));
				const QueueTimingPolicy::HoldPlan activeHold = activePol.PlanHold(vpHoldCtx);
				const QueueTimingPolicy::HoldPlan tightHold = activePol.PlanHold(tightCtx);
				const QueueTimingPolicy::HoldPlan tooTightHold = activePol.PlanHold(tooTightCtx);
				Assert::IsTrue(activeHold.active && activeHold.targetFrames >= 4,
					L"negative control: VP-V active policy activates QueueDelayHold on 267 ms budget");
				Assert::IsTrue(tightHold.active && tightHold.targetFrames == 0 && tightHold.degraded && tightHold.note.empty(),
					L"80 ms: active, 0 queued frames, degraded, note empty");
				Assert::IsFalse(tooTightHold.active, L"60 ms: inactive");
				Assert::IsFalse(tooTightHold.note.empty(), L"60 ms: note not empty");

				// Switching to Original (original=true) OR input.queue_timing slot-off (slotOff=true) with the EXACT SAME
				// non-zero HoldContext (budgetMs=267 and budgetMs=80) routes through BillQueuePolicy and clears active & note!
				const QueueTimingPolicy::IQueueTimingPolicy& origPol = selectQueuePolicy(false, true);
				Assert::AreEqual(std::string("upstream"), std::string(origPol.Name()));
				const QueueTimingPolicy::HoldPlan origHold267 = origPol.PlanHold(vpHoldCtx);
				const QueueTimingPolicy::HoldPlan origHold80 = origPol.PlanHold(tightCtx);
				Assert::IsFalse(origHold267.active || origHold80.active,
					L"S1-H2: Original pathway policy deactivates QueueDelayHold even when user budgetMs remains 267/80 ms");
				Assert::IsTrue(origHold267.note.empty() && origHold80.note.empty(),
					L"S1-H2: Original pathway policy clears delay budget fallback note on identical HoldContext");

				// Also verify VpFixedBudgetPolicy::Options::originalPathway itself suppresses hold & note on non-zero budgetMs:
				VpQueueTiming::VpFixedBudgetPolicy vpOrigOpt({ /*originalPathway=*/true, true, false, 0.0 });
				const QueueTimingPolicy::HoldPlan vpOrigPlan = vpOrigOpt.PlanHold(tightCtx);
				Assert::IsFalse(vpOrigPlan.active, L"VpFixedBudgetPolicy(originalPathway=true) deactivates hold on budgetMs=80");
				Assert::IsTrue(vpOrigPlan.note.empty(), L"VpFixedBudgetPolicy(originalPathway=true) clears fallback note on budgetMs=80");
			}

			// 3. S1-H3 / S6-H1: Real VpvRendererSettings + OutputSegments::BuildPipelineSlotsPlan transition (VP-V -> Original)
			//    synced into FallbackStatus::Registry (no manual test-body fallbacks.Release loop!).
			{
				auto syncPlan = [](const OutputSegments::PipelineSlotsPlan& plan, FallbackStatus::Registry& reg) {
					for (const FallbackCatalog::Decision& fb : plan.fallbacks)
					{
						if (fb.engaged)
							reg.Engage(fb.id.c_str(), fb.reason);
						else
							reg.Release(fb.id.c_str());
					}
				};

				ConfigFile vpCfg;
				loadCfg(
					"[vprenderer.Default]\n"
					"deband_vp: on\n"
					"[vpv]\n"
					"pipeline_original_pathway: off\n"
					"pipeline_order: invalid.slot\n"
					"pipeline_entrance_once: on\n"
					"entrance_gpu_drain: finish\n", vpCfg);
				VpvRenderer::Fields vpFields;
				VpvRendererSettings::ReadBase(vpCfg, vpFields);
				VpvRendererSettings::ReadProfile(vpCfg, "vprenderer.Default", "Default", false, vpFields);
				VpvRendererSettings::ReadGlobal(vpCfg, vpFields);
				(void)VpvRendererSettings::PostLoad(vpFields, /*presentEveryVsyncRequested=*/true);
				vpFields.presentEveryVsyncWithheld = true; // RenderAhead withholding present_every_vsync on VP-V

				FallbackStatus::Registry fallbacks;
				const OutputSegments::PipelineSlotsPlan vpPlan = OutputSegments::BuildPipelineSlotsPlan(vpFields);
				syncPlan(vpPlan, fallbacks);
				Assert::IsFalse(vpPlan.next.OriginalPathway(), L"negative control: VP-V plan is not OriginalPathway");
				Assert::IsTrue(vpPlan.next.EntranceOnce(), L"negative control: VP-V plan enables EntranceOnce");
				Assert::IsTrue(vpPlan.next.Runs(PipelineSlots::Id::RepairDeband), L"negative control: RepairDeband runs on VP-V");
				Assert::IsTrue(fallbacks.Engaged("pipeline order"), L"negative control: invalid pipeline_order engages fallback on VP-V");
				Assert::IsTrue(fallbacks.Engaged(PresentationOwner::FallbackId()), L"negative control: withheld present_every_vsync engages fallback on VP-V");
				Assert::IsTrue(fallbacks.Engaged("entrance GPU drain"), L"negative control: entrance_gpu_drain=finish engages fallback on VP-V");

				// Now parse Original pathway on top of the SAME invalid pipeline_order and entrance_gpu_drain=finish config!
				ConfigFile origCfg;
				loadCfg(
					"[vprenderer.Default]\n"
					"deband_vp: on\n"
					"[vpv]\n"
					"pipeline_original_pathway: on\n"
					"pipeline_order: invalid.slot\n"
					"pipeline_entrance_once: on\n"
					"entrance_gpu_drain: finish\n", origCfg);
				VpvRenderer::Fields origFields;
				VpvRendererSettings::ReadBase(origCfg, origFields);
				VpvRendererSettings::ReadProfile(origCfg, "vprenderer.Default", "Default", false, origFields);
				VpvRendererSettings::ReadGlobal(origCfg, origFields);
				const VpvRendererSettings::Overrides origOverrides =
					VpvRendererSettings::PostLoad(origFields, /*presentEveryVsyncRequested=*/true);
				Assert::IsTrue(origOverrides.presentEveryVsync, L"PostLoad restores host present_every_vsync on Original");
				Assert::IsFalse(origFields.presentEveryVsyncWithheld, L"PostLoad clears presentEveryVsyncWithheld on Original");

				const OutputSegments::PipelineSlotsPlan origPlan = OutputSegments::BuildPipelineSlotsPlan(origFields);
				syncPlan(origPlan, fallbacks);
				Assert::IsTrue(origPlan.next.OriginalPathway(), L"Original plan activates OriginalPathway");
				Assert::IsFalse(origPlan.next.EntranceOnce(), L"Original plan disables EntranceOnce");
				Assert::IsFalse(origPlan.next.Runs(PipelineSlots::Id::RepairDeband), L"Original plan disables RepairDeband");
				Assert::IsTrue(origPlan.logState.find("Original pathway (every VP addition off)") != std::string::npos,
					L"Original plan logs 'Original pathway (every VP addition off)'");
				Assert::AreEqual(std::string("Fallbacks engaged: none"), fallbacks.Heading(),
					L"S1-H3 / S6-H1: real BuildPipelineSlotsPlan + PostLoad releases all plan fallbacks on Original");
			}
		}

		// P-N4-VISIBLE (owner decision OD-2, 2026-12-05): the settings-load fact billChoicesReplaced reaches
		// "Fallbacks engaged" (Ctrl+I + Config status) through OutputSegments::BuildPipelineSlotsPlan. The
		// plan always carries exactly one "bill settings replaced" decision, so an empty field releases it;
		// Original-pathway settings (as the real readers produce them) leave it released.
		TEST_METHOD(BillChoicesReplacedPlanEntryFollowsTheSettingsField)
		{
			auto entry = [](const OutputSegments::PipelineSlotsPlan& plan) -> FallbackCatalog::Decision {
				FallbackCatalog::Decision found;
				int count = 0;
				for (const FallbackCatalog::Decision& fb : plan.fallbacks)
				{
					if (fb.id == "bill settings replaced")
					{
						found = fb;
						++count;
					}
				}
				Assert::AreEqual(1, count, L"the plan carries exactly one 'bill settings replaced' decision");
				return found;
			};
			auto syncPlan = [](const OutputSegments::PipelineSlotsPlan& plan, FallbackStatus::Registry& reg) {
				for (const FallbackCatalog::Decision& fb : plan.fallbacks)
					FallbackCatalog::Sync(reg, fb);
			};

			FallbackStatus::Registry fallbacks;

			// 1. VP-V settings with replacements: engaged, the reason is the field as given.
			const std::string replaced = FallbackCatalog::BillChoiceReplacedText("lanczos", "auto") + "; " +
				FallbackCatalog::BillChoiceReplacedText("white_noise", "blue_noise");
			VpvRenderer::Fields vpFields;
			vpFields.pipelineOriginalPathway = false;
			vpFields.billChoicesReplaced = replaced;
			const OutputSegments::PipelineSlotsPlan vpPlan = OutputSegments::BuildPipelineSlotsPlan(vpFields);
			const FallbackCatalog::Decision vpEntry = entry(vpPlan);
			Assert::IsTrue(vpEntry.engaged, L"P-N4-VISIBLE: replaced Bill choices engage the entry");
			Assert::AreEqual(replaced, vpEntry.reason);
			syncPlan(vpPlan, fallbacks);
			Assert::IsTrue(fallbacks.Engaged("bill settings replaced"));

			// 2. Same VP-V settings, nothing replaced: present and released.
			vpFields.billChoicesReplaced.clear();
			const OutputSegments::PipelineSlotsPlan emptyPlan = OutputSegments::BuildPipelineSlotsPlan(vpFields);
			Assert::IsFalse(entry(emptyPlan).engaged, L"P-N4-VISIBLE: an empty field releases the entry");

			// 3. Original pathway read by the real readers: the field stays empty, the entry is released,
			//    and syncing the plan clears the entry engaged by step 1.
			char tempDir[MAX_PATH] = {}, tempFile[MAX_PATH] = {};
			Assert::IsTrue(GetTempPathA(MAX_PATH, tempDir) != 0);
			Assert::IsTrue(GetTempFileNameA(tempDir, "n4v", 0, tempFile) != 0);
			struct TempGuard { std::string p; ~TempGuard() { DeleteFileA(p.c_str()); } } tg{ tempFile };
			{
				std::ofstream f(tg.p, std::ios::trunc | std::ios::binary);
				f << "[vpv]\npipeline_original_pathway: on\n";
			}
			ConfigFile origCfg;
			Assert::IsTrue(origCfg.Load(tg.p));
			VpvRenderer::Fields origFields;
			VpvRendererSettings::ReadBase(origCfg, origFields);
			VpvRendererSettings::ReadGlobal(origCfg, origFields);
			(void)VpvRendererSettings::PostLoad(origFields, /*presentEveryVsyncRequested=*/false);
			Assert::IsTrue(origFields.pipelineOriginalPathway, L"fixture check: Original pathway read");
			Assert::IsTrue(origFields.billChoicesReplaced.empty(), L"P-N4-VISIBLE: Original settings list nothing");
			const OutputSegments::PipelineSlotsPlan origPlan = OutputSegments::BuildPipelineSlotsPlan(origFields);
			Assert::IsFalse(entry(origPlan).engaged, L"P-N4-VISIBLE: Original pathway leaves the entry released");
			syncPlan(origPlan, fallbacks);
			Assert::IsFalse(fallbacks.Engaged("bill settings replaced"),
				L"P-N4-VISIBLE: entering the Original pathway releases an engaged 'bill settings replaced'");
		}

		// S6-H1 / Pod A H1 End-to-End Live Renderer Seam Proof:
		// Drives the REAL VideoProcessorVPRenderer.dll (UpdatePipelineSlots + UpdateQueueDelayHold) through
		// ApplyApplicationState pathway toggles (VP-V -> Original -> VP-V) while SetQueueDelayBudget(60) stays active on
		// 23.976p input, honouring ApplyPolicy::RestartRenderer (restart == true) by reopening on the same HWND and proving
		// real production host code engages VP-V fallbacks on VP-V and clears 100% of gated fallbacks + QueueDelayHold on Original.
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveRendererApplyApplicationStateToOriginalClearsQueueHoldAndGatedFallbacks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveRendererApplyApplicationStateToOriginalClearsQueueHoldAndGatedFallbacks)
		{
			std::string hwReason;
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"LiveRendererApplyApplicationStateToOriginalClearsQueueHoldAndGatedFallbacks",
				HardwarePrerequisites::HardwareD3D11Renderer(hwReason), hwReason))
				return;

			{
				std::lock_guard<std::mutex> lk(g_origGateLogMutex);
				g_origGateLogLines.clear();
			}

			struct Callback : IRendererCallback
			{
				std::atomic<int> restarts{ 0 };
				std::atomic<int> lastState{ -1 };
				void OnRendererState(RendererState state, uint32_t) override { lastState.store(static_cast<int>(state), std::memory_order_release); }
				void OnRendererDetailString(const CString&, uint32_t) override {}
				void OnRendererRestartRequired(uint32_t) override { ++restarts; }
			} callback;

			struct Clock : ITimingClock
			{
				timingclocktime_t TimingClockNow() override
				{
					LARGE_INTEGER now{};
					QueryPerformanceCounter(&now);
					return now.QuadPart;
				}
				timingclocktime_t TimingClockTicksPerSecond() const override
				{
					LARGE_INTEGER freq{};
					QueryPerformanceFrequency(&freq);
					return freq.QuadPart;
				}
				const TCHAR* TimingClockDescription() override { return TEXT("orig-gate QPC"); }
			} clock;

			struct SourceBuf : IUnknown
			{
				std::atomic<long> refs{ 1 };
				HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
				{
					if (riid == __uuidof(IUnknown)) { *out = this; AddRef(); return S_OK; }
					*out = nullptr;
					return E_NOINTERFACE;
				}
				ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++refs); }
				ULONG STDMETHODCALLTYPE Release() override { return static_cast<ULONG>(--refs); }
			};

			VpvTestSupport::ScopedTempDir tempCfgDir("vp-orig-gate-live");
			const std::string& cfgDir = tempCfgDir.path;
			const std::string cfgPath = cfgDir + "\\VideoProcessor.cfg";

			auto writeAndApplyCfg = [&](IVideoRenderer* r, const std::string& body, bool* outRestart = nullptr) {
				SettingsTestSupport::WriteSplitConfigFiles(
					cfgPath, "[general]\npersist_profile_selection: false\n" + body);
				if (!r) return;
				ConfigFile cf;
				Assert::IsTrue(cf.Load(cfgPath, ConfigFile::ReadPolicy::Fresh), L"ConfigFile::Load failed");
				std::string err;
				UnifiedProfileRuntime::Runtime rt;
				Assert::IsTrue(rt.Initialize(cf, {}, err), std::wstring(err.begin(), err.end()).c_str());
				const auto snap = rt.GetSnapshot();
				Assert::IsTrue(snap != nullptr, L"UnifiedProfileRuntime::GetSnapshot null");
				CString active;
				bool restart = false, live = false;
				Assert::IsTrue(r->ApplyApplicationState(*snap, active, restart, live), L"ApplyApplicationState returned false");
				if (outRestart)
					*outRestart = restart;
			};

			const std::string kVpvActiveBody =
				"[vprenderer.Default]\n"
				"switch_refresh_rate: never\n"
				"deband_vp: on\n"
				"temporal_dither: off\n"
				"source_geometry_detect: all\n"
				"[vpv]\n"
				"pipeline_original_pathway: off\n"
				"dither_need: auto\n"
				"resync_event: on\n"
				"frame_analysis_store: on\n"
				"entrance_gpu_drain: finish\n";

			const std::string kOrigBody =
				"[vprenderer.Default]\n"
				"switch_refresh_rate: never\n"
				"deband_vp: on\n"
				"temporal_dither: off\n"
				"source_geometry_detect: all\n"
				"[vpv]\n"
				"pipeline_original_pathway: on\n"
				"dither_need: auto\n"
				"resync_event: on\n"
				"frame_analysis_store: on\n"
				"entrance_gpu_drain: finish\n";

			writeAndApplyCfg(nullptr, kVpvActiveBody);

			char selfBuf[MAX_PATH] = {};
			HMODULE selfMod = nullptr;
			GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCSTR>(&Hub), &selfMod);
			GetModuleFileNameA(selfMod, selfBuf, MAX_PATH);
			const std::string binStr(selfBuf);
			const std::string selfDir = binStr.substr(0, binStr.find_last_of("\\/") + 1);
			const bool isDebug = selfDir.find("\\Debug\\") != std::string::npos || selfDir.find("/Debug/") != std::string::npos;
			const std::string cfgSub = isDebug ? "Debug" : "Release";
			const std::vector<std::string> dllCandidates = {
				selfDir + "..\\vprenderer\\VideoProcessorVPRenderer.dll",
				selfDir + "..\\..\\..\\VideoProcessor-VPRenderer\\x64\\" + cfgSub + "\\vprenderer\\VideoProcessorVPRenderer.dll",
				selfDir + "..\\..\\..\\x64\\" + cfgSub + "\\vprenderer\\VideoProcessorVPRenderer.dll",
				selfDir + "..\\..\\..\\..\\x64\\" + cfgSub + "\\vprenderer\\VideoProcessorVPRenderer.dll",
				selfDir + "vprenderer\\VideoProcessorVPRenderer.dll"
			};
			std::string dllPath = dllCandidates.back();
			FILETIME bestTime{};
			bool haveBest = false;
			for (const std::string& cand : dllCandidates)
			{
				WIN32_FILE_ATTRIBUTE_DATA fad{};
				if (GetFileAttributesExA(cand.c_str(), GetFileExInfoStandard, &fad) &&
					(!haveBest || CompareFileTime(&fad.ftLastWriteTime, &bestTime) > 0))
				{
					bestTime = fad.ftLastWriteTime;
					dllPath = cand;
					haveBest = true;
				}
			}

			using CreateFn = IVideoRenderer* (__cdecl*)(IRendererCallback*, uint32_t, HWND, ITimingClock*, bool, size_t,
				VideoConversionOverride, const char*, VideoProcessorLibplaceboLogSink);
			using DestroyFn = void(__cdecl*)(IVideoRenderer*);

			struct SessionCleanup
			{
				HMODULE dll = nullptr;
				HWND hwnd = nullptr;
				HINSTANCE wndInstance = nullptr;
				std::string wndClassName;
				IVideoRenderer* renderer = nullptr;
				DestroyFn destroyFn = nullptr;
				bool started = false;
				SessionCleanup() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
				~SessionCleanup()
				{
					if (renderer)
					{
						if (started) renderer->Stop();
						if (destroyFn) destroyFn(renderer);
					}
					if (hwnd) DestroyWindow(hwnd);
					if (!wndClassName.empty()) UnregisterClassA(wndClassName.c_str(), wndInstance);
					if (dll) FreeLibrary(dll);
					Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
				}
			} session;

			HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			session.dll = dll;
			Assert::IsNotNull(dll, L"Failed to load VideoProcessorVPRenderer.dll");

			const CreateFn createFn = reinterpret_cast<CreateFn>(GetProcAddress(dll, "VideoProcessorLibplaceboCreateRenderer"));
			const DestroyFn destroyFn = reinterpret_cast<DestroyFn>(GetProcAddress(dll, "VideoProcessorLibplaceboDestroyRenderer"));
			Assert::IsTrue(createFn != nullptr && destroyFn != nullptr, L"Missing renderer DLL exports");

			std::string attachReason;
			Assert::IsTrue(Vpv::PluginGuard::Check(dll, attachReason) && Vpv::PluginGuard::Attach(dll, attachReason),
				std::wstring(attachReason.begin(), attachReason.end()).c_str());

			session.destroyFn = destroyFn;

			const std::string uniqueClassName = "VpOrigGateLiveTestWnd_" + std::to_string(GetCurrentProcessId());
			WNDCLASSA wc{};
			wc.lpfnWndProc = DefWindowProcA;
			wc.hInstance = GetModuleHandleA(nullptr);
			wc.lpszClassName = uniqueClassName.c_str();
			if (RegisterClassA(&wc) != 0)
			{
				session.wndInstance = wc.hInstance;
				session.wndClassName = uniqueClassName;
			}
			const int screenW = GetSystemMetrics(SM_CXSCREEN);
			const int screenH = GetSystemMetrics(SM_CYSCREEN);
			const int winX = screenW > 640 ? screenW - 640 : 0;
			const int winY = screenH > 360 ? screenH - 360 : 0;
			session.hwnd = CreateWindowExA(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
				wc.lpszClassName, "VP Orig Gate Live Test", WS_POPUP, winX, winY, 640, 360,
				nullptr, nullptr, wc.hInstance, nullptr);
			Assert::IsNotNull(session.hwnd, L"CreateWindowExA failed");
			ShowWindow(session.hwnd, SW_SHOWNOACTIVATE);

			session.renderer = createFn(&callback, 1, session.hwnd, &clock, true, 8,
				VideoConversionOverride::VIDEOCONVERSION_NONE, cfgPath.c_str(), &OrigGateCaptureLog);
			Assert::IsNotNull(session.renderer, L"VideoProcessorLibplaceboCreateRenderer returned null");

			const int W = 640, H = 360;
			VideoStateComPtr state = new VideoState();
			state->valid = true;
			state->displayMode = std::make_shared<DisplayMode>(W, H, false, 24000, 1001);
			state->videoFrameEncoding = VideoFrameEncoding::P210;
			state->colorspace = ColorSpace::REC_709;
			Assert::IsTrue(session.renderer->OnVideoState(state), L"OnVideoState rejected");

			writeAndApplyCfg(session.renderer, kVpvActiveBody);
			session.renderer->Build();
			session.renderer->SetRenderLoadDisplayRefreshRate(60.0);
			session.renderer->SetQueueFramePolicy(2, 3, true);
			// Tight 60 ms budget at 23.976p (< 1.5 frames) -> engages "delay budget" & "look-ahead" fallbacks on VP-V!
			VpvCalls::SetQueueDelayBudget(session.renderer, 60);
			session.renderer->Start();
			session.started = true;

			P210FrameLayout layout{};
			Assert::IsTrue(GetP210FrameLayout(W, H, layout));
			std::vector<std::vector<BYTE>> ring(12, std::vector<BYTE>(layout.frameBytes, 0));
			for (size_t s = 0; s < ring.size(); ++s)
			{
				uint16_t* yPlane = reinterpret_cast<uint16_t*>(ring[s].data());
				uint16_t* uvPlane = reinterpret_cast<uint16_t*>(ring[s].data() + layout.planeBytes);
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
						yPlane[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((128 + ((x + y + static_cast<int>(s * 7)) % 512)) << 6);
				std::fill(uvPlane, uvPlane + (layout.planeBytes / 2), static_cast<uint16_t>(512u << 6));
			}
			std::vector<SourceBuf> bufs(ring.size());

			uint64_t seq = 0;
			const double ticksPerMs = static_cast<double>(clock.TimingClockTicksPerSecond()) / 1000.0;
			timingclocktime_t t0 = clock.TimingClockNow();
			auto pumpFrames = [&](int count, uint64_t minAdvance) {
				RendererRenderLoad before{};
				session.renderer->GetRenderLoad(before);
				const uint64_t baseGpuSeq = before.gpuValid ? before.latestGpuSourceSequence : 0;
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
				int sent = 0;
				RendererRenderLoad lastCur{};
				bool lastCurOk = false;
				while (std::chrono::steady_clock::now() < deadline)
				{
					const size_t slot = static_cast<size_t>(seq) % ring.size();
					++seq;
					const timingclocktime_t stamp = t0 + static_cast<timingclocktime_t>(
						static_cast<double>(seq) * (1001.0 * 1000.0 / 24000.0) * ticksPerMs);
					VideoFrame vf(ring[slot].data(), seq, stamp, &bufs[slot], stamp);
					session.renderer->OnVideoFrame(vf);
					++sent;
					MSG msg{};
					while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE))
					{
						TranslateMessage(&msg);
						DispatchMessageA(&msg);
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(42));
					RendererRenderLoad cur{};
					lastCurOk = session.renderer->GetRenderLoad(cur);
					lastCur = cur;
					if (sent >= count && lastCurOk && cur.gpuValid &&
						cur.latestGpuSourceSequence >= baseGpuSeq + minAdvance)
						return;
					if (callback.lastState.load(std::memory_order_acquire) == static_cast<int>(RENDERSTATE_FAILED))
						break;
				}
				std::string diag = "Timed out waiting for live renderer GPU sequence to advance (state=" +
					std::to_string(callback.lastState.load(std::memory_order_acquire)) +
					" sent=" + std::to_string(sent) +
					" loadOk=" + std::to_string(lastCurOk ? 1 : 0) +
					" gpuValid=" + std::to_string(lastCur.gpuValid ? 1 : 0) +
					" latestGpuSeq=" + std::to_string(lastCur.latestGpuSourceSequence) +
					" baseGpuSeq=" + std::to_string(baseGpuSeq) +
					" minAdvance=" + std::to_string(minAdvance) + "); tail logs:";
				{
					std::lock_guard<std::mutex> lk(g_origGateLogMutex);
					const size_t start = g_origGateLogLines.size() > 12 ? g_origGateLogLines.size() - 12 : 0;
					for (size_t i = start; i < g_origGateLogLines.size(); ++i)
						diag += "\n  " + g_origGateLogLines[i];
				}
				Assert::Fail(std::wstring(diag.begin(), diag.end()).c_str());
			};

			// Reopen helper honouring ApplyPolicy::RestartRenderer on pipeline_original_pathway toggle:
			// asserts synchronous ApplyApplicationState flags its restart == true out-parameter, then
			// cleanly recreates IVideoRenderer on the EXACT SAME session.hwnd with SetQueueDelayBudget(60) intact.
			auto togglePathwayAndReopenOnSameWindow = [&](const std::string& nextBody, const wchar_t* stepLabel) {
				bool restart = false;
				writeAndApplyCfg(session.renderer, nextBody, &restart);
				Assert::IsTrue(restart,
					(std::wstring(stepLabel) + L": toggling pipeline_original_pathway must honour ApplyPolicy::RestartRenderer (restart == true)").c_str());

				session.renderer->Stop();
				session.started = false;
				destroyFn(session.renderer);
				session.renderer = nullptr;
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
				callback.lastState.store(-1, std::memory_order_release);

				session.renderer = createFn(&callback, 1, session.hwnd, &clock, true, 8,
					VideoConversionOverride::VIDEOCONVERSION_NONE, cfgPath.c_str(), &OrigGateCaptureLog);
				Assert::IsNotNull(session.renderer, L"Reopened VideoProcessorLibplaceboCreateRenderer on same HWND returned null");
				Assert::IsTrue(session.renderer->OnVideoState(state), L"OnVideoState rejected after pathway reopen");
				bool preBuildRestart = false;
				writeAndApplyCfg(session.renderer, nextBody, &preBuildRestart);
				Assert::IsFalse(preBuildRestart, L"Matching pre-Build snapshot must not request another restart");
				session.renderer->Build();
				session.renderer->SetRenderLoadDisplayRefreshRate(60.0);
				session.renderer->SetQueueFramePolicy(2, 3, true);
				VpvCalls::SetQueueDelayBudget(session.renderer, 60);
				session.renderer->Start();
				session.started = true;
				seq = 0;
				t0 = clock.TimingClockNow();
			};

			// Leg 1 (VP-V active negative control): verify real UpdatePipelineSlots + UpdateQueueDelayHold engaged VP-V fallbacks!
			pumpFrames(16, 6);
			CString fbVpv;
			Assert::IsTrue(VpvCalls::GetFallbacksStatus(session.renderer, fbVpv), L"GetFallbacksStatus failed on VP-V");
			const std::string fbVpvStr = CStringA(fbVpv).GetString();
			Assert::IsTrue(fbVpvStr.find("Fallbacks engaged: none") == std::string::npos,
				(L"negative control: VP-V active leg must engage fallbacks, got: " + std::wstring(fbVpvStr.begin(), fbVpvStr.end())).c_str());
			Assert::IsTrue(fbVpvStr.find("delay budget") != std::string::npos,
				(L"negative control: 60 ms budget at 23.976p must engage 'delay budget' fallback on VP-V, got: " +
					std::wstring(fbVpvStr.begin(), fbVpvStr.end())).c_str());
			Assert::IsTrue(fbVpvStr.find("entrance GPU drain") != std::string::npos,
				(L"negative control: entrance_gpu_drain=finish must engage fallback on VP-V, got: " +
					std::wstring(fbVpvStr.begin(), fbVpvStr.end())).c_str());

			// Leg 2 (Switch VP-V -> Original: assert restart == true, reopen cleanly on SAME HWND keeping SetQueueDelayBudget(60)):
			togglePathwayAndReopenOnSameWindow(kOrigBody, L"VP-V -> Original");
			pumpFrames(14, 6);
			CString fbOrig;
			Assert::IsTrue(VpvCalls::GetFallbacksStatus(session.renderer, fbOrig), L"GetFallbacksStatus failed on Original");
			const std::string fbOrigStr = CStringA(fbOrig).GetString();
			Assert::AreEqual(std::string("Fallbacks engaged: none"), fbOrigStr,
				(L"S6-H1: Original pathway reopen on same HWND must keep all gated fallbacks & QueueDelayHold clear, got: " +
					std::wstring(fbOrigStr.begin(), fbOrigStr.end())).c_str());

			bool sawOrigPipelineLog = false;
			{
				std::lock_guard<std::mutex> lk(g_origGateLogMutex);
				for (const std::string& line : g_origGateLogLines)
					if (line.find("Pipeline: Original pathway (every VP addition off)") != std::string::npos)
						sawOrigPipelineLog = true;
			}
			Assert::IsTrue(sawOrigPipelineLog, L"Original pathway reopen did not log 'Pipeline: Original pathway (every VP addition off)'");

			// Leg 3 (Switch Original -> VP-V: assert restart == true, reopen cleanly on SAME HWND): prove bidirectional recovery!
			togglePathwayAndReopenOnSameWindow(kVpvActiveBody, L"Original -> VP-V");
			pumpFrames(14, 6);
			CString fbBack;
			Assert::IsTrue(VpvCalls::GetFallbacksStatus(session.renderer, fbBack), L"GetFallbacksStatus failed after returning to VP-V");
			const std::string fbBackStr = CStringA(fbBack).GetString();
			Assert::IsTrue(fbBackStr.find("delay budget") != std::string::npos &&
				fbBackStr.find("entrance GPU drain") != std::string::npos,
				(L"Switch Original -> VP-V on same HWND re-engages VP-V budget & drain fallbacks, got: " +
					std::wstring(fbBackStr.begin(), fbBackStr.end())).c_str());
		}

		// W5-1 Red-Team runtime contracts:
		//  1. Y#1 / S-01: CallbackGate concurrent Use vs CloseAndDrain + exception-safe RAII GateReopen.
		//  2. Y#2 / Y#3 (S0-HOST-RENDERMS): SlotBudgetFeedHost::FactsOf + SlotBudgetFeed::OnAfterPresent forwards host
		//     renderMs & captureRateHz on VP-V while clearing spare state and returning Off on Original.
		//  3. G2 + P-07: OriginalPathway skips SRM (Monitor stays idle, rebase kernel -1) vs VP-V active control,
		//     and live VP-V -> Original ResetEntrancePlan actions clear sourceAutoActive, rebase kernel, and SRM reading.
		TEST_METHOD(W5Track1CallbackGateSlotBudgetAndG2SrmRuntimeContracts)
		{
			// ---- 1. Y#1 / S-01: CallbackGate concurrent drain & exception-safe RAII reopen ----
			{
				Vpv::Ingress::CallbackGate gate;
				std::atomic<bool> callbackEntered{ false };
				std::atomic<bool> allowCallbackExit{ false };
				std::atomic<bool> drainCompleted{ false };
				std::atomic<bool> workerUseFailed{ false };

				struct StopJoinGuard
				{
					std::atomic<bool>& releaseFlag;
					std::thread thread;
					~StopJoinGuard()
					{
						releaseFlag.store(true, std::memory_order_release);
						if (thread.joinable())
							thread.join();
					}
				};

				StopJoinGuard inFlight{ allowCallbackExit, std::thread([&] {
					const Vpv::Ingress::CallbackGate::Use use(gate);
					if (!static_cast<bool>(use))
						workerUseFailed.store(true, std::memory_order_release);
					callbackEntered.store(true, std::memory_order_release);
					while (!allowCallbackExit.load(std::memory_order_acquire))
						std::this_thread::yield();
				}) };

				const auto enterDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
				while (!callbackEntered.load(std::memory_order_acquire) &&
					std::chrono::steady_clock::now() < enterDeadline)
				{
					std::this_thread::yield();
				}
				Assert::IsTrue(callbackEntered.load(std::memory_order_acquire),
					L"Timed out waiting 5s for inFlight worker to enter CallbackGate");

				StopJoinGuard drainer{ allowCallbackExit, std::thread([&] {
					gate.CloseAndDrain();
					drainCompleted.store(true, std::memory_order_release);
				}) };

				// Wait until CloseAndDrain has set closed_ == true; while inFlight holds Use, drain MUST NOT complete,
				// and any concurrent arriving callback MUST be refused immediately!
				const auto closeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
				while (!gate.Closed() && std::chrono::steady_clock::now() < closeDeadline)
					std::this_thread::yield();
				Assert::IsTrue(gate.Closed(), L"Timed out waiting 5s for CloseAndDrain to close CallbackGate");
				Assert::IsFalse(drainCompleted.load(std::memory_order_acquire),
					L"CloseAndDrain must wait for in-flight OnVideoFrame callback to exit");
				{
					const Vpv::Ingress::CallbackGate::Use refused(gate);
					Assert::IsFalse(static_cast<bool>(refused), L"Closed CallbackGate must refuse new callbacks during Build/Retire");
				}

				allowCallbackExit.store(true, std::memory_order_release);
				drainer.thread.join();
				inFlight.thread.join();
				Assert::IsFalse(workerUseFailed.load(std::memory_order_acquire),
					L"inFlight CallbackGate::Use must succeed prior to CloseAndDrain");
				Assert::IsTrue(drainCompleted.load(std::memory_order_acquire));
				Assert::AreEqual(0, gate.Active());

				// Exception-safe RAII GateReopen (exact pattern in Vpv::Renderer::Build): reopens even if Build throws.
				bool threw = false;
				try
				{
					struct GateReopen
					{
						Vpv::Ingress::CallbackGate& g;
						~GateReopen() { g.Open(); }
					} reopen{ gate };
					throw std::runtime_error("simulated Build failure");
				}
				catch (const std::runtime_error&)
				{
					threw = true;
				}
				Assert::IsTrue(threw && !gate.Closed(), L"RAII GateReopen must reopen CallbackGate on exception");
				const Vpv::Ingress::CallbackGate::Use acceptedAfterReopen(gate);
				Assert::IsTrue(static_cast<bool>(acceptedAfterReopen), L"Reopened gate must admit callbacks again");
			}

			// ---- 2. Y#2 / Y#3 (S0-HOST-RENDERMS): host renderMs + captureRateHz feed vs Original Off ----
			{
				RE::FrameContext fc;
				fc.seq = 12;
				fc.captureRateHz = 24000.0 / 1001.0;
				RE::PresentContext pc;
				pc.kind = RE::AfterPresentKind::AfterLastExtra;
				pc.rendered = true;
				pc.submitted = true;
				pc.cadenceRepeat = false;
				pc.renderMs = 6.25;
				int dummyNative = 7;
				IDXGISwapChain* const dummySwapChain = reinterpret_cast<IDXGISwapChain*>(&dummyNative);
				pc.native = dummySwapChain;

				const Vpv::Skeleton::SlotPresentFacts facts = Vpv::Skeleton::FactsOf(
					fc, pc, VpSkeleton::SpareTrigger::AfterLastExtra, 14.0 /* moduleRenderMs fallback */, 1000.0 / 60.0);
				Assert::AreEqual(6.25, facts.renderMs, 1e-12, L"FactsOf must prefer host PresentContext::renderMs over moduleRenderMs");
				Assert::AreEqual(24000.0 / 1001.0, facts.captureRateHz, 1e-9, L"FactsOf must forward host captureRateHz");
				Assert::IsTrue(pc.native == dummySwapChain, L"PresentContext::native must remain untouched");

				// Fallback when host renderMs == 0 (unit-test callers): uses moduleRenderMs.
				RE::PresentContext pcZero = pc;
				pcZero.renderMs = 0.0;
				Assert::AreEqual(14.0, Vpv::Skeleton::FactsOf(fc, pcZero, VpSkeleton::SpareTrigger::AfterLastExtra, 14.0, 16.666).renderMs, 1e-12);

				VpSkeleton::SpareHost spareHost;
				int spareRuns = 0;
				VpSkeleton::FunctionSpareWork work(1, VpSkeleton::SpareClass::Core, 1);
				work.hasWork = []() { return true; };
				work.run = [&](uint32_t) {
					++spareRuns;
					return 0.5;
				};
				spareHost.Slot().Register(&work);
				Vpv::Skeleton::SlotBudgetFeed feed;
				RenderAhead::Presenter presenter;
				presenter.originalPathway = false;
				const VpSkeleton::SpareReport vpvRep = feed.OnAfterPresent(spareHost, facts, &presenter);
				Assert::IsTrue(vpvRep.outcome == VpSkeleton::SpareOutcome::Ran, L"VP-V pathway feeds measured budget to SpareHost and runs registered spare work");
				Assert::AreEqual(1, spareRuns, L"VP-V pathway must run registered spare work once");
				Assert::IsTrue(feed.Budget().budgetMs > 30.0, L"23.976p period (~41.71 ms) minus 6.25 ms render minus 10% guard > 30 ms");

				// Same-input negative control on Original pathway: returns Off, never runs spare work, and clears spareSlotMs to 0.
				presenter.spareSlotMs.store(3.5, std::memory_order_release);
				presenter.originalPathway = true;
				const VpSkeleton::SpareReport origRep = feed.OnAfterPresent(spareHost, facts, &presenter);
				Assert::IsTrue(origRep.outcome == VpSkeleton::SpareOutcome::Off, L"Original pathway must return SpareOutcome::Off");
				Assert::AreEqual(1, spareRuns, L"Original pathway must not execute spare work");
				Assert::AreEqual(0.0, presenter.spareSlotMs.load(std::memory_order_acquire), 0.0,
					L"Original pathway must clear presenter.spareSlotMs");
				Assert::AreEqual(0.0, feed.Budget().budgetMs, 0.0);
				spareHost.Slot().Unregister(&work);
			}

			// ---- 3. G2 + P-07: Original SRM skip vs VP-V active control + live CPU VideoProcessorVPRenderer.dll switch ----
			{
				SourceResolutionMonitor::Monitor monitor;

				const int tilePx = SourceResolutionMonitor::Monitor::kTile * SourceResolutionMonitor::Monitor::kTile;
				std::vector<float> syntheticTiles(static_cast<size_t>(8 * tilePx), 0.0f);
				for (int t = 0; t < 8; ++t)
					for (int y = 0; y < SourceResolutionMonitor::Monitor::kTile; ++y)
						for (int x = 0; x < SourceResolutionMonitor::Monitor::kTile; ++x)
							syntheticTiles[static_cast<size_t>((t * SourceResolutionMonitor::Monitor::kTile + y) *
								SourceResolutionMonitor::Monitor::kTile + x)] =
								((x / 2 + y / 2 + t) % 2 == 0) ? 0.72f : 0.24f;

				// (a) Cold-start Original pathway (G2): monitor stays idle when unfed.
				const SourceResolutionMonitor::Snapshot coldOrig = monitor.Read();
				Assert::IsFalse(coldOrig.reading, L"G2: Original pathway never feeds SRM, so reading stays false");
				Assert::AreEqual<unsigned long long>(0, coldOrig.frames, L"G2: zero frames analysed on Original");

				// (b) Same-input opposing control (VP-V pathway): feeding the exact same tiles activates SRM reading,
				//     and Discontinuity("original pathway") clears it cleanly.
				monitor.AnalyseTilesForTest(syntheticTiles, 8, 0.5, 3840, 2160);
				const SourceResolutionMonitor::Snapshot vpvSnap = monitor.Read();
				Assert::IsTrue(vpvSnap.reading, L"Negative control: VP-V pathway feeding the same tiles sets reading == true");
				Assert::AreEqual<unsigned long long>(1, vpvSnap.frames);

				monitor.Discontinuity("original pathway");
				SourceResolutionMonitor::Snapshot afterSwitch = monitor.Read();
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
				while (afterSwitch.reading && std::chrono::steady_clock::now() < deadline)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
					afterSwitch = monitor.Read();
				}
				Assert::IsFalse(afterSwitch.reading, L"G2/P-07: Discontinuity('original pathway') clears SRM reading");
				Assert::AreEqual(1.0, afterSwitch.declaredRatio, 0.0);
				Assert::AreEqual(0.0, afterSwitch.confidence, 0.0);
				Assert::AreEqual(std::string("original pathway"), afterSwitch.lastDiscontinuity);

				// (c) Real VideoProcessorVPRenderer.dll on CPU: OnVideoState + Build() + ApplyApplicationState
				//     transitioning pipeline_original_pathway: off (active VP-V negative control) -> on.
				struct PathwayResetGuard
				{
					PathwayResetGuard() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
					~PathwayResetGuard() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
				} pathwayGuard;

				char selfBuf[MAX_PATH] = {};
				HMODULE selfMod = nullptr;
				GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCSTR>(&Hub), &selfMod);
				GetModuleFileNameA(selfMod, selfBuf, MAX_PATH);
				const std::string binStr(selfBuf);
				const std::string selfDir = binStr.substr(0, binStr.find_last_of("\\/") + 1);
				const bool isDebug = selfDir.find("\\Debug\\") != std::string::npos || selfDir.find("/Debug/") != std::string::npos;
				const std::string cfgSub = isDebug ? "Debug" : "Release";
				const std::vector<std::string> dllCandidates = {
					selfDir + "..\\vprenderer\\VideoProcessorVPRenderer.dll",
					selfDir + "..\\..\\..\\VideoProcessor-VPRenderer\\x64\\" + cfgSub + "\\vprenderer\\VideoProcessorVPRenderer.dll",
					selfDir + "..\\..\\..\\x64\\" + cfgSub + "\\vprenderer\\VideoProcessorVPRenderer.dll",
					selfDir + "..\\..\\..\\..\\x64\\" + cfgSub + "\\vprenderer\\VideoProcessorVPRenderer.dll",
					selfDir + "vprenderer\\VideoProcessorVPRenderer.dll"
				};
				std::string dllPath = dllCandidates.back();
				FILETIME bestTime{};
				bool haveBest = false;
				for (const std::string& cand : dllCandidates)
				{
					WIN32_FILE_ATTRIBUTE_DATA fad{};
					if (GetFileAttributesExA(cand.c_str(), GetFileExInfoStandard, &fad) &&
						(!haveBest || CompareFileTime(&fad.ftLastWriteTime, &bestTime) > 0))
					{
						bestTime = fad.ftLastWriteTime;
						dllPath = cand;
						haveBest = true;
					}
				}

				struct DllGuard
				{
					HMODULE m = nullptr;
					~DllGuard() { if (m) FreeLibrary(m); }
				} dllGuard{ LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH) };
				Assert::IsNotNull(dllGuard.m, L"Failed to load VideoProcessorVPRenderer.dll for CPU pathway gate check");

				const auto createFn = reinterpret_cast<VideoProcessorLibplaceboCreateRendererFn>(
					GetProcAddress(dllGuard.m, VP_LIBPLACEBO_CREATE_EXPORT));
				const auto destroyFn = reinterpret_cast<VideoProcessorLibplaceboDestroyRendererFn>(
					GetProcAddress(dllGuard.m, VP_LIBPLACEBO_DESTROY_EXPORT));
				Assert::IsTrue(createFn != nullptr && destroyFn != nullptr, L"Missing CreateRenderer/DestroyRenderer exports");

				std::string attachErr;
				Assert::IsTrue(Vpv::PluginGuard::Check(dllGuard.m, attachErr) && Vpv::PluginGuard::Attach(dllGuard.m, attachErr),
					std::wstring(attachErr.begin(), attachErr.end()).c_str());

				const std::string billHostCfg =
					"[general]\npersist_profile_selection: false\n"
					"[vprenderer.Default]\nquality: high\nswitch_refresh_rate: never\n";
				const std::string vpvOffSidecar =
					"[vpv]\npipeline_original_pathway: off\nsource_resolution: auto\nentrance_gpu_drain: finish\n";
				const std::string vpvOnSidecar =
					"[vpv]\npipeline_original_pathway: on\nsource_resolution: auto\nentrance_gpu_drain: finish\n";

				SettingsTestSupport::ScopedSplitConfigDir cpuCfg("vp-p07-cpu-host", billHostCfg, vpvOffSidecar);

				struct NoopCb final : IRendererCallback
				{
					void OnRendererState(RendererState, uint32_t) override {}
					void OnRendererDetailString(const CString&, uint32_t) override {}
				} cb;
				struct RendererGuard
				{
					IVideoRenderer* r = nullptr;
					VideoProcessorLibplaceboDestroyRendererFn fn = nullptr;
					~RendererGuard() { if (r && fn) fn(r); }
				} rendGuard{
					createFn(&cb, 1u, nullptr, nullptr, false, 4u,
						VideoConversionOverride::VIDEOCONVERSION_NONE, cpuCfg.hostPath.c_str(), nullptr),
					destroyFn
				};
				Assert::IsNotNull(rendGuard.r, L"CPU VideoProcessorVPRenderer instance must construct");

				VideoStateComPtr videoState = new VideoState();
				videoState->valid = true;
				videoState->displayMode = std::make_shared<DisplayMode>(3840, 2160, false, 60000, 1001);
				videoState->videoFrameEncoding = VideoFrameEncoding::V210;
				videoState->colorspace = ColorSpace::REC_709;
				videoState->eotf = EOTF::SDR;
				Assert::IsTrue(rendGuard.r->OnVideoState(videoState), L"CPU OnVideoState must accept valid 4K SDR V210 state");

				auto applySidecar = [&](const std::string& sidecarText, bool& outRestart) {
					SettingsTestSupport::WriteExplicitSplitConfigFiles(cpuCfg.hostPath, billHostCfg, sidecarText);
					ConfigFile cf;
					Assert::IsTrue(cf.Load(cpuCfg.hostPath, ConfigFile::ReadPolicy::Fresh));
					std::string err;
					UnifiedProfileRuntime::Runtime rt;
					Assert::IsTrue(rt.Initialize(cf, {}, err), std::wstring(err.begin(), err.end()).c_str());
					const auto snap = rt.GetSnapshot();
					Assert::IsTrue(snap != nullptr);
					// Host-side ProfileQueueAdvice::ForSnapshot commits host RunningPathway::Store (distinct DLL
					// from VideoProcessorVPRenderer.dll, which updates its own RunningPathway in AfterBuild).
					(void)Vpv::ProfileQueueAdvice::ForSnapshot(*snap);
					CString active;
					bool live = false;
					Assert::IsTrue(rendGuard.r->ApplyApplicationState(*snap, active, outRestart, live));
				};

				// Active VP-V negative control (pipeline_original_pathway: off):
				bool vpvRestart = false;
				applySidecar(vpvOffSidecar, vpvRestart);
				rendGuard.r->Build();
				Assert::IsFalse(Vpv::RunningPathway::Original(), L"Negative control: VP-V pathway must be active");
				CString srStatusVpv;
				Assert::IsTrue(VpvCalls::GetSourceResolutionStatus(rendGuard.r, srStatusVpv),
					L"Negative control: real host exposes source-resolution status on VP-V pathway");
				Assert::IsTrue(std::string(CStringA(srStatusVpv).GetString()).find("source_resolution") != std::string::npos);

				CString modStatusVpv;
				Assert::IsTrue(VpvCalls::GetModuleStatus(rendGuard.r, "vp", modStatusVpv));
				const auto parsedVpv = VpStatusText::ReadRendererModule(std::string(CStringA(modStatusVpv).GetString()));
				Assert::IsTrue(parsedVpv.btbWtw.known,
					L"Negative control: VP-V pathway module status must publish btb_wtw wire key");

				// Live transition pipeline_original_pathway: off -> on via ApplyApplicationState + Build():
				bool origRestart = false;
				applySidecar(vpvOnSidecar, origRestart);
				Assert::IsTrue(origRestart, L"ApplyApplicationState off -> on must flag rendererRestartRequired == true");
				rendGuard.r->Build();
				Assert::IsTrue(Vpv::RunningPathway::Original(), L"ApplyApplicationState off -> on must latch Original pathway");

				CString srStatusOrig;
				Assert::IsFalse(VpvCalls::GetSourceResolutionStatus(rendGuard.r, srStatusOrig),
					L"Original pathway host must suppress source-resolution / rebase status");
				Assert::IsTrue(srStatusOrig.IsEmpty());

				CString fbStatusOrig;
				Assert::IsTrue(VpvCalls::GetFallbacksStatus(rendGuard.r, fbStatusOrig));
				Assert::AreEqual(std::string("Fallbacks engaged: none"), std::string(CStringA(fbStatusOrig).GetString()),
					L"Original pathway host must keep all VP-V fallbacks disengaged");

				CString modStatusOrig;
				Assert::IsTrue(VpvCalls::GetModuleStatus(rendGuard.r, "vp", modStatusOrig));
				const std::string modOrigStr = CStringA(modStatusOrig).GetString();
				const auto parsedOrig = VpStatusText::ReadRendererModule(modOrigStr);
				Assert::IsTrue(modOrigStr.find("source_resolution") == std::string::npos &&
					!parsedOrig.sourceResolution.known &&
					!parsedOrig.btbWtw.known,
					L"Original pathway host must omit all VP-V entrance/colour status lines");
			}
		}
	};
}
