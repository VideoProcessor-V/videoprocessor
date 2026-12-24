// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// 70b G0 (render-thread GPU-work hook): the analysis lane's GPU live deferral (LivePending, RunDeferredLive),
// ReadOf / SourceOf, the fixed-step lane jobs (StepsFor) and the P12 begin gate, on the real SlotTable, Indicator,
// LaneRunner and the real CPU producers P1 + P4, with a recording fake dispatcher. CPU only, every test bounded.

#include <VP-V/core/AnalysisLaneInternal.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuJobs.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuLightKernel.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace AnalysisLaneGpuHookTestsNs
{
	using namespace VpSkeleton;
	using VpIndicator::Indicator;

	constexpr uint32_t kW = 64;
	constexpr uint32_t kH = 48;

	// Records every GPU call in order; fails the products named in failLive.
	class RecordingDispatcher : public IGpuDispatcher {
	public:
		struct Call {
			ProductId id;
			uint64_t seq;
			uint32_t missing;
			bool live;
			uint32_t chunk;
		};
		bool Dispatch(const LaneJobContext& job, uint32_t chunk, uint32_t) override
		{
			calls.push_back(Call{ job.node->id, job.seq, 0u, false, chunk });
			return true;
		}
		bool DispatchLive(const Node& n, uint64_t seq, int, const Header&, uint32_t missing) override
		{
			calls.push_back(Call{ n.id, seq, missing, true, 0u });
			for (ProductId f : failLive)
				if (f == n.id)
					return false;
			return true;
		}
		size_t LiveCalls() const
		{
			size_t n = 0;
			for (const Call& c : calls)
				n += c.live ? 1u : 0u;
			return n;
		}
		std::vector<Call> calls;
		std::vector<ProductId> failLive;
	};

	struct Rig {
		Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts());
		std::vector<ConsumerDecl> consumers;
		GraphSettings gs;
		CardProfile card;
		TierInput tier;
		std::atomic<uint64_t> clock{ 0 };
		Indicator ind;
		AnalysisLane lane;
		VpLaneProducts::HalfLumaProducer p1;
		VpLaneProducts::SourceStatsProducer p4;
		RecordingDispatcher disp;
		std::vector<uint16_t> store;

		Rig()
			: ind(7, 256)
			, lane(&ind, [this]() { return clock.fetch_add(3) + 3; })
			, p1([this]() { return clock.fetch_add(3) + 3; })
			, p4(Dims{ kW, kH }, [this]() { return clock.fetch_add(3) + 3; })
		{
			ConsumerDecl c;
			c.id = 1;
			AddConsume(c, kP10GrainSplit);
			AddConsume(c, kP11RegionBlockStats);
			AddConsume(c, kP12LightLevel);
			consumers.push_back(c);
			gs.dims.width = kW;
			gs.dims.height = kH;
			gs.renderAhead = 0;
			gs.laneLead = 1;
			gs.queueDepth = 4;
			card.vramBudgetBytes = 1ull << 30;
			card.systemRamFreeBytes = 1ull << 30;
			card.uploadGBps = 10.0;
			card.computeScale = 1.0;
			tier.framePeriodMs = 40.0;
			store.resize(8 * kW * kH);
			uint32_t x = 777u;
			for (size_t i = 0; i < store.size(); ++i) {
				x = x * 1664525u + 1013904223u;
				store[i] = uint16_t((x >> 12) & 0xFFFFu);
			}
			lane.RegisterProducer(&p1);
			lane.RegisterProducer(&p4);
			lane.RegisterCpuLiveCompute(kP1HalfLuma,
				[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
					return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
				});
			lane.RegisterCpuLiveCompute(kP4SourceStats,
				[](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
					return in[0] != nullptr && VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n);
				});
			lane.SetGpuDispatcher(&disp);
		}

		SourceFrameView View(uint64_t seq) const
		{
			SourceFrameView v;
			v.seq = seq;
			v.luma = store.data() + size_t(seq % 8) * kW * kH;
			v.width = kW;
			v.height = kH;
			v.strideSamples = kW;
			return v;
		}

		void Configure()
		{
			LaneSettings s;
			s.mode = LaneSettings::Mode::On;
			lane.Configure(s, reg, consumers, gs, card, tier, 0, false);
			Assert::IsTrue(lane.Active(), L"the lane has a graph");
		}

		void Pump()
		{
			for (int i = 0; i < 20000; ++i)
				if (!lane.StepWorker(Backend::Ofa, 1000) && !lane.StepWorker(Backend::Cpu, 1000))
					return;
			Assert::Fail(L"pump did not settle");
		}

		std::vector<ProductFrameResult> Begin(uint64_t s)
		{
			lane.OnSourceFrame(View(s));
			lane.OnSourceFrame(View(s + 1));
			Pump();
			return lane.OnRenderStart(s, 4000);
		}

		static const ProductFrameResult& Res(const std::vector<ProductFrameResult>& r, ProductId id)
		{
			for (const ProductFrameResult& x : r)
				if (x.id == id)
					return x;
			Assert::Fail(L"product not in the results");
			return r[0];
		}
	};

	TEST_CLASS(AnalysisLaneHookContractTests)
	{
	public:
		// The tap form: P10 / P11 read the analysis luma, not the source ring (P13); everything else is kept.
		TEST_METHOD(TapFormDropsOnlyTheSourceRingInput)
		{
			const Registry full = SkeletonProducts();
			const Registry tap = VpLaneProducts::TapFormProducts(full);
			const char* why = nullptr;
			Assert::IsTrue(tap.Validate(&why), L"the tap registry is valid");
			for (ProductId id : { kP10GrainSplit, kP11RegionBlockStats }) {
				const ProductDecl& a = full.Get(id);
				const ProductDecl& b = tap.Get(id);
				Assert::IsTrue(b.inputCount + 1 == a.inputCount, L"one input fewer");
				for (uint8_t k = 0; k < b.inputCount; ++k)
					Assert::IsTrue(b.inputs[k].product != kP13SourceRing, L"no source ring input");
			}
			Assert::IsTrue(tap.Get(kP12LightLevel).inputCount == full.Get(kP12LightLevel).inputCount, L"P12 unchanged");
			Assert::IsTrue(tap.Get(kP10cGrainSplitChroma).inputCount == full.Get(kP10cGrainSplitChroma).inputCount,
				L"P10c keeps its source ring input (it waits for M2 P10)");
		}

		// Default (not deferred): the dispatcher records at the seal, as before G0.
		TEST_METHOD(NotDeferredByDefault)
		{
			Rig r;
			r.Configure();
			Assert::IsFalse(r.lane.GpuLiveDeferred(), L"default off");
			r.Begin(0);
			Assert::IsTrue(r.disp.LiveCalls() == 3, L"P10, P11, P12 recorded at the seal");
			Assert::IsTrue(r.lane.LivePendingList().empty(), L"nothing pending");
		}

		// Deferred: nothing recorded at the seal; Entrance records P10 -> P11 -> P12, and reads move Pending -> Live.
		TEST_METHOD(DeferredLiveRunsAtEntranceInTopologicalOrder)
		{
			Rig r;
			r.lane.SetGpuLiveDeferred(true);
			r.Configure();
			const std::vector<ProductFrameResult> res = r.Begin(0);
			Assert::IsTrue(r.disp.calls.empty(), L"no GPU call before the render lock");
			Assert::IsTrue(r.lane.LivePendingList().size() == 3, L"three pending live fills");
			Assert::IsTrue(Rig::Res(res, kP10GrainSplit).liveFilled, L"P10 live buffer reserved");
			Assert::IsTrue(r.lane.ReadOf(kP10GrainSplit, 0).state == AnalysisLane::ProductRead::Pending, L"P10 pending");
			Assert::IsTrue(r.lane.ReadOf(kP4SourceStats, 0).cpu != nullptr, L"P4 bytes readable (CPU product)");
			SourceFrameView v;
			Assert::IsTrue(r.lane.SourceOf(0, &v) && v.width == kW, L"the source view of the frame");

			const AnalysisLane::DeferredReport rep = r.lane.RunDeferredLive(0);
			Assert::IsTrue(rep.run == 3 && rep.failed == 0 && rep.stale == 0, L"three run");
			Assert::IsTrue(r.disp.calls.size() == 3 && r.disp.calls[0].id == kP10GrainSplit &&
				r.disp.calls[1].id == kP11RegionBlockStats && r.disp.calls[2].id == kP12LightLevel, L"topological order");
			Assert::IsTrue(r.disp.calls[1].missing == 0, L"P11 had P10");
			Assert::IsTrue(r.lane.ReadOf(kP10GrainSplit, 0).state == AnalysisLane::ProductRead::Live, L"P10 live");
			Assert::IsTrue(r.lane.LivePendingList().empty(), L"nothing left");
			Assert::IsTrue(r.lane.RunDeferredLive(0).run == 0, L"idempotent");
		}

		// A failed P10 dispatch: P11 runs in its declared missing-input form (bit of P10 set); P10's read says Failed.
		TEST_METHOD(FailedDeferredDispatchCascadesVisibly)
		{
			Rig r;
			r.lane.SetGpuLiveDeferred(true);
			r.disp.failLive.push_back(kP10GrainSplit);
			r.Configure();
			r.Begin(0);
			const AnalysisLane::DeferredReport rep = r.lane.RunDeferredLive(0);
			Assert::IsTrue(rep.failed == 1 && rep.run == 2, L"P10 failed, P11 and P12 ran");
			Assert::IsTrue(r.lane.ReadOf(kP10GrainSplit, 0).state == AnalysisLane::ProductRead::Failed, L"P10 read Failed");
			Assert::IsTrue(r.lane.ReadOf(kP10GrainSplit, 0).info.kind == ReadInfo::None, L"no content to read");
			const Node* p11 = r.lane.State()->table->NodeOf(kP11RegionBlockStats);
			uint32_t bit = 0;
			for (size_t k = 0; k < p11->inputCount; ++k)
				if (p11->inputs[k].product == kP10GrainSplit)
					bit = 1u << k;
			Assert::IsTrue(bit != 0 && (r.disp.calls[1].missing & bit) != 0, L"P11 told P10 is missing");
			Assert::IsTrue(r.lane.DeferredTotals().failed == 1, L"counted");
		}

		// Entrance never reached: the next seal marks the entries stale (counted) and their reads Failed.
		TEST_METHOD(StalePendingIsCountedAtTheNextSeal)
		{
			Rig r;
			r.lane.SetGpuLiveDeferred(true);
			r.Configure();
			r.Begin(0);
			r.lane.OnFrameRetired(0, 0);
			r.Begin(1);
			Assert::IsTrue(r.lane.DeferredTotals().stale == 3, L"three stale");
			Assert::IsTrue(r.lane.ReadOf(kP10GrainSplit, 0).state == AnalysisLane::ProductRead::Failed, L"frame 0 failed");
			Assert::IsTrue(r.lane.ReadOf(kP10GrainSplit, 1).state == AnalysisLane::ProductRead::Pending, L"frame 1 pending");
			Assert::IsTrue(r.lane.RunDeferredLive(0).stale == 3, L"a wrong frame's Entrance runs nothing");
			Assert::IsTrue(r.disp.calls.empty(), L"nothing dispatched");
		}

		// StepsFor: P10 = tap bands + extend + 7 splitter passes (unit 5: HALF, DOWN, STATS per chunk, REDUCE, LEVEL, NMIN, APPLY; WAIVER-P10V5-01: was 6); P11 / P12 one pass; others not fixed-step.
		TEST_METHOD(StepsForCountsPasses)
		{
			using VpLaneProducts::StepsFor;
			using VpLaneProducts::TapBands;
			Assert::IsTrue(TapBands(Dims{ 1920, 1080 }) == 1 && StepsFor(kP10GrainSplit, Dims{ 1920, 1080 }) == 9, L"1080p (WAIVER-P10V5-01: was 8)");
			Assert::IsTrue(TapBands(Dims{ 3840, 2160 }) == 4 && StepsFor(kP10GrainSplit, Dims{ 3840, 2160 }) == 12, L"4K (WAIVER-P10V5-01: was 11)");
			Assert::IsTrue(StepsFor(kP11RegionBlockStats, Dims{ 3840, 2160 }) == 1, L"P11");
			Assert::IsTrue(StepsFor(kP12LightLevel, Dims{ 3840, 2160 }) == 1, L"P12");
			Assert::IsTrue(StepsFor(kP3AnalysisField, Dims{ 3840, 2160 }) == 0 && StepsFor(kP10GrainSplit, Dims{ 0, 0 }) == 0,
				L"not fixed-step / no size");
			uint32_t covered = 0;
			const Dims d{ 3840, 2160 };
			for (uint32_t b = 0; b < TapBands(d); ++b)
				covered += (std::min)(VpLaneProducts::TapRowsPerBand(d), d.height - b * VpLaneProducts::TapRowsPerBand(d));
			Assert::IsTrue(covered == d.height, L"bands cover every row once");
		}

		// A fixed-step job runs exactly its steps, one chunk each, whatever the cap; a closed gate refuses Begin.
		TEST_METHOD(FixedStepJobAndBeginGate)
		{
			RecordingDispatcher d;
			VpLaneProducts::GpuComputeLaneJob job(VpLaneProducts::GpuComputeLaneJob::FixedStepsTag(), kP10GrainSplit, &d,
				[]() { return 50.0; }, 7u);
			Node n;
			n.id = kP10GrainSplit;
			LaneJobContext ctx;
			ctx.node = &n;
			ctx.seq = 5;
			Assert::IsTrue(job.Begin(ctx) && job.Plan().chunkCount == 7, L"7 chunks (no budget split)");
			int chunks = 0;
			ChunkResult cr = ChunkResult::More;
			while (cr == ChunkResult::More && chunks < 100) {
				cr = job.RunChunk(ctx, 1);
				++chunks;
			}
			Assert::IsTrue(cr == ChunkResult::Done && chunks == 7 && d.calls.size() == 7 && d.calls[6].chunk == 6, L"in order");
			bool open = false;
			job.SetBeginGate([&open](const LaneJobContext&) { return open; });
			Assert::IsFalse(job.Begin(ctx), L"gate closed: Begin false");
			open = true;
			Assert::IsTrue(job.Begin(ctx) && job.NextChunk() == 0, L"gate open: job restarts");
		}

		// The P12 begin gate (70b section 3): lane P12(N) only after P12(N-1) is readable, through ReadOf on the render thread.
		TEST_METHOD(P12GateWaitsForThePreviousFrame)
		{
			Rig r;
			r.Configure();
			auto gate = [&r](uint64_t seq) {
				if (seq == 0)
					return true;   // no previous frame: the product resets (ll_reset)
				const AnalysisLane::ProductRead p = r.lane.ReadOf(kP12LightLevel, seq - 1);
				return p.state == AnalysisLane::ProductRead::Ring || p.state == AnalysisLane::ProductRead::Live;
			};
			Assert::IsFalse(gate(3), L"P12(2) never made: wait");
			r.Begin(0);
			Assert::IsTrue(gate(1), L"P12(0) live: P12(1) may run");
			r.lane.SetGpuLiveDeferred(true);
			r.lane.OnFrameRetired(0, 0);
			r.Begin(1);
			Assert::IsFalse(gate(2), L"P12(1) still pending: wait");
			r.lane.RunDeferredLive(1);
			Assert::IsTrue(gate(2), L"P12(1) recorded: go");
		}

		// W23-4p (G6): once Entrance drives RunDeferredLive (g6LiveDriven == true), Pending maps to
		// LightPrevState::Pending without counting as downgraded, so LightLevelBeginGate holds P12(N) for P12(N-1).
		// In-test negative control: on the EXACT SAME Pending read, legacy g6LiveDriven == false downgrades Pending
		// to None, increments pendingReadAsNone, and lets LightLevelBeginGate proceed prematurely.
		TEST_METHOD(LightPrevStateMapsPendingWhenG6LiveDriven)
		{
			using VpLaneProducts::LightPrevState;
			using VpLaneProducts::LightPrevStateOf;
			using VpLaneProducts::LightLevelBeginGate;
			using PR = AnalysisLane::ProductRead;

			// Negative control: legacy mode (g6LiveDriven = false) downgrades Pending -> None and counts it.
			{
				std::atomic<uint64_t> downgraded{ 0 };
				const LightPrevState legacy = LightPrevStateOf(PR::Pending, downgraded, false);
				Assert::IsTrue(legacy == LightPrevState::None, L"Negative control: non-G6 mode must downgrade Pending -> None");
				Assert::AreEqual(uint64_t(1), downgraded.load(), L"Negative control: downgrade must be counted");
				std::string why;
				Assert::IsTrue(LightLevelBeginGate(2, [&](uint64_t) { return LightPrevStateOf(PR::Pending, false); }, &why),
					L"Negative control: without G6 live-driven flag, begin gate does not wait for Pending P12(N-1)");
			}

			// G6 live-driven mode (g6LiveDriven = true): preserves Pending, counts 0 downgrades, gate holds P12(N).
			{
				std::atomic<uint64_t> downgraded{ 0 };
				const LightPrevState g6 = LightPrevStateOf(PR::Pending, downgraded, true);
				Assert::IsTrue(g6 == LightPrevState::Pending, L"G6 mode must preserve Pending");
				Assert::AreEqual(uint64_t(0), downgraded.load(), L"G6 mode must not count Pending as downgraded");
				std::string why;
				Assert::IsFalse(LightLevelBeginGate(2, [&](uint64_t) { return LightPrevStateOf(PR::Pending, true); }, &why),
					L"G6 mode begin gate must wait while P12(N-1) is Pending");
				Assert::AreEqual(std::string("waits for P12(N-1)"), why);
			}

			// All non-Pending states map identically in both modes.
			for (const bool driven : { false, true })
			{
				Assert::IsTrue(LightPrevStateOf(PR::Ring, driven) == LightPrevState::Ring);
				Assert::IsTrue(LightPrevStateOf(PR::Live, driven) == LightPrevState::Live);
				Assert::IsTrue(LightPrevStateOf(PR::Failed, driven) == LightPrevState::Failed);
				Assert::IsTrue(LightPrevStateOf(PR::None, driven) == LightPrevState::None);
			}
		}

		// Team 1: IsPublishedAwaitingSeal exposes unsealed Published GPU lane slots without changing
		// ReadOf (ahead=true remains CPU-only). Separate sub-assertions verify Failed and None return false.
		BEGIN_TEST_METHOD_ATTRIBUTE(IsPublishedAwaitingSealTracksPublishedOnlyUntilSealed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(IsPublishedAwaitingSealTracksPublishedOnlyUntilSealed)
		{
			Rig r;
			VpLaneProducts::GpuComputeLaneJob job10(VpLaneProducts::GpuComputeLaneJob::FixedStepsTag(), kP10GrainSplit, &r.disp,
				[]() { return 0.1; }, 1u);
			VpLaneProducts::GpuComputeLaneJob job11(VpLaneProducts::GpuComputeLaneJob::FixedStepsTag(), kP11RegionBlockStats, &r.disp,
				[]() { return 0.1; }, 1u);
			VpLaneProducts::GpuComputeLaneJob job12(VpLaneProducts::GpuComputeLaneJob::FixedStepsTag(), kP12LightLevel, &r.disp,
				[]() { return 0.1; }, 1u);
			r.lane.RegisterProducer(&job10);
			r.lane.RegisterProducer(&job11);
			r.lane.RegisterProducer(&job12);
			r.lane.SetGpuLiveDeferred(true);
			r.Configure();
			struct OffGuard { AnalysisLane* l; const Registry* reg; const std::vector<ConsumerDecl>* c; const GraphSettings* gs; const CardProfile* card; const TierInput* tier;
				~OffGuard() { l->Configure(LaneSettings{}, *reg, *c, *gs, *card, *tier, 0, false); }
			} offGuard{ &r.lane, &r.reg, &r.consumers, &r.gs, &r.card, &r.tier };

			// 1. Seal frame 0 and run its deferred live fill so P12(0) is readable.
			r.Begin(0);
			r.lane.RunDeferredLive(0);
			Assert::IsFalse(r.lane.IsPublishedAwaitingSeal(kP12LightLevel, 1),
				L"negative control: frame 1 is not Published before OnPostSubmitGap runs P12(1)");

			// 2. Run P12(1) ahead during OnPostSubmitGap so slot 1 holds SlotState::Published (awaiting seal).
			r.lane.OnSourceFrame(r.View(1));
			r.Pump();
			r.lane.OnPostSubmitGap(r.clock.load() + 500000u);
			const int idx12 = r.lane.State()->IndexOf(kP12LightLevel);
			Assert::IsTrue(idx12 >= 0);
			Assert::IsTrue(r.lane.State()->table->At(size_t(idx12)).StateOf(1) == SlotState::Published,
				L"precondition: P12(1) must be in SlotState::Published awaiting seal");
			Assert::IsTrue(r.lane.ReadOf(kP12LightLevel, 1).state == AnalysisLane::ProductRead::None,
				L"underlying hazard: ReadOf keeps ahead=false for GPU products and returns None for Published");
			Assert::IsTrue(r.lane.IsPublishedAwaitingSeal(kP12LightLevel, 1),
				L"IsPublishedAwaitingSeal must return true while slot 1 is Published awaiting seal");

			// 3. Seal frame 1: slot transitions Published -> Sealed; IsPublishedAwaitingSeal clears and ReadOf returns Ring.
			r.lane.OnRenderStart(1, 4000);
			Assert::IsFalse(r.lane.IsPublishedAwaitingSeal(kP12LightLevel, 1),
				L"once frame 1 is sealed, IsPublishedAwaitingSeal must return false");
			Assert::IsTrue(r.lane.ReadOf(kP12LightLevel, 1).state == AnalysisLane::ProductRead::Ring,
				L"sealed frame 1 must be readable as ProductRead::Ring");

			// 4. Separate genuine-reset sub-assertions: Failed and never-published None must NOT report awaiting seal.
			r.disp.failLive.push_back(kP12LightLevel);
			r.lane.OnFrameRetired(0, 0);
			r.lane.OnSourceFrame(r.View(2));
			r.Pump();
			r.lane.OnRenderStart(2, 4000);
			r.lane.RunDeferredLive(2);
			Assert::IsTrue(r.lane.ReadOf(kP12LightLevel, 2).state == AnalysisLane::ProductRead::Failed);
			Assert::IsFalse(r.lane.IsPublishedAwaitingSeal(kP12LightLevel, 2),
				L"Failed frame 2 must not report awaiting seal");

			Assert::IsTrue(r.lane.ReadOf(kP12LightLevel, 3).state == AnalysisLane::ProductRead::None);
			Assert::IsFalse(r.lane.IsPublishedAwaitingSeal(kP12LightLevel, 3),
				L"never-published frame 3 must not report awaiting seal");
		}

		// Team 5 #1a: TakeOverGpuDeferred when Abandon returns false (WaitingDevice) must stay in Abandoning,
		// keep the slot un-reclaimed, and complete the abandon once the producer fence catches up.
		BEGIN_TEST_METHOD_ATTRIBUTE(TakeOverGpuDeferred_WaitingDevice_KeepsAbandoningPhase)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TakeOverGpuDeferred_WaitingDevice_KeepsAbandoningPhase)
		{
			struct FakeGpuProd : public ILaneProducer {
				ProductId id;
				uint64_t sig = 0;
				uint64_t done = 0;
				int chunks = 0;
				int cancels = 0;
				ChunkResult second = ChunkResult::Failed;
				explicit FakeGpuProd(ProductId p) : id(p) {}
				ProductId Product() const override { return id; }
				bool Begin(const LaneJobContext&) override { chunks = 0; ++sig; return true; }
				ChunkResult RunChunk(const LaneJobContext&, uint32_t) override { return (++chunks == 1) ? ChunkResult::More : second; }
				uint64_t ProducerSignal() const override { return sig; }
				uint64_t ProducerCompleted() const override { return done; }
				void Cancel(const LaneJobContext&) override { ++cancels; }
			};
			struct BlitDisp : public IGpuDispatcher {
				bool blitOk = false;
				int blitCalls = 0;
				bool Dispatch(const LaneJobContext&, uint32_t, uint32_t) override { return true; }
				bool DispatchLive(const Node&, uint64_t, int, const Header&, uint32_t) override { return true; }
				bool SupportsBlitRingToLive() const override { return true; }
				bool BlitRingToLive(ProductId, int, int) override { ++blitCalls; return blitOk; }
			};

			auto makeGraph = []() {
				std::vector<ProductDecl> decls = VpLaneProducts::TapFormProducts(SkeletonProducts()).All();
				decls[kP10GrainSplit].inputCount = 0;
				for (uint8_t k = 0; k < kMaxInputs; ++k)
					decls[kP10GrainSplit].inputs[k] = InputRef();
				Registry reg(std::move(decls));
				ConsumerDecl c;
				c.id = 1;
				AddConsume(c, kP10GrainSplit);
				GraphSettings gs;
				gs.dims = Dims{ kW, kH };
				gs.renderAhead = 0;
				gs.laneLead = 1;
				gs.queueDepth = 4;
				return BuildGraph(reg, { c }, gs);
			};

			// Primary case: fence pending (done < sig) keeps Abandoning until fence passes.
			{
				Graph g = makeGraph();
				SlotTable table(g);
				table.SeedFrom(1);
				Indicator ind(VpIndicator::NextEra(), 64);
				LaneRunner runner(table, &ind, []() { return uint64_t(100); });
				FakeGpuProd prod(kP10GrainSplit);
				BlitDisp disp;
				runner.Register(&prod);
				runner.SetSources([](uint64_t, SourceFrameView*) { return true; });
				runner.SetSkipBefore(1);
				runner.OnSourceFrame(1);
				Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::Ran, L"first chunk enters Running");
				Assert::AreEqual(1, prod.chunks);

				prod.second = ChunkResult::Failed;
				prod.done = 0;   // fence NOT passed yet -> SlotSet::Abandon returns false (WaitingDevice)
				const LaneRunner::GpuTakeOver to = runner.TakeOverGpuDeferred(kP10GrainSplit, 1, &disp, 0);
				Assert::IsTrue(to == LaneRunner::GpuTakeOver::Failed);
				Assert::AreEqual(uint64_t(0), runner.Counters(kP10GrainSplit).abandoned.load(),
					L"WaitingDevice must not count abandoned before Abandon succeeds");
				Assert::IsTrue(table.Find(kP10GrainSplit)->StateOf(1) == SlotState::Writing,
					L"WaitingDevice must keep slot un-reclaimed");
				const int chunksBeforePoll = prod.chunks;
				Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::WaitingDevice,
					L"phase must stay Abandoning while fence is incomplete");
				Assert::AreEqual(chunksBeforePoll, prod.chunks, L"no extra chunk run while Abandoning");

				prod.done = prod.sig;
				Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::Abandoned,
					L"once fence completes, Abandoning transitions to Idle");
				Assert::AreEqual(uint64_t(1), runner.Counters(kP10GrainSplit).abandoned.load());
				Assert::IsTrue(table.Find(kP10GrainSplit)->StateOf(1) == SlotState::Abandoned);
			}

			// Negative control: same input with fence already passed (done == sig) completes abandon immediately.
			{
				Graph g = makeGraph();
				SlotTable table(g);
				table.SeedFrom(1);
				Indicator ind(VpIndicator::NextEra(), 64);
				LaneRunner runner(table, &ind, []() { return uint64_t(100); });
				FakeGpuProd prod(kP10GrainSplit);
				BlitDisp disp;
				runner.Register(&prod);
				runner.SetSources([](uint64_t, SourceFrameView*) { return true; });
				runner.SetSkipBefore(1);
				runner.OnSourceFrame(1);
				Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::Ran);
				prod.second = ChunkResult::Failed;
				prod.done = prod.sig;
				Assert::IsTrue(runner.TakeOverGpuDeferred(kP10GrainSplit, 1, &disp, 0) == LaneRunner::GpuTakeOver::Failed);
				Assert::AreEqual(uint64_t(1), runner.Counters(kP10GrainSplit).abandoned.load(),
					L"negative control: passed fence abandons immediately");
				Assert::IsTrue(table.Find(kP10GrainSplit)->StateOf(1) == SlotState::Abandoned);
				Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::WaitingSource,
					L"negative control: already back in Idle");
			}
		}

		// Team 5 #1b/#1d: Blitted TakeOverGpuDeferred counts latePublishes once (idempotent), keeps
		// suppressAbandonedCount sticky across WaitingDevice retries, and leaves finished=false uncounted.
		BEGIN_TEST_METHOD_ATTRIBUTE(TakeOverGpuDeferred_Blitted_AdvancesOrderedChainAndCountsLatePublishOnce)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TakeOverGpuDeferred_Blitted_AdvancesOrderedChainAndCountsLatePublishOnce)
		{
			struct FakeGpuProd : public ILaneProducer {
				ProductId id;
				uint64_t sig = 0;
				uint64_t done = 0;
				int chunks = 0;
				int cancels = 0;
				ChunkResult second = ChunkResult::Done;
				explicit FakeGpuProd(ProductId p) : id(p) {}
				ProductId Product() const override { return id; }
				bool Begin(const LaneJobContext&) override { chunks = 0; ++sig; return true; }
				ChunkResult RunChunk(const LaneJobContext&, uint32_t) override { return (++chunks == 1) ? ChunkResult::More : second; }
				uint64_t ProducerSignal() const override { return sig; }
				uint64_t ProducerCompleted() const override { return done; }
				void Cancel(const LaneJobContext&) override { ++cancels; }
			};
			struct BlitDisp : public IGpuDispatcher {
				bool blitOk = true;
				int blitCalls = 0;
				bool Dispatch(const LaneJobContext&, uint32_t, uint32_t) override { return true; }
				bool DispatchLive(const Node&, uint64_t, int, const Header&, uint32_t) override { return true; }
				bool SupportsBlitRingToLive() const override { return true; }
				bool BlitRingToLive(ProductId, int, int) override { ++blitCalls; return blitOk; }
			};

			auto makeOrderedGraph = [](bool ordered) {
				std::vector<ProductDecl> decls = VpLaneProducts::TapFormProducts(SkeletonProducts()).All();
				ProductDecl d = decls[kP10GrainSplit];
				d.backend = Backend::GpuCompute;
				d.orderedChain = ordered;
				d.inputCount = 0;
				for (uint8_t k = 0; k < kMaxInputs; ++k)
					d.inputs[k] = InputRef();
				if (ordered) {
					// Registry::Validate requires orderedChain nodes to declare a self lag >= 1 input and missingInputForm.
					d.inputs[0] = InputRef{ kP10GrainSplit, 1, 0 };
					d.inputCount = 1;
					d.missingInputForm = true;
					if (d.history < 1)
						d.history = 1;
				}
				decls[kP10GrainSplit] = d;
				Registry reg(std::move(decls));
				ConsumerDecl c;
				c.id = 1;
				AddConsume(c, kP10GrainSplit);
				GraphSettings gs;
				gs.dims = Dims{ kW, kH };
				gs.renderAhead = 0;
				gs.laneLead = 1;
				gs.queueDepth = 4;
				return BuildGraph(reg, { c }, gs);
			};

			// Primary: orderedChain=true/false, blitted=true while fence pending (WaitingDevice retry must NOT count abandoned).
			for (const bool ordered : { true, false })
			{
				Graph g = makeOrderedGraph(ordered);
				Assert::IsTrue(g.error == nullptr || g.error[0] == '\0', L"makeOrderedGraph must build a valid graph");
				SlotTable table(g);
				table.SeedFrom(1);
				Indicator ind(VpIndicator::NextEra(), 64);
				LaneRunner runner(table, &ind, []() { return uint64_t(100); });
				FakeGpuProd prod(kP10GrainSplit);
				BlitDisp disp;
				disp.blitOk = true;
				runner.Register(&prod);
				runner.SetSources([](uint64_t, SourceFrameView*) { return true; });
				runner.SetSkipBefore(1);
				runner.OnSourceFrame(1);
				Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::Ran);
				prod.second = ChunkResult::Done;
				prod.done = 0;   // WaitingDevice on AbandonJobLocked after blit succeeds

				Assert::IsTrue(runner.TakeOverGpuDeferred(kP10GrainSplit, 1, &disp, 0) == LaneRunner::GpuTakeOver::Completed);
				Assert::AreEqual(uint64_t(1), runner.Counters(kP10GrainSplit).latePublishes.load());
				Assert::AreEqual(uint64_t(0), runner.Counters(kP10GrainSplit).abandoned.load());
				Assert::AreEqual(0, prod.cancels);
				// Idempotent repeat call must not double-count latePublishes.
				Assert::IsTrue(runner.TakeOverGpuDeferred(kP10GrainSplit, 1, &disp, 0) == LaneRunner::GpuTakeOver::NotInFlight);
				Assert::AreEqual(uint64_t(1), runner.Counters(kP10GrainSplit).latePublishes.load());

				// Retry AbandonJobLocked after fence completes: sticky suppressAbandonedCount keeps abandoned == 0.
				prod.done = prod.sig;
				Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::Abandoned);
				Assert::AreEqual(uint64_t(0), runner.Counters(kP10GrainSplit).abandoned.load(),
					L"sticky suppressAbandonedCount must keep abandoned == 0 across WaitingDevice retry");
				Assert::AreEqual(uint64_t(1), runner.Counters(kP10GrainSplit).latePublishes.load());

				// Frame 2: verify clean admission and publication after blitted takeover of frame 1.
				// Note: LaneRunner's private ChainOrder::last_ has no public getter; because AbandonJobLocked advances
				// nextSeq = 2 and ChainOrder::Admit(2) only gates on Refused (seq <= last_), frame 2's chainCarryForward
				// is driven by SlotTable::LaneAncestors seeing seq 1 in SlotState::Abandoned (2 for ordered, 0 otherwise).
				runner.OnSourceFrame(2);
				Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::Ran);
				prod.done = prod.sig;
				Assert::IsTrue(runner.Step(kP10GrainSplit, 0, true) == StepOutcome::Published);
				Assert::AreEqual(uint64_t(0), runner.Counters(kP10GrainSplit).chainRefused.load());
				Assert::AreEqual(uint64_t(ordered ? 2u : 0u), runner.Counters(kP10GrainSplit).chainCarryForward.load());
				Assert::AreEqual(uint64_t(1), runner.Counters(kP10GrainSplit).latePublishes.load());
				Assert::AreEqual(uint64_t(0), runner.Counters(kP10GrainSplit).abandoned.load());
			}

			// Negative control: finished=false, blitted=false leaves latePublishes == 0 and increments abandoned once.
			{
				Graph g = makeOrderedGraph(true);
				SlotTable table(g);
				table.SeedFrom(1);
				Indicator ind(VpIndicator::NextEra(), 64);
				LaneRunner runner(table, &ind, []() { return uint64_t(100); });
				FakeGpuProd prod(kP10GrainSplit);
				BlitDisp disp;
				disp.blitOk = false;
				runner.Register(&prod);
				runner.SetSources([](uint64_t, SourceFrameView*) { return true; });
				runner.SetSkipBefore(1);
				runner.OnSourceFrame(1);
				Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::Ran);
				prod.second = ChunkResult::Failed;
				prod.done = prod.sig;
				Assert::IsTrue(runner.TakeOverGpuDeferred(kP10GrainSplit, 1, &disp, 0) == LaneRunner::GpuTakeOver::Failed);
				Assert::AreEqual(uint64_t(0), runner.Counters(kP10GrainSplit).latePublishes.load());
				Assert::AreEqual(uint64_t(1), runner.Counters(kP10GrainSplit).abandoned.load());
				Assert::AreEqual(1, prod.cancels);
			}
		}

		// Team 1 Hunk 5 (merged into LaneRunnerImpl.inl): finished=true && blitted=false must call Cancel(job).
		BEGIN_TEST_METHOD_ATTRIBUTE(TakeOverGpuDeferred_FinishedNotBlitted_CallsCancel)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TakeOverGpuDeferred_FinishedNotBlitted_CallsCancel)
		{
			struct FakeGpuProd : public ILaneProducer {
				ProductId id;
				uint64_t sig = 0;
				uint64_t done = 0;
				int chunks = 0;
				int cancels = 0;
				explicit FakeGpuProd(ProductId p) : id(p) {}
				ProductId Product() const override { return id; }
				bool Begin(const LaneJobContext&) override { chunks = 0; ++sig; done = sig; return true; }
				ChunkResult RunChunk(const LaneJobContext&, uint32_t) override { return (++chunks == 1) ? ChunkResult::More : ChunkResult::Done; }
				uint64_t ProducerSignal() const override { return sig; }
				uint64_t ProducerCompleted() const override { return done; }
				void Cancel(const LaneJobContext&) override { ++cancels; }
			};
			struct BlitDisp : public IGpuDispatcher {
				bool blitOk = false;
				bool Dispatch(const LaneJobContext&, uint32_t, uint32_t) override { return true; }
				bool DispatchLive(const Node&, uint64_t, int, const Header&, uint32_t) override { return true; }
				bool SupportsBlitRingToLive() const override { return true; }
				bool BlitRingToLive(ProductId, int, int) override { return blitOk; }
			};

			auto runCase = [](bool blitOk, int& cancelsOut, uint64_t& lateOut, uint64_t& abanOut) {
				std::vector<ProductDecl> decls = VpLaneProducts::TapFormProducts(SkeletonProducts()).All();
				decls[kP10GrainSplit].inputCount = 0;
				for (uint8_t k = 0; k < kMaxInputs; ++k)
					decls[kP10GrainSplit].inputs[k] = InputRef();
				Registry reg(std::move(decls));
				ConsumerDecl c;
				c.id = 1;
				AddConsume(c, kP10GrainSplit);
				GraphSettings gs;
				gs.dims = Dims{ kW, kH };
				gs.renderAhead = 0;
				gs.laneLead = 1;
				gs.queueDepth = 4;
				Graph g = BuildGraph(reg, { c }, gs);
				SlotTable table(g);
				table.SeedFrom(1);
				Indicator ind(VpIndicator::NextEra(), 64);
				LaneRunner runner(table, &ind, []() { return uint64_t(100); });
				FakeGpuProd prod(kP10GrainSplit);
				BlitDisp disp;
				disp.blitOk = blitOk;
				runner.Register(&prod);
				runner.SetSources([](uint64_t, SourceFrameView*) { return true; });
				runner.SetSkipBefore(1);
				runner.OnSourceFrame(1);
				Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::Ran);
				const LaneRunner::GpuTakeOver res = runner.TakeOverGpuDeferred(kP10GrainSplit, 1, &disp, 0);
				cancelsOut = prod.cancels;
				lateOut = runner.Counters(kP10GrainSplit).latePublishes.load();
				abanOut = runner.Counters(kP10GrainSplit).abandoned.load();
				return res;
			};

			int cancels = 0;
			uint64_t late = 0, aban = 0;
			Assert::IsTrue(runCase(false, cancels, late, aban) == LaneRunner::GpuTakeOver::Failed);
			Assert::AreEqual(1, cancels, L"finished && !blitted must call Cancel(job)");
			Assert::AreEqual(uint64_t(0), late);
			Assert::AreEqual(uint64_t(1), aban);

			// Negative control: same input with blitOk == true does not cancel and counts latePublishes once.
			Assert::IsTrue(runCase(true, cancels, late, aban) == LaneRunner::GpuTakeOver::Completed);
			Assert::AreEqual(0, cancels, L"negative control: blitted takeover must not call Cancel(job)");
			Assert::AreEqual(uint64_t(1), late);
			Assert::AreEqual(uint64_t(0), aban);
		}

		// Team 5 #3b: Full 2x2 (ahead, indValid) truth table for ReadAndPinOf matches ReadOf.
		BEGIN_TEST_METHOD_ATTRIBUTE(ReadAndPinOf_AheadIndValidTruthTable_MatchesReadOfAndPinRef)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReadAndPinOf_AheadIndValidTruthTable_MatchesReadOfAndPinRef)
		{
			auto runCell = [](bool ahead, bool indValid) {
				Rig r;
				r.Configure();
				if (ahead) {
					r.Begin(0);
					r.lane.OnSourceFrame(r.View(1));
					r.Pump();
				} else {
					r.lane.OnSourceFrame(r.View(0));
					r.Pump();
				}
				const uint64_t seq = ahead ? 1u : 0u;
				std::shared_ptr<Indicator> nextInd;
				if (!indValid) {
					nextInd = std::make_shared<Indicator>(VpIndicator::NextEra(), 256);
					r.ind.HandOverTo(nextInd);
				}
				const AnalysisLane::ProductRead plain = r.lane.ReadOf(kP1HalfLuma, seq);
				const AnalysisLane::PinnedProductRead pinned = r.lane.ReadAndPinOf(kP1HalfLuma, seq);
				Assert::IsTrue(pinned.read.state == plain.state, L"ReadAndPinOf state must match ReadOf");
				const bool expectReadable = ahead && indValid;
				Assert::AreEqual(expectReadable, pinned.read.state == AnalysisLane::ProductRead::Ring,
					L"Published unsealed CPU slot readable iff ahead && indValid");
				Assert::AreEqual(expectReadable, pinned.pin != nullptr,
					L"pin populated iff slot is readable");
				Assert::AreEqual(expectReadable, pinned.read.cpu != nullptr,
					L"cpu pointer populated iff slot is readable");
			};

			runCell(/*ahead=*/false, /*indValid=*/false);
			runCell(/*ahead=*/false, /*indValid=*/true);
			runCell(/*ahead=*/true,  /*indValid=*/false);
			runCell(/*ahead=*/true,  /*indValid=*/true);
		}
	};
}
