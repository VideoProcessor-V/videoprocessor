// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// R13-M1 (p3-audit\r13m1-spec.md, Red contract): the rig shared by QualityPatternTakeoverTests.cpp (builds at baseline 720c70f5f) and
// QualityPatternTakeoverBlueTests.cpp (asserts the new names kTakeoverBudgetUs / takeoverForcedLate: builds only with the blue fix).
//
// One P15 node (kQualityPattern, Backend::Cpu, lead 2, ordered chain) on the REAL SlotTable and LaneRunner. The node is hand-built (as
// SchedulerS1Tests does): P15's declared lane inputs (P4 pair, P5 view, P14 held read) are left out because the takeover path pins
// nothing new and the producer reads P16 through CodingEvidence::SummaryRegistry (an external view, not a pinned input); an absent P4
// pair only counts scenePairMissing. The lane worker's Step runs the job with an ordinary budget until the producer waits (More, slot
// Writing); the test then calls LaneRunner::TakeOverCpuInFlight as the render thread's seal does (SlotTable::Resolve -> onCpuWriting).
//
// Spin detection without hanging: SpinCountingDecorator wraps the producer and, under the takeover budget only, turns the N-th
// consecutive More into Failed and records `spun`. The takeover then abandons the job (slot not Published) instead of looping forever.
// N (kMaxTakeoverMores) is derived below from the producer's own work for the job.

#include <VP-V/core/LaneInterfaces.h>
#include <VP-V/core/LaneRunner.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/ProductSlots.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/FrameRoleDetector.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternProducer.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>

#include <cstdint>
#include <cstring>

namespace Tests
{
	namespace QualityPatternTakeoverNs
	{
		using QualityPattern::FrameRoleDetector;
		using QualityPattern::Record;
		using VpSkeleton::ChunkResult;
		using VpSkeleton::ILaneProducer;
		using VpSkeleton::LaneJobContext;
		using VpSkeleton::SlotState;
		using VpSkeleton::StepOutcome;
		using VpUnit::CodingEvidence::SummaryEntry;
		using VpUnit::CodingEvidence::SummaryRegistry;

		// The budget LaneRunner::TakeOverCpuInFlight passes at 720c70f5f (LaneRunner.h:233 `RunChunk(st.job, ~uint32_t(0))`). The blue
		// fix names it VpSkeleton::kTakeoverBudgetUs with the same value; QualityPatternTakeoverBlueTests asserts that equality and that
		// the runner really passes it, so this literal cannot drift from the production constant unnoticed.
		constexpr uint32_t kObservedTakeoverBudget = ~uint32_t(0);

		// An ordinary lane chunk budget (the producer tests' value): anything other than the takeover budget.
		constexpr uint32_t kLaneBudgetUs = 1000u;

		// The job's lead: the node is built at P15's full lead (FrameRoleDetector::kMaxLeadFrames = 2, the catalog's AddLead 1 / 2).
		constexpr uint8_t kLead = FrameRoleDetector::kMaxLeadFrames;

		// Frames the job of S needs: it is a chain start (no frame pushed before; LaneAncestors finds no self input, so the producer's
		// `continuous` is false), so it reads the summaries of S .. S + lead (QualityPatternProducer::RunChunk, `first = seq`).
		constexpr uint32_t kFramesNeeded = uint32_t(kLead) + 1u;

		// N: the producer's own maximum chunks for the job. A producer whose every More stands for its own remaining CPU work does at
		// least one of its kFramesNeeded frames per chunk, so it returns at most kFramesNeeded Mores before Done; the (kFramesNeeded + 1)-th
		// consecutive More under the takeover budget can only be a wait on something outside the job (spec: frames needed + 1).
		constexpr uint32_t kMaxTakeoverMores = kFramesNeeded + 1u;

		// Forwards every call to `inner`; under the takeover budget the N-th consecutive More becomes Failed and sets `spun`.
		class SpinCountingDecorator : public ILaneProducer
		{
		public:
			SpinCountingDecorator(ILaneProducer& inner, uint32_t maxTakeoverMores)
				: inner_(inner), max_(maxTakeoverMores)
			{
			}

			VpSkeleton::ProductId Product() const override { return inner_.Product(); }
			bool Begin(const LaneJobContext& job) override
			{
				consecutive_ = 0;
				return inner_.Begin(job);
			}
			ChunkResult RunChunk(const LaneJobContext& job, uint32_t budgetUs) override
			{
				lastBudget = budgetUs;
				const bool takeover = budgetUs == kObservedTakeoverBudget;
				takeoverChunks += takeover ? 1u : 0u;
				const ChunkResult r = inner_.RunChunk(job, budgetUs);
				if (!takeover || r != ChunkResult::More)
				{
					consecutive_ = 0;
					return r;
				}
				if (++consecutive_ < max_)
					return r;
				spun = true;
				return ChunkResult::Failed;
			}
			uint32_t PredictChunkUs() const override { return inner_.PredictChunkUs(); }
			uint64_t ProducerSignal() const override { return inner_.ProducerSignal(); }
			uint64_t ProducerCompleted() const override { return inner_.ProducerCompleted(); }
			void Cancel(const LaneJobContext& job) override { inner_.Cancel(job); }

			bool spun = false;
			uint32_t takeoverChunks = 0;
			uint32_t lastBudget = 0;

		private:
			ILaneProducer& inner_;
			uint32_t max_;
			uint32_t consecutive_ = 0;
		};

