// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// W1-SKG: the skeleton seal/graph capabilities of doc 72 section 5 items 1-4.
//   1. lead edges: the SlotTable seals a look-ahead ancestor (Published, stamp == StampOf(N+k)) and refuses the rest
//   2. limits: a node with 16 inputs, a consumer with 10 consumes
//   3. ordered-chain lane jobs: frame order, visible carry-forward, out-of-order refused
//   4. budget-governed history: the VRAM governor sheds history in steps, visibly; the graph is built with the grant
// CPU only.

#include <VP-V/core/AnalysisLaneInternal.h>
#include <VP-V/core/LaneRunner.h>
#include <VP-V/core/OrderedChain.h>
#include <VP-V/core/ProductSlots.h>
#include <VP-V/core/VramGovernor.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SkeletonGraphTestsNs
{
	using namespace VpSkeleton;
	using VpIndicator::Bit;
	using VpIndicator::Indicator;
	using VpIndicator::Stamp;
	using VpResync::Cause;

	constexpr uint64_t kNoFence = ~uint64_t(0);

	bool Has(const std::string& s, const char* needle) { return s.find(needle) != std::string::npos; }

	// ---- the lead registry: 0 base, 1 reader (base at lead 2), 2 causal reader (the short-queue form) ----
	constexpr ProductId kBase = 0, kLeadReader = 1, kCausal = 2;

	Registry LeadRegistry()
	{
		using namespace VpIndicator;
		const CounterMask content = Bit(kFull) | Bit(kContinuity);
		std::vector<ProductDecl> d;
		d.push_back(detail::Make(kBase, "base", "base", Backend::Cpu, 0, Tier::T0, content, 0));
		d.push_back(detail::Make(kLeadReader, "lead_reader", "lead reader", Backend::Cpu, 0, Tier::T0, content, 0));
		d.push_back(detail::Make(kCausal, "causal", "causal reader", Backend::Cpu, 0, Tier::T0, content, 0));
		detail::AddLead(d[kLeadReader], kBase, 2);
		d[kLeadReader].shortQueueSubstitute = kCausal;
		d[kLeadReader].missingInputForm = true;
		detail::AddInput(d[kCausal], kBase, 0);
		for (ProductDecl& p : d)
			p.size.fixedBytes = 64;
		return Registry(std::move(d));
	}

	// Generic CPU harness over any registry and one consumer list: lane jobs by hand (claim, pins, stamp, write, publish).
	struct Rig {
		Graph graph;
		SlotTable table;
		Indicator ind;
		std::vector<CpuBuffers> bufs;

		Rig(const Registry& reg, const std::vector<ConsumerDecl>& consumers, uint8_t laneLead, bool stampSource = true)
			: graph(BuildGraph(reg, consumers, MakeSettings(laneLead)))
			, table(graph)
			, ind(21, 64)
		{
			if (stampSource)
				table.SetStampSource([this](uint64_t s) { return ind.StampOf(s); });
			for (const Node& n : graph.nodes)
				bufs.emplace_back(n);
		}

		static GraphSettings MakeSettings(uint8_t laneLead)
		{
			GraphSettings gs;
			gs.dims.width = 64;
			gs.dims.height = 64;
			gs.renderAhead = 0;
			gs.laneLead = laneLead;
			gs.queueDepth = 4;
			return gs;
		}

		SlotSet& Set(ProductId p) { return *table.Find(p); }
		size_t IndexOf(ProductId p) const { return size_t(graph.IndexOf(p)); }

		// False when an input has no content (the job would wait).
		bool Lane(ProductId p, uint64_t seq, bool breakChainFlag = false, bool forceCarry = false)
		{
			SlotSet& s = Set(p);
			LaneTicket t;
			if (s.Claim(seq, Provenance::AheadLane, kNoFence, &t) != ClaimResult::Claimed)
				return false;
			Header& h = s.LaneHeader(t);
			LaneInputs pins;
			if (!table.LaneAncestors(p, seq, h, pins)) {
				s.Abandon(t);
				return false;
			}
			if (forceCarry) {   // a reduced job although its predecessor exists (what a transient pin failure would produce)
				AncestorRef empty;
				empty.productId = p;
				empty.seq = seq - 1u;
				empty.slotIndex = s.SlotOf(seq - 1u);
				h.ancestors[1] = empty;
				h.chainReduced = true;
			}
			if (breakChainFlag)
				h.chainReduced = false;   // tamper: the seal must not accept an undeclared hole
			h.honoured = ind.StampOf(seq);
			std::memset(bufs[IndexOf(p)].Ring(t.slot), int(seq + p), bufs[IndexOf(p)].Bytes());
			const PublishResult r = s.Publish(t);
			pins.Unpin();
			return r == PublishResult::Published;
		}

		const std::vector<ProductFrameResult>& Resolve(uint64_t seq)
		{
			const Stamp st = ind.Seal(seq);
			return table.Resolve(seq, st, [this](const Node& n, uint64_t s, int live, Header&, uint32_t) {
				std::memset(bufs[IndexOf(n.id)].Live(size_t(live)), int(s + n.id + 100u), bufs[IndexOf(n.id)].Bytes());
				return true;
			});
		}
		const ProductFrameResult& Result(const std::vector<ProductFrameResult>& r, ProductId p) const { return r[IndexOf(p)]; }
		// B3 X1: the final seal of lagged-seal frames after Resolve(seq) (the render stamp of seq), then the frame retires.
		// (FinalSeal: the render of seq still reads the result; Retire: the frame is done.)
		const std::vector<ProductFrameResult>& FinalSeal(uint64_t seq)
		{
			const Stamp st = ind.StampOf(seq);
			return table.ResolveLagged(seq, st, [this](const Node& n, uint64_t s, int live, Header&, uint32_t) {
				std::memset(bufs[IndexOf(n.id)].Live(size_t(live)), int(s + n.id + 100u), bufs[IndexOf(n.id)].Bytes());
				return true;
			});
		}
		void Retire(uint64_t seq) { table.ReleaseAfter(seq); }
	};

	std::vector<ConsumerDecl> OneConsumer(ProductId p)
	{
		ConsumerDecl c;
		c.id = 1;
		c.name = "reader";
		AddConsume(c, p);
		return std::vector<ConsumerDecl>(1, c);
	}

	// A scripted lead scenario; its digest is the determinism witness.
	uint64_t LeadScenarioDigest()
	{
		Rig r(LeadRegistry(), OneConsumer(kLeadReader), 4);
		uint64_t d = 1469598103934665603ull;
		auto mix = [&d](uint64_t v) { d = (d ^ v) * 1099511628211ull; };
		for (uint64_t s = 0; s < 6; ++s)
			r.Lane(kBase, s);
		for (uint64_t s = 0; s < 4; ++s) {
			r.Lane(kLeadReader, s);
			const auto& res = r.Resolve(s);
			for (const ProductFrameResult& f : res) {
				mix(uint64_t(f.final));
				mix(uint64_t(f.finalReason));
				mix(f.liveFilled ? 1u : 0u);
			}
			r.table.ReleaseAfter(s);
		}
		mix(r.Set(kLeadReader).Counters().leadAccepted.load() + r.Set(kBase).Counters().leadAccepted.load());
		return d;
	}

	// ---- many inputs: 16 sources and a sink that reads all of them ----
	constexpr size_t kSources = 16;

	Registry ManyInputsRegistry()
	{
		using namespace VpIndicator;
		std::vector<ProductDecl> d;
		for (size_t i = 0; i < kSources; ++i)
			d.push_back(detail::Make(ProductId(i), "src", "source", Backend::Cpu, 0, Tier::T0, Bit(kFull), 0));
		ProductDecl sink = detail::Make(ProductId(kSources), "sink", "sink", Backend::Cpu, 0, Tier::T0, Bit(kFull), 0);
		for (size_t i = 0; i < kSources; ++i)
			detail::AddInput(sink, ProductId(i), 0);   // exactly the limit (one more asserts)
		d.push_back(sink);
		for (ProductDecl& p : d)
			p.size.fixedBytes = 64;
		return Registry(std::move(d));
	}

	// ---- ordered chain: 0 base, 1 chain (base at lag 0, itself at lag 1) ----
	constexpr ProductId kChainBase = 0, kChain = 1;

	Registry ChainRegistry(bool declareChain = true)
	{
		using namespace VpIndicator;
		const CounterMask content = Bit(kFull) | Bit(kContinuity);
		std::vector<ProductDecl> d;
		d.push_back(detail::Make(kChainBase, "cbase", "chain base", Backend::Cpu, 0, Tier::T0, content, 0));
		d.push_back(detail::Make(kChain, "chain", "chain", Backend::Cpu, 1, Tier::T0, content, 0));
		detail::AddInput(d[kChain], kChainBase, 0);
		detail::AddInput(d[kChain], kChain, 1);
		d[kChain].orderedChain = declareChain;
		d[kChain].missingInputForm = true;
		for (ProductDecl& p : d)
			p.size.fixedBytes = 64;
		return Registry(std::move(d));
	}

	// ---- single store (W1-RES): 0 store (singletonStore), 1 reader (the store at lag 1) ----
	constexpr ProductId kStore = 0, kStoreReader = 1;

	Registry SingleStoreRegistry()
	{
		using namespace VpIndicator;
		std::vector<ProductDecl> d;
		ProductDecl store = detail::Make(kStore, "store", "single store", Backend::Cpu, 0, Tier::T0, Bit(kFull), 0);
		store.singletonStore = true;
		d.push_back(store);
		ProductDecl reader = detail::Make(kStoreReader, "store_reader", "store reader", Backend::Cpu, 0, Tier::T0, Bit(kFull), 0);
		detail::AddInput(reader, kStore, 1);
		reader.missingInputForm = true;
		d.push_back(reader);
		for (ProductDecl& p : d)
			p.size.fixedBytes = 64;
		return Registry(std::move(d));
	}

	// ---- the real catalog chain products: td.blocks, quality_pattern (+ causal) ----
	// The declarations are the catalog's own; only the reads that need OTHER lane products (grain split, region stats, source ring) are
	// stripped from td.blocks and coding_evidence so the closure is the chain product itself (those products are exercised elsewhere).
	// WAIVER-15D-P16: coding_evidence is no longer a chain (15d J5: its fill reads no history), so only a chain keeps its self read here.
	Registry CatalogChainRegistry()
	{
		std::vector<ProductDecl> d = SkeletonProducts().All();
		const ProductId stripped[] = { kTdBlocks, kCodingEvidence };
		for (ProductId id : stripped) {
			ProductDecl& p = d[id];
			p.inputs.fill(InputRef());
			p.inputCount = 0;
			if (p.orderedChain)
				detail::AddInput(p, id, 1);
		}
		// P15-DECL: quality_pattern(.causal) also declare a held read of P14 source identity at lag 1 (Products.h). A lag-1 read of ANOTHER
		// product cannot be satisfied at frame 0 (InputSeq: seq < lag, ProductSlots.h LaneAncestors: only the self chain input is optional), so
		// that lane job first runs at frame 1; this test is about the chain start (reduced predecessor), so, as for the other products'
		// foreign reads above, the foreign P14 read is stripped here. The P5 tiles read (lag 0) and every other declaration stay as catalogued.
		// FP3: P15 / P15c also read the P4 record of frame N - 1 (lag 1, the U7 cut / fade pair, Products.h): the same foreign lag-1 rule,
		// so that one read is stripped too; the P4 lag-0 / lead reads stay as catalogued.
		const ProductId pictureReaders[] = { kQualityPattern, kQualityPatternCausal };
		for (ProductId id : pictureReaders) {
			ProductDecl& p = d[id];
			size_t kept = 0;
			for (size_t i = 0; i < p.inputCount; ++i)
				if (p.inputs[i].product != kSourceIdentity && !(p.inputs[i].product == kP4SourceStats && p.inputs[i].lag >= 1))
					p.inputs[kept++] = p.inputs[i];
			for (size_t i = kept; i < p.inputCount; ++i)
				p.inputs[i] = InputRef();
			p.inputCount = uint8_t(kept);
		}
		return Registry(std::move(d));
	}

	// S2: the lead registry with its BASE made an ordered chain (reads itself at lag 1): lead_reader reads a chain at lead 2.
	Registry LeadOfChainRegistry()
	{
		std::vector<ProductDecl> d = LeadRegistry().All();
		detail::AddInput(d[kBase], kBase, 1);
		d[kBase].orderedChain = true;
		d[kBase].missingInputForm = true;
		return Registry(std::move(d));
	}

	// B3 X1: the lead-of-chain registry with the reader at lead `lead` and seal lag `lag` (lag >= lead: the chain is read SEALED).
	Registry LaggedLeadOfChainRegistry(uint8_t lead, uint8_t lag)
	{
		std::vector<ProductDecl> d = LeadOfChainRegistry().All();
		d[kLeadReader].inputs[0].lead = lead;
		d[kLeadReader].sealLag = lag;
		return Registry(std::move(d));
	}

	// ---- held state (wave S2 audit): 0 held record, 1 reader (the record at `readerLag`), 2 causal reader (the lead reader's substitute) ----
	constexpr ProductId kHeld = 0, kHeldReader = 1, kHeldCausal = 2;

	Registry HeldRegistry(uint8_t readerLag, bool readerAtLead = false)
	{
		using namespace VpIndicator;
		const CounterMask content = Bit(kFull) | Bit(kContinuity);
		std::vector<ProductDecl> d;
		ProductDecl held = detail::Make(kHeld, "held", "held record", Backend::Cpu, 1, Tier::T0, content, 0);
		held.heldState = true;
		d.push_back(held);
		ProductDecl reader = detail::Make(kHeldReader, "held_reader", "held reader", Backend::Cpu, 0, Tier::T0, content, 0);
		if (readerAtLead)
		{
			detail::AddLead(reader, kHeld, 1);
			reader.shortQueueSubstitute = kHeldCausal;
		}
		else
			detail::AddInput(reader, kHeld, readerLag);
		reader.missingInputForm = true;
		d.push_back(reader);
		ProductDecl causal = detail::Make(kHeldCausal, "held_causal", "held causal reader", Backend::Cpu, 0, Tier::T0, content, 0);
		detail::AddInput(causal, kHeld, 1);
		causal.missingInputForm = true;
		d.push_back(causal);
		for (ProductDecl& p : d)
			p.size.fixedBytes = 64;
		return Registry(std::move(d));
	}

	// ---- two single stores and two readers: A, B (stores), R (reads A@1 and B@1), R2 (reads A@1) ----
	constexpr ProductId kPairA = 0, kPairB = 1, kPairR = 2, kPairR2 = 3;

	Registry PairRegistry()
	{
		using namespace VpIndicator;
		const CounterMask content = Bit(kFull) | Bit(kContinuity);
		std::vector<ProductDecl> d;
		for (ProductId id : { kPairA, kPairB })
		{
			ProductDecl s = detail::Make(id, id == kPairA ? "store_a" : "store_b", "single store", Backend::Cpu, 0, Tier::T0, content, 0);
			s.singletonStore = true;
			d.push_back(s);
		}
		ProductDecl r = detail::Make(kPairR, "reader_r", "reader of both", Backend::Cpu, 0, Tier::T0, content, 0);
		detail::AddInput(r, kPairA, 1);
		detail::AddInput(r, kPairB, 1);
		r.missingInputForm = true;
		d.push_back(r);
		ProductDecl r2 = detail::Make(kPairR2, "reader_r2", "reader of A", Backend::Cpu, 0, Tier::T0, content, 0);
		detail::AddInput(r2, kPairA, 1);
		r2.missingInputForm = true;
		d.push_back(r2);
		for (ProductDecl& p : d)
			p.size.fixedBytes = 64;
		return Registry(std::move(d));
	}

	std::vector<ConsumerDecl> PairConsumers()
	{
		ConsumerDecl c;
		c.id = 1;
		c.name = "readers";
		AddConsume(c, kPairR);
		AddConsume(c, kPairR2);
		return std::vector<ConsumerDecl>(1, c);
	}

	// Frames 0..3 through the lane protocol by hand. leads: the product reads its input at lead 1 and 2 (quality_pattern): the render
	// is simulated sealing the lead target ahead (a real render seals in frame order, see the README note on lead readers of chains).
	void CatalogChainRuns(const Registry& reg, ProductId product, bool leads)
	{
		Assert::IsTrue(reg.Validate());
		Assert::IsTrue(reg.Get(product).orderedChain && reg.Get(product).missingInputForm, L"declared as an ordered chain with its reduced form");
		ConsumerDecl c;
		c.id = 1;
		c.name = "chain reader";
		AddConsume(c, product);
		Rig r(reg, std::vector<ConsumerDecl>(1, c), 4);
		Assert::IsTrue(r.graph.valid && r.graph.Has(product));
		Assert::IsTrue(r.graph.Find(product)->orderedChain);
		// The products the chain reads AHEAD (lead > 0): coding_evidence and, since FP3, the P4 pair of the frames the lead-2 job feeds.
		// Each is sealed as it is made, exactly as coding_evidence always was here (the same rule for every lead-read product).
		std::vector<ProductId> leadRead;
		const Node* chainNode = r.graph.Find(product);
		for (size_t k = 0; chainNode && k < chainNode->inputCount; ++k)
			if (chainNode->inputs[k].lead > 0
				&& std::find(leadRead.begin(), leadRead.end(), chainNode->inputs[k].product) == leadRead.end())
				leadRead.push_back(chainNode->inputs[k].product);
		Assert::AreEqual(leads, !leadRead.empty(), L"fixture: only the lead-2 chain reads ahead");
		uint64_t made = 0;
		for (uint64_t s = 0; s < 4; ++s) {
			for (; made < s + (leads ? 3u : 1u); ++made)
				for (const Node& n : r.graph.nodes) {
					if (n.id == product)
						continue;
					Assert::IsTrue(r.Lane(n.id, made), L"an input of the chain job is made");
					if (leads && std::find(leadRead.begin(), leadRead.end(), n.id) != leadRead.end())
						r.Set(n.id).Seal(made, [](const Header&) { return SealReason::Accepted; });
				}
			Assert::IsTrue(r.Lane(product, s), s == 0 ? L"frame 0: the chain start runs reduced" : L"frame N: the sealed predecessor is pinned");
			const auto& res = r.Resolve(s);
			const ProductFrameResult& f = r.Result(res, product);
			Assert::IsTrue(f.seal.reason == SealReason::Accepted && f.final == SealOutcome::Sealed && !f.liveFilled, L"the lane result is accepted");
			Assert::IsTrue(r.Set(product).Read(s).header->chainReduced == (s == 0), L"only frame 0 is reduced");
			r.table.ReleaseAfter(s);
		}
		Assert::AreEqual(uint64_t(1), r.Set(product).Counters().chainCarryForward.load(), L"one declared carry-forward: the start");
		Assert::AreEqual(uint64_t(0), r.Set(product).Counters().live.load(), L"never live-filled");
	}

	class FillProducer : public ILaneProducer {
	public:
		explicit FillProducer(ProductId id) : id_(id) {}
		ProductId Product() const override { return id_; }
		bool Begin(const LaneJobContext& job) override
		{
			chainReduced = job.chainReduced;
			if (job.chainReduced)
				++reducedJobs;
			return true;
		}
		ChunkResult RunChunk(const LaneJobContext& job, uint32_t) override
		{
			if (job.out)
				std::memset(job.out, int(job.seq + id_), job.outBytes);
			return ChunkResult::Done;
		}
		bool chainReduced = false;
		int reducedJobs = 0;

	private:
		ProductId id_;
	};

	// ---- governed history: one T1 GPU product with a full history of 4 down to a floor of 1 ----
	constexpr ProductId kHist = 0;
	constexpr uint64_t kHistBuf = 8ull << 20;

	Registry HistoryRegistry(bool governed = true)
	{
		using namespace VpIndicator;
		std::vector<ProductDecl> d;
		ProductDecl p = detail::Make(kHist, "td_history", "temporal history", Backend::GpuCompute, 4, Tier::T1,
			Bit(kFull) | Bit(kContinuity), 0);
		p.size.fixedBytes = kHistBuf;
		p.refRenderMs = 2.0f;
		p.historyFloor = governed ? 1 : kHistoryFixed;
		d.push_back(p);
		return Registry(std::move(d));
	}

	CardProfile BigCard(uint64_t budgetBytes)
	{
		CardProfile c;
		c.vramBudgetBytes = budgetBytes;
		c.systemRamFreeBytes = 1ull << 30;
		c.uploadGBps = 10.0;
		c.computeScale = 1.0;
		return c;
	}

	struct HistRig {
		Registry reg;
		std::vector<ConsumerDecl> consumers;
		GraphSettings gs;
		HistRig(bool governed = true) : reg(HistoryRegistry(governed)), consumers(OneConsumer(kHist))
		{
			gs.dims.width = 64;
			gs.dims.height = 64;
			gs.laneLead = 1;
			gs.queueDepth = 4;
		}
		TierPlan Plan(uint64_t budgetBytes, const std::vector<HistoryCap>& caps = std::vector<HistoryCap>())
		{
			GraphSettings g = gs;
			g.historyCaps = caps;
			const Graph graph = BuildGraph(reg, consumers, g);
			TierInput in;
			in.headroom = 0.9;
			in.framePeriodMs = 40.0;
			return PlanTiers(reg, graph, BigCard(budgetBytes), in);
		}
	};

	TEST_CLASS(SkeletonGraphTests)
	{
	public:
		// ---- limits ----

		TEST_METHOD(LimitsAreRaisedAndEveryFixedArrayFollows)
		{
			static_assert(kMaxInputs >= 16, "doc 72 5.2");
			static_assert(kMaxConsumes >= 10, "doc 72 5.2");
			static_assert(VpAncestry::kMaxAncestors >= kMaxInputs, "a header records every input");
			Node n;
			Assert::IsTrue(n.inputs.size() == kMaxInputs);
			LaneInputs li;
			Assert::IsTrue(li.sets.size() == kMaxInputs && li.seqs.size() == kMaxInputs && li.liveIndex.size() == kMaxInputs);
			LaneJobContext job;
			Assert::IsTrue(job.inputData.size() == kMaxInputs);
			ConsumerDecl c;
			Assert::IsTrue(c.consumes.size() == kMaxConsumes);
		}

		TEST_METHOD(ANodeWithSixteenInputsSealsAndRecordsEveryAncestor)
		{
			const Registry reg = ManyInputsRegistry();
			Assert::IsTrue(reg.Validate());
			Assert::AreEqual(int(kMaxInputs), int(reg.Get(ProductId(kSources)).inputCount), L"all 16 inputs declared");
			Rig r(reg, OneConsumer(ProductId(kSources)), 1);
			Assert::AreEqual(kSources + 1u, r.graph.nodes.size());
			for (size_t i = 0; i < kSources; ++i)
				Assert::IsTrue(r.Lane(ProductId(i), 0));
			Assert::IsTrue(r.Lane(ProductId(kSources), 0));
			const auto& res = r.Resolve(0);
			const ProductFrameResult& f = r.Result(res, ProductId(kSources));
			Assert::IsTrue(f.seal.reason == SealReason::Accepted && f.final == SealOutcome::Sealed);
			Assert::AreEqual(int(kSources), int(r.Set(ProductId(kSources)).Read(0).header->ancestorCount));
			// Input 15 is checked as strictly as input 0: replace source 15 after the sink published -> cascade.
			Rig r2(reg, OneConsumer(ProductId(kSources)), 1);
			for (size_t i = 0; i < kSources; ++i)
				r2.Lane(ProductId(i), 0);
			r2.Lane(ProductId(kSources), 0);
			// Source 15 is rejected at its seal (no lane result for frame 0 of it would leave a hole): drop its content.
			r2.Set(ProductId(kSources - 1u)).Discard(0);
			const auto& res2 = r2.Resolve(0);
			Assert::IsTrue(r2.Result(res2, ProductId(kSources)).seal.outcome == SealOutcome::NeedsLive,
				L"the 16th ancestor is validated");
		}

		TEST_METHOD(AConsumerWithTenConsumesBuildsTheWholeClosure)
		{
			const Registry reg = ManyInputsRegistry();
			ConsumerDecl c;
			c.id = 3;
			for (size_t i = 0; i < kMaxConsumes; ++i)
				AddConsume(c, ProductId(i));   // exactly the limit (one more is an overflow, rejected: see below)
			Assert::AreEqual(int(kMaxConsumes), int(c.count));
			Assert::IsFalse(c.overflow);
			GraphSettings gs = Rig::MakeSettings(1);
			const Graph g = BuildGraph(reg, std::vector<ConsumerDecl>(1, c), gs);
			Assert::IsTrue(g.valid);
			Assert::AreEqual(size_t(kMaxConsumes), g.nodes.size());
			for (size_t i = 0; i < kMaxConsumes; ++i)
				Assert::IsTrue(g.Has(ProductId(i)));
			Assert::IsFalse(g.Has(ProductId(kMaxConsumes)));
			// The fingerprint covers the tenth consume: changing it changes the consumer key.
			ConsumerDecl c2 = c;
			c2.consumes[kMaxConsumes - 1u].lag = 1;
			Assert::IsTrue(ConsumerFingerprint(std::vector<ConsumerDecl>(1, c)) != ConsumerFingerprint(std::vector<ConsumerDecl>(1, c2)));
		}

		// ---- lead edges ----

		TEST_METHOD(ATableWithLeadEdgesIsValidAndTheLaneReadsThePublishedAncestor)
		{
			Rig r(LeadRegistry(), OneConsumer(kLeadReader), 4);
			Assert::IsTrue(r.table.Valid());
			const Node* n = r.graph.Find(kLeadReader);
			Assert::IsNotNull(n);
			Assert::AreEqual(2, int(n->inputs[0].lead));
			// The reader cannot run before the ancestor N+2 exists.
			Assert::IsTrue(r.Lane(kBase, 0));
			Assert::IsTrue(r.Lane(kBase, 1));
			{
				Header scratch;
				LaneInputs pins;
				Assert::IsFalse(r.table.LaneAncestors(kLeadReader, 0, scratch, pins), L"base(2) not published yet: the job waits");
				Assert::AreEqual(size_t(0), pins.count, L"nothing stays pinned");
			}
			Assert::IsTrue(r.Lane(kBase, 2));
			Assert::IsTrue(r.Lane(kLeadReader, 0));
			const ReadInfo ri = r.Set(kLeadReader).Read(0, true);
			Assert::IsTrue(ri.kind == ReadInfo::Ring && ri.header->ancestors[0].seq == 2u, L"the ancestor recorded is frame N+2");
			Assert::IsTrue(r.Set(kLeadReader).Read(0).kind == ReadInfo::None, L"Published is not readable without the lead flag");
		}

		TEST_METHOD(TheSealAcceptsAPublishedLeadAncestorWithTheRightStamp)
		{
			Rig r(LeadRegistry(), OneConsumer(kLeadReader), 4);
			for (uint64_t s = 0; s < 4; ++s)
				r.Lane(kBase, s);
			Assert::IsTrue(r.Lane(kLeadReader, 0));
			Assert::IsTrue(r.Set(kBase).StateOf(2) == SlotState::Published, L"N+2 is not sealed yet");
			const auto& res = r.Resolve(0);
			const ProductFrameResult& f = r.Result(res, kLeadReader);
			Assert::IsTrue(f.seal.outcome == SealOutcome::Sealed && f.seal.reason == SealReason::Accepted);
			Assert::IsFalse(f.liveFilled);
			Assert::AreEqual(uint64_t(1), r.Set(kBase).Counters().leadAccepted.load());
			Assert::IsTrue(r.Set(kBase).StateOf(2) == SlotState::Published, L"the seal of N does not seal N+2");
		}

		TEST_METHOD(TheSealRejectsALeadAncestorWhoseStampMovedAfterItPublished)
		{
			Rig r(LeadRegistry(), OneConsumer(kLeadReader), 4);
			for (uint64_t s = 0; s < 4; ++s)
				r.Lane(kBase, s);
			Assert::IsTrue(r.Lane(kLeadReader, 0));
			// A late event re-stamps frame 2 and later: base(2) was honoured under the old stamp.
			r.ind.Advance(VpIndicator::kFull, Cause::RendererReset, 2);
			const auto& res = r.Resolve(0);
			const ProductFrameResult& f = r.Result(res, kLeadReader);
			Assert::IsTrue(f.seal.outcome == SealOutcome::NeedsLive && f.seal.reason == SealReason::StampMismatch);
			Assert::IsTrue(f.liveFilled && f.final == SealOutcome::Sealed, L"visible live fill, not a silent accept");
			// K1 binds the live fill too: the stale N+2 is a MISSING input, so the declared form runs and is marked.
			Assert::IsTrue((f.missingInputs & 1u) != 0u, L"stale lead ancestor = missing input");
			Assert::IsTrue(r.Set(kLeadReader).Read(0).header->prov == Provenance::LiveFallback, L"never a full LiveRender result");
		}

		TEST_METHOD(ALiveFillRefusesAStaleLeadAncestorEvenWithoutALaneResult)
		{
			Rig r(LeadRegistry(), OneConsumer(kLeadReader), 4);
			for (uint64_t s = 0; s < 4; ++s)
				r.Lane(kBase, s);   // base(2) Published; no reader lane result
			r.ind.Advance(VpIndicator::kFull, Cause::RendererReset, 2);   // base(2) is now stale
			const auto& res = r.Resolve(0);
			const ProductFrameResult& f = r.Result(res, kLeadReader);
			Assert::IsTrue(f.liveFilled && (f.missingInputs & 1u) != 0u);
			Assert::IsTrue(r.Set(kLeadReader).Read(0).header->prov == Provenance::LiveFallback);
			// Without a stamp source the live fill cannot vouch for the lead ancestor either.
			Rig n(LeadRegistry(), OneConsumer(kLeadReader), 4, false);
			for (uint64_t s = 0; s < 4; ++s)
				n.Lane(kBase, s);
			const auto& nres = n.Resolve(0);
			Assert::IsTrue((n.Result(nres, kLeadReader).missingInputs & 1u) != 0u);
		}

		TEST_METHOD(AnAcceptedLeadAncestorRejectedAtItsOwnSealIsCounted)
		{
			Rig r(LeadRegistry(), OneConsumer(kLeadReader), 4);
			for (uint64_t s = 0; s < 4; ++s)
				r.Lane(kBase, s);
			Assert::IsTrue(r.Lane(kLeadReader, 0));
			r.Resolve(0);
			Assert::AreEqual(uint64_t(1), r.Set(kBase).Counters().leadAccepted.load());
			r.ind.Advance(VpIndicator::kFull, Cause::RendererReset, 2);   // base(2) turns stale after the reader used it
			r.Resolve(1);
			r.Resolve(2);
			Assert::AreEqual(uint64_t(1), r.Set(kBase).Counters().leadLaterRejected.load(), L"the documented residual risk is visible");
		}

		TEST_METHOD(ARejectedLeadSealCountsNothing)
		{
			Rig r(LeadRegistry(), OneConsumer(kLeadReader), 4);
			for (uint64_t s = 0; s < 4; ++s)
				r.Lane(kBase, s);
			Assert::IsTrue(r.Lane(kLeadReader, 0));
			r.ind.Advance(VpIndicator::kFull, Cause::RendererReset, 2);
			r.Resolve(0);
			Assert::AreEqual(uint64_t(0), r.Set(kBase).Counters().leadAccepted.load());
		}

		TEST_METHOD(TheSealRefusesALeadAncestorWithoutAStampSourceVisibly)
		{
			Rig r(LeadRegistry(), OneConsumer(kLeadReader), 4, false);
			for (uint64_t s = 0; s < 4; ++s)
				r.Lane(kBase, s);
			Assert::IsTrue(r.Lane(kLeadReader, 0));
			const auto& res = r.Resolve(0);
			Assert::IsTrue(r.Result(res, kLeadReader).seal.reason == SealReason::AncestryIncomplete);
			Assert::AreEqual(uint64_t(0), r.Set(kBase).Counters().leadAccepted.load());
		}

		TEST_METHOD(TheSealRejectsAReplacedAndAMissingLeadAncestor)
		{
			// Replaced: the reader recorded base(2); the render re-fills base(2) live first (cgen moves).
			Rig r(LeadRegistry(), OneConsumer(kLeadReader), 4);
			for (uint64_t s = 0; s < 4; ++s)
				r.Lane(kBase, s);
			Assert::IsTrue(r.Lane(kLeadReader, 0));
			SlotSet& base = r.Set(kBase);
			Assert::IsTrue(base.Seal(2, [](const Header&) { return SealReason::StampMismatch; }).outcome == SealOutcome::NeedsLive);
			const int live = base.BeginLive(2);
			Assert::IsTrue(live >= 0);
			Header lh;
			lh.prov = Provenance::LiveRender;
			Assert::IsTrue(base.CommitLive(2, lh));
			const auto& res = r.Resolve(0);
			Assert::IsTrue(r.Result(res, kLeadReader).seal.reason == SealReason::AncestorReplaced);

			// Missing: nothing of base(2) exists at the live fill of the reader: the declared missing-input form runs.
			Rig m(LeadRegistry(), OneConsumer(kLeadReader), 4);
			m.Lane(kBase, 0);
			m.Lane(kBase, 1);
			const auto& mres = m.Resolve(0);
			const ProductFrameResult& f = m.Result(mres, kLeadReader);
			Assert::IsTrue(f.missingInputs == 1u && f.liveFilled, L"input 0 (the lead) was missing; the declared form ran");
			Assert::IsTrue(m.Set(kLeadReader).Read(0).header->prov == Provenance::LiveFallback);
		}

		TEST_METHOD(ALiveFillOfTheReaderUsesThePublishedLeadAncestor)
		{
			Rig r(LeadRegistry(), OneConsumer(kLeadReader), 4);
			for (uint64_t s = 0; s < 4; ++s)
				r.Lane(kBase, s);   // base(2) Published, no reader lane result for frame 0
			const auto& res = r.Resolve(0);
			const ProductFrameResult& f = r.Result(res, kLeadReader);
			Assert::IsTrue(f.liveFilled && f.missingInputs == 0u, L"a Published lead ancestor is a valid input of a live fill");
			Assert::IsTrue(r.Set(kLeadReader).Read(0).header->ancestors[0].seq == 2u);
		}

		TEST_METHOD(LeadSealingIsDeterministic)
		{
			const uint64_t a = LeadScenarioDigest();
			const uint64_t b = LeadScenarioDigest();
			Assert::IsTrue(a == b);
		}

		TEST_METHOD(AShortQueueStillResolvesToTheCausalSubstituteNotALead)
		{
			GraphSettings gs = Rig::MakeSettings(1);   // lane lead 1: no lead available
			const Graph g = BuildGraph(LeadRegistry(), OneConsumer(kLeadReader), gs);
			Assert::IsTrue(g.valid && g.Has(kCausal) && !g.Has(kLeadReader));
			SlotTable t(g);
			Assert::IsTrue(t.Valid());
			Assert::AreEqual(size_t(1), g.ReducedNodes().size());
		}

		// ---- ordered chain ----

		TEST_METHOD(RegistryRejectsAnOrderedChainWithoutASelfLagInputOrALane)
		{
			Registry ok = ChainRegistry();
			Assert::IsTrue(ok.Validate());
			std::vector<ProductDecl> d = ok.All();
			d[kChain].inputCount = 1;   // drop the self input
			const char* why = "";
			Assert::IsFalse(Registry(d).Validate(&why));
			Assert::IsTrue(Has(why, "ordered chain"));
			d = ok.All();
			d[kChain].missingInputForm = false;   // the chain start / a gap live-fills in the reduced form: it must be declared
			Assert::IsFalse(Registry(d).Validate(&why));
			Assert::IsTrue(Has(why, "missing-input form"));
			d = ok.All();
			d[kChain].backend = Backend::RenderOnly;
			Assert::IsFalse(Registry(d).Validate(&why));
			Assert::IsTrue(Has(why, "ordered chain"));
		}

		TEST_METHOD(ChainOrderAdmitsInOrderCarriesGapsAndRefusesOutOfOrder)
		{
			ChainOrder c;
			Assert::IsTrue(c.Admit(0) == ChainOrder::Verdict::CarryForward, L"chain start has no predecessor");
			c.Published(5);
			Assert::IsTrue(c.Admit(6) == ChainOrder::Verdict::InOrder);
			Assert::IsTrue(c.Admit(9) == ChainOrder::Verdict::CarryForward, L"a gap is a declared carry-forward");
			Assert::IsTrue(c.Admit(5) == ChainOrder::Verdict::Refused, L"a repeat");
			Assert::IsTrue(c.Admit(4) == ChainOrder::Verdict::Refused, L"a late N after N+1: refused, never published");
			c.Published(4);   // an out-of-order publish never moves the tail backwards
			Assert::AreEqual(uint64_t(5), c.Last());
		}

		TEST_METHOD(ChainJobsRunInOrderWithOneCountedStartAndOneCountedGap)
		{
			Rig r(ChainRegistry(), OneConsumer(kChain), 2);
			LaneRunner run(r.table, &r.ind, []() { return uint64_t(0); });
			FillProducer pb(kChainBase), pc(kChain);
			run.Register(&pb);
			run.Register(&pc);
			run.SetBuffers([&r](ProductId p, int slot) { return r.bufs[r.IndexOf(p)].Ring(size_t(slot)); },
				[&r](ProductId p, uint64_t seq, int live) -> const uint8_t* {
					const size_t i = r.IndexOf(p);
					return live >= 0 ? r.bufs[i].Live(size_t(live)) : r.bufs[i].Ring(r.Set(p).SlotOf(seq));
				},
				[&r](ProductId p) { return r.bufs[r.IndexOf(p)].Bytes(); });
			for (uint64_t s = 0; s < 8; ++s)
				run.OnSourceFrame(s);
			auto drive = [&](ProductId p) {
				for (int i = 0; i < 20; ++i) {
					const StepOutcome o = run.Step(p, 1000);
					if (o == StepOutcome::Published || o == StepOutcome::WaitingInputs || o == StepOutcome::WaitingSlot
						|| o == StepOutcome::WaitingSource || o == StepOutcome::Late)
						return o;
				}
				return StepOutcome::Failed;
			};
			for (uint64_t s = 0; s < 3; ++s) {
				Assert::IsTrue(drive(kChainBase) == StepOutcome::Published);
				Assert::IsTrue(drive(kChain) == StepOutcome::Published);
				r.Resolve(s);   // the render seals and releases (frees the slots for the later claims)
				r.table.ReleaseAfter(s);
			}
			Assert::AreEqual(uint64_t(1), run.Counters(kChain).chainCarryForward.load(), L"frame 0: the chain start");
			Assert::AreEqual(1, pc.reducedJobs);
			// A skipped range: the lane resumes at frame 6 (a drop, a seek): the gap is declared, not silent.
			run.SetSkipBefore(6);
			Assert::IsTrue(drive(kChainBase) == StepOutcome::Published);
			Assert::IsTrue(drive(kChain) == StepOutcome::Published);
			Assert::AreEqual(uint64_t(2), run.Counters(kChain).chainCarryForward.load());
			Assert::AreEqual(2, pc.reducedJobs);
			// And the seal accepts the carried-forward frame (the empty self ancestor is declared).
			const auto& res = r.Resolve(6);
			const ProductFrameResult& f = r.Result(res, kChain);
			Assert::IsTrue(f.seal.reason == SealReason::Accepted && f.final == SealOutcome::Sealed);
			Assert::AreEqual(uint64_t(2), r.Set(kChain).Counters().chainCarryForward.load(), L"sealed carry-forwards: start + gap");
			Assert::IsTrue(r.Set(kChain).Read(6).header->chainReduced);
		}

		TEST_METHOD(AnUndeclaredHoleInTheChainIsRejectedAtTheSeal)
		{
			Rig r(ChainRegistry(), OneConsumer(kChain), 2);
			r.Lane(kChainBase, 2);
			Assert::IsTrue(r.Lane(kChain, 2, true), L"frame 1 never published; the flag is tampered off");
			const auto& res = r.Resolve(2);
			const ProductFrameResult& f = r.Result(res, kChain);
			Assert::IsTrue(f.seal.outcome == SealOutcome::NeedsLive, L"not accepted without the declaration");
			Assert::IsTrue(f.seal.reason == SealReason::AncestorGone || f.seal.reason == SealReason::AncestryIncomplete
				|| f.seal.reason == SealReason::AncestorInvalid);
		}

		TEST_METHOD(WithoutTheChainDeclarationAMissingSelfInputStillWaitsAsToday)
		{
			Rig r(ChainRegistry(false), OneConsumer(kChain), 2);
			r.Lane(kChainBase, 2);
			Assert::IsFalse(r.Lane(kChain, 2), L"no chain: the lag-1 self input is required (today's behaviour)");
		}

		TEST_METHOD(ALateChainStartLiveFillsInTheReducedFormNotUnavailable)
		{
			Rig r(ChainRegistry(), OneConsumer(kChain), 2);
			r.Lane(kChainBase, 0);   // no lane result for the chain at frame 0
			const auto& res = r.Resolve(0);
			const ProductFrameResult& f = r.Result(res, kChain);
			Assert::IsTrue(f.liveFilled && f.final == SealOutcome::Sealed);
			Assert::IsTrue((f.missingInputs & 2u) != 0u, L"the self lag input is the missing one");
			Assert::IsTrue(r.Set(kChain).Read(0).header->prov == Provenance::LiveFallback);
		}

		TEST_METHOD(TheSealRejectsAChainCarryForwardWhenThePredecessorIsValid)
		{
			Rig r(ChainRegistry(), OneConsumer(kChain), 2);
			r.Lane(kChainBase, 0);
			r.Lane(kChainBase, 1);
			Assert::IsTrue(r.Lane(kChain, 0));
			r.Resolve(0);   // chain(0) is Sealed: a valid predecessor
			Assert::IsTrue(r.Lane(kChain, 1, false, true));
			const auto& res = r.Resolve(1);
			const ProductFrameResult& f = r.Result(res, kChain);
			Assert::IsTrue(f.seal.outcome == SealOutcome::NeedsLive && f.seal.reason == SealReason::AncestryIncomplete);
			Assert::IsTrue(f.liveFilled && f.missingInputs == 0u, L"made in full by the live fill, not reduced");
			Assert::IsTrue(r.Set(kChain).Read(1).header->prov == Provenance::LiveRender);
		}

		TEST_METHOD(ATransientPredecessorIsWaitedForNotCarriedForward)
		{
			Rig r(ChainRegistry(), OneConsumer(kChain), 2);
			r.Lane(kChainBase, 0);
			r.Lane(kChainBase, 1);
			// chain(0): rejected by the seal and not live-filled yet (the render will fill it): content may still come.
			Assert::IsTrue(r.Set(kChain).Seal(0, [](const Header&) { return SealReason::StampMismatch; }).outcome == SealOutcome::NeedsLive);
			Assert::IsTrue(r.Set(kChain).AbsenceOf(0) == SlotSet::Absence::Transient);
			Header scratch;
			LaneInputs pins;
			Assert::IsFalse(r.table.LaneAncestors(kChain, 1, scratch, pins), L"the job waits");
			Assert::IsFalse(scratch.chainReduced);
			// A frame that was never claimed is absent for good: carried forward.
			Assert::IsTrue(r.Set(kChain).AbsenceOf(5) == SlotSet::Absence::Absent);
		}

		TEST_METHOD(AChainWaitingOnARejectedPredecessorIsCountedOncePerFrame)
		{
			Rig r(ChainRegistry(), OneConsumer(kChain), 2);
			r.Lane(kChainBase, 0);
			r.Lane(kChainBase, 1);
			// The live fill of chain(0) is DECLINED: the slot stays Rejected with no content.
			const Stamp st = r.ind.Seal(0);
			const auto& res = r.table.Resolve(0, st, [](const Node& n, uint64_t, int, Header&, uint32_t) { return n.id != kChain; });
			Assert::IsTrue(r.Result(res, kChain).final == SealOutcome::Unavailable
				&& r.Result(res, kChain).finalReason == SealReason::FillDeclined);
			Assert::IsTrue(r.Set(kChain).RejectedAwaitingLive(0));
			Assert::AreEqual(uint64_t(0), r.Set(kChain).Counters().chainWaitRejected.load());
			Header scratch;
			LaneInputs pins;
			for (int poll = 0; poll < 5; ++poll)
				Assert::IsFalse(r.table.LaneAncestors(kChain, 1, scratch, pins), L"the successor job waits");
			Assert::AreEqual(uint64_t(1), r.Set(kChain).Counters().chainWaitRejected.load(), L"one frame waited, not five polls");
			// A frame that was never claimed is Absent, not Rejected: carried forward, nothing counted.
			Assert::IsFalse(r.Set(kChain).RejectedAwaitingLive(5));
			// The same through the seal-only path (no live buffer was ever begun: the NoLiveBuffer shape).
			Rig q(ChainRegistry(), OneConsumer(kChain), 2);
			q.Lane(kChainBase, 0);
			q.Lane(kChainBase, 1);
			q.Set(kChain).Seal(0, [](const Header&) { return SealReason::StampMismatch; });
			Assert::IsFalse(q.table.LaneAncestors(kChain, 1, scratch, pins));
			Assert::AreEqual(uint64_t(1), q.Set(kChain).Counters().chainWaitRejected.load());
		}

		TEST_METHOD(ARealPredecessorIsPinnedNotCarriedForward)
		{
			Rig r(ChainRegistry(), OneConsumer(kChain), 2);
			r.Lane(kChainBase, 0);
			r.Lane(kChainBase, 1);
			Assert::IsTrue(r.Lane(kChain, 0));   // chain start: carried
			r.Resolve(0);                        // the predecessor is sealed: render-valid
			Assert::IsTrue(r.Lane(kChain, 1));   // predecessor present
			Assert::IsTrue(r.Set(kChain).Read(0, true).header->chainReduced);
			Assert::IsFalse(r.Set(kChain).Read(1, true).header->chainReduced);
			Assert::IsTrue(r.Set(kChain).Read(1, true).header->ancestors[1].cgen != 0u);
		}

		TEST_METHOD(AChainJobPinsOnlyARenderValidPredecessorAndTheWaitIsCounted)
		{
			Rig r(ChainRegistry(), OneConsumer(kChain), 2);
			r.Lane(kChainBase, 0);
			r.Lane(kChainBase, 1);
			Assert::IsTrue(r.Lane(kChain, 0));
			Assert::IsTrue(r.Set(kChain).StateOf(0) == SlotState::Published, L"published, not sealed");
			Header scratch;
			LaneInputs pins;
			for (int poll = 0; poll < 5; ++poll)
				Assert::IsFalse(r.table.LaneAncestors(kChain, 1, scratch, pins), L"a Published predecessor is Transient: the job waits");
			Assert::AreEqual(size_t(0), pins.count, L"nothing stays pinned");
			Assert::IsFalse(scratch.chainReduced, L"waited, not carried forward");
			Assert::AreEqual(uint64_t(1), r.Set(kChain).Counters().chainWaitUnsealed.load(), L"one frame waited, not five polls");
			Assert::AreEqual(uint64_t(0), r.Set(kChain).Counters().chainWaitRejected.load());
			// The pin rule is the chain's: an ordinary reader (and a lead reader) may still pin the Published content.
			AncestorRef ref;
			int live = -1;
			Assert::IsFalse(r.Set(kChain).PinRef(0, &ref, &live, true), L"render-valid only: refused");
			Assert::IsTrue(r.Set(kChain).PinRef(0, &ref, &live), L"the default pin still takes Published content");
			r.Set(kChain).Unpin(0, live);
			r.Resolve(0);
			Assert::IsTrue(r.Set(kChain).PinRef(0, &ref, &live, true), L"sealed: pinnable");
			r.Set(kChain).Unpin(0, live);
			Assert::IsTrue(r.Lane(kChain, 1), L"the wait ends at the seal");
			Assert::IsFalse(r.Set(kChain).Read(1, true).header->chainReduced);
		}

		TEST_METHOD(AChainRecoversFromOneRejectionWithoutACascade)
		{
			Rig r(ChainRegistry(), OneConsumer(kChain), 2);
			std::vector<bool> accepted;
			std::vector<bool> liveFilled;
			r.Lane(kChainBase, 0);
			for (uint64_t s = 0; s < 8; ++s) {
				Assert::IsTrue(r.Lane(kChain, s), L"the chain job runs once its predecessor is sealed or live");
				if (s == 3)
					r.ind.Advance(VpIndicator::kFull, Cause::RendererReset, 3);   // frame 3 was made under the old stamp: rejected at its seal
				r.Lane(kChainBase, s + 1);
				// The lane tries to run one frame ahead of the seal: it must wait (the predecessor is only Published).
				Header scratch;
				LaneInputs pins;
				Assert::IsFalse(r.table.LaneAncestors(kChain, s + 1, scratch, pins), L"no chain job ahead of the predecessor's seal");
				Assert::AreEqual(size_t(0), pins.count);
				const auto& res = r.Resolve(s);
				const ProductFrameResult& f = r.Result(res, kChain);
				accepted.push_back(f.seal.reason == SealReason::Accepted);
				liveFilled.push_back(f.liveFilled);
				Assert::IsTrue(f.final == SealOutcome::Sealed, L"every frame has valid content");
				r.table.ReleaseAfter(s);
			}
			for (uint64_t s = 0; s < 8; ++s) {
				if (s == 3) {
					Assert::IsFalse(accepted[3]);
					Assert::IsTrue(liveFilled[3], L"the rejected frame is live-filled once");
				} else {
					Assert::IsTrue(accepted[s] && !liveFilled[s], L"no cascade: the next frame (and every later one) is accepted from the lane");
				}
			}
			Assert::AreEqual(uint64_t(1), r.Set(kChain).Counters().live.load(), L"exactly one live fill of the chain product");
			Assert::AreEqual(uint64_t(8), r.Set(kChain).Counters().chainWaitUnsealed.load(), L"each waiting frame is visible, once");
		}

		TEST_METHOD(TheCatalogChainProductsAreMadeByTheLaneFromFrameOne)
		{
			const Registry reg = CatalogChainRegistry();
			CatalogChainRuns(reg, kTdBlocks, false);
			// WAIVER-15D-P16: P16 declares no self read (15d J5), so it is not a chain; its lane job is a plain one (made above for P15's reads).
			Assert::IsFalse(reg.Get(kCodingEvidence).orderedChain, L"coding_evidence reads no history today (15d J5): not an ordered chain");
			CatalogChainRuns(reg, kQualityPatternCausal, false);
			CatalogChainRuns(reg, kQualityPattern, true);
			// The full catalog (nothing stripped) validates with every chain declared.
			Assert::IsTrue(SkeletonProducts().Validate());
		}

		TEST_METHOD(ALiveFillThatReadAPublishedLeadAncestorIsCountedWhenThatAncestorIsRejectedLater)
		{
			Rig r(LeadRegistry(), OneConsumer(kLeadReader), 4);
			for (uint64_t s = 0; s < 4; ++s)
				r.Lane(kBase, s);   // base(2) Published; no reader lane result for frame 0: the reader is live-filled from it
			const auto& res = r.Resolve(0);
			const ProductFrameResult& f = r.Result(res, kLeadReader);
			Assert::IsTrue(f.liveFilled && f.missingInputs == 0u, L"the live fill used the Published lead ancestor");
			Assert::AreEqual(uint64_t(0), r.Set(kBase).Counters().leadLaterRejected.load());
			r.ind.Advance(VpIndicator::kFull, Cause::RendererReset, 2);   // base(2) turns stale after the live fill used it
			r.Resolve(1);
			r.Resolve(2);
			Assert::AreEqual(uint64_t(1), r.Set(kBase).Counters().leadLaterRejected.load(), L"the live fill marked the lead ancestor: the residual risk is visible");
		}

		// ---- declaration overflow fails closed (also in Release, where the assert is compiled out) ----

		TEST_METHOD(AnInputOverflowIsRejectedByTheRegistryWithAPlainReason)
		{
			std::vector<ProductDecl> d = ManyInputsRegistry().All();
			ProductDecl& sink = d[kSources];
			Assert::IsFalse(sink.overflow, L"exactly the limit is not an overflow");
			Assert::IsTrue(Registry(d).Validate());
#ifdef NDEBUG   // the helper asserts in a Debug build; in Release it must set the flag, not drop the read silently
			detail::AddInput(sink, ProductId(0), 0);
			Assert::IsTrue(sink.overflow);
			Assert::AreEqual(size_t(kMaxInputs), size_t(sink.inputCount), L"the extra read was not recorded");
#else
			sink.overflow = true;
#endif
			const char* why = "";
			Assert::IsFalse(Registry(d).Validate(&why));
			Assert::IsTrue(Has(why, "more inputs"));
			const Graph g = BuildGraph(Registry(d), OneConsumer(ProductId(kSources)), Rig::MakeSettings(1));
			Assert::IsFalse(g.valid);
			Assert::IsTrue(Has(g.error, "more inputs"));
			// A look-ahead overflow too.
			d = ManyInputsRegistry().All();
#ifdef NDEBUG
			detail::AddLead(d[kSources], ProductId(0), 1);
			Assert::IsTrue(d[kSources].overflow);
#else
			d[kSources].overflow = true;
#endif
			Assert::IsFalse(Registry(d).Validate());
		}

		TEST_METHOD(AConsumerOverflowFailsTheGraphWithAPlainReason)
		{
			ConsumerDecl c;
			c.id = 1;
			c.name = "greedy";
			for (size_t i = 0; i < kMaxConsumes; ++i)
				AddConsume(c, kBase);
			Assert::IsFalse(c.overflow, L"exactly the limit is not an overflow");
			Assert::IsTrue(BuildGraph(LeadRegistry(), std::vector<ConsumerDecl>(1, c), Rig::MakeSettings(2)).valid);
#ifdef NDEBUG
			AddConsume(c, kBase);
			Assert::IsTrue(c.overflow);
			Assert::AreEqual(size_t(kMaxConsumes), size_t(c.count), L"the extra read was not recorded");
#else
			c.overflow = true;
#endif
			const Graph g = BuildGraph(LeadRegistry(), std::vector<ConsumerDecl>(1, c), Rig::MakeSettings(2));
			Assert::IsFalse(g.valid);
			Assert::IsTrue(Has(g.error, "more reads"));
		}

		TEST_METHOD(AnOverflowedDeclarationMakesTheLaneUnavailableAndSaysSo)
		{
			std::vector<ProductDecl> d = ManyInputsRegistry().All();
#ifdef NDEBUG
			detail::AddInput(d[kSources], ProductId(0), 0);
#else
			d[kSources].overflow = true;
#endif
			Indicator ind(9, 256);
			AnalysisLane lane(&ind, []() { return uint64_t(0); });
			LaneSettings ls;
			ls.mode = LaneSettings::Mode::On;
			TierInput tier;
			tier.framePeriodMs = 40.0;
			lane.Configure(ls, Registry(d), OneConsumer(ProductId(kSources)), Rig::MakeSettings(1), BigCard(1ull << 30), tier, 0, false);
			Assert::IsFalse(lane.Active());
			bool shown = false;
			for (const FallbackCatalog::Decision& f : lane.Fallbacks())
				shown = shown || (f.engaged && Has(f.reason, "more inputs"));
			Assert::IsTrue(shown, L"the reason reaches the Fallbacks list (Config status)");
			Assert::IsTrue(Has(lane.StatusLines().front(), "more inputs"));
		}

		// ---- single store (W1-RES) ----

		TEST_METHOD(ASingleStoreIsValidatedAndCopiedToTheNode)
		{
			using namespace VpIndicator;
			std::vector<ProductDecl> d;
			ProductDecl store = detail::Make(0, "store", "single store", Backend::Cpu, 0, Tier::T0, Bit(kFull), 0);
			store.singletonStore = true;
			store.size.fixedBytes = 64;
			d.push_back(store);
			ProductDecl reader = detail::Make(1, "reader", "store reader", Backend::Cpu, 0, Tier::T0, Bit(kFull), 0);
			detail::AddInput(reader, 0, 1);
			reader.size.fixedBytes = 64;
			d.push_back(reader);
			Assert::IsTrue(Registry(d).Validate());
			const Graph g = BuildGraph(Registry(d), OneConsumer(1), Rig::MakeSettings(1));
			Assert::IsTrue(g.valid);
			Assert::IsTrue(g.Find(0)->singletonStore);
			Assert::IsFalse(g.Find(1)->singletonStore);
			Assert::AreEqual(1, int(g.Find(0)->history), L"depth stays max(0, largest lag read)");
			Assert::AreEqual(1, int(g.Find(0)->historyMin), L"never governed: no shedding below the lag");

			const char* why = "";
			std::vector<ProductDecl> bad = d;
			bad[0].history = 2;
			Assert::IsFalse(Registry(bad).Validate(&why));
			Assert::IsTrue(Has(why, "single-store"));
			bad = d;
			bad[0].historyFloor = 0;
			Assert::IsFalse(Registry(bad).Validate(&why));
			Assert::IsTrue(Has(why, "single-store"));
			bad = d;
			detail::AddInput(bad[0], 0, 1);
			Assert::IsFalse(Registry(bad).Validate(&why));
			Assert::IsTrue(Has(why, "single-store"));
		}

		TEST_METHOD(ASingleStoreIsATwoBufferPingPongWithoutALivePool)
		{
			GraphSettings gs = Rig::MakeSettings(4);
			gs.renderAhead = 3;
			gs.laneJobsInFlight = 2;
			const Graph g = BuildGraph(SingleStoreRegistry(), OneConsumer(kStoreReader), gs);
			Assert::IsTrue(g.valid);
			const Node* store = g.Find(kStore);
			Assert::IsNotNull(store);
			Assert::AreEqual(int(kSingletonStoreBuffers), int(store->ring), L"ring = 2 whatever R and L are");
			Assert::AreEqual(0, int(store->livePool), L"lane-only: no live pool");
			Assert::AreEqual(1, int(store->history), L"depth stays the largest lag read");
			Assert::AreEqual(store->bufferBytes * 2u, store->ringBytes, L"2x the store");
			Assert::AreEqual(uint64_t(0), store->liveBytes);
			Assert::IsTrue(g.Find(kStoreReader)->ring > 2u, L"an ordinary product keeps its R / L ring");
			// The slot table follows the node: no live buffer exists.
			SlotTable t(g);
			Assert::AreEqual(2, int(t.Find(kStore)->Ring()));
			Assert::AreEqual(0, int(t.Find(kStore)->LivePool()));
			Assert::AreEqual(-1, t.Find(kStore)->BeginLive(0), L"nothing to begin");
			// Different R and L: the same two buffers.
			gs.renderAhead = 0;
			gs.laneLead = 1;
			Assert::AreEqual(2, int(BuildGraph(SingleStoreRegistry(), OneConsumer(kStoreReader), gs).Find(kStore)->ring));
		}

		TEST_METHOD(AnAbsentSingleStoreFrameIsUnavailableAndTheReaderRunsItsOwnFallback)
		{
			Rig r(SingleStoreRegistry(), OneConsumer(kStoreReader), 2);
			const auto& res0 = r.Resolve(0);   // the lane made nothing: there is no live fill for a store
			const ProductFrameResult& s0 = r.Result(res0, kStore);
			Assert::IsTrue(s0.final == SealOutcome::Unavailable && s0.finalReason == SealReason::NoLiveBuffer && !s0.liveFilled);
			Assert::AreEqual(uint64_t(0), r.Set(kStore).Counters().noLiveBuffer.load(), L"not a pool shortage: there is no pool");
			const ProductFrameResult& rd0 = r.Result(res0, kStoreReader);
			Assert::IsTrue(rd0.liveFilled && (rd0.missingInputs & 1u) != 0u, L"frame 0: no lag-1 store at all");
			r.table.ReleaseAfter(0);   // the render is done with frame 0: the reader's single live buffer is free for frame 1
			const auto& res1 = r.Resolve(1);
			const ProductFrameResult& rd1 = r.Result(res1, kStoreReader);
			Assert::IsTrue(rd1.liveFilled && (rd1.missingInputs & 1u) != 0u, L"frame 1: the store of frame 0 was never made: the declared reduced form");
			Assert::IsTrue(r.Set(kStoreReader).Read(1).header->prov == Provenance::LiveFallback, L"visible, never a full result");
		}

		TEST_METHOD(ASingleStoreProducerWaitsWhileALagOneReaderPinsItsSlotAndTheWaitIsCounted)
		{
			Rig r(SingleStoreRegistry(), OneConsumer(kStoreReader), 2);
			Assert::IsTrue(r.Lane(kStore, 0));
			r.Resolve(0);
			Assert::IsTrue(r.Lane(kStore, 1));
			// A lag-1 reader job at frame 1 holds store(0) (slot 0) through its whole job.
			Header readerHdr;
			LaneInputs held;
			Assert::IsTrue(r.table.LaneAncestors(kStoreReader, 1, readerHdr, held));
			Assert::AreEqual(size_t(1), held.count);
			r.Resolve(1);
			r.table.ReleaseAfter(1);   // the render is done with frame 0 (history 1): the slot is released, the lane reader is not
			// The producer's job for frame 2 uses the slot of frame 0.
			LaneRunner run(r.table, &r.ind, []() { return uint64_t(0); });
			FillProducer ps(kStore);
			run.Register(&ps);
			for (uint64_t s = 0; s < 3; ++s)
				run.OnSourceFrame(s);
			for (int poll = 0; poll < 4; ++poll)
				Assert::IsTrue(run.Step(kStore, 1000) == StepOutcome::WaitingSlot, L"waits (Transient) while the reader pins the slot");
			Assert::AreEqual(uint64_t(1), r.Set(kStore).Counters().writeWaitPinned.load(), L"counted once per job, not per poll");
			held.Unpin();
			StepOutcome o = StepOutcome::Failed;
			for (int i = 0; i < 10 && o != StepOutcome::Published; ++i)
				o = run.Step(kStore, 1000);
			Assert::IsTrue(o == StepOutcome::Published, L"the wait ends when the reader lets go");
			Assert::AreEqual(uint64_t(1), r.Set(kStore).Counters().writeWaitPinned.load());
		}

		TEST_METHOD(ASingleStoreAcceptsOnlyLagZeroOrOneReaders)
		{
			std::vector<ProductDecl> d = SingleStoreRegistry().All();
			Assert::IsTrue(Registry(d).Validate());
			detail::AddInput(d[kStoreReader], kStore, 0);   // lag 0 is fine too
			Assert::IsTrue(Registry(d).Validate());
			d = SingleStoreRegistry().All();
			d[kStoreReader].inputs[0].lag = 2;
			const char* why = "";
			Assert::IsFalse(Registry(d).Validate(&why));
			Assert::IsTrue(Has(why, "single-store") && Has(why, "lag"));
			// A consumer reading it deeper than lag 1 fails the graph with the same plain reason.
			ConsumerDecl c;
			c.id = 1;
			c.name = "deep reader";
			AddConsume(c, kStore, 2);
			const Graph g = BuildGraph(SingleStoreRegistry(), std::vector<ConsumerDecl>(1, c), Rig::MakeSettings(2));
			Assert::IsFalse(g.valid);
			Assert::IsTrue(Has(g.error, "single-store"));
			Assert::IsTrue(g.errorProduct == kStore);
			ConsumerDecl ok;
			ok.id = 1;
			ok.name = "lag 1 reader";
			AddConsume(ok, kStore, 1);
			Assert::IsTrue(BuildGraph(SingleStoreRegistry(), std::vector<ConsumerDecl>(1, ok), Rig::MakeSettings(2)).valid);
			// No lane, no live fill: a render-only store would have no storage at all.
			d = SingleStoreRegistry().All();
			d[kStore].backend = Backend::RenderOnly;
			Assert::IsFalse(Registry(d).Validate(&why));
			Assert::IsTrue(Has(why, "single-store") && Has(why, "lane"));
		}

		// ---- budget-governed history ----

		TEST_METHOD(RegistryRejectsAHistoryFloorAboveTheFullHistory)
		{
			std::vector<ProductDecl> d = HistoryRegistry().All();
			d[0].historyFloor = 5;
			const char* why = "";
			Assert::IsFalse(Registry(d).Validate(&why));
			Assert::IsTrue(Has(why, "history floor"));
		}

		TEST_METHOD(AFixedHistoryProductIsNeverShed)
		{
			HistRig h(false);
			const TierPlan big = h.Plan(1ull << 30);
			const TierPlan tiny = h.Plan(64ull << 20);
			Assert::IsTrue(tiny.historyCaps.empty());
			Assert::AreEqual(4, int(tiny.Find(kHist)->historyGranted));
			Assert::IsTrue(big.historyCaps.empty());
		}

		TEST_METHOD(TheGovernorGrantsFullHistoryWhenItFits)
		{
			HistRig h;
			const TierPlan p = h.Plan(1ull << 30);
			Assert::IsTrue(p.historyCaps.empty());
			Assert::AreEqual(4, int(p.Find(kHist)->historyGranted));
			Assert::IsFalse(p.Find(kHist)->historyReduced);
			Assert::IsTrue(p.Laned(kHist));
		}

		TEST_METHOD(TheGovernorShedsHistoryInStepsAndSaysSo)
		{
			HistRig h;
			// Sweep the budget down: the lane drops first (lossless), then history steps 4 -> 1, monotonically.
			int last = 4;
			bool sawMiddle = false, sawFloor = false, sawLaneDrop = false;
			for (uint64_t mb = 400; mb >= 8; mb -= 4) {
				const TierPlan p = h.Plan(mb << 20);
				const TierEntry* e = p.Find(kHist);
				Assert::IsNotNull(e);
				Assert::IsTrue(int(e->historyGranted) <= last, L"history never grows as the budget shrinks");
				last = int(e->historyGranted);
				Assert::IsTrue(e->historyGranted >= 1);
				sawLaneDrop = sawLaneDrop || (!p.Laned(kHist) && e->historyGranted == 4);
				if (e->historyGranted > 1 && e->historyGranted < 4)
					sawMiddle = true;
				if (e->historyGranted == 1)
					sawFloor = true;
				if (e->historyReduced) {
					Assert::IsTrue(p.historyCaps.size() == 1 && p.historyCaps[0].id == kHist
						&& p.historyCaps[0].history == e->historyGranted);
					Assert::IsFalse(p.Laned(kHist), L"history is shed after the lossless lane drop");
					Assert::IsTrue(Has(p.notice, "past frames of history"), L"visible, never silent");
				} else {
					Assert::IsTrue(p.historyCaps.empty());
				}
			}
			Assert::IsTrue(sawLaneDrop && sawMiddle && sawFloor);
		}

		TEST_METHOD(TheGraphIsBuiltWithTheGrantAndListsTheReducedNode)
		{
			HistRig h;
			GraphSettings gs = h.gs;
			const Graph full = BuildGraph(h.reg, h.consumers, gs);
			Assert::AreEqual(4, int(full.Find(kHist)->history));
			Assert::IsTrue(full.HistoryReducedNodes().empty());
			HistoryCap cap;
			cap.id = kHist;
			cap.history = 2;
			gs.historyCaps.push_back(cap);
			const Graph cut = BuildGraph(h.reg, h.consumers, gs);
			const Node* n = cut.Find(kHist);
			Assert::AreEqual(2, int(n->history));
			Assert::AreEqual(4, int(n->historyFull));
			Assert::AreEqual(1, int(n->historyMin));
			Assert::AreEqual(int(full.Find(kHist)->ring) - 2, int(n->ring), L"ring and live pool shrink by the shed frames");
			Assert::AreEqual(int(full.Find(kHist)->livePool) - 2, int(n->livePool));
			Assert::AreEqual(size_t(1), cut.HistoryReducedNodes().size());
			// A cap below the floor is clamped; a cap above the full depth is clamped.
			gs.historyCaps[0].history = 0;
			Assert::AreEqual(1, int(BuildGraph(h.reg, h.consumers, gs).Find(kHist)->history));
			gs.historyCaps[0].history = 9;
			Assert::AreEqual(4, int(BuildGraph(h.reg, h.consumers, gs).Find(kHist)->history));
			// A rebuild is triggered by a changed grant, and only by that.
			GraphSettings a = h.gs, b = h.gs;
			b.historyCaps.push_back(cap);
			const VpIndicator::Stamp st;
			Assert::AreEqual(uint32_t(kRebuildHistory),
				RebuildReasons(KeyOf(st, a, h.consumers), KeyOf(st, b, h.consumers), false));
		}

		TEST_METHOD(AReaderLagKeepsTheHistoryItReadsEvenAtTheFloor)
		{
			// A consumer reading the product at lag 3 pins the depth at 3 whatever the governor grants.
			HistRig h;
			h.consumers[0].count = 0;
			AddConsume(h.consumers[0], kHist, 3);
			GraphSettings gs = h.gs;
			HistoryCap cap;
			cap.id = kHist;
			cap.history = 1;
			gs.historyCaps.push_back(cap);
			const Graph g = BuildGraph(h.reg, h.consumers, gs);
			Assert::AreEqual(3, int(g.Find(kHist)->history));
			Assert::AreEqual(3, int(g.Find(kHist)->historyMin));
		}

		TEST_METHOD(TheAnalysisLaneAppliesTheGrantAndShowsIt)
		{
			Indicator ind(9, 256);
			AnalysisLane lane(&ind, []() { return uint64_t(0); });
			HistRig h;
			LaneSettings ls;
			ls.mode = LaneSettings::Mode::On;
			TierInput tier;
			tier.framePeriodMs = 40.0;
			// Full history: no grant.
			lane.Configure(ls, h.reg, h.consumers, h.gs, BigCard(1ull << 30), tier, 0, false);
			Assert::IsTrue(lane.Active());
			Assert::AreEqual(4, int(lane.State()->graph.Find(kHist)->history));
			// A card with room for little: the grant caps the history and the graph is rebuilt with it.
			AnalysisLane lane2(&ind, []() { return uint64_t(0); });
			lane2.Configure(ls, h.reg, h.consumers, h.gs, BigCard(30ull << 20), tier, 0, false);
			Assert::IsTrue(lane2.Active());
			const Node* n = lane2.State()->graph.Find(kHist);
			Assert::IsTrue(n->history < n->historyFull, L"the lane built the graph with the granted depth");
			bool shown = false;
			for (const std::string& l : lane2.StatusLines())
				shown = shown || Has(l, "past frames of history");
			Assert::IsTrue(shown, L"the reduced history is on the status lines");
			// The same Configure again keeps the graph (no flapping on the grant).
			const uint32_t rebuilds = lane2.Rebuilds();
			Assert::AreEqual(uint32_t(0), lane2.Configure(ls, h.reg, h.consumers, h.gs, BigCard(30ull << 20), tier, 0, false));
			Assert::AreEqual(rebuilds, lane2.Rebuilds());
		}

		// ---- S2: a lead read of an ordered chain is a visible WARNING, never a reject ----

		TEST_METHOD(ALeadReadOfAnOrderedChainIsAWarningNotAReject)
		{
			const char* why = "";
			std::string warning = "stale";
			// No chain behind the lead: no warning.
			Assert::IsTrue(LeadRegistry().Validate(&why, &warning));
			Assert::IsTrue(warning.empty(), L"the out is cleared and stays empty");
			Assert::IsTrue(LeadRegistry().LeadChainReads().empty());
			// The base is an ordered chain: the registry stays VALID and says what happens to the reader.
			const Registry chain = LeadOfChainRegistry();
			Assert::IsTrue(chain.Validate(&why, &warning), L"a warning never rejects");
			Assert::IsTrue(Has(warning, "lead_reader -> base (lead 2): lead read of an ordered chain: reader live-fills its reduced form"));
			Assert::IsTrue(Has(warning, kLeadChainWarning));
			Assert::IsTrue(chain.Validate(&why), L"the original one-argument form is unchanged");
			const std::vector<LeadChainRead> reads = chain.LeadChainReads();
			Assert::AreEqual(size_t(1), reads.size());
			Assert::AreEqual(int(kLeadReader), int(reads[0].reader));
			Assert::AreEqual(int(kBase), int(reads[0].chain));
			Assert::AreEqual(2, int(reads[0].lead));
			// The catalog: quality_pattern still reads coding_evidence at lead 1 and 2, but coding_evidence is no longer an ordered chain
			// (WAIVER-15D-P16, 15d J5: its fill reads no history), so the catalog has no lead read of a chain and no warning.
			const Registry cat = SkeletonProducts();
			std::string catWarning = "stale";
			Assert::IsTrue(cat.Validate(&why, &catWarning));
			Assert::IsTrue(cat.LeadChainReads().empty(), L"no catalog product reads an ordered chain at a lead (15d J5)");
			Assert::IsTrue(catWarning.empty(), L"so the catalog has no lead-chain warning");
		}

		TEST_METHOD(TheGraphKeepsTheEffectiveLeadChainReadsAndNothingIsRejected)
		{
			const Registry reg = LeadOfChainRegistry();
			for (uint8_t laneLead : { uint8_t(4), uint8_t(2) }) {
				const Graph g = BuildGraph(reg, OneConsumer(kLeadReader), Rig::MakeSettings(laneLead));
				Assert::IsTrue(g.valid, L"never a reject");
				Assert::AreEqual(size_t(1), g.leadChainReads.size());
				Assert::AreEqual(int(laneLead == 4 ? 2 : 1), int(g.leadChainReads[0].lead), L"the effective lead (the lane lead caps it)");
				Assert::IsTrue(Has(g.leadChainWarning, "lead_reader -> base"));
				Assert::IsTrue(Has(g.leadChainWarning, kLeadChainWarning));
			}
			// Lane lead 1: the queue supplies no lead, the reader resolves to its causal substitute: no lead read, no warning.
			const Graph shortQueue = BuildGraph(reg, OneConsumer(kLeadReader), Rig::MakeSettings(1));
			Assert::IsTrue(shortQueue.valid);
			Assert::IsTrue(shortQueue.leadChainReads.empty() && shortQueue.leadChainWarning.empty());
			// A graph without the reader has none either.
			const Graph none = BuildGraph(reg, OneConsumer(kBase), Rig::MakeSettings(4));
			Assert::IsTrue(none.valid && none.leadChainReads.empty() && none.leadChainWarning.empty());
			// The catalog's own quality_pattern: coding_evidence is not a chain (WAIVER-15D-P16, 15d J5), so no warning with the lead supplied
			// either, nor through the causal form.
			const Registry cat = SkeletonProducts();
			const Graph withLead = BuildGraph(cat, OneConsumer(kQualityPattern), Rig::MakeSettings(4));
			Assert::IsTrue(withLead.valid);
			Assert::IsTrue(withLead.leadChainReads.empty() && withLead.leadChainWarning.empty(), L"no lead read of a chain in the catalog");
			const Graph causal = BuildGraph(cat, OneConsumer(kQualityPattern), Rig::MakeSettings(1));
			Assert::IsTrue(causal.valid && causal.leadChainWarning.empty());
		}

		TEST_METHOD(TheAnalysisLaneShowsTheLeadChainWarningOnStatusAndFallbacks)
		{
			Indicator ind(9, 256);
			AnalysisLane lane(&ind, []() { return uint64_t(0); });
			LaneSettings ls;
			ls.mode = LaneSettings::Mode::On;
			TierInput tier;
			tier.framePeriodMs = 40.0;
			lane.Configure(ls, LeadOfChainRegistry(), OneConsumer(kLeadReader), Rig::MakeSettings(4), BigCard(1ull << 30), tier, 0, false);
			Assert::IsTrue(lane.Active(), L"the warning does not stop the lane");
			bool line = false;
			for (const std::string& l : lane.StatusLines())
				line = line || (Has(l, "Analysis warning:") && Has(l, kLeadChainWarning));
			Assert::IsTrue(line, L"on the status lines (Ctrl+I)");
			bool entry = false;
			for (const FallbackCatalog::Decision& d : lane.Fallbacks())
				entry = entry || (d.id == "skeleton_lead_chain" && d.engaged && Has(d.reason, "lead_reader -> base"));
			Assert::IsTrue(entry, L"and on the Fallbacks list");
			// Without a lead read nothing is added to either.
			AnalysisLane quiet(&ind, []() { return uint64_t(0); });
			quiet.Configure(ls, LeadOfChainRegistry(), OneConsumer(kBase), Rig::MakeSettings(4), BigCard(1ull << 30), tier, 0, false);
			Assert::IsTrue(quiet.Active());
			for (const std::string& l : quiet.StatusLines())
				Assert::IsFalse(Has(l, "Analysis warning:"));
			for (const FallbackCatalog::Decision& d : quiet.Fallbacks())
				Assert::IsFalse(d.id == "skeleton_lead_chain");
		}

		// ---- S2: a Rejected single-store frame makes its readers wait: counted, once per reader frame, and shown ----

		TEST_METHOD(AReaderWaitingOnARejectedSingleStoreFrameIsCountedOncePerFrame)
		{
			Rig r(SingleStoreRegistry(), OneConsumer(kStoreReader), 2);
			Assert::IsTrue(r.Lane(kStore, 0));
			// The seal REFUSES store(0): it is Rejected and a store has no live fill, so the frame never gets content.
			Assert::IsTrue(r.Set(kStore).Seal(0, [](const Header&) { return SealReason::StampMismatch; }).outcome == SealOutcome::NeedsLive);
			Assert::IsTrue(r.Set(kStore).RejectedAwaitingLive(0));
			Assert::AreEqual(uint64_t(0), r.Set(kStore).Counters().storeWaitRejected.load());
			Header scratch;
			LaneInputs pins;
			for (int poll = 0; poll < 5; ++poll)
				Assert::IsFalse(r.table.LaneAncestors(kStoreReader, 1, scratch, pins), L"the lag-1 reader job waits");
			Assert::AreEqual(size_t(0), pins.count, L"nothing stays pinned");
			Assert::AreEqual(uint64_t(1), r.Set(kStore).Counters().storeWaitRejected.load(), L"one reader frame waited, not five polls");
			Assert::AreEqual(uint64_t(0), r.Set(kStore).Counters().chainWaitRejected.load(), L"not a chain wait");
			// Another reader frame is counted again (frame 2 reads store(1): make store(1) Rejected too).
			Assert::IsTrue(r.Lane(kStore, 1));
			Assert::IsTrue(r.Set(kStore).Seal(1, [](const Header&) { return SealReason::StampMismatch; }).outcome == SealOutcome::NeedsLive);
			Assert::IsFalse(r.table.LaneAncestors(kStoreReader, 2, scratch, pins));
			Assert::IsFalse(r.table.LaneAncestors(kStoreReader, 2, scratch, pins));
			Assert::AreEqual(uint64_t(2), r.Set(kStore).Counters().storeWaitRejected.load());
			// A store frame that was simply never made is not Rejected: the reader waits as before, nothing is counted as a rejection.
			Rig q(SingleStoreRegistry(), OneConsumer(kStoreReader), 2);
			Assert::IsFalse(q.table.LaneAncestors(kStoreReader, 1, scratch, pins));
			Assert::AreEqual(uint64_t(0), q.Set(kStore).Counters().storeWaitRejected.load());
			// A healthy sealed store frame is pinned, not counted.
			Rig h(SingleStoreRegistry(), OneConsumer(kStoreReader), 2);
			Assert::IsTrue(h.Lane(kStore, 0));
			h.Resolve(0);
			Assert::IsTrue(h.table.LaneAncestors(kStoreReader, 1, scratch, pins));
			pins.Unpin();
			Assert::AreEqual(uint64_t(0), h.Set(kStore).Counters().storeWaitRejected.load());
		}

		TEST_METHOD(TheStoreReaderWaitIsOnTheAnalysisStatusLines)
		{
			Indicator ind(9, 256);
			AnalysisLane lane(&ind, []() { return uint64_t(0); });
			LaneSettings ls;
			ls.mode = LaneSettings::Mode::On;
			TierInput tier;
			tier.framePeriodMs = 40.0;
			lane.Configure(ls, SingleStoreRegistry(), OneConsumer(kStoreReader), Rig::MakeSettings(2), BigCard(1ull << 30), tier, 0, false);
			Assert::IsTrue(lane.Active());
			for (const std::string& l : lane.StatusLines())
				Assert::IsFalse(Has(l, "held-state reader frames"), L"nothing to show yet");
			const std::shared_ptr<LaneState> st = lane.State();
			const int store = st->IndexOf(kStore);
			Assert::IsTrue(store >= 0);
			st->table->At(size_t(store)).MutableCounters().storeWaitRejected.fetch_add(3, std::memory_order_relaxed);
			bool shown = false;
			for (const std::string& l : lane.StatusLines())
				shown = shown || (Has(l, "3 single-store / held-state reader frames waited on a rejected store frame") && Has(l, "no live fill"));
			Assert::IsTrue(shown, L"shown in plain language");
		}

		// ---- S2 audit: held state is ENFORCED (lag >= 1 readers only, no live pool) ----

		TEST_METHOD(AHeldStateProductIsReadAtLagOneOrMoreAndNeverAtLagZeroOrALead)
		{
			const char* why = "";
			Assert::IsTrue(HeldRegistry(1).Validate(&why), L"lag 1 is the held read");
			Assert::IsTrue(HeldRegistry(2).Validate(&why), L"deeper lags are fine (the history keeps them)");
			Assert::IsFalse(HeldRegistry(0).Validate(&why), L"a lag-0 read is refused");
			Assert::IsTrue(Has(why, "held-state"));
			Assert::IsFalse(HeldRegistry(1, true).Validate(&why), L"a look-ahead read is refused");
			Assert::IsTrue(Has(why, "held-state"));
			// A held-state product needs a lane backend.
			std::vector<ProductDecl> d = HeldRegistry(1).All();
			d[kHeld].backend = Backend::RenderOnly;
			Assert::IsFalse(Registry(d).Validate(&why));
			Assert::IsTrue(Has(why, "held-state"));
			// The graph refuses a CONSUMER at lag 0 with a visible reason and the product named; at lag 1 it builds.
			ConsumerDecl c;
			c.id = 1;
			c.name = "lag zero";
			AddConsume(c, kHeld, 0);
			const Graph bad = BuildGraph(HeldRegistry(1), std::vector<ConsumerDecl>(1, c), Rig::MakeSettings(2));
			Assert::IsFalse(bad.valid);
			Assert::IsTrue(Has(bad.error, "held-state") && Has(bad.error, "lag 0"));
			Assert::AreEqual(int(kHeld), int(bad.errorProduct));
			Assert::AreEqual(std::string("held"), bad.errorProductName);
			Assert::IsTrue(bad.nodes.empty());
			ConsumerDecl ok;
			ok.id = 2;
			ok.name = "lag one";
			AddConsume(ok, kHeld, 1);
			const Graph good = BuildGraph(HeldRegistry(1), std::vector<ConsumerDecl>(1, ok), Rig::MakeSettings(2));
			Assert::IsTrue(good.valid);
			Assert::IsTrue(good.Find(kHeld)->heldState);
			Assert::IsFalse(good.Find(kHeldReader) != nullptr && good.Find(kHeldReader)->heldState);
		}

		TEST_METHOD(AHeldStateProductHasNoLivePoolAndAnAbsentRecordIsUnavailableForItsReader)
		{
			Rig r(HeldRegistry(1), OneConsumer(kHeldReader), 2);
			const Node* held = r.graph.Find(kHeld);
			Assert::IsNotNull(held);
			Assert::IsTrue(held->heldState && !held->singletonStore);
			Assert::AreEqual(0, int(held->livePool), L"no live fill, so no live pool");
			Assert::AreEqual(uint64_t(0), held->liveBytes);
			Assert::IsTrue(int(held->ring) >= int(held->history) + 1, L"the ring keeps its history");
			Assert::AreEqual(0, int(r.table.Find(kHeld)->LivePool()));
			Assert::AreEqual(-1, r.table.Find(kHeld)->BeginLive(0), L"nothing to begin");
			Assert::IsTrue(r.graph.Find(kHeldReader)->livePool > 0u, L"an ordinary product keeps its live pool");
			// Nothing published: the record is Unavailable for the frame (not a pool shortage) and the reader runs its declared reduced form.
			const auto& res0 = r.Resolve(0);
			const ProductFrameResult& h0 = r.Result(res0, kHeld);
			Assert::IsTrue(h0.final == SealOutcome::Unavailable && h0.finalReason == SealReason::NoLiveBuffer && !h0.liveFilled);
			Assert::AreEqual(uint64_t(0), r.Set(kHeld).Counters().noLiveBuffer.load());
			const ProductFrameResult& rd0 = r.Result(res0, kHeldReader);
			Assert::IsTrue(rd0.liveFilled && (rd0.missingInputs & 1u) != 0u, L"visible reduced form, never a full result");
			// A published record is read normally at lag 1.
			Rig q(HeldRegistry(1), OneConsumer(kHeldReader), 2);
			Assert::IsTrue(q.Lane(kHeld, 0));
			q.Resolve(0);
			Assert::IsTrue(q.Lane(kHeldReader, 1), L"the lag-1 reader pins the sealed record");
		}

		// ---- S2 audit: the store wait is counted per (reader, store) pair ----

		TEST_METHOD(TheStoreWaitIsCountedPerReaderAndStorePair)
		{
			Header scratch;
			LaneInputs pins;
			// A healthy, B rejected: reader R pins A and then waits on B. The wait is counted on B only; R2 (A only) runs.
			Rig r(PairRegistry(), PairConsumers(), 2);
			Assert::IsTrue(r.Lane(kPairA, 0));
			r.Resolve(0);
			Assert::IsTrue(r.Set(kPairB).RejectedAwaitingLive(0), L"B(0) was never made: Rejected, no live fill");
			for (int poll = 0; poll < 3; ++poll)
				Assert::IsFalse(r.table.LaneAncestors(kPairR, 1, scratch, pins));
			Assert::AreEqual(size_t(0), pins.count, L"A's pin is released again");
			Assert::AreEqual(uint64_t(1), r.Set(kPairB).Counters().storeWaitRejected.load(), L"once per frame, not per poll");
			Assert::AreEqual(uint64_t(0), r.Set(kPairA).Counters().storeWaitRejected.load(), L"A is healthy: nothing counted");
			Assert::IsTrue(r.table.LaneAncestors(kPairR2, 1, scratch, pins));
			pins.Unpin();
			Assert::AreEqual(uint64_t(0), r.Set(kPairA).Counters().storeWaitRejected.load());
			// Both stores rejected: R waits on A (the first input) and is counted for the (R, A) pair; R2 is a SECOND pair on the same store.
			Rig q(PairRegistry(), PairConsumers(), 2);
			q.Resolve(0);
			Assert::IsTrue(q.Set(kPairA).RejectedAwaitingLive(0) && q.Set(kPairB).RejectedAwaitingLive(0));
			Assert::IsFalse(q.table.LaneAncestors(kPairR, 1, scratch, pins));
			Assert::IsFalse(q.table.LaneAncestors(kPairR, 1, scratch, pins));
			Assert::AreEqual(uint64_t(1), q.Set(kPairA).Counters().storeWaitRejected.load());
			Assert::IsFalse(q.table.LaneAncestors(kPairR2, 1, scratch, pins));
			Assert::AreEqual(uint64_t(2), q.Set(kPairA).Counters().storeWaitRejected.load(), L"two readers of one store are two pairs");
			Assert::AreEqual(uint64_t(0), q.Set(kPairB).Counters().storeWaitRejected.load(), L"B is behind A's wait: not reached, not counted");
			// A HELD-STATE record (livePool 0, no live fill) the writer did not publish is Unavailable: its lag-1 reader is counted the same way.
			Rig h(HeldRegistry(1), OneConsumer(kHeldReader), 2);
			h.Resolve(0);
			Assert::IsTrue(h.Set(kHeld).RejectedAwaitingLive(0), L"held(0) was never published: Rejected, no live fill");
			Assert::AreEqual(uint64_t(0), h.Set(kHeld).Counters().storeWaitRejected.load());
			for (int poll = 0; poll < 3; ++poll)
				Assert::IsFalse(h.table.LaneAncestors(kHeldReader, 1, scratch, pins));
			Assert::AreEqual(uint64_t(1), h.Set(kHeld).Counters().storeWaitRejected.load(), L"once per reader frame, not per poll");
		}

		// ---- B3 X1: lead reads of an ordered chain with a seal lag (td.delta(N) reads td.blocks(N+2)) ----

		// The reader (lead 2, seal lag 2) over the chain at a lane lead: no lead-chain warning; every reader frame is sealed at N + 2
		// from the SEALED chain frame N + 2: late (its lane result) or live-filled in its FULL form, never the reduced one.
		static void LeadReadOfAnOrderedChainAt(uint8_t laneLead)
		{
			const Registry reg = LaggedLeadOfChainRegistry(2, 2);
			const char* why = "";
			std::string warning = "stale";
			Assert::IsTrue(reg.Validate(&why, &warning));
			Assert::IsTrue(warning.empty() && reg.LeadChainReads().empty(), L"a sealed lead read is not the warned lead-chain read");
			Rig r(reg, OneConsumer(kLeadReader), laneLead);
			Assert::IsTrue(r.graph.valid && r.table.Valid());
			Assert::IsTrue(r.graph.Has(kLeadReader) && !r.graph.Has(kCausal), L"the declared lead is supplied: no substitute");
			const Node* n = r.graph.Find(kLeadReader);
			Assert::AreEqual(2, int(n->inputs[0].lead));
			Assert::AreEqual(2, int(n->sealLag));
			Assert::AreEqual(2, int(r.graph.maxSealLag));
			Assert::IsTrue(r.graph.leadChainReads.empty() && r.graph.leadChainWarning.empty());
			for (uint64_t s = 0; s < 8; ++s) {
				if (s >= 1)
					Assert::IsTrue(r.Lane(kBase, s), L"the chain runs in order");
				if (s >= 2 && (s % 2u) == 0u)
					Assert::IsTrue(r.Lane(kLeadReader, s - 2u), L"the reader job runs once base(N+2) is published");
				const auto& res = r.Resolve(s);
				Assert::IsTrue(r.Result(res, kLeadReader).pending, L"never accepted at N: its lead ancestor is not sealed yet");
				Assert::IsTrue(r.Result(res, kBase).final == SealOutcome::Sealed);
				const auto& fin = r.FinalSeal(s);
				if (s < 2) {
					r.Retire(s);
					continue;
				}
				const uint64_t f = s - 2u;
				const ProductFrameResult& x = r.Result(fin, kLeadReader);
				Assert::AreEqual(f, x.seq);
				Assert::IsTrue(x.final == SealOutcome::Sealed && x.missingInputs == 0u);
				if ((f % 2u) == 0u) {
					Assert::IsTrue(x.late && !x.liveFilled, L"the lane result accepted at the final seal");
					Assert::IsTrue(r.Set(kLeadReader).Read(f).kind == ReadInfo::Ring);
				} else {
					Assert::IsTrue(x.liveFilled && !x.late);
					Assert::IsTrue(r.Set(kLeadReader).Read(f).header->prov == Provenance::LiveRender, L"full form, not LiveFallback");
				}
				Assert::AreEqual(f + 2u, r.Set(kLeadReader).Read(f).header->ancestors[0].seq);
				r.Retire(s);
			}
			const SlotCounters& c = r.Set(kLeadReader).Counters();
			Assert::AreEqual(uint64_t(3), c.sealLate.load());
			Assert::AreEqual(uint64_t(3), c.sealLiveFilled.load());
			Assert::AreEqual(uint64_t(0), c.sealAhead.load() + c.sealAbsent.load());
			Assert::AreEqual(uint64_t(0), r.Set(kBase).Counters().leadAccepted.load(), L"no K1 residual: the ancestor was sealed");
			// Spec row "the ancestor is not released before N + k": no reader frame lost its lead ancestor.
			Assert::AreEqual(uint64_t(0), c.ancestorGone.load(), L"the lead ancestor N + 2 was held until the final seal");
			Assert::AreEqual(uint64_t(0), r.Set(kBase).Counters().ancestorGone.load() + r.Set(kBase).Counters().leadLaterRejected.load());
		}

		TEST_METHOD(LeadReadOfAnOrderedChainAtLaneLead3) { LeadReadOfAnOrderedChainAt(3); }
		TEST_METHOD(LeadReadOfAnOrderedChainAtLaneLead4) { LeadReadOfAnOrderedChainAt(4); }
		TEST_METHOD(LeadReadOfAnOrderedChainAtLaneLead5) { LeadReadOfAnOrderedChainAt(5); }

		TEST_METHOD(LeadReadSubstitutesAtLeadTwoOrLess)
		{
			const Registry reg = LaggedLeadOfChainRegistry(2, 2);
			for (uint8_t laneLead : { uint8_t(2), uint8_t(1) }) {
				const Graph g = BuildGraph(reg, OneConsumer(kLeadReader), Rig::MakeSettings(laneLead));
				Assert::IsTrue(g.valid && g.Has(kCausal) && !g.Has(kLeadReader), L"the substitute, never a partial lead");
				Assert::AreEqual(size_t(1), g.ReducedNodes().size());
				Assert::AreEqual(0, int(g.maxSealLag));
				Assert::IsTrue(g.leadChainReads.empty());
			}
			// Unchanged without a seal lag: at lane lead 2 the reader of today runs at the reduced lead 1.
			const Graph today = BuildGraph(LeadOfChainRegistry(), OneConsumer(kLeadReader), Rig::MakeSettings(2));
			Assert::IsTrue(today.Has(kLeadReader) && !today.Has(kCausal));
			Assert::AreEqual(1, int(today.Find(kLeadReader)->inputs[0].lead));
		}

		static void DeclaredLeadModeRow(uint8_t lead)
		{
			const Registry reg = LaggedLeadOfChainRegistry(lead, lead);
			Assert::IsTrue(reg.Validate());
			// Lane lead lead + 1 supplies the declared lead: the reader runs at it.
			const Graph full = BuildGraph(reg, OneConsumer(kLeadReader), Rig::MakeSettings(uint8_t(lead + 1)));
			Assert::IsTrue(full.valid && full.Has(kLeadReader) && !full.Has(kCausal));
			Assert::AreEqual(int(lead), int(full.Find(kLeadReader)->inputs[0].lead));
			Assert::AreEqual(int(lead), int(full.maxSealLag));
			// One less: the substitute (the mode follows the declared lead).
			const Graph shortQ = BuildGraph(reg, OneConsumer(kLeadReader), Rig::MakeSettings(lead));
			Assert::IsTrue(shortQ.valid && shortQ.Has(kCausal) && !shortQ.Has(kLeadReader));
		}

		TEST_METHOD(ALaggedLeadReaderOfDeclaredLead3RunsAtLaneLead4AndSubstitutesBelow) { DeclaredLeadModeRow(3); }
		TEST_METHOD(ALaggedLeadReaderOfDeclaredLead4RunsAtLaneLead5AndSubstitutesBelow) { DeclaredLeadModeRow(4); }

		TEST_METHOD(OnTimeOrAbsentReadNeverInheritsLag)
		{
			// base has seal lag 2; causal reads it at lag 0 and declares none: it is sealed at N with base(N) ABSENT.
			std::vector<ProductDecl> d = LeadRegistry().All();
			d[kBase].sealLag = 2;
			const Registry reg(std::move(d));
			Assert::IsTrue(reg.Validate());
			Rig r(reg, OneConsumer(kCausal), 4);
			Assert::AreEqual(2, int(r.graph.Find(kBase)->sealLag));
			Assert::AreEqual(0, int(r.graph.Find(kCausal)->sealLag));
			const auto& res = r.Resolve(0);
			Assert::IsTrue(r.Result(res, kBase).pending);
			const ProductFrameResult& c = r.Result(res, kCausal);
			Assert::IsFalse(c.pending);
			Assert::IsTrue(c.final == SealOutcome::Unavailable && c.finalReason == SealReason::InputMissing,
				L"no missing-input form: unavailable on time, never deferred");
			Assert::AreEqual(uint64_t(1), r.Set(kBase).Counters().onTimeAbsent.load());
			// With the base on time the reader reads it in full at N.
			Assert::IsTrue(r.Lane(kBase, 1));
			const auto& r1 = r.Resolve(1);
			Assert::IsTrue(r.Result(r1, kBase).final == SealOutcome::Sealed && r.Result(r1, kCausal).final == SealOutcome::Sealed);
			Assert::AreEqual(uint64_t(1), r.Set(kBase).Counters().sealAhead.load());
		}

		TEST_METHOD(TheAnalysisLaneShowsTheSealClassesOnStatus)
		{
			Indicator ind(9, 256);
			LaneSettings ls;
			ls.mode = LaneSettings::Mode::On;
			TierInput tier;
			tier.framePeriodMs = 40.0;
			AnalysisLane lane(&ind, []() { return uint64_t(0); });
			lane.Configure(ls, LaggedLeadOfChainRegistry(2, 2), OneConsumer(kLeadReader), Rig::MakeSettings(4), BigCard(1ull << 30), tier, 0, false);
			Assert::IsTrue(lane.Active());
			bool line = false;
			for (const std::string& l : lane.StatusLines())
				line = line || Has(l, "Analysis seal lead reader (seal lag 2): 0 ahead, 0 live-filled, 0 late, 0 absent");
			Assert::IsTrue(line, L"on the status lines (Ctrl+I), never log-only");
			// No seal lag: no seal line (the lines of today).
			AnalysisLane quiet(&ind, []() { return uint64_t(0); });
			quiet.Configure(ls, LeadOfChainRegistry(), OneConsumer(kLeadReader), Rig::MakeSettings(4), BigCard(1ull << 30), tier, 0, false);
			for (const std::string& l : quiet.StatusLines())
				Assert::IsFalse(Has(l, "Analysis seal"));
		}
	};
}
