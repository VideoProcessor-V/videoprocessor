// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// GF-P4 (test spec lead20\testspec-P4.md): behavioural pins of the P4 production fixes and seams.
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/motion/estimation/P2CpuForm.h>   // FIRST VP include on purpose: the header must stand alone
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/MotionValidity.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/core/Indicator.h>
#include <VP-V/modules/input/source_analysis/P1AcquireSource.h>
#include <VP-V/modules/motion/consumers/tests/DejudderDecisionRunnerHost.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/FallbackCatalog.h>

#include "CppUnitTest.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace GfP4MotionTest
{
	namespace
	{
		// The process-wide confirmed-cut seam, set for one scope and restored (the seam is shared by every test).
		struct ConfirmedCutScope
		{
			::MotionValidity::State::ConfirmedCutFn before;
			explicit ConfirmedCutScope(::MotionValidity::State::ConfirmedCutFn fn)
				: before(::MotionValidity::State::ConfirmedCutReader().load())
			{
				::MotionValidity::State::ConfirmedCutReader().store(fn);
			}
			~ConfirmedCutScope() { ::MotionValidity::State::ConfirmedCutReader().store(before); }
			ConfirmedCutScope(const ConfirmedCutScope&) = delete;
			ConfirmedCutScope& operator=(const ConfirmedCutScope&) = delete;
		};

		bool CutAtTen(uint64_t seq) { return seq == 10; }

		struct ComputeOnceScope
		{
			bool before;
			ComputeOnceScope() : before(::ComputeOnce::Enabled())
			{
				::ComputeOnce::SetEnabled(true);
				::ComputeOnce::Global().Reset();
			}
			~ComputeOnceScope()
			{
				::ComputeOnce::Global().Reset();
				::ComputeOnce::SetEnabled(before);
			}
			ComputeOnceScope(const ComputeOnceScope&) = delete;
			ComputeOnceScope& operator=(const ComputeOnceScope&) = delete;
		};

		VpvAnalysisLumaSource MakeP010Frame(int w, int h, uint16_t code10)
		{
			const size_t rowBytes = static_cast<size_t>(w) * 2;
			const size_t lumaBytes = rowBytes * static_cast<size_t>(h);
			const size_t chromaBytes = rowBytes * static_cast<size_t>(h / 2);
			auto buf = std::make_shared<std::vector<uint8_t>>(lumaBytes + chromaBytes, uint8_t(0));
			uint16_t* p16 = reinterpret_cast<uint16_t*>(buf->data());
			for (int i = 0; i < w * h; ++i)
				p16[i] = static_cast<uint16_t>((code10 & 1023u) << 6);
			VpvAnalysisLumaSource src;
			src.data = buf->data();
			src.dataBytes = buf->size();
			src.width = w;
			src.height = h;
			src.rowBytes = rowBytes;
			src.chromaRowBytes = rowBytes;
			src.format = AnalysisLumaFormat::P010;
			src.encoding = VideoFrameEncoding::P010;
			src.backingOwner = buf;
			return src;
		}

		// Configurable IP1Source test double for Producer::LumaAtTarget behavioural testing.
		struct StubP1Source : VpSkeleton::IP1Source
		{
			std::atomic<int> mode{ 0 };   // 0 = LanePublished (shared), 1 = Released, 2 = None (miss -> private decode)
			bool ReadEngine8(uint64_t, const VpvAnalysisLumaSource& source, std::vector<uint8_t>& out, int& hw, int& hh,
				VpSkeleton::P1ReadKind& how) override
			{
				const int m = mode.load(std::memory_order_acquire);
				if (m == 0)
				{
					hw = (source.width + 1) / 2;
					hh = (source.height + 1) / 2;
					out.assign(static_cast<size_t>(hw) * hh, uint8_t(128));
					how = VpSkeleton::P1ReadKind::LanePublished;
					return true;
				}
				if (m == 1)
				{
					how = VpSkeleton::P1ReadKind::Released;
					return false;
				}
				how = VpSkeleton::P1ReadKind::None;
				return false;
			}
		};

		// Every pure virtual answered "absent"; P2RecordEndingAt declines with a fixed reason and counts its calls, and the
		// P2 CPU form's read count is kept (the same fake shape as P2CpuFormHeaderTests).
		struct CountingEngine : VpMotion::IVectorEngine
		{
			mutable int p2Calls = 0;
			mutable int served = 0;
			mutable int declined = 0;
			uint64_t LatestVerifiedFieldSeq() const override { return 0; }
			uint64_t FieldEra() const override { return 1; }
			bool FieldOf(uint64_t, VpMotion::VerifiedField&) const override { return false; }
			float FieldScale() const override { return 1; }
			bool GlobalFromEngine() const override { return false; }
			bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
			bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
			bool FlowIsCpuResident() const override { return false; }
			bool FlowOf(uint64_t, VpMotion::FlowView&) const override { return false; }
			void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
			bool P2RecordEndingAt(uint64_t, VpMotion::P2PairRecord&, std::string& why) const override
			{
				++p2Calls;
				why = "p2 cpu form: fake decline";
				return false;
			}
			void NoteP2CpuFormRead(bool ok) const override { (ok ? served : declined) += 1; }
		};

		// A directory that only knows EngineFor: ReadP2Record is the interface's default.
		struct FakeDirectory : VpMotion::IVectorEngineDirectory
		{
			VpMotion::IVectorEngine* engine = nullptr;
			mutable int asked = 0;
			VpMotion::IVectorEngine* EngineFor(const void*) override
			{
				++asked;
				return engine;
			}
		};
	}

	namespace
	{
		// LS-MO-VEC 1 (MOA-3): confirmed-cut seams for a gap pair 10 -> 12 (the span (from, to] is {11, 12}).
		bool CutAtEleven(uint64_t seq) { return seq == 11; }
		bool CutAtTwelve(uint64_t seq) { return seq == 12; }
		bool CutNowhere(uint64_t) { return false; }

		// A vector engine whose P2 slot holds only the gap pair (10, 12), keyed with the current stream generation (the P2CpuFormTests
		// rig shape: a never-started producer, the pair published straight into the slot). The hole 10 -> 12 is noted on the engine's
		// validity state FIRST, as the render thread does when it presents 12 after 10 (NoteKept: a Gap invalidation), and the pair
		// is published after it, so the pair's own epoch is current (LS-MO-VEC 2 then has nothing to say about it).
		struct GapPairEngine
		{
			VpMotion::VectorEngine engine;
			explicit GapPairEngine(bool noteTheHole)
			{
				if (noteTheHole)
				{
					engine.motionValidity.NoteKept(10);
					engine.motionValidity.NoteKept(12);
				}
				engine.PublishProducer(std::make_shared<MotionAhead::Producer>());
				engine.p2Slot->SetGeneration(engine.motionValidity.StreamGeneration());
				engine.p2Slot->Publish(10, 12, engine.p2Slot->Generation(), std::make_shared<MotionAhead::Flow>());
			}
			// The production on-demand gate exactly as RunDejudderEstimate asks it (VectorEngineEstimate.inl).
			bool OnDemandAllowed() const
			{
				const ::MotionValidity::State& v = engine.motionValidity;
				return ::MotionValidity::EvaluateEstimatePairGate(v, 10, 12, v.EpochOfLastKept(), v.Epoch()).onDemandAllowed;
			}
			bool P2Serves() const
			{
				VpMotion::P2PairRecord rec;
				std::string why;
				return engine.P2RecordEndingAt(12, rec, why);
			}
		};
	}

	TEST_CLASS(GfP4MotionTests)
	{
	public:
		// GF-P4 MUST-11 / Seg-02 NEW-05(a): EvaluateEstimatePairGate (the production RunDejudderEstimate gate)
		// asks PairServes ONCE per estimate and reuses the verdict for onDemandAllowed, counting confirmed-cut
		// refusals once (vs naive double-ask negative control counting twice), and gates gap pairs on Cause::Gap.
		TEST_METHOD(PairServesAcceptsValidPairAndRefusesCutOrEpochMismatch)
		{
			const ConfirmedCutScope scope(&CutAtTen);
			::MotionValidity::State state;
			state.NoteKept(8);
			state.NoteKept(9);
			const uint64_t epoch89 = state.Epoch();
			const auto okGate = ::MotionValidity::EvaluateEstimatePairGate(state, 8, 9, state.EpochOfLastKept(), epoch89);
			Assert::IsTrue(okGate.pairServes && okGate.onDemandAllowed,
				L"valid same-epoch adjacent pair (8->9) must be served and allow on-demand");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(state.ConfirmedCutRefusals()),
				L"valid pair must not increment cut refusals");

			const auto badEpochGate = ::MotionValidity::EvaluateEstimatePairGate(state, 8, 9, epoch89 + 1, epoch89);
			Assert::IsFalse(badEpochGate.pairServes || badEpochGate.onDemandAllowed,
				L"negative control: mismatched epoch must refuse both pairServes and onDemandAllowed");

			state.NoteKept(10);
			const auto cutGate = ::MotionValidity::EvaluateEstimatePairGate(state, 9, 10, state.EpochOfLastKept(), state.Epoch());
			Assert::IsFalse(cutGate.pairServes || cutGate.onDemandAllowed,
				L"pair ending on confirmed cut (10) must refuse both P2 lookup and on-demand fill");
			Assert::AreEqual(1ull, static_cast<unsigned long long>(state.ConfirmedCutRefusals()),
				L"NEW-05(a): EvaluateEstimatePairGate must ask PairServes ONCE across pairServes and onDemandAllowed");

			// Negative control: asking PairServes twice (the pre-GF-P4 bug) double-counts ConfirmedCutRefusals.
			{
				::MotionValidity::State naive;
				naive.NoteKept(9);
				naive.NoteKept(10);
				const bool p2Ok = naive.PairServes(9, 10, naive.EpochOfLastKept(), naive.Epoch());
				const bool onDemandOk = naive.PairServes(9, 10, naive.EpochOfLastKept(), naive.Epoch());
				Assert::IsFalse(p2Ok || onDemandOk);
				Assert::AreEqual(2ull, static_cast<unsigned long long>(naive.ConfirmedCutRefusals()),
					L"negative control: double-asking PairServes inflates ConfirmedCutRefusals to 2");
			}

			// Gap pair (to > from + 1): never serves adjacent P2, allows on-demand ONLY when LastCause == Gap.
			state.Invalidate(::MotionValidity::Cause::Gap);
			const auto gapAllowed = ::MotionValidity::EvaluateEstimatePairGate(state, 10, 12, state.Epoch(), state.Epoch());
			Assert::IsFalse(gapAllowed.pairServes);
			Assert::IsTrue(gapAllowed.onDemandAllowed, L"plain Gap allows gap-pair on-demand fill");
			state.Invalidate(::MotionValidity::Cause::Resync);
			const auto resyncBlocked = ::MotionValidity::EvaluateEstimatePairGate(state, 10, 12, state.Epoch(), state.Epoch());
			Assert::IsFalse(resyncBlocked.pairServes || resyncBlocked.onDemandAllowed,
				L"negative control: non-Gap invalidation (Resync) blocks gap-pair on-demand fill");
		}

		// GF-P4 MUST-11 (behaviour): one PairServes ask over a pair whose end is a confirmed cut is refused and counted ONCE.
		TEST_METHOD(PairServesCountsOneRefusalPerAsk)
		{
			const ConfirmedCutScope scope(&CutAtTen);
			::MotionValidity::State state;
			state.NoteKept(9);
			state.NoteKept(10);
			Assert::AreEqual(0ull, static_cast<unsigned long long>(state.ConfirmedCutRefusals()));
			const bool served = state.PairServes(9, 10, state.EpochOfLastKept(), state.Epoch());
			Assert::IsFalse(served, L"the pair ending on a confirmed cut is not served");
			Assert::AreEqual(1ull, static_cast<unsigned long long>(state.ConfirmedCutRefusals()), L"one ask, one counted refusal");
		}

		// GF-P4 MUST-12 (behaviour): MotionAhead::Producer::LumaAtTarget records ZERO U3 private copies when P1 is
		// served via IP1Source (LanePublished) or skipped cleanly (Released), and records a real U3 private:motion_ahead
		// copy + p1OwnReads increment ONLY on the negative control when P1 misses (None -> private HalfLuma8).
		TEST_METHOD(ProducerLumaAtTargetCountsU3PrivateOnlyOnP1MissNotSharedOrReleased)
		{
			ComputeOnceScope coScope;
			auto p1 = std::make_shared<StubP1Source>();
			std::atomic<int> jobsDone{ 0 };
			auto engine = std::make_shared<MotionAhead::Producer::TestEngine>();
			engine->job = [&jobsDone](uint64_t, uint64_t) {
				jobsDone.fetch_add(1, std::memory_order_release);
				return true;
			};

			MotionAhead::Producer producer;
			producer.SetP1Source(p1);
			Assert::IsTrue(producer.StartForTest(engine), L"StartForTest");

			auto waitJobs = [&](int expected) {
				for (int i = 0; i < 400 && jobsDone.load(std::memory_order_acquire) < expected; ++i)
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				Assert::AreEqual(expected, jobsDone.load(std::memory_order_acquire), L"producer processed submitted frames");
			};
			auto countU3Private = []() -> uint64_t {
				uint64_t total = 0;
				for (const auto& row : ::ComputeOnce::Global().Rows())
					if (row.unit == "U3" && row.variant == "private:motion_ahead")
						total += row.calls;
				return total;
			};

			const VpvAnalysisLumaSource frame = MakeP010Frame(32, 16, 400);
			Assert::IsTrue(frame.IsValid(), L"premise: synthetic P010 AnalysisLumaSource must be valid");

			// 1. Shared P1 hit (LanePublished): p1Reads increments, 0 p1OwnReads, 0 U3 private copies.
			p1->mode.store(0, std::memory_order_release);
			producer.Submit(1, 1, frame);
			producer.Submit(2, 1, frame);
			waitJobs(2);
			{
				const auto rs = producer.GetRequestStats();
				Assert::AreEqual(2ull, rs.p1Reads, L"shared P1 hits counted");
				Assert::AreEqual(0ull, rs.p1OwnReads, L"shared P1 hits must not count own reads");
				Assert::AreEqual(0ull, rs.p1Released, L"no released frames yet");
				Assert::AreEqual(0ull, static_cast<unsigned long long>(countU3Private()),
					L"shared P1 reads must record zero U3 private copies");
			}

			// 2. Released P1 frame (R22): p1Released increments, 0 p1OwnReads, 0 U3 private copies.
			p1->mode.store(1, std::memory_order_release);
			producer.Submit(3, 1, frame);
			waitJobs(3);
			{
				const auto rs = producer.GetRequestStats();
				Assert::AreEqual(1ull, rs.p1Released, L"released P1 frame counted visibly");
				Assert::AreEqual(0ull, rs.p1OwnReads, L"released frame must skip without private decode");
				Assert::AreEqual(0ull, static_cast<unsigned long long>(countU3Private()),
					L"released frame must record zero U3 private copies");
			}

			// 3. Negative control: wired P1 misses (None) -> private HalfLuma8 runs -> p1OwnReads == 1 and U3 private == 1.
			p1->mode.store(2, std::memory_order_release);
			producer.Submit(4, 1, frame);
			waitJobs(4);
			{
				const auto rs = producer.GetRequestStats();
				Assert::AreEqual(1ull, rs.p1OwnReads, L"negative control: P1 miss increments p1OwnReads");
				Assert::AreEqual(1ull, static_cast<unsigned long long>(countU3Private()),
					L"negative control: P1 miss records U3 private:motion_ahead copy");
			}

			producer.Stop();

			// 4. Bug 4A / HIGH-2 fail-closed check on real P1AcquireSource: AcquireCause::WrongThread maps to
			// P1ReadKind::Released (same as FrameReleased) so MotionAhead::Producer NEVER falls through to private U3.
			{
				VpFrameAnalysis::P1AcquireSource wrongThreadSrc([](uint64_t) {
					VpSkeleton::AcquireResult r;
					r.status = VpSkeleton::AcquireStatus::Unavailable;
					r.cause = VpSkeleton::AcquireCause::WrongThread;
					return r;
				});
				std::vector<uint8_t> out;
				int hw = 0, hh = 0;
				VpSkeleton::P1ReadKind how = VpSkeleton::P1ReadKind::None;
				Assert::IsFalse(wrongThreadSrc.ReadEngine8(5, frame, out, hw, hh, how),
					L"WrongThread must return false from P1AcquireSource");
				Assert::IsTrue(how == VpSkeleton::P1ReadKind::Released,
					L"Bug 4A: WrongThread must map to P1ReadKind::Released (fail closed, no private U3 decode)");
			}
		}

		// GF-P4 S4 (behaviour): RunDejudderDecision + production SyncPolicyMotionWarpRelease (the exact function
		// called by DejudderPolicyRunner.inl) preserve product.motion_warp on PairCheck, unconditionally release
		// product.motion_warp / motion.u7_scene / motion.pair_global_unavailable on ReleaseBranch, and stay SettledOff
		// (never reaching PairCheck) on subsequent off frames.
		TEST_METHOD(DejudderPolicyReleaseBranchAndSettledOffKeepMotionWarpReleased)
		{
			using DejudderDecisionLegacy::Facts;
			using DejudderDecisionLegacy::Outcome;

			auto toPolicyOutcome = [](Outcome o) -> VpMotion::DecisionOutcome {
				switch (o)
				{
				case Outcome::SettledOff: return VpMotion::DecisionOutcome::SettledOff;
				case Outcome::ReleaseBranch: return VpMotion::DecisionOutcome::ReleaseBranch;
				case Outcome::NoEstimate: return VpMotion::DecisionOutcome::NoEstimate;
				default: return VpMotion::DecisionOutcome::PairCheck;
				}
			};

			FallbackStatus::Registry reg;
			auto syncReg = [&reg](const FallbackCatalog::Decision& d) { FallbackCatalog::Sync(reg, d); };

			// 1. Active 24->60 de-judder reaches PairCheck; production SyncPolicyMotionWarpRelease leaves row engaged.
			Facts active;
			active.activeSettings.dejudderStrength = 0.5;
			active.sourceHz = 23.976;
			active.measuredDisplayHz = 60.0;
			active.haveNext = true;
			active.nextMatches = true;
			const auto obsActive = DejudderDecisionRunner::RunRow(active);
			Assert::IsTrue(obsActive.outcome == Outcome::PairCheck, L"active de-judder reaches PairCheck");
			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::ProductFallback("product.motion_warp", "matcher fallback")));
			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::Engaged("motion.u7_scene", "scene fallback")));
			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::PairGlobalUnavailable(true, "test")));
			VpMotion::SyncPolicyMotionWarpRelease(toPolicyOutcome(obsActive.outcome), syncReg);
			Assert::IsTrue(reg.Engaged("product.motion_warp"),
				L"negative control: PairCheck must NOT release product.motion_warp");

			// 2. De-judder switched off while matcher still held -> ReleaseBranch -> production SyncPolicyMotionWarpRelease
			// unconditionally clears all estimate-scoped fallback rows.
			Facts turningOff;
			turningOff.activeSettings.dejudderStrength = 0.0;
			turningOff.activeSettings.interpolationFillGaps = false;
			turningOff.dejudder = true;
			turningOff.dejudderReason = DejudderPolicy::Reason::Active;
			const auto obsRelease = DejudderDecisionRunner::RunRow(turningOff);
			Assert::IsTrue(obsRelease.outcome == Outcome::ReleaseBranch,
				L"turning off with held matcher must take ReleaseBranch");
			Assert::IsTrue(obsRelease.released, L"ReleaseBranch invokes ReleaseDejudder");
			VpMotion::SyncPolicyMotionWarpRelease(toPolicyOutcome(obsRelease.outcome), syncReg);
			Assert::IsFalse(reg.Engaged("product.motion_warp"), L"SyncPolicyMotionWarpRelease released product.motion_warp");
			Assert::IsFalse(reg.Engaged("motion.u7_scene"), L"SyncPolicyMotionWarpRelease released motion.u7_scene");
			Assert::IsFalse(reg.Engaged("motion.pair_global_unavailable"),
				L"SyncPolicyMotionWarpRelease released motion.pair_global_unavailable");

			// 3. Subsequent frames with de-judder off stay SettledOff (never PairCheck), keeping rows released.
			Facts settledOff;
			settledOff.activeSettings.dejudderStrength = 0.0;
			settledOff.dejudder = false;
			settledOff.dejudderReason = DejudderPolicy::Reason::Off;
			for (int frame = 0; frame < 5; ++frame)
			{
				const auto obsOff = DejudderDecisionRunner::RunRow(settledOff);
				Assert::IsTrue(obsOff.outcome == Outcome::SettledOff, L"subsequent off frames stay SettledOff");
				VpMotion::SyncPolicyMotionWarpRelease(toPolicyOutcome(obsOff.outcome), syncReg);
				Assert::IsFalse(reg.Engaged("product.motion_warp"), L"product.motion_warp stays released while off");
			}
		}

		// GF-P4 S7 (a): the interface's DEFAULT ReadP2Record (a fake directory that only knows EngineFor) forwards to the engine's
		// P2RecordEndingAt once and counts the one decline; with no engine it answers "engine absent" and counts nothing.
		TEST_METHOD(FakeDirectoryDefaultReadUsesEngineFor)
		{
			int host = 0;
			CountingEngine engine;
			FakeDirectory dir;
			dir.engine = &engine;
			VpMotion::P2PairRecord rec;
			std::string why;
			Assert::IsFalse(dir.ReadP2Record(&host, 11, rec, why), L"the fake engine declines");
			Assert::AreEqual(1, dir.asked, L"the engine is found through EngineFor once");
			Assert::AreEqual(1, engine.p2Calls, L"P2RecordEndingAt is asked once");
			Assert::AreEqual(std::string("p2 cpu form: fake decline"), why, L"the engine's reason is returned");
			Assert::AreEqual(1, engine.declined, L"one decline counted");
			Assert::AreEqual(0, engine.served, L"nothing counted served");

			dir.engine = nullptr;
			std::string absentWhy;
			Assert::IsFalse(dir.ReadP2Record(&host, 11, rec, absentWhy), L"no engine");
			Assert::AreEqual(std::string("p2 cpu form: engine absent"), absentWhy);
			Assert::AreEqual(1, engine.p2Calls, L"no further engine call");
			Assert::AreEqual(1, engine.declined, L"no count when the engine is absent");
		}

		// LS-MO-VEC 1 (MOA-3 + S02 N-15): a gap pair (from + 1 < to) is filled on demand only when no frame in (from, to] is a CONFIRMED
		// cut, and the on-demand gate decides as the P2 reader (VectorEngine::P2RecordEndingAt) decides for the same pair.
		// Fails on the base: EvaluateEstimatePairGate allows every gap pair while LastCause() == Gap, so the cut at 11 (inside the span,
		// not at `to`) and the cut at 12 are both allowed, while P2RecordEndingAt refuses them (the disagreement the plan names).
		// Negative control (same engine shape, same hole): a cut at 10 = `from` is outside (from, to], so both allow and serve.
		TEST_METHOD(GapPairOnDemandIsRefusedAcrossAConfirmedCutInTheSpanAsTheP2ReaderRefusesIt)
		{
			{
				const ConfirmedCutScope scope(&CutAtEleven);
				GapPairEngine rig(true);
				Assert::IsFalse(rig.P2Serves(), L"plausibility: the P2 reader refuses the gap pair across the cut at 11 (base behaviour)");
				Assert::IsFalse(rig.OnDemandAllowed(), L"MOA-3: the on-demand gate refuses the gap pair across the confirmed cut at 11");
			}
			{
				const ConfirmedCutScope scope(&CutAtTwelve);
				GapPairEngine rig(true);
				Assert::IsFalse(rig.P2Serves(), L"plausibility: the P2 reader refuses the gap pair ending on the cut at 12");
				Assert::IsFalse(rig.OnDemandAllowed(), L"MOA-3: the on-demand gate refuses the gap pair ending on the confirmed cut at 12");
			}
			{
				const ConfirmedCutScope scope(&CutAtTen);
				GapPairEngine rig(true);
				Assert::IsTrue(rig.P2Serves(), L"control: a cut at `from` (10) is outside (from, to]; the P2 reader serves the pair");
				Assert::IsTrue(rig.OnDemandAllowed(), L"control: and the on-demand gate allows it (the same decision)");
			}
		}

		// LS-MO-VEC 1 (MOA-3): a fresh validity state has seen no gap, so there is no gap pair to fill on demand.
		// Fails on the base: lastCause is initialised to Cause::Gap (MotionValidity.h), so EvaluateEstimatePairGate allows the gap pair
		// 10 -> 12 on a state no invalidation ever touched. Negative control: the same pair after a real hole (NoteKept 10, 12) is
		// allowed.
		// Not asserted here: P2RecordEndingAt for a gap pair on a fresh state. It does not read the last cause, and
		// P2CpuFormTests::GapPairAcrossAConfirmedCutIsDeclined pins it SERVING a fresh-engine gap pair; a pair the producer already
		// computed and a pair still to be computed on demand are different facts. Integrator ruling (LS-MO-VEC round 2): the fresh
		// case is gate-only; P2RecordEndingAt is NOT required to refuse it. The agreement asserts stay on the cut and real-gap cases.
		TEST_METHOD(GapPairOnDemandIsRefusedOnAFreshState)
		{
			const ConfirmedCutScope scope(&CutNowhere);
			{
				GapPairEngine fresh(false);
				Assert::AreEqual(0ull, static_cast<unsigned long long>(fresh.engine.motionValidity.Total()),
					L"plausibility: no invalidation of any cause happened");
				Assert::IsFalse(fresh.OnDemandAllowed(), L"MOA-3: a fresh state (no gap seen) allows no gap pair on demand");
			}
			{
				::MotionValidity::State state;
				Assert::IsFalse(::MotionValidity::EvaluateEstimatePairGate(state, 10, 12, state.Epoch(), state.Epoch()).onDemandAllowed,
					L"MOA-3: the same on a bare State, with the epochs the estimate would pass");
			}
			GapPairEngine afterHole(true);
			Assert::AreEqual(1ull, static_cast<unsigned long long>(afterHole.engine.motionValidity.Count(::MotionValidity::Cause::Gap)),
				L"plausibility: the hole 10 -> 12 was one Gap invalidation");
			Assert::IsTrue(afterHole.OnDemandAllowed(), L"control: after a real hole the gap pair is allowed on demand");
		}

		// LS-MO-VEC 1 (MOA-3), the negative control of the package: a real gap pair (the hole noted by NoteKept, no cut anywhere, unbound)
		// is still allowed on demand AND served by the P2 reader: the fix must not starve hiccup repair. Passes on the base by design
		// (it is the control); it fails a fix that refuses every gap pair or that keys the gap rule on something the hole does not set.
		TEST_METHOD(ARealGapPairIsAllowedOnDemandAndServedByTheP2Reader)
		{
			const ConfirmedCutScope scope(&CutNowhere);
			GapPairEngine rig(true);
			Assert::IsTrue(rig.engine.motionValidity.LastCause() == ::MotionValidity::Cause::Gap, L"plausibility: the hole was a Gap");
			Assert::IsTrue(rig.P2Serves(), L"the P2 reader serves the gap pair");
			Assert::IsTrue(rig.OnDemandAllowed(), L"the on-demand gate allows it: the same decision");
			const ::MotionValidity::State& v = rig.engine.motionValidity;
			Assert::IsFalse(::MotionValidity::EvaluateEstimatePairGate(v, 10, 12, v.EpochOfLastKept(), v.Epoch()).pairServes,
				L"a gap pair is never an adjacent P2 hit (unchanged)");
		}

		// LS-MO-VEC 1 (MOA-3): bound to an Indicator, a gap pair whose span (from, to] carries a FULL (SpanStatus(from, to, true) ==
		// Invalid: across the loss continuity is left out, FULL is not) is refused on demand although the last cause is Gap.
		// Fails on the base: the gate reads only LastCause() == Gap. Negative control: the FULL after `to` (at 13) leaves the span
		// Valid and the pair is allowed. (Gate only: the P2 reader's gap branch is not part of the contract for this case.)
		TEST_METHOD(GapPairOnDemandIsRefusedAcrossAFullInTheSpanWhenBound)
		{
			const ConfirmedCutScope scope(&CutNowhere);
			for (const uint64_t fullAt : { uint64_t(11), uint64_t(13) })
			{
				::MotionValidity::State state;
				std::shared_ptr<VpIndicator::Indicator> ind = std::make_shared<VpIndicator::Indicator>(VpIndicator::NextEra(), 64);
				state.Bind(ind);
				ind->SealAndObserve(1);
				ind->SealAndObserve(2);
				ind->Advance(VpIndicator::kFull, VpResync::Cause::LiveQueueReset, fullAt);
				state.NoteKept(10);
				state.NoteKept(12);   // the hole: Gap stays an immediate move while bound
				Assert::IsTrue(state.LastCause() == ::MotionValidity::Cause::Gap, L"plausibility: the last cause is the Gap");
				const bool spanInvalid = state.SpanStatus(10, 12, true) == ::MotionValidity::State::SpanState::Invalid;
				Assert::AreEqual(fullAt == 11, spanInvalid, L"plausibility: only the FULL at 11 lies in (10, 12]");
				const bool allowed =
					::MotionValidity::EvaluateEstimatePairGate(state, 10, 12, state.EpochOfLastKept(), state.Epoch()).onDemandAllowed;
				if (fullAt == 11)
					Assert::IsFalse(allowed, L"MOA-3: the gap pair across the FULL at 11 is refused on demand");
				else
					Assert::IsTrue(allowed, L"control: the FULL at 13 is after `to`; the gap pair is allowed");
				state.Unbind();
			}
		}
	};
}