		// Namespace scope (not static members): Assert::AreEqual takes references, an odr-use a C++14 static member would need defined.
		constexpr uint64_t kFrame = 10;   // S (the producer tests' first frame); >= the ring, so SeedFrom places it
		constexpr uint8_t kRing = 4;      // any ring >= 1 holds the one job; 4 = lead 2 + the frame + one spare slot

		// The one-node P15 lane: graph, slots, CPU ring, runner. Frame S = kFrame; the host's summary source is active and EMPTY.
		struct TakeoverRig
		{

			const void* host;
			VpSkeleton::Graph graph;
			VpSkeleton::SlotTable table;
			VpSkeleton::CpuBuffers buf;
			uint64_t clock = 0;
			VpSkeleton::LaneRunner runner;

			static VpSkeleton::Graph MakeGraph()
			{
				VpSkeleton::Node n;
				n.id = VpSkeleton::kQualityPattern;
				n.declared = VpSkeleton::kQualityPattern;
				n.backend = VpSkeleton::Backend::Cpu;
				n.orderedChain = true;
				n.lead = kLead;
				n.declaredLead = kLead;
				n.ring = kRing;
				n.livePool = 1;
				n.bufferBytes = sizeof(Record);
				n.ringBytes = uint64_t(kRing) * sizeof(Record);
				n.liveBytes = sizeof(Record);
				VpSkeleton::Graph g;
				g.valid = true;
				g.nodes.push_back(n);
				return g;
			}

			explicit TakeoverRig(const void* h)
				: host(h)
				, graph(MakeGraph())
				, table(graph)
				, buf(graph.nodes[0])
				, runner(table, nullptr, [this]() { return ++clock; })
			{
				SummaryRegistry::Instance().ClearHost(host);
				SummaryRegistry::Instance().SetActive(host, true);   // a readback is running: Begin accepts the job
				table.SeedFrom(kFrame);
				runner.SetBuffers(
					[this](VpSkeleton::ProductId, int slot) -> uint8_t* { return buf.Ring(size_t(slot)); },
					[](VpSkeleton::ProductId, uint64_t, int) -> const uint8_t* { return nullptr; },
					[this](VpSkeleton::ProductId) -> size_t { return buf.Bytes(); });
				runner.SetSkipBefore(kFrame);
				runner.OnSourceFrame(kFrame + kLead);   // the source frames up to S + lead have arrived
			}
			~TakeoverRig() { SummaryRegistry::Instance().ClearHost(host); }

			TakeoverRig(const TakeoverRig&) = delete;
			TakeoverRig& operator=(const TakeoverRig&) = delete;

			void Register(ILaneProducer* p) { runner.Register(p); }
			StepOutcome Step(uint32_t budgetUs, bool completeOnDone = false)
			{
				return runner.Step(VpSkeleton::kQualityPattern, budgetUs, completeOnDone);
			}
			SlotState State() { return table.Find(VpSkeleton::kQualityPattern)->StateOf(kFrame); }
			bool TakeOver() { return runner.TakeOverCpuInFlight(VpSkeleton::kQualityPattern, kFrame); }
			const VpSkeleton::LaneProductCounters& LaneCounters() const { return runner.Counters(VpSkeleton::kQualityPattern); }

			// The bytes of S's ring slot (the job's output buffer).
			Record RecordAt()
			{
				Record r;
				const uint16_t slot = table.Find(VpSkeleton::kQualityPattern)->SlotOf(kFrame);
				std::memcpy(&r, buf.Ring(slot), sizeof(Record));
				return r;
			}

			// A real P16 summary of `seq` (distinct non-zero hash per frame, the producer tests' fixture law).
			void Publish(uint64_t seq, double blockiness)
			{
				SummaryEntry e;
				e.seq = seq;
				e.epoch = 0;
				e.summary.blockiness = blockiness;
				e.summary.blockiness8 = blockiness;
				e.summary.dominantPeriod = 8.0;
				e.summary.frameHash32 = uint32_t(seq * 2654435761u) | 1u;
				e.sourceBits = 10;
				SummaryRegistry::Instance().Publish(host, e);
			}
		};

		// What the absent-summary run observed, step by step.
		struct AbsentRun
		{
			StepOutcome laneStep = StepOutcome::Failed;
			SlotState beforeTakeover = SlotState::Empty;
			bool activeBeforeTakeover = false;
			uint64_t lateBeforeTakeover = 0;
			uint64_t waitedBeforeTakeover = 0;
			bool tookOver = false;
			SlotState afterTakeover = SlotState::Empty;
		};

		// The R13-M1 scenario: the lane worker runs S with an ordinary budget while no summary exists (More: the job stays Running,
		// slot Writing), then the render thread's seal takes the job over. Nothing publishes a summary in between (only the render
		// thread could, and it is the one in the takeover).
		inline AbsentRun RunAbsentSummaryTakeover(TakeoverRig& rig, const QualityPattern::QualityPatternProducer& p)
		{
			AbsentRun r;
			r.laneStep = rig.Step(kLaneBudgetUs);
			r.beforeTakeover = rig.State();
			r.activeBeforeTakeover = rig.runner.HasActiveJobFor(VpSkeleton::kQualityPattern, kFrame);
			r.lateBeforeTakeover = p.Counters().codingEvidenceLate.load();
			r.waitedBeforeTakeover = p.Counters().waitedChunks.load();
			r.tookOver = rig.TakeOver();
			r.afterTakeover = rig.State();
			return r;
		}
	}
}
