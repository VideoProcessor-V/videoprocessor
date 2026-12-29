// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CFA-3B red tests (spec cf-a-spec.md section "CFA-3B"; MO-11; LaneAheadSpareWork.h header):
// P3 precompute wired to the post-present slot. On the base (08b3520a4) LaneAheadSpareWork has NO production ILaneAheadEngine and is
// never registered: the renderer's SpareHost has WorkCount() == 0 (SkeletonModule.cpp OnAfterPresent comment "SpareHost::Fire returns
// SpareOutcome::Off whenever WorkCount()==0 (current production state)"; SkeletonModuleTests pins the same 0). The render keeps its
// private snapshot / uploadAfter ahead path (Dejudder::AheadSchedule::TryAhead).
//
// PINNED CONTRACT (spec): VpMotion::LaneAhead::VectorEngineLaneAhead (an ILaneAheadEngine), VectorEngine::LaneAheadRegistered() const,
// VectorEngine::P3AheadCounts() returning { slotMade, renderMade, sourceNotServed }, the Ctrl+I line
// "P3 ahead: N made in the slot, M at render (<top cause>)".
// NOT PINNED (assumed; every such call is in namespace Seam below, so the integrator maps blue's names in ONE place):
//   (integrator ruling 2026-12-05: the names below are the implemented ones; P3AheadCounts() returns LaneAhead::P3AheadTally)
//   - header VP-V/modules/motion/estimation/VectorEngineLaneAhead.h declares VectorEngineLaneAhead and LaneAhead::EstimateFn;
//   - VectorEngine::BindLaneAheadForTesting(SpareHost*, LaneAhead::AcquireFn, EstimateFn): the host's SpareOf(host), the memo's Acquire
//     binding (production: LaneAhead::AcquireThrough(MemoOf(host))) and the matcher call the engine side makes (production: the ONE
//     matcher through the renderer's estimate state). CPU tests have no GPU matcher and no P13 owner, so both are fakes here;
//   - VectorEngine::UpdateLaneAhead(const LaneAhead::Input& facts, uint64_t sourceFrame, bool originalPathway): the render thread's
//     once-per-source-frame decision that registers / unregisters the slot job (spec item 2);
//   - VectorEngine::ConsumeLaneAheadAtRender(from, to, epoch, int* slot): the render's take of a held pair (spec item 3);
//   - VectorEngine::P3AheadStatusLine() const: the Ctrl+I line of spec item 4.
//   - VectorEngine::NoteHostLaneAhead(const std::string& key, bool originalPathway) (R8 2026-12-05, preview 6fe9affb3): the host's
//     once-per-frame note after PlanProducer; it reads the board's `current` and calls UpdateLaneAhead(LaneAheadFactsNow(..)).
//
// What fails each test on the base and its negative control (rule 14):
//   VectorEngineLaneAheadIsTheEngineSideOfTheSlotJob: base has no production ILaneAheadEngine (no type). Control: a class that is not an
//     ILaneAheadEngine fails the static_assert.
//   EngineOnAndMatcherEstimatingRegistersTheP3SlotJob: base registers nothing (WorkCount 0, no LaneAheadRegistered). Control: comment
//     out the JobRegistry::Register call in the engine -> WorkCount 0 and the slot's fake matcher is never called.
//   EngineOffOriginalAndDefaultKeyRegisterNothing: negative control of the above (matcher not estimating, Original pathway, key auto
//     without the S1 acceptance row = today's default OFF) plus unregistration on Original and on engine teardown. Control: drop the
//     Unregister on Original / in the destructor -> WorkCount stays 1 (a dangling ISpareWork* in the renderer's slot).
//   AHeldSlotPairIsConsumedAtRender: base makes every pair at render (no slot job). Control: make ConsumeLaneAheadAtRender always miss
//     (the old render path) -> renderMade + 1 and the fake matcher runs twice for one pair.
//   UnservedSlotPlanesAreCountedAndTheRenderEstimatesVisibly: base counts nothing. Control: drop the sourceNotServed counter or the
//     Ctrl+I line -> the counter / line assertions fail.
//   P3AheadRaisesTheLaneOnlyWhileTheKeyIsOnAndTheMatcherRuns: base raises nothing for P3 (no "P3 ahead" demand entry). Control: key
//     auto (default) / off, matcher stopped and Original raise nothing; drop the ClearExternalDemand on stop / Original / teardown -> the
//     raise stays (the lane would stay up for a consumer that no longer runs).
//   PlanProducerMatcherFactsRegisterTheSlotOnlyWhileTheMatcherRuns (R8-L12): base has no NoteHostLaneAhead and registers nothing.
//     Control: the same board and key with the de-judder absent / not engaging, or Original -> nothing registers; drop the
//     PlanProducer latch (matcherActive from a stale or constant fact) -> the registration does not follow the matcher.
// Bars are derived (no fitted numbers): the render frame N's queue holds N+1 .. N+1+queuedAfterNext; LaneAhead::Decide gives
// depth = min(RingCapacity(kDepthMin), queuedAfterNext) = 1 pair for queuedAfterNext 1, so ONE slot estimate of the pair after the render
// frame's next pair, (N+1, N+2) (ILaneAheadEngine::PairFrom(0)); every count is the number of slots / renders the test drives.
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/core/PostPresentSpare.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/motion/estimation/LaneAheadPolicy.h>
#include <VP-V/modules/motion/estimation/LaneAheadSpareWork.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/VectorEngineLaneAhead.h>

#include "CppUnitTest.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <thread>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace P3SlotWiringTest
{
	namespace
	{
		using VpMotion::VectorEngine;
		using VpMotion::LaneAhead::EntryKey;
		using VpMotion::LaneAhead::Input;
		using VpMotion::LaneAhead::Reason;
		using VpMotion::LaneAhead::SpareKey;
		using VpSkeleton::AcquireCause;
		using VpSkeleton::AcquireForm;
		using VpSkeleton::AcquireResult;
		using VpSkeleton::AcquireStatus;
		using VpSkeleton::ProductId;
		using VpSkeleton::SpareHost;

		using VpMotion::LaneAhead::EstimateFn;   // VectorEngineLaneAhead.h: the slot's matcher call

		// ---- Seam: the ONLY calls into names the spec did not pin (see the file header) -------------------------------------------
		namespace Seam
		{
			inline void Bind(VectorEngine& e, SpareHost* spare, VpMotion::LaneAhead::AcquireFn acquire, EstimateFn estimate)
			{
				e.BindLaneAheadForTesting(spare, std::move(acquire), std::move(estimate));
			}
			inline void Update(VectorEngine& e, const Input& facts, uint64_t sourceFrame, bool originalPathway)
			{
				e.UpdateLaneAhead(facts, sourceFrame, originalPathway);
			}
			inline bool ConsumeAtRender(VectorEngine& e, uint64_t from, uint64_t to, uint64_t epoch)
			{
				int slot = -1;
				return e.ConsumeLaneAheadAtRender(from, to, epoch, &slot);
			}
			inline std::string StatusLine(const VectorEngine& e) { return e.P3AheadStatusLine(); }
			inline void NoteHost(VectorEngine& e, const std::string& key, bool originalPathway) { e.NoteHostLaneAhead(key, originalPathway); }
		}
		// -----------------------------------------------------------------------------------------------------------------------------

		constexpr uint64_t kRenderFrame = 10;   // N: any source sequence > 0
		constexpr uint64_t kWindowEpoch = 5;    // any non-zero invalidation epoch
		constexpr int kQueuedAfterNext = 1;     // frames queued after N+1: exactly one pair ahead, (N+1, N+2)
		constexpr double kSlotBudgetMs = 8.0;   // any positive budget: the slot runs an unmeasured Core job while nothing is used yet
		constexpr double kFakePairMs = 1.0;     // the fake matcher's measured cost (>= 0 = success)

		// The facts of an engine that is ON with its matcher estimating and the spare key on: LaneAhead::Decide says Ahead.
		Input OnFacts()
		{
			Input in;
			in.key = SpareKey::On;
			in.matcherActive = true;
			in.requestedDepth = VpMotion::LaneAhead::kDepthMin;
			in.queuedAfterNext = kQueuedAfterNext;
			return in;
		}

		// The render frame N's queue on the host's board (the engine's queue reader, VectorEngine::SetQueueWindowBoard).
		void PublishQueueAt(VpSkeleton::QueueWindowBoard& board, uint64_t current)
		{
			VpSkeleton::QueueWindow w;
			w.current = current;
			w.ahead = static_cast<uint16_t>(1 + kQueuedAfterNext);   // N+1 and the frames after it
			w.aheadCompute = w.ahead;
			w.epoch = kWindowEpoch;
			board.Publish(w);
		}
		void PublishQueue(VpSkeleton::QueueWindowBoard& board) { PublishQueueAt(board, kRenderFrame); }

		// The P13 Acquire fake: served (a view of the frame) or Unavailable with `cause`.
		struct FakeAcquire
		{
			bool serve = true;
			AcquireCause cause = AcquireCause::FrameReleased;
			std::vector<std::pair<ProductId, uint64_t>> asked;
			VpMotion::LaneAhead::AcquireFn Fn()
			{
				return [this](ProductId id, uint64_t seq, AcquireForm) {
					asked.push_back(std::make_pair(id, seq));
					AcquireResult r;
					if (serve)
					{
						r.status = AcquireStatus::Reused;
						r.source = VpSkeleton::AcquireSource::Memo;
						r.cpuBytes = static_cast<size_t>(seq);
					}
					else
						r.cause = cause;
					return r;
				};
			}
		};

		// The matcher fake: records every pair it is asked to estimate.
		struct FakeMatcher
		{
			std::vector<EntryKey> pairs;
			EstimateFn Fn()
			{
				return [this](const EntryKey& k, int, const AcquireResult&, const AcquireResult&) {
					pairs.push_back(k);
					return kFakePairMs;
				};
			}
		};

		VpSkeleton::SpareReport Present(SpareHost& spare, uint64_t seq)
		{
			spare.NotePresented(seq, false);
			spare.SetBudget(kSlotBudgetMs);
			return spare.Fire(VpSkeleton::SpareTrigger::PostPresentNoExtras);
		}

		unsigned long long U(unsigned long long v) { return v; }

		bool Contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

		std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		// The lane raise (integrator ruling 2026-12-05): IExternalDemand::SetRaisingExternalDemand with reason "P3 ahead" and the P3
		// ahead consumer id while the key resolves on and the matcher runs; ClearExternalDemand withdraws it.
		constexpr uint16_t kP3AheadConsumerId = 0x5033;
		const char* const kP3AheadReason = "P3 ahead";

		// Records the demand entries per owner; an entry is a P3 raise when its reason is "P3 ahead" and it names the P3 consumer.
		class RecordingDemand : public Vpv::Skeleton::IExternalDemand
		{
		public:
			struct Entry
			{
				const void* host = nullptr;
				bool raising = false;
				std::string reason;
				std::vector<uint16_t> consumerIds;
			};
			std::map<const void*, Entry> entries;   // by owner; erased by ClearExternalDemand
			int clears = 0;

			void SetExternalDemand(const void* host, const void* owner, const std::vector<VpSkeleton::ConsumerDecl>& consumers,
				const std::vector<VpSkeleton::ProductId>&) override
			{
				Note(host, owner, consumers, false, std::string());
			}
			void SetRaisingExternalDemand(const void* host, const void* owner, const std::vector<VpSkeleton::ConsumerDecl>& consumers,
				const std::vector<VpSkeleton::ProductId>&, const std::string& reason) override
			{
				Note(host, owner, consumers, true, reason);
			}
			void ClearExternalDemand(const void*, const void* owner) override
			{
				++clears;
				entries.erase(owner);
			}
			// The live P3 raises for `host` (0 or 1 expected).
			int P3Raises(const void* host) const
			{
				int n = 0;
				for (const auto& e : entries)
				{
					const Entry& x = e.second;
					bool names = false;
					for (uint16_t id : x.consumerIds) names = names || id == kP3AheadConsumerId;
					if (x.host == host && x.raising && x.reason == kP3AheadReason && names) ++n;
				}
				return n;
			}

		private:
			void Note(const void* host, const void* owner, const std::vector<VpSkeleton::ConsumerDecl>& consumers, bool raising,
				const std::string& reason)
			{
				if (consumers.empty()) { entries.erase(owner); return; }   // an empty list raises nothing (SkeletonFacts.h)
				Entry e;
				e.host = host;
				e.raising = raising;
				e.reason = reason;
				for (const VpSkeleton::ConsumerDecl& c : consumers) e.consumerIds.push_back(c.id);
				entries[owner] = e;
			}
		};

		class RecordingDemandModule : public Vpv::Hub::ISkeletonModule
		{
		public:
			explicit RecordingDemandModule(RecordingDemand* d) : demand_(d) {}
			const char* Name() const override { return "test.cfa3b.p3_ahead_demand"; }
			void* Query(const char* iid) override
			{
				return iid != nullptr && std::strcmp(iid, Vpv::Skeleton::kExternalDemandQueryId) == 0
					? static_cast<Vpv::Skeleton::IExternalDemand*>(demand_) : nullptr;
			}

		private:
			RecordingDemand* demand_;
		};

		struct DemandHubScope
		{
			explicit DemandHubScope(RecordingDemand* d)
			{
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new RecordingDemandModule(d)));
			}
			~DemandHubScope() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
			DemandHubScope(const DemandHubScope&) = delete;
			DemandHubScope& operator=(const DemandHubScope&) = delete;
		};
	}

	TEST_CLASS(P3SlotWiringTests)
	{
	public:
		// Spec item 1: the vector engine implements the slot job's engine side (the ONE matcher; never a second ahead path).
		TEST_METHOD(VectorEngineLaneAheadIsTheEngineSideOfTheSlotJob)
		{
			static_assert(std::is_base_of<VpMotion::LaneAhead::ILaneAheadEngine, VpMotion::LaneAhead::VectorEngineLaneAhead>::value,
				"CFA-3B: VectorEngineLaneAhead is the production ILaneAheadEngine");
			static_assert(!std::is_abstract<VpMotion::LaneAhead::VectorEngineLaneAhead>::value,
				"CFA-3B: every ILaneAheadEngine member is implemented by the vector engine");
			VpMotion::LaneAhead::VectorEngineLaneAhead adapter;
			VpMotion::LaneAhead::EntryKey outKey{};
			VpSkeleton::AcquireResult emptyPlanes{};

			// Negative control: default-constructed unbound adapter has no frame, inactive facts, no pair, and fails Estimate closed (< 0).
			Assert::AreEqual<uint64_t>(0u, adapter.SourceFrame());
			Assert::IsFalse(adapter.Facts().matcherActive);
			Assert::IsFalse(adapter.EstimateBound());
			Assert::IsFalse(adapter.PairFrom(0u, &outKey));
			Assert::IsTrue(adapter.Estimate(VpMotion::LaneAhead::EntryKey{ 1u, 2u, 1u }, 0, emptyPlanes, emptyPlanes) < 0.0);
			Assert::IsFalse(adapter.MadeHere(1u, 2u));

			// Positive runtime contract through ILaneAheadEngine: SetFacts / SetPairSource / SetEstimate round-trip and record MadeHere on >= 0 ms.
			VpMotion::LaneAhead::ILaneAheadEngine& iface = adapter;
			VpMotion::LaneAhead::Input facts{};
			facts.matcherActive = true;
			adapter.SetFacts(facts, 42u);
			adapter.SetPairSource([](uint64_t from, VpMotion::LaneAhead::EntryKey* out) {
				*out = VpMotion::LaneAhead::EntryKey{ from == 0u ? 43u : from, (from == 0u ? 43u : from) + 1u, 7u };
				return true;
			});
			adapter.SetEstimate([](const VpMotion::LaneAhead::EntryKey&, int, const VpSkeleton::AcquireResult&, const VpSkeleton::AcquireResult&) {
				return 1.25;
			});
			Assert::IsTrue(adapter.EstimateBound());
			Assert::AreEqual<uint64_t>(42u, iface.SourceFrame());
			Assert::IsTrue(iface.Facts().matcherActive);
			Assert::IsTrue(iface.PairFrom(0u, &outKey) && outKey == (VpMotion::LaneAhead::EntryKey{ 43u, 44u, 7u }));
			Assert::AreEqual(1.25, iface.Estimate(outKey, 0, emptyPlanes, emptyPlanes), 1e-9);
			Assert::IsTrue(adapter.MadeHere(43u, 44u));
		}

		// Spec item 2 + red row 1: engine on + matcher estimating (decision Ahead) -> the P3 job is in the host's slot and it runs there.
		TEST_METHOD(EngineOnAndMatcherEstimatingRegistersTheP3SlotJob)
		{
			SpareHost spare;   // outlives the engine: teardown must unregister from it
			VpSkeleton::QueueWindowBoard board;
			PublishQueue(board);
			FakeAcquire acq;
			FakeMatcher matcher;
			VectorEngine engine;
			engine.SetQueueWindowBoard(&board);
			Seam::Bind(engine, &spare, acq.Fn(), matcher.Fn());
			Assert::IsFalse(engine.LaneAheadRegistered(), L"nothing registered before the first decision");
			Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());

			Seam::Update(engine, OnFacts(), kRenderFrame, false);
			Assert::IsTrue(engine.LaneAheadRegistered(), L"decision Ahead registers the slot job (base: never)");
			// Derived: one engine registers ONE adapter (kP3AnalysisField); a second would estimate each pair twice.
			Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount(), L"the P3 Core job is the slot's one work");
			Seam::Update(engine, OnFacts(), kRenderFrame, false);
			Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount(), L"a repeat decision of the same frame does not register twice");

			const VpSkeleton::SpareReport r = Present(spare, kRenderFrame);
			Assert::IsTrue(r.outcome == VpSkeleton::SpareOutcome::Ran, L"the slot runs the registered job");
			Assert::AreEqual<size_t>(1u, matcher.pairs.size(), L"one pair wanted (depth 1): one slot estimate");
			Assert::AreEqual<uint64_t>(kRenderFrame + 1, matcher.pairs[0].from, L"PairFrom(0): the pair after the render frame's next");
			Assert::AreEqual<uint64_t>(kRenderFrame + 2, matcher.pairs[0].to);
			// Rule 1: both frames are Acquired from the P13 source ring (never a lane copy).
			Assert::AreEqual<size_t>(2u, acq.asked.size());
			Assert::IsTrue(acq.asked[0].first == VpSkeleton::kP13SourceRing && acq.asked[1].first == VpSkeleton::kP13SourceRing);
			Assert::AreEqual<uint64_t>(kRenderFrame + 1, acq.asked[0].second);
			Assert::AreEqual<uint64_t>(kRenderFrame + 2, acq.asked[1].second);
		}

		// Negative controls of the registration: no Ahead decision -> nothing in the slot; Original / teardown unregister.
		TEST_METHOD(EngineOffOriginalAndDefaultKeyRegisterNothing)
		{
			SpareHost spare;
			VpSkeleton::QueueWindowBoard board;
			PublishQueue(board);
			FakeAcquire acq;
			FakeMatcher matcher;
			{
				VectorEngine engine;
				engine.SetQueueWindowBoard(&board);
				Seam::Bind(engine, &spare, acq.Fn(), matcher.Fn());

				Input off = OnFacts();
				off.matcherActive = false;   // engine off / matcher not estimating: Decide = EngineOff
				Seam::Update(engine, off, kRenderFrame, false);
				Assert::IsFalse(engine.LaneAheadRegistered(), L"matcher not estimating: not registered");
				Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());
				Assert::IsTrue(Present(spare, kRenderFrame).outcome == VpSkeleton::SpareOutcome::Off, L"an empty slot reports Off");

				Input dflt = OnFacts();
				dflt.key = SpareKey::Auto;   // today's default; auto stays off until the S1 acceptance row (defaults unchanged)
				dflt.autoAccepted = false;
				Seam::Update(engine, dflt, kRenderFrame + 1, false);
				Assert::IsFalse(engine.LaneAheadRegistered(), L"key auto without the acceptance row: not registered");
				Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());

				Seam::Update(engine, OnFacts(), kRenderFrame + 2, true);
				Assert::IsFalse(engine.LaneAheadRegistered(), L"Original pathway: never registered");
				Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());

				Seam::Update(engine, OnFacts(), kRenderFrame + 3, false);
				Assert::IsTrue(engine.LaneAheadRegistered(), L"the same facts outside Original register (the control is live)");
				Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount());
				Seam::Update(engine, OnFacts(), kRenderFrame + 4, true);
				Assert::IsFalse(engine.LaneAheadRegistered(), L"switching to Original unregisters");
				Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());

				Seam::Update(engine, OnFacts(), kRenderFrame + 5, false);
				Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount());
				Seam::Update(engine, off, kRenderFrame + 6, false);
				Assert::IsFalse(engine.LaneAheadRegistered(), L"the matcher stopping unregisters");
				Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());

				Seam::Update(engine, OnFacts(), kRenderFrame + 7, false);
				Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount(), L"registered at teardown");
			}
			Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount(), L"engine teardown unregisters (no dangling ISpareWork in the slot)");
			Assert::IsTrue(matcher.pairs.empty(), L"no slot ever ran the matcher in this test");
		}

		// Spec item 3 + red row 3: a pair made in the slot is taken at render: slotMade + 1, renderMade unchanged, no second estimate.
		TEST_METHOD(AHeldSlotPairIsConsumedAtRender)
		{
			SpareHost spare;
			VpSkeleton::QueueWindowBoard board;
			PublishQueue(board);
			FakeAcquire acq;
			FakeMatcher matcher;
			VectorEngine engine;
			engine.SetQueueWindowBoard(&board);
			Seam::Bind(engine, &spare, acq.Fn(), matcher.Fn());
			Seam::Update(engine, OnFacts(), kRenderFrame, false);
			const auto before = engine.P3AheadCounts();

			Present(spare, kRenderFrame);
			Assert::AreEqual<size_t>(1u, matcher.pairs.size(), L"the slot made the one wanted pair");
			const EntryKey made = matcher.pairs[0];
			const auto afterSlot = engine.P3AheadCounts();
			Assert::AreEqual(U(before.slotMade) + 1u, U(afterSlot.slotMade), L"slotMade + 1");
			Assert::AreEqual(U(before.renderMade), U(afterSlot.renderMade), L"nothing made at render yet");
			Assert::AreEqual(U(before.sourceNotServed), U(afterSlot.sourceNotServed));

			// The render of frame N+1 estimates (N+1, N+2): the held entry is taken, the matcher does not run again.
			Assert::IsTrue(Seam::ConsumeAtRender(engine, made.from, made.to, made.epoch), L"the held pair is consumed at render");
			const auto afterRender = engine.P3AheadCounts();
			Assert::AreEqual(U(afterSlot.slotMade), U(afterRender.slotMade));
			Assert::AreEqual(U(before.renderMade), U(afterRender.renderMade), L"renderMade unchanged: no render-time P3 for this pair");
			Assert::AreEqual<size_t>(1u, matcher.pairs.size(), L"the pair is estimated once");

			const std::string line = Seam::StatusLine(engine);
			const std::string want = "P3 ahead: " + std::to_string(U(afterRender.slotMade)) + " made in the slot, "
				+ std::to_string(U(afterRender.renderMade)) + " at render";
			Assert::IsTrue(Contains(line, want), W("Ctrl+I line from the counters: " + line).c_str());
		}

		// Red row 4: Unavailable source planes in the slot -> counted sourceNotServed, no estimate; the render estimates, visibly.
		TEST_METHOD(UnservedSlotPlanesAreCountedAndTheRenderEstimatesVisibly)
		{
			SpareHost spare;
			VpSkeleton::QueueWindowBoard board;
			PublishQueue(board);
			FakeAcquire acq;
			acq.serve = false;   // P13 serves no view of the pair's frames in the slot
			FakeMatcher matcher;
			VectorEngine engine;
			engine.SetQueueWindowBoard(&board);
			Seam::Bind(engine, &spare, acq.Fn(), matcher.Fn());
			Seam::Update(engine, OnFacts(), kRenderFrame, false);
			const auto before = engine.P3AheadCounts();

			Present(spare, kRenderFrame);
			Assert::IsTrue(matcher.pairs.empty(), L"no planes: the slot does not estimate");
			Assert::IsFalse(acq.asked.empty(), L"the slot asked P13 (the decline is P13's answer, not a skipped Acquire)");
			const auto afterSlot = engine.P3AheadCounts();
			Assert::AreEqual(U(before.sourceNotServed) + 1u, U(afterSlot.sourceNotServed), L"one pair not served: counted once");
			Assert::AreEqual(U(before.slotMade), U(afterSlot.slotMade), L"nothing made in the slot");

			// The render of (N+1, N+2) finds no held entry: it estimates now (today's path), counted.
			Assert::IsFalse(Seam::ConsumeAtRender(engine, kRenderFrame + 1, kRenderFrame + 2, kWindowEpoch), L"no held pair: render estimates");
			const auto afterRender = engine.P3AheadCounts();
			Assert::AreEqual(U(before.renderMade) + 1u, U(afterRender.renderMade), L"renderMade + 1 (the visible fallback)");
			Assert::AreEqual(U(afterSlot.slotMade), U(afterRender.slotMade));

			const std::string line = Seam::StatusLine(engine);
			const std::string want = "P3 ahead: " + std::to_string(U(afterRender.slotMade)) + " made in the slot, "
				+ std::to_string(U(afterRender.renderMade)) + " at render (";
			Assert::IsTrue(Contains(line, want), W("Ctrl+I line from the counters: " + line).c_str());
			const std::string cause = VpMotion::LaneAhead::ReasonName(Reason::SourceNotServed);
			Assert::IsTrue(Contains(line, cause), W("the top cause is named: " + line).c_str());
		}

		// Integrator ruling 2026-12-05: the analysis lane is raised on demand (reason "P3 ahead", consumer 0x5033) ONLY while the key
		// resolves on and the matcher runs, and withdrawn when either stops, in the Original pathway and at engine teardown. Defaults stay:
		// key auto without the S1 acceptance row and key off raise nothing (analysis_lane is never flipped; the raise is the demand entry).
		TEST_METHOD(P3AheadRaisesTheLaneOnlyWhileTheKeyIsOnAndTheMatcherRuns)
		{
			RecordingDemand demand;
			DemandHubScope hub(&demand);   // outlives the engine: teardown's withdrawal reaches it
			int renderer = 0;              // the renderer's host key
			const void* const host = &renderer;
			SpareHost spare;
			VpSkeleton::QueueWindowBoard board;
			PublishQueue(board);
			FakeAcquire acq;
			FakeMatcher matcher;
			{
				VectorEngine engine(host);
				engine.SetQueueWindowBoard(&board);
				Seam::Bind(engine, &spare, acq.Fn(), matcher.Fn());

				Input dflt = OnFacts();
				dflt.key = SpareKey::Auto;
				dflt.autoAccepted = false;
				Seam::Update(engine, dflt, kRenderFrame, false);
				Assert::AreEqual(0, demand.P3Raises(host), L"key auto (default, no acceptance row): no raise");
				Input off = OnFacts();
				off.key = SpareKey::Off;
				Seam::Update(engine, off, kRenderFrame + 1, false);
				Assert::AreEqual(0, demand.P3Raises(host), L"key off: no raise");
				Input idle = OnFacts();
				idle.matcherActive = false;
				Seam::Update(engine, idle, kRenderFrame + 2, false);
				Assert::AreEqual(0, demand.P3Raises(host), L"key on, matcher not running: no raise");

				Seam::Update(engine, OnFacts(), kRenderFrame + 3, false);
				Assert::AreEqual(1, demand.P3Raises(host), L"key on + matcher running: ONE raise named \"P3 ahead\" for consumer 0x5033");
				Seam::Update(engine, OnFacts(), kRenderFrame + 4, false);
				Assert::AreEqual(1, demand.P3Raises(host), L"a repeat decision keeps one raise");

				Seam::Update(engine, idle, kRenderFrame + 5, false);
				Assert::AreEqual(0, demand.P3Raises(host), L"the matcher stopping withdraws the raise");
				Seam::Update(engine, OnFacts(), kRenderFrame + 6, false);
				Assert::AreEqual(1, demand.P3Raises(host), L"raised again (the control is live)");
				Seam::Update(engine, off, kRenderFrame + 7, false);
				Assert::AreEqual(0, demand.P3Raises(host), L"the key turned off withdraws the raise");
				Seam::Update(engine, OnFacts(), kRenderFrame + 8, false);
				Assert::AreEqual(1, demand.P3Raises(host));
				Seam::Update(engine, OnFacts(), kRenderFrame + 9, true);
				Assert::AreEqual(0, demand.P3Raises(host), L"Original pathway: withdrawn, never raised");
				Seam::Update(engine, OnFacts(), kRenderFrame + 10, false);
				Assert::AreEqual(1, demand.P3Raises(host), L"raised at teardown");
			}
			Assert::AreEqual(0, demand.P3Raises(host), L"engine teardown withdraws the raise (no lane kept up for a dead engine)");
		}

		// R8-M5 (integrator 2026-12-05): the slot's "matcher runs" fact is VpMotion::LaneAhead::MatcherRunsForSlot (VectorEngineLaneAhead.h),
		// = present && engaged && !(lowLatency && queueAheadCapacity == 0) && !original; pairsExpected never changes it. The old derivation
		// read vectorDemand.estimate, which is FALSE whenever optical-flow pairs are expected, so with the key on nothing registered.
		// Fails on the old derivation: pairsExpected = true gave "not running". Fed into UpdateLaneAhead, it registers the slot job.
		TEST_METHOD(MatcherRunsForSlotIsTrueWhenPairsAreExpectedAndTheDejudderIsEngaged)
		{
			using VpMotion::LaneAhead::MatcherRunsForSlot;
			constexpr int kGamesCapacity = 1;      // games: low latency with one frame queued ahead
			constexpr int kStandardCapacity = 4;   // any capacity > 0 (the standard queue)
			const bool withPairs = MatcherRunsForSlot(true, true, true, false, kStandardCapacity, false);
			const bool withoutPairs = MatcherRunsForSlot(true, true, false, false, kStandardCapacity, false);
			Assert::IsTrue(withPairs, L"pairs expected + de-judder engaged: the matcher runs (old derivation: false)");
			Assert::AreEqual(withPairs, withoutPairs, L"pairsExpected never changes the answer");
			Assert::IsTrue(MatcherRunsForSlot(true, true, true, true, kGamesCapacity, false), L"games (low latency, capacity 1): runs");
			Assert::IsTrue(MatcherRunsForSlot(true, true, false, true, kGamesCapacity, false), L"games without pairs: the same");

			SpareHost spare;
			VpSkeleton::QueueWindowBoard board;
			PublishQueue(board);
			FakeAcquire acq;
			FakeMatcher matcher;
			VectorEngine engine;
			engine.SetQueueWindowBoard(&board);
			Seam::Bind(engine, &spare, acq.Fn(), matcher.Fn());
			Input facts = OnFacts();
			facts.matcherActive = withPairs;   // the production fact, not an injected true
			Seam::Update(engine, facts, kRenderFrame, false);
			Assert::IsTrue(engine.LaneAheadRegistered(), L"key on + pairs expected + de-judder engaged: registered");
			Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount());
		}

		// Negative controls of R8-M5: the de-judder policy off (not engaged / acquiring), no de-judder matcher, competitive latency
		// (low latency with no queue ahead) and the Original pathway give "not running"; fed into UpdateLaneAhead nothing registers.
		TEST_METHOD(MatcherRunsForSlotIsFalseWhenTheDejudderPolicyIsOffOrCompetitive)
		{
			using VpMotion::LaneAhead::MatcherRunsForSlot;
			constexpr int kCompetitiveCapacity = 0;   // competitive: nothing queued ahead
			constexpr int kStandardCapacity = 4;
			const bool policyOff = MatcherRunsForSlot(true, false, true, false, kStandardCapacity, false);
			const bool competitive = MatcherRunsForSlot(true, true, true, true, kCompetitiveCapacity, false);
			Assert::IsFalse(policyOff, L"de-judder policy off: not running");
			Assert::IsFalse(MatcherRunsForSlot(true, false, false, false, kStandardCapacity, false), L"policy off without pairs: the same");
			Assert::IsFalse(MatcherRunsForSlot(false, true, true, false, kStandardCapacity, false), L"no de-judder matcher: not running");
			Assert::IsFalse(competitive, L"competitive (low latency, capacity 0): not running");
			Assert::IsFalse(MatcherRunsForSlot(true, true, false, true, kCompetitiveCapacity, false), L"competitive without pairs: the same");
			Assert::IsFalse(MatcherRunsForSlot(true, true, true, false, kStandardCapacity, true), L"Original pathway: not running");
			Assert::IsTrue(MatcherRunsForSlot(true, true, true, false, kCompetitiveCapacity, false),
				L"capacity 0 without low latency is not competitive (the control is live)");

			SpareHost spare;
			VpSkeleton::QueueWindowBoard board;
			PublishQueue(board);
			FakeAcquire acq;
			FakeMatcher matcher;
			VectorEngine engine;
			engine.SetQueueWindowBoard(&board);
			Seam::Bind(engine, &spare, acq.Fn(), matcher.Fn());
			Input facts = OnFacts();
			facts.matcherActive = policyOff;
			Seam::Update(engine, facts, kRenderFrame, false);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"policy off: not registered");
			facts.matcherActive = competitive;
			facts.competitive = true;
			Seam::Update(engine, facts, kRenderFrame + 1, false);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"competitive: not registered");
			Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());
		}

		// R8-L12: the production fact path. PlanProducer latches the de-judder's facts (present; estimating || can engage) and
		// NoteHostLaneAhead (the host's note after it, same frame) derives matcherActive through MatcherRunsForSlot and decides. The
		// board, key and binding are IDENTICAL in every case, so only the matcher's facts (or Original) decide the registration.
		TEST_METHOD(PlanProducerMatcherFactsRegisterTheSlotOnlyWhileTheMatcherRuns)
		{
			const std::atomic<bool> lowLatency{ false };   // standard latency: the capacity never makes it competitive
			const std::atomic<size_t> queued{ static_cast<size_t>(1 + kQueuedAfterNext) };
			const auto producerInputs = [&](bool present, bool estimating, bool canEngage) {
				VectorEngine::ProducerInputs in;
				in.lowLatency = &lowLatency;
				in.queuedFutureFrames = &queued;
				in.dejudderPresent = present;
				in.dejudderEstimating = estimating;
				in.dejudderCanEngage = canEngage;
				return in;   // gpu stays null: the producer does not start, the facts are latched before that (R8 contract item 4)
			};
			const std::string keyOn = "on";

			SpareHost spare;
			VpSkeleton::QueueWindowBoard board;
			FakeAcquire acq;
			FakeMatcher matcher;
			VectorEngine engine;
			engine.SetQueueWindowBoard(&board);
			Seam::Bind(engine, &spare, acq.Fn(), matcher.Fn());
			uint64_t frame = kRenderFrame;
			const auto renderFrame = [&](bool present, bool estimating, bool canEngage, bool original) {
				PublishQueueAt(board, frame++);   // the same queue shape every frame
				engine.PlanProducer(producerInputs(present, estimating, canEngage));
				Seam::NoteHost(engine, keyOn, original);
			};

			// Negative controls first (nothing registered yet, so a pass cannot be a leftover registration).
			renderFrame(false, true, true, false);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"no de-judder matcher: nothing registers");
			renderFrame(true, false, false, false);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"de-judder present, neither estimating nor able to engage: nothing registers");
			renderFrame(true, true, false, true);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"Original pathway: nothing registers");
			Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount(), L"the slot is empty while the matcher does not run");

			// The matcher runs: estimating (base: no NoteHostLaneAhead, never registered).
			renderFrame(true, true, false, false);
			Assert::IsTrue(engine.LaneAheadRegistered(), L"PlanProducer's facts (estimating) reach the slot: registered");
			Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount(), L"one P3 job in the slot");

			// The matcher stops (de-judder no longer engaging) -> withdrawn; it can engage again -> registered again.
			renderFrame(true, false, false, false);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"the matcher stopped: withdrawn");
			Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());
			renderFrame(true, false, true, false);
			Assert::IsTrue(engine.LaneAheadRegistered(), L"can engage (acquiring) counts as running: registered");
			Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount());
		}

		// RA1-M5: exhaustive verification of the 5-argument MatcherRunsForSlot overload across all positive/negative
		// combinations, with parity against the 6-argument compatibility overload for both pairsExpected values.
		BEGIN_TEST_METHOD_ATTRIBUTE(FiveArgMatcherRunsForSlotCoversAllCombinationsAndMatchesLegacyOverload)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FiveArgMatcherRunsForSlotCoversAllCombinationsAndMatchesLegacyOverload)
		{
			using VpMotion::LaneAhead::MatcherRunsForSlot;
			const bool bools[] = { false, true };
			const int caps[] = { 0, 1, 4 };
			int positiveCount = 0;
			int negativeCount = 0;

			for (bool present : bools)
				for (bool engaged : bools)
					for (bool lowLatency : bools)
						for (int capacity : caps)
							for (bool original : bools)
							{
								const bool expected = present && engaged && !(lowLatency && capacity == 0) && !original;
								const bool got5 = MatcherRunsForSlot(present, engaged, lowLatency, capacity, original);
								Assert::AreEqual(expected, got5, L"5-arg MatcherRunsForSlot must match contract truth table");
								Assert::AreEqual(got5, MatcherRunsForSlot(present, engaged, false, lowLatency, capacity, original),
									L"6-arg compatibility overload with pairsExpected=false must match 5-arg");
								Assert::AreEqual(got5, MatcherRunsForSlot(present, engaged, true, lowLatency, capacity, original),
									L"6-arg compatibility overload with pairsExpected=true must match 5-arg");
								if (got5)
									++positiveCount;
								else
									++negativeCount;
							}

			// Exact truth-table partition over 2 * 2 * 2 * 3 * 2 = 48 states: 5 positive, 43 negative.
			Assert::AreEqual(5, positiveCount, L"exactly 5 positive combinations in truth table");
			Assert::AreEqual(43, negativeCount, L"exactly 43 negative combinations in truth table");

			// Explicit single-factor negative controls against a known-positive baseline.
			Assert::IsTrue(MatcherRunsForSlot(true, true, false, 4, false), L"positive baseline: standard latency");
			Assert::IsTrue(MatcherRunsForSlot(true, true, true, 1, false), L"positive: low latency with queue ahead capacity > 0");
			Assert::IsTrue(MatcherRunsForSlot(true, true, false, 0, false), L"positive: capacity 0 outside low latency");
			Assert::IsFalse(MatcherRunsForSlot(false, true, false, 4, false), L"negative control: absent matcher");
			Assert::IsFalse(MatcherRunsForSlot(true, false, false, 4, false), L"negative control: not engaged or acquiring");
			Assert::IsFalse(MatcherRunsForSlot(true, true, true, 0, false), L"negative control: competitive low latency (cap 0)");
			Assert::IsFalse(MatcherRunsForSlot(true, true, false, 4, true), L"negative control: Original pathway");
		}

		// #1131 #1 (CFA-3B): exhaustive truth-table and single-factor negative controls for LiveOutputsSafeForAheadSlot.
		// The matcher holds one live output set; running the post-present ahead slot while Stage B refreshes 2..K or
		// queued cadence repeats remain (or in source-warp mode) would clobber the live (A, B) outputs.
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveOutputsSafeForAheadSlotCoversTruthTableAndSingleFactorControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveOutputsSafeForAheadSlotCoversTruthTableAndSingleFactorControls)
		{
			using VpMotion::LaneAhead::LiveOutputsSafeForAheadSlot;
			const bool bools[] = { false, true };
			const size_t drawIndices[] = { 0u, 1u, 2u, 3u, 4u };
			const size_t phaseCounts[] = { 0u, 1u, 2u, 3u };
			int positiveCount = 0;
			int negativeCount = 0;

			for (bool warpRendered : bools)
			{
				for (bool timelineActive : bools)
				{
					for (size_t drawIndex : drawIndices)
					{
						for (size_t phaseCount : phaseCounts)
						{
							for (bool repeatQueued : bools)
							{
								const bool timelineSafe = !timelineActive || (phaseCount > 0u && drawIndex >= phaseCount);
								const bool expected = warpRendered && !repeatQueued && timelineSafe;
								const bool got = LiveOutputsSafeForAheadSlot(
									warpRendered, timelineActive, drawIndex, phaseCount, repeatQueued);
								Assert::AreEqual(expected, got,
									L"#1131 #1: LiveOutputsSafeForAheadSlot must match contract truth table");
								if (got)
									++positiveCount;
								else
									++negativeCount;
							}
						}
					}
				}
			}

			// Exact partition over 2 * 2 * 5 * 4 * 2 = 160 states: 20 non-timeline + 9 timeline-final = 29 positive, 131 negative.
			Assert::AreEqual(29, positiveCount, L"exactly 29 positive combinations in truth table");
			Assert::AreEqual(131, negativeCount, L"exactly 131 negative combinations in truth table");

			// Positive baselines: final Stage B draw (drawIndex == phaseCount > 0) and non-timeline single refresh.
			Assert::IsTrue(LiveOutputsSafeForAheadSlot(true, true, 3u, 3u, false),
				L"positive baseline: final Stage B draw (drawIndex == phaseCount == 3)");
			Assert::IsTrue(LiveOutputsSafeForAheadSlot(true, true, 1u, 1u, false),
				L"positive baseline: single-phase Stage B final draw (1 == 1)");
			Assert::IsTrue(LiveOutputsSafeForAheadSlot(true, false, 0u, 0u, false),
				L"positive baseline: non-timeline single refresh");

			// Single-factor negative controls flipping one condition from each positive baseline.
			Assert::IsFalse(LiveOutputsSafeForAheadSlot(false, true, 3u, 3u, false),
				L"negative control: !warpRendered (source-warp mode) on final Stage B draw");
			Assert::IsFalse(LiveOutputsSafeForAheadSlot(false, false, 0u, 0u, false),
				L"negative control: !warpRendered (source-warp mode) on non-timeline refresh");
			Assert::IsFalse(LiveOutputsSafeForAheadSlot(true, true, 3u, 3u, true),
				L"negative control: repeatNextQueued == true on final Stage B draw");
			Assert::IsFalse(LiveOutputsSafeForAheadSlot(true, false, 0u, 0u, true),
				L"negative control: repeatNextQueued == true on non-timeline refresh");
			Assert::IsFalse(LiveOutputsSafeForAheadSlot(true, true, 0u, 0u, false),
				L"negative control: vpTimelineActive && vpPlannedPhaseCount == 0 (draw 0)");
			Assert::IsFalse(LiveOutputsSafeForAheadSlot(true, true, 1u, 0u, false),
				L"negative control: vpTimelineActive && vpPlannedPhaseCount == 0 (draw 1)");
			Assert::IsFalse(LiveOutputsSafeForAheadSlot(true, true, 0u, 3u, false),
				L"negative control: vpTimelineActive && drawIndex 0 < phaseCount 3");
			Assert::IsFalse(LiveOutputsSafeForAheadSlot(true, true, 1u, 3u, false),
				L"negative control: vpTimelineActive && drawIndex 1 < phaseCount 3");
			Assert::IsFalse(LiveOutputsSafeForAheadSlot(true, true, 2u, 3u, false),
				L"negative control: vpTimelineActive && drawIndex 2 < phaseCount 3");
		}

		// #1131 #1 (CFA-3B): NoteHostLaneAhead(key, false, liveOutputsHeldForRepeats=true) withdraws the SpareHost
		// slot job (SpareHost::Fire returns Off without running the bound matcher) while keeping the "P3 ahead"
		// analysis-lane raise steady across refreshes; NoteHostLaneAhead(key, false, false) on the final draw
		// re-registers and runs the slot job once. Negative control: liveOutputsHeldForRepeats=false runs immediately.
		BEGIN_TEST_METHOD_ATTRIBUTE(NoteHostLaneAheadWithLiveOutputsHeldWithdrawsSlotJobWhileKeepingLaneRaise)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NoteHostLaneAheadWithLiveOutputsHeldWithdrawsSlotJobWhileKeepingLaneRaise)
		{
			class HostLaneDemand : public RecordingDemand
			{
			public:
				HostLaneDemand(const void* host, SpareHost* spare)
					: host_(host)
					, spare_(spare)
					, memo_(std::make_shared<VpSkeleton::SkeletonMemo>())
				{
					VpSkeleton::GraphSettings gs;
					gs.dims = VpSkeleton::Dims{ 1920, 1080 };
					gs.laneLead = 3;
					gs.queueDepth = 6;
					gs.lookAheadWalk = 2;
					graph_ = std::make_shared<const VpSkeleton::Graph>(VpSkeleton::Catalog::FullGraph(gs));
					memo_->SetRenderThread(std::this_thread::get_id());
					VpSkeleton::OwnerFill p13Fill;
					p13Fill.view = true;
					p13Fill.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&,
						VpSkeleton::OwnerFillOutput& out) {
						out.gpu.resource = reinterpret_cast<void*>(static_cast<uintptr_t>(req.seq));
						out.gpu.bytes = 0u;
						return true;
					};
					const auto reg = memo_->RegisterOwnerFill(
						VpSkeleton::kP13SourceRing, AcquireForm::Gpu, "input/capture (queue + early upload)", p13Fill);
					Assert::IsTrue(reg == VpSkeleton::SkeletonMemo::Registration::Registered,
						L"precondition: P13 view owner fill registered");
				}

				VpSkeleton::SpareHost* SpareHostOf(const void* h) override
				{
					return h == host_ ? spare_ : nullptr;
				}
				std::shared_ptr<const VpSkeleton::Graph> LaneGraphOf(const void* h) const override
				{
					return h == host_ ? graph_ : std::shared_ptr<const VpSkeleton::Graph>();
				}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					Vpv::Skeleton::FrameMemo fm;
					if (h == host_)
					{
						fm.memo = memo_;
						fm.host = h;
						fm.seq = seq;
					}
					return fm;
				}

			private:
				const void* host_ = nullptr;
				SpareHost* spare_ = nullptr;
				std::shared_ptr<const VpSkeleton::Graph> graph_;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo_;
			};

			const std::atomic<bool> lowLatency{ false };
			const std::atomic<size_t> queued{ static_cast<size_t>(1 + kQueuedAfterNext) };
			const auto makeProducerInputs = [&]() {
				VectorEngine::ProducerInputs in;
				in.lowLatency = &lowLatency;
				in.queuedFutureFrames = &queued;
				in.dejudderPresent = true;
				in.dejudderEstimating = true;
				in.dejudderCanEngage = false;
				return in;
			};
			const std::string keyOn = "on";

			// 1. Negative control on the exact same host wiring: liveOutputsHeldForRepeats == false registers
			// immediately, holds the "P3 ahead" lane raise, and runs the bound matcher once on PostPresent.
			{
				int renderer = 0;
				const void* const host = &renderer;
				SpareHost spare;
				HostLaneDemand demand(host, &spare);
				DemandHubScope hub(&demand);
				VpSkeleton::QueueWindowBoard board;
				PublishQueueAt(board, kRenderFrame);
				FakeMatcher matcher;

				VectorEngine engine(host);
				engine.SetQueueWindowBoard(&board);
				engine.BindLaneAheadEstimate(matcher.Fn());
				engine.PlanProducer(makeProducerInputs());
				engine.NoteHostLaneAhead(keyOn, false, false);

				Assert::IsTrue(engine.LaneAheadRegistered(),
					L"negative control: liveOutputsHeldForRepeats=false registers immediately");
				Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount(),
					L"negative control: one P3 job in the host SpareHost");
				Assert::AreEqual(1, demand.P3Raises(host),
					L"negative control: P3 ahead lane raise is held");
				const VpSkeleton::SpareReport rep = Present(spare, kRenderFrame);
				Assert::IsTrue(rep.outcome == VpSkeleton::SpareOutcome::Ran,
					L"negative control: SpareHost::Fire runs the P3 slot job immediately");
				Assert::AreEqual<size_t>(1u, matcher.pairs.size(),
					L"negative control: bound matcher runs once for (N+1, N+2)");
				Assert::AreEqual<uint64_t>(kRenderFrame + 1u, matcher.pairs[0].from);
				Assert::AreEqual<uint64_t>(kRenderFrame + 2u, matcher.pairs[0].to);
			}

			// 2. Protected path: holding live outputs across intermediate Stage B draws withdraws the SpareHost job
			// (both from an already-registered state and before running), keeps "P3 ahead" lane raise held, and
			// releasing liveOutputsHeldForRepeats on the final draw re-registers and runs the bound matcher once.
			{
				int renderer = 0;
				const void* const host = &renderer;
				SpareHost spare;
				HostLaneDemand demand(host, &spare);
				DemandHubScope hub(&demand);
				VpSkeleton::QueueWindowBoard board;
				FakeMatcher matcher;
				{
					VectorEngine engine(host);
					engine.SetQueueWindowBoard(&board);
					engine.BindLaneAheadEstimate(matcher.Fn());

					// Frame N-1 completes final draw -> job registered and lane raise held before frame N arrives.
					PublishQueueAt(board, kRenderFrame - 1u);
					engine.PlanProducer(makeProducerInputs());
					engine.NoteHostLaneAhead(keyOn, false, false);
					Assert::IsTrue(engine.LaneAheadRegistered(),
						L"precondition: slot registered from prior frame's final draw");
					Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount());
					Assert::AreEqual(1, demand.P3Raises(host),
						L"precondition: P3 ahead lane raise active");

					// Frame N intermediate Stage B refresh (liveOutputsHeldForRepeats = true): must withdraw the
					// SpareHost job so (A, B) live outputs are not clobbered, while keeping the lane raise steady.
					PublishQueueAt(board, kRenderFrame);
					engine.PlanProducer(makeProducerInputs());
					engine.NoteHostLaneAhead(keyOn, false, true);

					Assert::IsFalse(engine.LaneAheadRegistered(),
						L"#1131 #1: liveOutputsHeldForRepeats=true must withdraw the SpareHost job");
					Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount(),
						L"#1131 #1: SpareHost must hold zero jobs while live outputs are held");
					Assert::AreEqual(1, demand.P3Raises(host),
						L"#1131 #1: P3 ahead analysis-lane raise must stay held across refreshes");
					const VpSkeleton::SpareReport heldReport = Present(spare, kRenderFrame);
					Assert::IsTrue(heldReport.outcome == VpSkeleton::SpareOutcome::Off,
						L"#1131 #1: SpareHost::Fire must return Off while live outputs are held");
					Assert::IsTrue(matcher.pairs.empty(),
						L"#1131 #1: bound matcher must NOT run while live outputs are held");

					// Final Stage B draw of the same source frame N (liveOutputsHeldForRepeats = false):
					// re-registers the slot job, keeps the lane raise held, and runs the bound matcher once.
					engine.NoteHostLaneAhead(keyOn, false, false);
					Assert::IsTrue(engine.LaneAheadRegistered(),
						L"#1131 #1: final draw (liveOutputsHeldForRepeats=false) re-registers the slot job");
					Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount(),
						L"#1131 #1: one P3 job back in SpareHost on final draw");
					Assert::AreEqual(1, demand.P3Raises(host),
						L"#1131 #1: P3 ahead lane raise remains held on final draw");
					const VpSkeleton::SpareReport finalReport = Present(spare, kRenderFrame);
					Assert::IsTrue(finalReport.outcome == VpSkeleton::SpareOutcome::Ran,
						L"#1131 #1: SpareHost::Fire runs on final draw");
					Assert::AreEqual<size_t>(1u, matcher.pairs.size(),
						L"#1131 #1: bound matcher runs exactly once on final draw");
					Assert::AreEqual<uint64_t>(kRenderFrame + 1u, matcher.pairs[0].from);
					Assert::AreEqual<uint64_t>(kRenderFrame + 2u, matcher.pairs[0].to);

					// Original pathway even with liveOutputsHeldForRepeats=true must still withdraw the lane raise.
					engine.NoteHostLaneAhead(keyOn, true, true);
					Assert::IsFalse(engine.LaneAheadRegistered(), L"Original pathway keeps job withdrawn");
					Assert::AreEqual(0, demand.P3Raises(host),
						L"Original pathway must withdraw the P3 ahead raise even when liveOutputsHeldForRepeats=true");
				}
				Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount(), L"teardown leaves SpareHost empty");
				Assert::AreEqual(0, demand.P3Raises(host), L"teardown leaves zero P3 raises");
			}
		}

		// #1141 LOW #8: VectorEngine::HasLaneAheadAtRender must peek without popping the shared ring or bumping
		// RenderSaved / RenderFallback counters; negative controls verify post-consume false and non-MadeHere false.
		BEGIN_TEST_METHOD_ATTRIBUTE(HasLaneAheadAtRenderPeeksWithoutPoppingOrBumpingCounters)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HasLaneAheadAtRenderPeeksWithoutPoppingOrBumpingCounters)
		{
			VpMotion::LaneAhead::AheadRing ring;
			SpareHost spare;
			VpSkeleton::QueueWindowBoard board;
			PublishQueue(board);
			FakeAcquire acq;
			FakeMatcher matcher;
			VectorEngine engine;
			engine.SetQueueWindowBoard(&board);
			engine.BindLaneAheadRing(&ring);
			Seam::Bind(engine, &spare, acq.Fn(), matcher.Fn());
			Seam::Update(engine, OnFacts(), kRenderFrame, false);

			const uint64_t pairA = kRenderFrame + 1u;
			const uint64_t pairB = kRenderFrame + 2u;

			// Pre-slot check: empty ring returns false without changing counters.
			Assert::IsFalse(engine.HasLaneAheadAtRender(pairA, pairB),
				L"precondition: empty ring reports HasLaneAheadAtRender == false");
			Assert::AreEqual(0ull, U(engine.P3AheadCounts().renderMade));
			Assert::AreEqual(0ull, ring.Hits());
			Assert::AreEqual(0ull, ring.Sequential());

			// Populate ring entry (pairA, pairB) in the post-present slot.
			const VpSkeleton::SpareReport rep = Present(spare, kRenderFrame);
			Assert::IsTrue(rep.outcome == VpSkeleton::SpareOutcome::Ran, L"precondition: slot ran");
			Assert::AreEqual<size_t>(1u, matcher.pairs.size(), L"precondition: slot estimated one pair");
			Assert::AreEqual(pairA, matcher.pairs[0].from);
			Assert::AreEqual(pairB, matcher.pairs[0].to);
			const uint64_t madeEpoch = matcher.pairs[0].epoch;
			Assert::IsTrue(madeEpoch > 0u, L"precondition: slot pair carries a non-zero motion validity epoch");
			Assert::AreEqual(1, ring.Held(), L"precondition: one entry held in shared ring");

			const auto countsBeforePeek = engine.P3AheadCounts();
			Assert::AreEqual(1ull, U(countsBeforePeek.slotMade));
			Assert::AreEqual(0ull, U(countsBeforePeek.renderMade));

			// Protected leg: repeated HasLaneAheadAtRender returns true WITHOUT popping or bumping RenderSaved / RenderFallback.
			Assert::IsTrue(engine.HasLaneAheadAtRender(pairA, pairB),
				L"#1141 LOW #8: first HasLaneAheadAtRender must return true for held slot pair");
			Assert::AreEqual(1, ring.Held(), L"first peek must NOT pop the ring entry");
			Assert::IsTrue(ring.Holds(pairA, pairB), L"ring must still hold (pairA, pairB) after first peek");
			Assert::AreEqual(0ull, ring.Hits(), L"first peek must NOT increment ring Hits / RenderSaved");
			Assert::AreEqual(0ull, ring.Sequential(), L"first peek must NOT increment ring Sequential");
			Assert::AreEqual(U(countsBeforePeek.renderMade), U(engine.P3AheadCounts().renderMade),
				L"first peek must NOT increment RenderFallback / renderMade");
			Assert::AreEqual(U(countsBeforePeek.slotMade), U(engine.P3AheadCounts().slotMade));

			Assert::IsTrue(engine.HasLaneAheadAtRender(pairA, pairB),
				L"#1141 LOW #8: second HasLaneAheadAtRender must still return true");
			Assert::AreEqual(1, ring.Held(), L"second peek must NOT pop the ring entry");
			Assert::AreEqual(0ull, ring.Hits(), L"second peek must NOT increment ring Hits / RenderSaved");
			Assert::AreEqual(U(countsBeforePeek.renderMade), U(engine.P3AheadCounts().renderMade),
				L"second peek must NOT increment RenderFallback / renderMade");

			// Peeking a non-matching pair returns false without popping (pairA, pairB) or bumping RenderFallback.
			Assert::IsFalse(engine.HasLaneAheadAtRender(pairA, pairB + 1u),
				L"peek of non-matching pair must return false");
			Assert::AreEqual(1, ring.Held(), L"non-matching peek must leave held entry intact");
			Assert::AreEqual(U(countsBeforePeek.renderMade), U(engine.P3AheadCounts().renderMade),
				L"non-matching peek must NOT bump RenderFallback");

			// Subsequent ConsumeLaneAheadAtRender still succeeds and pops the entry once.
			int slot = -1;
			Assert::IsTrue(engine.ConsumeLaneAheadAtRender(pairA, pairB, madeEpoch, &slot),
				L"ConsumeLaneAheadAtRender must still succeed after non-destructive peeks");
			Assert::IsTrue(slot >= 0, L"ConsumeLaneAheadAtRender must return valid slot index");
			Assert::AreEqual(0, ring.Held(), L"ConsumeLaneAheadAtRender pops the entry");
			Assert::AreEqual(1ull, ring.Hits(), L"ConsumeLaneAheadAtRender records exactly one hit");
			Assert::AreEqual(U(countsBeforePeek.renderMade), U(engine.P3AheadCounts().renderMade),
				L"successful consume leaves renderMade unchanged");

			// Negative control 1: after ConsumeLaneAheadAtRender, HasLaneAheadAtRender returns false,
			// whereas a second destructive ConsumeLaneAheadAtRender DOES bump renderMade (RenderFallback).
			Assert::IsFalse(engine.HasLaneAheadAtRender(pairA, pairB),
				L"negative control: HasLaneAheadAtRender returns false after entry is consumed");
			Assert::AreEqual(U(countsBeforePeek.renderMade), U(engine.P3AheadCounts().renderMade),
				L"post-consume peek leaves renderMade unchanged");
			Assert::IsFalse(engine.ConsumeLaneAheadAtRender(pairA, pairB, madeEpoch, &slot),
				L"negative control: second ConsumeLaneAheadAtRender misses after entry was popped");
			Assert::AreEqual(U(countsBeforePeek.renderMade) + 1u, U(engine.P3AheadCounts().renderMade),
				L"negative control: destructive ConsumeLaneAheadAtRender miss increments renderMade");

			// Negative control 2: an entry pushed into the shared ring by render-side ahead (NOT MadeHere)
			// must return false from HasLaneAheadAtRender and stay untouched in the ring.
			EntryKey renderSideKey;
			renderSideKey.from = kRenderFrame + 20u;
			renderSideKey.to = kRenderFrame + 21u;
			renderSideKey.epoch = madeEpoch;
			Assert::IsTrue(ring.Push(renderSideKey) == VpMotion::LaneAhead::PushResult::Held,
				L"precondition: render-side entry pushed into shared ring");
			Assert::IsTrue(ring.Holds(renderSideKey.from, renderSideKey.to));
			Assert::IsFalse(engine.HasLaneAheadAtRender(renderSideKey.from, renderSideKey.to),
				L"negative control: pair in ring that was NOT MadeHere must return false");
			Assert::AreEqual(1, ring.Held(),
				L"negative control: non-MadeHere entry must remain untouched in ring");
			Assert::IsFalse(engine.ConsumeLaneAheadAtRender(renderSideKey.from, renderSideKey.to, madeEpoch, &slot),
				L"negative control: ConsumeLaneAheadAtRender also leaves non-MadeHere entry untouched");
			Assert::AreEqual(1, ring.Held(),
				L"negative control: ring still holds non-MadeHere entry for render-side ahead");
		}

		// WAIVER-F44-AUTO-OFF (Owner 12-05): LaneAhead::kAutoAccepted == false keeps "auto" off while explicit "on" registers.
		TEST_METHOD(S1AutoKeyRegistersSlotWithoutNvofAndRespectsOffAndOriginal)
		{
			Assert::IsFalse(VpMotion::LaneAhead::kAutoAccepted,
				L"F44: LaneAhead::kAutoAccepted stays false until spare-time board is connected (Batch 4)");
			Assert::IsFalse(VpMotion::LaneAhead::KeyOn(SpareKey::Auto, VpMotion::LaneAhead::kAutoAccepted),
				L"F44: Auto with LaneAhead::kAutoAccepted == false resolves off");
			Assert::IsTrue(VpMotion::LaneAhead::KeyOn(SpareKey::On, VpMotion::LaneAhead::kAutoAccepted),
				L"F44: explicit On still resolves on");

			const std::atomic<bool> lowLatency{ false };
			const std::atomic<size_t> queued{ static_cast<size_t>(1 + kQueuedAfterNext) };
			VectorEngine::ProducerInputs pi;
			pi.lowLatency = &lowLatency;
			pi.queuedFutureFrames = &queued;
			pi.dejudderPresent = true;
			pi.dejudderEstimating = true;
			pi.dejudderCanEngage = true;   // gpu null -> non-NVOF software backup (producer not running)

			SpareHost spare;
			VpSkeleton::QueueWindowBoard board;
			FakeAcquire acq;
			FakeMatcher matcher;
			VectorEngine engine;
			engine.SetQueueWindowBoard(&board);
			Seam::Bind(engine, &spare, acq.Fn(), matcher.Fn());

			uint64_t frame = kRenderFrame;
			auto step = [&](const std::string& key, bool original) {
				PublishQueueAt(board, frame++);
				engine.PlanProducer(pi);
				Seam::NoteHost(engine, key, original);
			};

			// Negative control 1: explicit "off" never registers.
			step("off", false);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"negative control: key=off must not register");
			Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());

			// Negative control 1b (F44): "auto" does not register while LaneAhead::kAutoAccepted == false.
			step("auto", false);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"F44: key=auto must not register while LaneAhead::kAutoAccepted == false");
			Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());

			// S1 protected leg: explicit "on" registers even with no NVOF producer running (software backup pathway).
			step("on", false);
			Assert::IsTrue(engine.LaneAheadRegistered(), L"S1: key=on must register P3 slot on VP-V");
			Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount());

			// Negative control 2: Original pathway immediately withdraws the slot even with key="on".
			step("on", true);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"negative control: Original pathway must withdraw slot");
			Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());

			// Returning to VP-V with "on" re-registers; switching to "off" withdraws again.
			step("on", false);
			Assert::IsTrue(engine.LaneAheadRegistered(), L"returning to VP-V re-registers key=on");
			step("off", false);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"switching to key=off withdraws slot");
			Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());

			// TD Pre-Compute Contract: matched-rate TD (dejudderEstimating=false, dejudderCanEngage=false)
			// with forward horizon E > 0 (tdNeedsForwardVectors=true) registers the P3 post-present slot,
			// while backward-only E = 0 (tdNeedsForwardVectors=false) withdraws it cleanly.
			pi.dejudderEstimating = false;
			pi.dejudderCanEngage = false;
			pi.tdNeedsForwardVectors = false;
			step("on", false);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"negative control: dejudder off + TD backward-only E=0 does not register");
			pi.tdNeedsForwardVectors = true;
			step("on", false);
			Assert::IsTrue(engine.LaneAheadRegistered(), L"TD Pre-Compute Contract: TD E>0 registers P3 slot even when dejudder is off");
			Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount());
			pi.tdNeedsForwardVectors = false;
			step("on", false);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"switching TD back to E=0 / off withdraws P3 slot");
			Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());
		}
	};

	TEST_CLASS(LaneAheadHostGateAndRangeWiringTests)
	{
		static Dejudder::LaneAheadHostGateInput BaseGateInput()
		{
			Dejudder::LaneAheadHostGateInput in;
			in.keyText = "on";
			in.originalPathway = false;
			in.motionEstimateHeld = false;
			in.dejudderExtrasAllowed = true;
			in.dejudderWarpRendered = true;
			in.dejudderGeometryValid = true;
			in.dejudderActiveWithMatcher = true;
			return in;
		}

	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(EvaluateLaneAheadHostGateCoversInvalidTokenMatchedRateTdStage6dAndHold)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EvaluateLaneAheadHostGateCoversInvalidTokenMatchedRateTdStage6dAndHold)
		{
			// Baseline active configuration (AUDIT-3-8-A §5 granted): keyText="on" -> effectiveKey="on", callbackMayEstimate=true;
			// "auto" does not register.
			Dejudder::LaneAheadHostGateInput base = BaseGateInput();
			Dejudder::LaneAheadHostGateVerdict g = Dejudder::EvaluateLaneAheadHostGate(base);
			Assert::AreEqual(std::string("on"), g.effectiveKey);
			Assert::IsTrue(g.wanted);
			Assert::IsFalse(g.liveOutputsHeld);
			Assert::IsTrue(g.callbackMayEstimate);
			{
				Dejudder::LaneAheadHostGateInput autoIn = base;
				autoIn.keyText = "auto";
				const Dejudder::LaneAheadHostGateVerdict ag = Dejudder::EvaluateLaneAheadHostGate(autoIn);
				Assert::IsFalse(ag.wanted, L"auto must not register P3 ahead");
			}

			// P2-2: invalid / unrecognized motionEstimateAheadSpare token must map to "off" (never silently "auto" -> on!).
			for (const char* bad : { "bogus", "1", "true", "ON", "Auto", "enabled" })
			{
				Dejudder::LaneAheadHostGateInput invalid = base;
				invalid.keyText = bad;
				const Dejudder::LaneAheadHostGateVerdict dg = Dejudder::EvaluateLaneAheadHostGate(invalid);
				Assert::AreEqual(std::string("off"), dg.effectiveKey);
				Assert::IsFalse(dg.wanted);
			}
			// Valid "on" and "off" tokens map verbatim.
			{
				Dejudder::LaneAheadHostGateInput onIn = base;
				onIn.keyText = "on";
				Assert::AreEqual(std::string("on"), Dejudder::EvaluateLaneAheadHostGate(onIn).effectiveKey);
				onIn.keyText = "off";
				Assert::AreEqual(std::string("off"), Dejudder::EvaluateLaneAheadHostGate(onIn).effectiveKey);
			}

			// P1-9: standalone matched-rate TD (!dejudderExtrasAllowed) with dejudderWarpRendered = false MUST NOT be blocked.
			{
				Dejudder::LaneAheadHostGateInput tdOnly = base;
				tdOnly.dejudderExtrasAllowed = false;
				tdOnly.dejudderWarpRendered = false;
				tdOnly.dejudderGeometryValid = false;
				const Dejudder::LaneAheadHostGateVerdict dg = Dejudder::EvaluateLaneAheadHostGate(tdOnly);
				Assert::AreEqual(std::string("on"), dg.effectiveKey);
				Assert::IsTrue(dg.wanted, L"P1-9: standalone TD must not be blocked by dejudderWarpRendered=false");
				Assert::IsFalse(dg.liveOutputsHeld);
				Assert::IsTrue(dg.callbackMayEstimate);
			}

			// P0-2: when dejudderExtrasAllowed && dejudderWarpRendered, Stage 6d disarming rendered-warp cache
			// (dejudderGeometryValid = false -> source-warp fallback requiring chroma planes) MUST block P3 luma-only ahead!
			{
				Dejudder::LaneAheadHostGateInput stage6dFallback = base;
				stage6dFallback.dejudderExtrasAllowed = true;
				stage6dFallback.dejudderWarpRendered = true;
				stage6dFallback.dejudderGeometryValid = false;
				const Dejudder::LaneAheadHostGateVerdict dg = Dejudder::EvaluateLaneAheadHostGate(stage6dFallback);
				Assert::IsTrue(dg.liveOutputsHeld, L"P0-2: Stage 6d source-warp fallback must withdraw P3 luma-only ahead");
				Assert::IsFalse(dg.callbackMayEstimate, L"P0-2: Stage 6d source-warp fallback must block P3 ahead callback");

				// Same when dejudderExtrasAllowed && !dejudderWarpRendered (explicit source-plane warp mode).
				Dejudder::LaneAheadHostGateInput sourceWarp = base;
				sourceWarp.dejudderExtrasAllowed = true;
				sourceWarp.dejudderWarpRendered = false;
				sourceWarp.dejudderGeometryValid = true;
				const Dejudder::LaneAheadHostGateVerdict sw = Dejudder::EvaluateLaneAheadHostGate(sourceWarp);
				Assert::AreEqual(std::string("off"), sw.effectiveKey);
				Assert::IsFalse(sw.wanted);
				Assert::IsFalse(sw.callbackMayEstimate);
			}

			// P1-2: motionEstimateHeld (debug freeze / held vector field) must suppress both registration and callback.
			{
				Dejudder::LaneAheadHostGateInput held = base;
				held.motionEstimateHeld = true;
				const Dejudder::LaneAheadHostGateVerdict dg = Dejudder::EvaluateLaneAheadHostGate(held);
				Assert::IsFalse(dg.wanted, L"P1-2: held motion estimate must withdraw P3 slot registration");
				Assert::IsTrue(dg.liveOutputsHeld, L"P1-2: held motion estimate must hold live outputs");
				Assert::IsFalse(dg.callbackMayEstimate, L"P1-2: held motion estimate must block post-present spare callback");
			}

			// End-to-end SpareHost + VectorEngine::NoteHostLaneAhead wiring through EvaluateLaneAheadHostGate:
			SpareHost spare;
			VpSkeleton::QueueWindowBoard board;
			FakeAcquire acq;
			FakeMatcher matcher;
			VectorEngine engine;
			engine.SetQueueWindowBoard(&board);

			bool liveCallbackAllowed = true;
			Seam::Bind(engine, &spare, acq.Fn(), [&](const EntryKey& k, int s, const AcquireResult& ra, const AcquireResult& rb) -> double {
				if (!liveCallbackAllowed)
					return -1.0;
				return matcher.Fn()(k, s, ra, rb);
			});

			const std::atomic<bool> lowLatency{ false };
			const std::atomic<size_t> queued{ static_cast<size_t>(1 + kQueuedAfterNext) };
			VectorEngine::ProducerInputs pi;
			pi.lowLatency = &lowLatency;
			pi.queuedFutureFrames = &queued;
			pi.dejudderPresent = true;
			pi.tdNeedsForwardVectors = true;
			pi.dejudderEstimating = false;
			pi.dejudderCanEngage = false;

			uint64_t seq = 50;
			auto driveHost = [&](const Dejudder::LaneAheadHostGateInput& gin) {
				const Dejudder::LaneAheadHostGateVerdict gate = Dejudder::EvaluateLaneAheadHostGate(gin);
				liveCallbackAllowed = gate.callbackMayEstimate;
				PublishQueueAt(board, seq);
				engine.PlanProducer(pi);
				engine.NoteHostLaneAhead(gate.effectiveKey, gin.originalPathway, gate.liveOutputsHeld);
			};

			// Invalid token -> unregistered.
			Dejudder::LaneAheadHostGateInput invalidToken = base;
			invalidToken.keyText = "invalid_token";
			invalidToken.dejudderExtrasAllowed = false;
			invalidToken.dejudderWarpRendered = false;
			driveHost(invalidToken);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"invalid spare token must not register P3 slot");

			// 5 Dec decision (AUDIT-3-8-A s5): "auto" does not register P3 ahead; explicit "on" registers and fires
			// for standalone matched-rate TD even when dejudderWarpRendered=false.
			Dejudder::LaneAheadHostGateInput tdAuto = invalidToken;
			tdAuto.keyText = "auto";
			driveHost(tdAuto);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"5 Dec decision: auto must not register P3 ahead");

			Dejudder::LaneAheadHostGateInput tdActive = invalidToken;
			tdActive.keyText = "on";
			driveHost(tdActive);
			Assert::IsTrue(engine.LaneAheadRegistered(), L"standalone TD with dejudderWarpRendered=false must register");
			Assert::IsTrue(Present(spare, seq).outcome == VpSkeleton::SpareOutcome::Ran);
			Assert::AreEqual<size_t>(1u, matcher.pairs.size());

			// Stage 6d !dejudderGeometryValid when dejudderExtrasAllowed -> immediately withdraws registration!
			++seq;
			Assert::IsTrue(Seam::ConsumeAtRender(engine, matcher.pairs[0].from, matcher.pairs[0].to, matcher.pairs[0].epoch),
				L"render frame 51 consumes the pair (51, 52) estimated ahead at frame 50");
			pi.dejudderEstimating = true;
			pi.dejudderCanEngage = true;
			Dejudder::LaneAheadHostGateInput fallback6d = base;
			fallback6d.dejudderGeometryValid = false;
			driveHost(fallback6d);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"Stage 6d fallback must unregister P3 slot");
			Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());

			// Mid-frame motionEstimateHeld flipped true AFTER registration -> callback refuses (-1.0) without mutating matcher.
			++seq;
			driveHost(base);
			Assert::IsTrue(engine.LaneAheadRegistered());
			Dejudder::LaneAheadHostGateInput midFrameHeld = base;
			midFrameHeld.motionEstimateHeld = true;
			liveCallbackAllowed = Dejudder::EvaluateLaneAheadHostGate(midFrameHeld).callbackMayEstimate;
			Present(spare, seq);
			Assert::AreEqual<size_t>(1u, matcher.pairs.size(),
				L"P1-2: mid-frame motionEstimateHeld=true before post-present fire must block matcher execution");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SourcePlanesFactsPropagatePerFrameFullRangeIntoLaneAheadCallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SourcePlanesFactsPropagatePerFrameFullRangeIntoLaneAheadCallback)
		{
			// Seam 1,2 P1 regression: DV / mixed-levels SourceRing P13 unpacks stamp SourcePlaneSet::fullRange = false
			// (studio-limited unpacked Y), even if dejudderLayout.fullRange was true from an RGB/tunnel Entrance frame.
			// Verify SourcePlanes::FactsOf(from/to)->fullRange carries each frame's own fullRange through LaneAhead::AcquireThrough.
			int hostTag = 0;
			const void* host = &hostTag;
			pl_tex_t fakeLumaA{}, fakeLumaB{};
			fakeLumaA.params.w = 64;
			fakeLumaA.params.h = 36;
			fakeLumaB.params.w = 64;
			fakeLumaB.params.h = 36;

			VpSkeleton::SkeletonMemo memo;
			memo.SetHost(host);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(false);
			memo.SetGpuBudget(false, 0);
			memo.SetGpuDevice(nullptr);
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			// Render frame N=100; post-present slot estimates (101, 102).
			// Offer 101 as studio-limited (fullRange = false, e.g. DV SourceRing unpack) and 102 as full-range (fullRange = true)
			// while stale dejudderLayoutFallback is true.
			Vpv::Capture::SourcePlaneSet set101;
			set101.seq = 101;
			set101.planes = 1;
			set101.tex[0] = &fakeLumaA;
			set101.components[0] = 1;
			set101.fullRange = false;

			Vpv::Capture::SourcePlaneSet set102;
			set102.seq = 102;
			set102.planes = 1;
			set102.tex[0] = &fakeLumaB;
			set102.components[0] = 1;
			set102.fullRange = true;

			Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(host, set101));
			Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(host, set102));

			const bool staleDejudderLayoutFullRange = true;
			bool observedFromFullRange = true;
			bool observedToFullRange = false;
			bool callbackRan = false;

			SpareHost spare;
			VpSkeleton::QueueWindowBoard board;
			PublishQueueAt(board, 100);
			VectorEngine engine;
			engine.SetQueueWindowBoard(&board);
			Seam::Bind(engine, &spare, VpMotion::LaneAhead::AcquireThrough(&memo),
				[&](const EntryKey&, int, const AcquireResult& from, const AcquireResult& to) -> double {
					const Vpv::Capture::SourcePlaneSet* fromFacts = Vpv::Capture::SourcePlanes::FactsOf(from);
					const Vpv::Capture::SourcePlaneSet* toFacts = Vpv::Capture::SourcePlanes::FactsOf(to);
					Assert::IsNotNull(fromFacts);
					Assert::IsNotNull(toFacts);
					observedFromFullRange = fromFacts ? fromFacts->fullRange : staleDejudderLayoutFullRange;
					observedToFullRange = toFacts ? toFacts->fullRange : staleDejudderLayoutFullRange;
					callbackRan = true;
					return kFakePairMs;
				});

			Seam::Update(engine, OnFacts(), 100, false);
			Assert::IsTrue(Present(spare, 100).outcome == VpSkeleton::SpareOutcome::Ran);
			Assert::IsTrue(callbackRan);
			Assert::IsFalse(observedFromFullRange,
				L"Seam 1,2: studio-limited P13 frame 101 must keep fullRange=false instead of inheriting stale dejudderLayout.fullRange=true");
			Assert::IsTrue(observedToFullRange,
				L"Seam 1,2: full-range P13 frame 102 must report fullRange=true");

			Vpv::Capture::SourcePlanes::Forget(host);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(StageAInterpolatingBlocksLaneAheadRegistrationAndCallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StageAInterpolatingBlocksLaneAheadRegistrationAndCallback)
		{
			// PROD-03 / TEST-12: Stage A interpolating mode (dejudderExtrasAllowed && interpolating) renders directly
			// from source planes without populating the rendered-warp cache, so P3 luma-only ahead MUST be blocked
			// both at registration (wanted == false, effectiveKey == "off") and at callback (callbackMayEstimate == false).
			Dejudder::LaneAheadHostGateInput stageA = BaseGateInput();
			stageA.dejudderExtrasAllowed = true;
			stageA.dejudderWarpRendered = true;
			stageA.interpolating = true;
			stageA.dejudderGeometryValid = true;
			const Dejudder::LaneAheadHostGateVerdict vStageA = Dejudder::EvaluateLaneAheadHostGate(stageA);
			Assert::IsFalse(vStageA.stageAllowsRegistration, L"Stage A interpolating must forbid P3 slot registration");
			Assert::IsFalse(vStageA.wanted, L"Stage A interpolating must report wanted == false");
			Assert::AreEqual(std::string("off"), vStageA.effectiveKey, L"Stage A interpolating must clamp effectiveKey to off");
			Assert::IsFalse(vStageA.callbackMayEstimate, L"Stage A interpolating must forbid post-present callback estimation");

			// Negative control 1: non-interpolating Stage B rendered warp (interpolating == false) allows registration & callback.
			Dejudder::LaneAheadHostGateInput stageB = stageA;
			stageB.interpolating = false;
			const Dejudder::LaneAheadHostGateVerdict vStageB = Dejudder::EvaluateLaneAheadHostGate(stageB);
			Assert::IsTrue(vStageB.stageAllowsRegistration, L"Negative control: Stage B rendered warp allows registration");
			Assert::IsTrue(vStageB.wanted);
			Assert::AreEqual(std::string("on"), vStageB.effectiveKey);
			Assert::IsTrue(vStageB.callbackMayEstimate);

			// Negative control 2: standalone matched-rate TD (dejudderExtrasAllowed == false) ignores stale interpolating flag.
			Dejudder::LaneAheadHostGateInput tdOnly = stageA;
			tdOnly.dejudderExtrasAllowed = false;
			const Dejudder::LaneAheadHostGateVerdict vTd = Dejudder::EvaluateLaneAheadHostGate(tdOnly);
			Assert::IsTrue(vTd.wanted, L"Negative control: standalone matched-rate TD stays active");
			Assert::IsTrue(vTd.callbackMayEstimate);

			// End-to-end SpareHost withdrawal when transitioning from Stage B (interpolating=false) into Stage A (interpolating=true).
			SpareHost spare;
			VpSkeleton::QueueWindowBoard board;
			FakeAcquire acq;
			FakeMatcher matcher;
			VectorEngine engine;
			engine.SetQueueWindowBoard(&board);
			bool callbackAllowed = true;
			Seam::Bind(engine, &spare, acq.Fn(), [&](const EntryKey& k, int s, const AcquireResult& ra, const AcquireResult& rb) -> double {
				if (!callbackAllowed)
					return -1.0;
				return matcher.Fn()(k, s, ra, rb);
			});

			const std::atomic<bool> lowLatency{ false };
			const std::atomic<size_t> queued{ static_cast<size_t>(1 + kQueuedAfterNext) };
			VectorEngine::ProducerInputs pi;
			pi.lowLatency = &lowLatency;
			pi.queuedFutureFrames = &queued;
			pi.dejudderPresent = true;
			pi.dejudderEstimating = true;
			pi.dejudderCanEngage = true;

			PublishQueueAt(board, 80);
			engine.PlanProducer(pi);
			callbackAllowed = vStageB.callbackMayEstimate;
			engine.NoteHostLaneAhead(vStageB.effectiveKey, stageB.originalPathway, vStageB.liveOutputsHeld);
			Assert::IsTrue(engine.LaneAheadRegistered(), L"Precondition: Stage B registers P3 slot");
			Assert::AreEqual<size_t>(1u, spare.Slot().WorkCount());

			PublishQueueAt(board, 81);
			engine.PlanProducer(pi);
			callbackAllowed = vStageA.callbackMayEstimate;
			engine.NoteHostLaneAhead(vStageA.effectiveKey, stageA.originalPathway, vStageA.liveOutputsHeld);
			Assert::IsFalse(engine.LaneAheadRegistered(), L"Stage A interpolating transition immediately unregisters P3 slot");
			Assert::AreEqual<size_t>(0u, spare.Slot().WorkCount());
		}

		// GAP-03 (Batch 3): (A) Cross-epoch MadeHere(const EntryKey&) prevents P3 from claiming or stealing a render-side
		// ahead entry reusing the same (from, to) sequences in a newer epoch; (B) DiscardLaneAheadAtRender(PictureChanged)
		// clears the held ring entry, increments ring.Discarded(PictureChanged) and renderMade, leaves the ring unwedged,
		// and ResetFieldRecords() clears made-here tracking.
		TEST_METHOD(CrossEpochMadeHereGuardAndDiscardLaneAheadAtRenderKeepSharedRingConsistent)
		{
			VpMotion::LaneAhead::AheadRing ring;
			SpareHost spare;
			VpSkeleton::QueueWindowBoard board;
			FakeAcquire acq;
			FakeMatcher matcher;
			VectorEngine engine;
			struct RingUnbindGuard
			{
				VectorEngine& e;
				~RingUnbindGuard() { e.BindLaneAheadRing(nullptr); }
			} unbindGuard{ engine };

			engine.SetQueueWindowBoard(&board);
			engine.BindLaneAheadRing(&ring);
			Seam::Bind(engine, &spare, acq.Fn(), matcher.Fn());

			// Sub-test A: P3 makes (N+1, N+2) at epoch kWindowEpoch; after seek/resync to kWindowEpoch + 1 (ring.Reset()
			// without engine.ResetFieldRecords() so m_made still holds {from, to, kWindowEpoch}), a render-side ahead entry
			// pushed at kWindowEpoch + 1 for the same (from, to) must NOT be claimed or consumed by P3.
			PublishQueueAt(board, kRenderFrame);
			Seam::Update(engine, OnFacts(), kRenderFrame, false);
			Present(spare, kRenderFrame);
			Assert::AreEqual<size_t>(1u, matcher.pairs.size(), L"P3 slot estimates (N+1, N+2) in initial epoch");
			const EntryKey made1 = matcher.pairs[0];
			Assert::AreEqual(engine.motionValidity.Epoch(), made1.epoch);
			Assert::IsTrue(made1.epoch > 0u);
			Assert::AreEqual(1, ring.Held(), L"shared ring holds the P3-made pair");
			Assert::IsTrue(engine.HasLaneAheadAtRender(made1.from, made1.to), L"HasLaneAheadAtRender matches current-epoch P3 entry");

			ring.Reset();   // seek/resync clears ring entries while m_made still holds {made1.from, made1.to, made1.epoch}
			Assert::AreEqual(0, ring.Held());
			const EntryKey renderEntry{ made1.from, made1.to, made1.epoch + 1u };
			Assert::IsTrue(ring.Push(renderEntry, 0) == VpMotion::LaneAhead::PushResult::Held,
				L"render-side ahead pushes new-epoch entry with reused (from, to)");
			Assert::AreEqual(1, ring.Held());
			Assert::IsFalse(engine.HasLaneAheadAtRender(made1.from, made1.to),
				L"GAP-03: cross-epoch MadeHere(EntryKey) must reject new-epoch render-side entry");
			Assert::IsFalse(Seam::ConsumeAtRender(engine, made1.from, made1.to, made1.epoch + 1u),
				L"GAP-03: ConsumeLaneAheadAtRender must leave render-side ahead entry untouched");
			Assert::AreEqual(1, ring.Held(), L"render-side entry remains intact in ring (not stolen or dropped by P3)");

			// Clean up Sub-test A's render-side entry before Sub-test B.
			int renderSlot = -1;
			Assert::IsTrue(ring.Consume(made1.from, made1.to, made1.epoch + 1u, &renderSlot));
			Assert::AreEqual(0, ring.Held());
			engine.ResetFieldRecords();

			// Sub-test B: DiscardLaneAheadAtRender(PictureChanged) discards held P3 entry, counts PictureChanged + renderMade,
			// and leaves the ring unwedged for the next frame.
			PublishQueueAt(board, kRenderFrame + 10);
			Seam::Update(engine, OnFacts(), kRenderFrame + 10, false);
			Present(spare, kRenderFrame + 10);
			Assert::AreEqual<size_t>(2u, matcher.pairs.size());
			const EntryKey made2 = matcher.pairs[1];
			Assert::AreEqual(1, ring.Held());
			Assert::IsTrue(engine.HasLaneAheadAtRender(made2.from, made2.to));

			const auto beforeDiscard = engine.P3AheadCounts();
			const unsigned long long picDiscardsBefore = ring.Discarded(VpMotion::LaneAhead::DiscardCause::PictureChanged);
			engine.DiscardLaneAheadAtRender(VpMotion::LaneAhead::DiscardCause::PictureChanged);
			Assert::AreEqual(0, ring.Held(), L"DiscardLaneAheadAtRender must empty the held ring slot");
			Assert::AreEqual(picDiscardsBefore + 1ull, ring.Discarded(VpMotion::LaneAhead::DiscardCause::PictureChanged),
				L"AheadRing must count DiscardCause::PictureChanged");
			Assert::IsTrue(engine.P3AheadCounts().renderMade >= beforeDiscard.renderMade + 1ull,
				L"DiscardLaneAheadAtRender must increment visible renderMade fallback counter");
			Assert::IsFalse(engine.HasLaneAheadAtRender(made2.from, made2.to));

			// Unwedged negative control: subsequent slot run + ConsumeAtRender succeeds cleanly, and ResetFieldRecords clears m_made.
			PublishQueueAt(board, kRenderFrame + 11);
			Seam::Update(engine, OnFacts(), kRenderFrame + 11, false);
			Present(spare, kRenderFrame + 11);
			Assert::AreEqual<size_t>(3u, matcher.pairs.size());
			const EntryKey made3 = matcher.pairs[2];
			Assert::IsTrue(Seam::ConsumeAtRender(engine, made3.from, made3.to, made3.epoch),
				L"ring stays unwedged: subsequent P3 pair consumes cleanly");

			PublishQueueAt(board, kRenderFrame + 12);
			Seam::Update(engine, OnFacts(), kRenderFrame + 12, false);
			Present(spare, kRenderFrame + 12);
			const EntryKey made4 = matcher.pairs.back();
			Assert::IsTrue(engine.HasLaneAheadAtRender(made4.from, made4.to));
			engine.ResetFieldRecords();
			Assert::IsFalse(engine.HasLaneAheadAtRender(made4.from, made4.to),
				L"ResetFieldRecords clears made-here tracking");
		}
	};
}
