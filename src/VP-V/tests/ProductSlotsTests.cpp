// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Skeleton S1 (src/VP-V/core/ProductSlots.h): the slot ownership protocol. ABA-proof claims, the
// seal (lane-owned rejection N3, stamp/span/ancestry validation), live fills for CPU products while
// the lane is mid-chunk, the ancestry cascade, stamp last, late never overwrites, release fences
// (N4), lane input pins, discard, overrun, determinism, and a 10^7 seal/publish stress. CPU only.

#include <VP-V/core/LaneInterfaces.h>
#include <VP-V/core/ProductSlots.h>
#include <VP-V/core/AnalysisLane.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace ProductSlotsTestsNs
{
	using namespace VpSkeleton;
	using VpIndicator::Bit;
	using VpIndicator::Indicator;
	using VpIndicator::Stamp;
	using VpResync::Cause;

	constexpr ProductId kA = 0;   // single-frame product (reads settings[analysis] too)
	constexpr ProductId kB = 1;   // pair product: A(N) and A(N-1), span rule on full + continuity
	constexpr ProductId kC = 2;   // reads B(N)
	constexpr uint64_t kNoFence = ~uint64_t(0);

	Registry Chain(bool bMissingForm = true)
	{
		using namespace VpIndicator;
		const CounterMask content = Bit(kFull) | Bit(kContinuity);
		std::vector<ProductDecl> d;
		d.push_back(detail::Make(kA, "a", "a", Backend::Cpu, 0, Tier::T0, content, Bit(kSettingsAnalysis)));
		d.push_back(detail::Make(kB, "b", "b", Backend::Cpu, 0, Tier::T0, content, 0));
		d.push_back(detail::Make(kC, "c", "c", Backend::Cpu, 0, Tier::T0, Bit(kFull), 0));
		detail::AddInput(d[kB], kA, 0);
		detail::AddInput(d[kB], kA, 1);
		d[kB].spanMask = content;
		d[kB].missingInputForm = bMissingForm;   // B(0) has no A(-1): a declared single-frame form
		detail::AddInput(d[kC], kB, 0);
		for (ProductDecl& p : d)
			p.size.fixedBytes = 64;
		return Registry(std::move(d));
	}

	Graph ChainGraph(ProductId top, bool bMissingForm = true)
	{
		ConsumerDecl c;
		c.id = 1;
		AddConsume(c, top);
		GraphSettings gs;
		gs.dims.width = 64;
		gs.dims.height = 64;
		gs.renderAhead = 0;
		gs.laneLead = 1;
		return BuildGraph(Chain(bMissingForm), { c }, gs);
	}

	uint8_t Pattern(uint64_t seq, ProductId p, bool live) { return uint8_t(seq * 31u + p * 7u + (live ? 128u : 0u)); }

	bool Filled(const uint8_t* b, size_t n, uint8_t v)
	{
		for (size_t i = 0; i < n; ++i)
			if (b[i] != v)
				return false;
		return true;
	}

	// The lane and render of one SlotTable, CPU buffers, and an Indicator.
	struct Harness {
		Graph graph;
		SlotTable table;
		Indicator ind;
		std::vector<CpuBuffers> bufs;
		uint32_t declineMask = 0;   // products whose live fill declines
		uint64_t fills = 0;

		explicit Harness(ProductId top, uint32_t era = 11, bool bMissingForm = true)
			: graph(ChainGraph(top, bMissingForm))
			, table(graph)
			, ind(era, 64)
		{
			for (const Node& n : graph.nodes)
				bufs.emplace_back(n);
		}

		size_t IndexOf(ProductId p) const { return size_t(graph.IndexOf(p)); }
		SlotSet& Set(ProductId p) { return *table.Find(p); }
		CpuBuffers& Buf(ProductId p) { return bufs[IndexOf(p)]; }

		// Claim, pin inputs, stamp, write, publish: the whole lane job at once.
		PublishResult Lane(ProductId p, uint64_t seq, ClaimResult* claim = nullptr)
		{
			SlotSet& s = Set(p);
			LaneTicket t;
			const ClaimResult c = s.Claim(seq, Provenance::AheadLane, kNoFence, &t);
			if (claim)
				*claim = c;
			if (c != ClaimResult::Claimed)
				return PublishResult::BadTicket;
			Header& h = s.LaneHeader(t);
			LaneInputs pins;
			if (!table.LaneAncestors(p, seq, h, pins)) {
				s.Abandon(t);
				return PublishResult::BadTicket;
			}
			h.honoured = ind.StampOf(seq);
			std::memset(Buf(p).Ring(t.slot), Pattern(seq, p, false), Buf(p).Bytes());
			const PublishResult r = s.Publish(t);
			pins.Unpin();
			return r;
		}

		const std::vector<ProductFrameResult>& Resolve(uint64_t seq)
		{
			const Stamp st = ind.Seal(seq);
			return table.Resolve(seq, st, [this](const Node& n, uint64_t s, int live, Header&, uint32_t) {
				if ((declineMask >> n.id) & 1u)
					return false;
				++fills;
				std::memset(Buf(n.id).Live(size_t(live)), Pattern(s, n.id, true), Buf(n.id).Bytes());
				return true;
			});
		}

		const ProductFrameResult& Result(const std::vector<ProductFrameResult>& r, ProductId p) const
		{
			return r[IndexOf(p)];
		}

		// The bytes the render would read for frame seq of product p.
		const uint8_t* ReadBytes(ProductId p, uint64_t seq, bool* live)
		{
			const ReadInfo ri = Set(p).Read(seq);
			*live = ri.kind == ReadInfo::Live;
			if (ri.kind == ReadInfo::Ring)
				return Buf(p).Ring(size_t(ri.index));
			if (ri.kind == ReadInfo::Live)
				return Buf(p).Live(size_t(ri.index));
			return nullptr;
		}
	};

	// ---- B3 X1 seal lag: 0 a (lag 0), 1 b (reads a(N), seal lag `lagB`), 2 c (lag 0, reads b(N); missing-input form) ----
	Registry LagRegistry(uint8_t lagB)
	{
		using namespace VpIndicator;
		const CounterMask content = Bit(kFull) | Bit(kContinuity);
		std::vector<ProductDecl> d;
		d.push_back(detail::Make(kA, "a", "a", Backend::Cpu, 0, Tier::T0, content, 0));
		d.push_back(detail::Make(kB, "b", "b", Backend::Cpu, 0, Tier::T0, content, 0));
		d.push_back(detail::Make(kC, "c", "c", Backend::Cpu, 0, Tier::T0, content, 0));
		detail::AddInput(d[kB], kA, 0);
		d[kB].sealLag = lagB;
		detail::AddInput(d[kC], kB, 0);
		d[kC].missingInputForm = true;
		for (ProductDecl& p : d)
			p.size.fixedBytes = 64;
		return Registry(std::move(d));
	}

	GraphSettings LagSettings(QueueMode mode = QueueMode::Normal, uint8_t laneLead = 1)
	{
		GraphSettings gs;
		gs.dims.width = 64;
		gs.dims.height = 64;
		gs.renderAhead = 0;
		gs.laneLead = laneLead;
		gs.queueMode = mode;
		return gs;
	}

	Graph LagGraph(uint8_t lagB, QueueMode mode = QueueMode::Normal, uint8_t laneLead = 1)
	{
		ConsumerDecl c;
		c.id = 1;
		AddConsume(c, kC);
		return BuildGraph(LagRegistry(lagB), { c }, LagSettings(mode, laneLead));
	}

	// The Harness's lane and render over a seal-lag graph; FinalSeal = SlotTable::ResolveLagged with the render stamp (the frame's
	// render still reads it), Retire = ReleaseAfter (the frame is done); Finalize = both.
	struct LagHarness {
		Graph graph;
		SlotTable table;
		Indicator ind;
		std::vector<CpuBuffers> bufs;

		explicit LagHarness(uint8_t lagB, QueueMode mode = QueueMode::Normal, uint8_t laneLead = 1)
			: graph(LagGraph(lagB, mode, laneLead))
			, table(graph)
			, ind(13, 64)
		{
			table.SetStampSource([this](uint64_t s) { return ind.StampOf(s); });
			for (const Node& n : graph.nodes)
				bufs.emplace_back(n);
		}
		size_t IndexOf(ProductId p) const { return size_t(graph.IndexOf(p)); }
		SlotSet& Set(ProductId p) { return *table.Find(p); }
		CpuBuffers& Buf(ProductId p) { return bufs[IndexOf(p)]; }
		bool Lane(ProductId p, uint64_t seq)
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
			h.honoured = ind.StampOf(seq);
			std::memset(Buf(p).Ring(t.slot), Pattern(seq, p, false), Buf(p).Bytes());
			const PublishResult r = s.Publish(t);
			pins.Unpin();
			return r == PublishResult::Published;
		}
		bool FillOne(const Node& n, uint64_t s, int live)
		{
			std::memset(Buf(n.id).Live(size_t(live)), Pattern(s, n.id, true), Buf(n.id).Bytes());
			return true;
		}
		const std::vector<ProductFrameResult>& Resolve(uint64_t seq)
		{
			const Stamp st = ind.Seal(seq);
			return table.Resolve(seq, st, [this](const Node& n, uint64_t s, int live, Header&, uint32_t) { return FillOne(n, s, live); });
		}
		const std::vector<ProductFrameResult>& FinalSeal(uint64_t seq)
		{
			const Stamp st = ind.StampOf(seq);
			return table.ResolveLagged(seq, st, [this](const Node& n, uint64_t s, int live, Header&, uint32_t) { return FillOne(n, s, live); });
		}
		void Retire(uint64_t seq) { table.ReleaseAfter(seq); }   // the frame retires after its render (AnalysisLane::OnFrameRetired order)
		const std::vector<ProductFrameResult>& Finalize(uint64_t seq)
		{
			const std::vector<ProductFrameResult>& r = FinalSeal(seq);
			Retire(seq);
			return r;
		}
		const ProductFrameResult& Result(const std::vector<ProductFrameResult>& r, ProductId p) const { return r[IndexOf(p)]; }
	};

	TEST_CLASS(ProductSlotsTests)
	{
	public:
		TEST_METHOD(StateWordPacksAndUnpacks)
		{
			SlotWord w;
			w.seq = kSlotSeqMask - 3;
			w.gen = 0xBEEF;
			w.state = SlotState::ReleasedLaneOwned;
			w.prov = Provenance::LiveFallback;
			const SlotWord u = Unpack(Pack(w));
			Assert::AreEqual(w.seq, u.seq);
			Assert::AreEqual(int(w.gen), int(u.gen));
			Assert::IsTrue(u.state == w.state);
			Assert::IsTrue(u.prov == w.prov);
		}

		TEST_METHOD(OnTimeLaneResultIsSealedAndReadFromTheRing)
		{
			Harness h(kA);
			Assert::AreEqual(3, int(h.Set(kA).Ring()), L"history 0 + 1 + R 0 + L 1 + q 1");
			Assert::IsTrue(h.Lane(kA, 0) == PublishResult::Published);
			const auto& r = h.Resolve(0);
			Assert::IsTrue(h.Result(r, kA).final == SealOutcome::Sealed);
			Assert::IsTrue(h.Result(r, kA).seal.reason == SealReason::Accepted);
			Assert::IsFalse(h.Result(r, kA).liveFilled);
			bool live = true;
			const uint8_t* b = h.ReadBytes(kA, 0, &live);
			Assert::IsFalse(live);
			Assert::IsTrue(Filled(b, 64, Pattern(0, kA, false)));
			Assert::IsTrue(h.Set(kA).Read(0).header->prov == Provenance::AheadLane);
			Assert::AreEqual(uint64_t(1), h.Set(kA).Counters().sealed.load());
		}

		TEST_METHOD(StaleClaimCannotMatchAFreedSlotAbaProof)
		{
			Harness h(kA);   // ring 3
			SlotSet& s = h.Set(kA);
			// Frame 2 is sealed with no lane result, live-filled and released.
			h.Resolve(0);
			s.Release(0);
			h.Resolve(1);
			s.Release(1);
			h.Resolve(2);
			s.Release(2);
			// A very late lane now claims frame 2 again: the slot's seq already says 2 -> Stale.
			LaneTicket t;
			Assert::IsTrue(s.Claim(2, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Stale);
			Assert::IsTrue(s.Claim(0, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Stale);
			// Frame 5 (same slot) is claimable; frame 8 (a ring too far ahead) is not yet.
			Assert::IsTrue(s.Claim(8, Provenance::AheadLane, kNoFence, &t) == ClaimResult::TooEarly);
			Assert::IsTrue(s.Claim(5, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Claimed);
			Assert::IsTrue(s.Claim(5, Provenance::AheadLane, kNoFence, nullptr) == ClaimResult::Stale,
				L"a second claim of the same frame cannot match");
		}

		TEST_METHOD(SealRejectsStaleLaneWorkAsLaneOwnedN3)
		{
			Harness h(kA);   // ring 3: frames 1 and 4 share a slot
			SlotSet& s = h.Set(kA);
			h.Resolve(0);
			s.Release(0);
			LaneTicket t1;
			Assert::IsTrue(s.Claim(1, Provenance::AheadLane, kNoFence, &t1) == ClaimResult::Claimed);
			// Frames 1..3 dropped without a discard; the render seals 4 while the lane still writes 1.
			const auto& r = h.Resolve(4);
			Assert::IsTrue(h.Result(r, kA).seal.reason == SealReason::LaneLate);
			Assert::IsTrue(h.Result(r, kA).liveFilled);
			Assert::IsTrue(s.StateOf(4) == SlotState::LiveLaneOwned, L"the lane still owns its buffer");
			// The late publish of frame 1 is refused and returns the buffer.
			h.Set(kA).LaneHeader(t1).honoured = h.ind.StampOf(1);
			Assert::IsTrue(s.Publish(t1) == PublishResult::Late);
			Assert::IsTrue(s.StateOf(4) == SlotState::Live);
			bool live = false;
			Assert::IsTrue(Filled(h.ReadBytes(kA, 4, &live), 64, Pattern(4, kA, true)));
			Assert::IsTrue(live);
			Assert::AreEqual(uint64_t(1), s.Counters().lateDiscards.load());
			Assert::AreEqual(uint64_t(0), s.Counters().overruns.load());
		}

		TEST_METHOD(LaneOwnedReleaseBlocksTheNextClaimUntilTheAck)
		{
			Harness h(kA);
			SlotSet& s = h.Set(kA);
			LaneTicket t;
			Assert::IsTrue(s.Claim(1, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Claimed);
			h.Resolve(0);
			s.Release(0);
			h.Resolve(1);   // lane late
			s.Release(1);
			Assert::IsTrue(s.StateOf(1) == SlotState::ReleasedLaneOwned);
			Assert::IsTrue(s.Claim(4, Provenance::AheadLane, kNoFence, nullptr) == ClaimResult::TooEarly);
			s.Abandon(t);
			Assert::IsTrue(s.StateOf(1) == SlotState::Empty);
			Assert::IsTrue(s.Claim(4, Provenance::AheadLane, kNoFence, nullptr) == ClaimResult::Claimed);
		}

		TEST_METHOD(CpuLiveFillWhileTheLaneIsMidChunk)
		{
			Harness h(kA);
			SlotSet& s = h.Set(kA);
			const size_t bytes = h.Buf(kA).Bytes();
			std::atomic<int> phase(0);   // 1 lane chunk 1 done, 2 render filling, 3 lane chunk 2 done, 4 committed
			std::atomic<bool> abortSpin{ false }, claimOk{ false };
			bool laneSawCancel = false;
			uint16_t laneSlot = 0;
			auto waitPhase = [&](int target) -> bool {
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
				while (phase.load(std::memory_order_acquire) < target && !abortSpin.load(std::memory_order_acquire)) {
					if (std::chrono::steady_clock::now() >= deadline) {
						abortSpin.store(true, std::memory_order_release);
						return false;
					}
					std::this_thread::yield();
				}
				return !abortSpin.load(std::memory_order_acquire) && phase.load(std::memory_order_acquire) >= target;
			};
			std::thread lane([&] {
				LaneTicket t;
				if (s.Claim(0, Provenance::AheadLane, kNoFence, &t) != ClaimResult::Claimed) {
					abortSpin.store(true, std::memory_order_release);
					return;
				}
				claimOk.store(true, std::memory_order_release);
				laneSlot = t.slot;
				uint8_t* ring = h.Buf(kA).Ring(t.slot);
				std::memset(ring, 0xAA, bytes / 2);
				phase.store(1, std::memory_order_release);
				if (!waitPhase(2)) {
					s.Abandon(t);
					return;
				}
				// Still mid-job: write the second chunk while the render writes its live buffer.
				std::memset(ring + bytes / 2, 0xAA, bytes - bytes / 2);
				phase.store(3, std::memory_order_release);
				if (!waitPhase(4)) {
					s.Abandon(t);
					return;
				}
				laneSawCancel = !s.LaneContinue(t);
				if (laneSawCancel)
					s.Abandon(t);
				else
					s.Publish(t);
			});
			struct LaneGuard {
				std::thread& t;
				std::atomic<bool>& abort;
				~LaneGuard() {
					abort.store(true, std::memory_order_release);
					if (t.joinable())
						t.join();
				}
			} laneGuard{ lane, abortSpin };
			Assert::IsTrue(waitPhase(1), L"lane worker reached phase 1 before deadline");
			Assert::IsTrue(claimOk.load(std::memory_order_acquire), L"lane worker Claim(0) must succeed");
			const Stamp st = h.ind.Seal(0);
			bool reachedPhase3 = false;
			const auto& r = h.table.Resolve(0, st, [&](const Node&, uint64_t, int live, Header&, uint32_t) {
				uint8_t* b = h.Buf(kA).Live(size_t(live));
				phase.store(2, std::memory_order_release);
				std::memset(b, 0x55, bytes);
				reachedPhase3 = waitPhase(3);
				return reachedPhase3 && Filled(b, bytes, 0x55);
			});
			phase.store(4, std::memory_order_release);
			if (lane.joinable())
				lane.join();
			Assert::IsTrue(reachedPhase3, L"lane worker reached phase 3 before deadline");
			Assert::IsTrue(h.Result(r, kA).seal.reason == SealReason::LaneLate);
			Assert::IsTrue(h.Result(r, kA).liveFilled);
			Assert::IsTrue(laneSawCancel, L"the lane sees the cancel at its next chunk");
			Assert::IsTrue(s.StateOf(0) == SlotState::Live);
			bool live = false;
			Assert::IsTrue(Filled(h.ReadBytes(kA, 0, &live), bytes, 0x55), L"the live buffer is intact");
			Assert::IsTrue(live);
			Assert::IsTrue(Filled(h.Buf(kA).Ring(laneSlot), bytes, 0xAA), L"the render never wrote the lane buffer");
			Assert::AreEqual(uint64_t(1), s.Counters().late.load());
			Assert::AreEqual(uint64_t(1), s.Counters().abandoned.load());
			Assert::AreEqual(uint64_t(0), s.Counters().published.load());
			Assert::IsTrue(s.Release(0));
			Assert::IsTrue(s.Claim(3, Provenance::AheadLane, kNoFence, nullptr) == ClaimResult::Claimed);

			// Same-input negative control: when the lane completes frame 0 before Resolve(0),
			// seal accepts the ring buffer (SealReason::Accepted, liveFilled == false).
			{
				Harness onTime(kA);
				SlotSet& os = onTime.Set(kA);
				LaneTicket ot;
				Assert::IsTrue(os.Claim(0, Provenance::AheadLane, kNoFence, &ot) == ClaimResult::Claimed);
				Header& oh = os.LaneHeader(ot);
				LaneInputs opins;
				Assert::IsTrue(onTime.table.LaneAncestors(kA, 0, oh, opins));
				oh.honoured = onTime.ind.StampOf(0);
				std::memset(onTime.Buf(kA).Ring(ot.slot), 0xAA, bytes);
				Assert::IsTrue(os.Publish(ot) == PublishResult::Published);
				opins.Unpin();
				const auto& orRes = onTime.Resolve(0);
				Assert::IsTrue(onTime.Result(orRes, kA).seal.reason == SealReason::Accepted,
					L"same-input contrast: completed lane publish is Accepted");
				Assert::IsFalse(onTime.Result(orRes, kA).liveFilled,
					L"same-input contrast: completed lane publish does not live-fill");
				bool onTimeLive = true;
				Assert::IsTrue(Filled(onTime.ReadBytes(kA, 0, &onTimeLive), bytes, 0xAA));
				Assert::IsFalse(onTimeLive);
			}
		}

		TEST_METHOD(AncestryCascadeRefillsEveryDescendant)
		{
			Harness h(kC);
			Assert::AreEqual(size_t(3), h.graph.nodes.size());
			h.Resolve(0);   // nothing published: all live (B has no previous frame; its fill accepts)
			h.Set(kB).Release(0);   // history 0: released before the next seal (A(0) is B's lag-1 input)
			h.Set(kC).Release(0);
			Assert::IsTrue(h.Lane(kA, 1) == PublishResult::Published);
			Assert::IsTrue(h.Lane(kB, 1) == PublishResult::Published);
			Assert::IsTrue(h.Lane(kC, 1) == PublishResult::Published);
			// A settings change only A honours, from frame 1, after the lane made A(1).
			h.ind.Advance(VpIndicator::kSettingsAnalysis, Cause::SettingsApply, 1);
			const auto& r = h.Resolve(1);
			Assert::IsTrue(h.Result(r, kA).seal.reason == SealReason::StampMismatch);
			Assert::IsTrue(h.Result(r, kB).seal.reason == SealReason::AncestorReplaced, L"cascade to B");
			Assert::IsTrue(h.Result(r, kC).seal.reason == SealReason::AncestorReplaced, L"cascade to C");
			for (ProductId p : { kA, kB, kC }) {
				Assert::IsTrue(h.Result(r, p).liveFilled);
				Assert::IsTrue(h.Result(r, p).final == SealOutcome::Sealed);
			}
			// B's live header records A's live content.
			const Header* hb = h.Set(kB).Read(1).header;
			Assert::AreEqual(h.Set(kA).Read(1).header->cgen, hb->ancestors[0].cgen);
			Assert::IsTrue(hb->ancestors[0].prov == Provenance::LiveRender);

			// Frame 2: everything on time and valid.
			h.Set(kA).Release(0);
			h.Set(kB).Release(1);
			h.Set(kC).Release(1);
			Assert::IsTrue(h.Lane(kA, 2) == PublishResult::Published);
			Assert::IsTrue(h.Lane(kB, 2) == PublishResult::Published);
			Assert::IsTrue(h.Lane(kC, 2) == PublishResult::Published);
			const auto& r2 = h.Resolve(2);
			for (ProductId p : { kA, kB, kC })
				Assert::IsTrue(h.Result(r2, p).seal.reason == SealReason::Accepted);
			Assert::AreEqual(uint64_t(0), h.Set(kB).Counters().ancestorGone.load());
		}

		TEST_METHOD(AncestorLateMeansTheDescendantIsMissingNotStale)
		{
			Harness h(kC);
			h.Resolve(0);
			LaneTicket ta;
			Assert::IsTrue(h.Set(kA).Claim(1, Provenance::AheadLane, kNoFence, &ta) == ClaimResult::Claimed);
			// B cannot pin A(1) (no content yet) so the lane cannot start it.
			ClaimResult c;
			Assert::IsTrue(h.Lane(kB, 1, &c) == PublishResult::BadTicket);
			Assert::IsTrue(c == ClaimResult::Claimed);
			const auto& r = h.Resolve(1);
			Assert::IsTrue(h.Result(r, kA).seal.reason == SealReason::LaneLate);
			Assert::IsTrue(h.Result(r, kB).seal.reason == SealReason::LaneMissing);
			Assert::IsTrue(h.Result(r, kC).seal.reason == SealReason::LaneMissing);
			h.Set(kA).Abandon(ta);
		}

		TEST_METHOD(PairSpanningASlipIsRejected)
		{
			Harness h(kB);
			h.Resolve(0);
			Assert::IsTrue(h.Lane(kA, 1) == PublishResult::Published);
			Assert::IsTrue(h.Lane(kB, 1) == PublishResult::Published);
			h.Resolve(1);
			h.Set(kA).Release(0);
			h.Set(kB).Release(0);
			// A MINOR slip at frame 2, before the lane runs: stamps match, the pair (1, 2) spans it.
			h.ind.Advance(VpIndicator::kContinuity, Cause::DriftDrop, 2);
			Assert::IsTrue(h.Lane(kA, 2) == PublishResult::Published);
			Assert::IsTrue(h.Lane(kB, 2) == PublishResult::Published);
			const auto& r = h.Resolve(2);
			Assert::IsTrue(h.Result(r, kA).seal.reason == SealReason::Accepted, L"single-frame product keeps its result");
			Assert::IsTrue(h.Result(r, kB).seal.reason == SealReason::SpanBroken);
			Assert::IsTrue(h.Result(r, kB).liveFilled);
		}

		TEST_METHOD(StampLastAndLateNeverOverwrites)
		{
			Harness h(kA);
			SlotSet& s = h.Set(kA);
			LaneTicket t;
			Assert::IsTrue(s.Claim(0, Provenance::AheadOfa, kNoFence, &t) == ClaimResult::Claimed);
			Assert::IsTrue(s.StateOf(0) == SlotState::Claimed);
			Assert::IsTrue(s.StartWriting(t));
			Assert::IsTrue(s.StateOf(0) == SlotState::Writing);
			s.LaneHeader(t).honoured = h.ind.StampOf(0);
			s.LaneHeader(t).reads = h.graph.nodes[0].reads;
			std::memset(h.Buf(kA).Ring(t.slot), Pattern(0, kA, false), 64);
			// The producer signalled 5; only 4 has completed: nothing is published.
			Assert::IsTrue(s.Publish(t, 5, 4) == PublishResult::NotComplete);
			Assert::IsTrue(s.StateOf(0) == SlotState::Writing);
			const auto& r = h.Resolve(0);
			Assert::IsTrue(h.Result(r, kA).seal.reason == SealReason::LaneLate);
			const uint32_t liveCgen = s.Read(0).header->cgen;
			Assert::IsTrue(s.Publish(t, 5, 5) == PublishResult::Late);
			const ReadInfo ri = s.Read(0);
			Assert::IsTrue(ri.kind == ReadInfo::Live);
			Assert::AreEqual(liveCgen, ri.header->cgen, L"the live header is untouched");
			Assert::IsTrue(Filled(h.Buf(kA).Live(size_t(ri.index)), 64, Pattern(0, kA, true)));
			// A second seal is idempotent and counted.
			const auto& again = h.Resolve(0);
			Assert::IsTrue(h.Result(again, kA).seal.reason == SealReason::AlreadySealed);
			Assert::AreEqual(uint64_t(1), s.Counters().doubleSeals.load());
			Assert::AreEqual(uint64_t(1), s.Counters().live.load(), L"no refill of a live frame");
		}

		TEST_METHOD(ProducerFenceValueIsWhatTheRenderWaitsOn)
		{
			Harness h(kA);
			SlotSet& s = h.Set(kA);
			LaneTicket t;
			s.Claim(0, Provenance::AheadOfa, kNoFence, &t);
			s.LaneHeader(t).honoured = h.ind.StampOf(0);
			s.LaneHeader(t).reads = h.graph.nodes[0].reads;
			Assert::IsTrue(s.Publish(t, 77, 80) == PublishResult::Published);
			h.Resolve(0);
			const ReadInfo ri = s.Read(0);
			Assert::IsTrue(ri.kind == ReadInfo::Ring);
			Assert::AreEqual(uint64_t(77), ri.waitValue);
			Assert::IsTrue(s.WordFor(0).prov == Provenance::AheadOfa);
		}

		TEST_METHOD(ReleaseFenceGatesReuseAndTheCpuFlagIsTheState)
		{
			Harness h(kA);
			SlotSet& s = h.Set(kA);
			Assert::IsTrue(h.Lane(kA, 0) == PublishResult::Published);
			h.Resolve(0);
			Assert::IsTrue(s.Release(0, 10));
			Assert::IsTrue(s.StateOf(0) == SlotState::Released);
			Assert::IsTrue(s.Claim(3, Provenance::AheadLane, 9, nullptr) == ClaimResult::ReleasePending);
			Assert::IsTrue(s.Claim(3, Provenance::AheadLane, 10, nullptr) == ClaimResult::Claimed);
			// CPU products: release value 0, no fence to wait for.
			Assert::IsTrue(h.Lane(kA, 1) == PublishResult::Published);
			h.Resolve(1);
			Assert::IsTrue(s.Release(1, 0));
			Assert::IsTrue(s.Claim(4, Provenance::AheadLane, 0, nullptr) == ClaimResult::Claimed);
		}

		TEST_METHOD(OlderPendingReleaseValueSurvivesARejectedTenant)
		{
			Harness h(kA);
			SlotSet& s = h.Set(kA);
			Assert::IsTrue(h.Lane(kA, 0) == PublishResult::Published);
			h.Resolve(0);
			s.Release(0, 20);   // GPU reads of the ring buffer pending until 20
			h.Resolve(1);
			s.Release(1, 21);
			h.Resolve(2);
			s.Release(2, 22);
			h.Resolve(3);       // same slot as 0: no lane result, live
			s.Release(3, 0);
			Assert::IsTrue(s.Claim(6, Provenance::AheadLane, 19, nullptr) == ClaimResult::ReleasePending);
			Assert::IsTrue(s.Claim(6, Provenance::AheadLane, 20, nullptr) == ClaimResult::Claimed);
		}

		TEST_METHOD(PinnedInputBlocksTheWriteNotTheClaim)
		{
			Harness h(kB);   // A ring 4 (history 1)
			SlotSet& a = h.Set(kA);
			Assert::IsTrue(h.Lane(kA, 0) == PublishResult::Published);
			h.Resolve(0);
			AncestorRef ref;
			Assert::IsTrue(a.PinRef(0, &ref), L"a lane reader pins A(0)");
			Assert::AreEqual(uint64_t(0), ref.seq);
			Assert::IsTrue(a.Release(0));
			LaneTicket t;
			Assert::IsTrue(a.Claim(4, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Claimed);
			Assert::IsFalse(a.Writable(t), L"the reader still holds the old tenant");
			a.Unpin(0);
			Assert::IsTrue(a.Writable(t));
			Assert::IsFalse(a.PinRef(0, &ref), L"no content for frame 0 any more");
		}

		TEST_METHOD(PinnedLiveBufferIsNotReusedUnderALaneReader)
		{
			Harness h(kB);   // A: history 1, read twice by B's lane -> live pool 1 + 1 + 0 + 2 spares = 4
			SlotSet& a = h.Set(kA);
			Assert::AreEqual(4, int(a.LivePool()));
			h.Resolve(0);   // A(0) live
			h.Set(kB).Release(0);
			AncestorRef ref;
			int pinnedLive = -1;
			Assert::IsTrue(a.PinRef(0, &ref, &pinnedLive), L"a late lane reader pins A(0)");
			Assert::AreEqual(a.Read(0).index, pinnedLive, L"the reader learns the live buffer");
			Assert::IsTrue(ref.prov == Provenance::LiveRender);
			// B's lane job for frame 1 records where to read A(0).
			Header hb;
			LaneInputs in;
			Assert::IsFalse(h.table.LaneAncestors(kB, 1, hb, in), L"A(1) has no content yet");
			a.Release(0);
			h.Resolve(1);   // A(1) live: must not take the pinned buffer
			h.Set(kB).Release(1);
			Assert::AreNotEqual(pinnedLive, a.Read(1).index);
			h.Resolve(2);   // A(2) live, A(1) still held (history)
			h.Set(kB).Release(2);
			Assert::AreNotEqual(pinnedLive, a.Read(2).index);
			a.Release(1);
			Assert::IsTrue(h.Lane(kA, 3) == PublishResult::Published);
			Assert::IsTrue(h.table.LaneAncestors(kB, 3, hb, in));
			Assert::AreEqual(size_t(2), in.count);
			Assert::AreEqual(-1, in.liveIndex[0], L"A(3) is read from the ring");
			Assert::AreEqual(a.Read(2).index, in.liveIndex[1], L"A(2) is read from its live buffer");
			in.Unpin();
			// Hold A(2) and A(3); with A(1) released only the pinned buffer and A(1)'s are free.
			h.Resolve(3);
			h.Set(kB).Release(3);
			a.Release(2);
			LaneTicket t;
			Assert::IsTrue(a.Claim(4, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Claimed);
			a.Abandon(t);   // A(4) will need a live fill
			const auto& r = h.Resolve(4);
			Assert::IsTrue(h.Result(r, kA).liveFilled);
			Assert::AreNotEqual(pinnedLive, a.Read(4).index);
			a.Unpin(0, pinnedLive);
			Assert::AreEqual(uint64_t(0), a.Counters().noLiveBuffer.load());
		}

		TEST_METHOD(OnlyPinnedFreeLiveBuffersAreCountedNotReused)
		{
			Harness h(kB);   // A live pool 4
			SlotSet& a = h.Set(kA);
			h.Resolve(0);
			h.Set(kB).Release(0);
			h.Resolve(1);
			h.Set(kB).Release(1);
			int live0 = -1, live1 = -1;
			Assert::IsTrue(a.PinRef(0, nullptr, &live0));
			Assert::IsTrue(a.PinRef(1, nullptr, &live1));   // more pins than one reader job holds
			a.Release(0);
			h.Resolve(2);
			h.Set(kB).Release(2);
			a.Release(1);
			h.Resolve(3);
			h.Set(kB).Release(3);
			// A(2), A(3) held; the two other buffers are free but pinned.
			const auto& r = h.Resolve(4);
			Assert::IsTrue(h.Result(r, kA).finalReason == SealReason::NoLiveBuffer, L"slot 0 is free; the live pool is not");
			Assert::AreEqual(uint64_t(1), a.Counters().pinnedLiveSkips.load());
			a.Unpin(0, live0);
			Assert::AreEqual(live0, a.BeginLive(4), L"free again once unpinned");
			a.Unpin(1, live1);
		}

		TEST_METHOD(DiscardFreesTheSlotForTheLane)
		{
			Harness h(kA);
			SlotSet& s = h.Set(kA);
			Assert::IsTrue(h.Lane(kA, 0) == PublishResult::Published);
			Assert::IsTrue(h.Lane(kA, 1) == PublishResult::Published);
			h.Resolve(0);
			s.Release(0);
			Assert::IsTrue(s.Discard(1), L"frame 1 dropped before render");
			Assert::IsTrue(s.Claim(4, Provenance::AheadLane, kNoFence, nullptr) == ClaimResult::Claimed);
			// Discard while the lane writes: lane-owned until its (late) publish.
			LaneTicket t;
			Assert::IsTrue(s.Claim(2, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Claimed);
			Assert::IsTrue(s.Discard(2));
			Assert::IsTrue(s.StateOf(2) == SlotState::ReleasedLaneOwned);
			Assert::IsTrue(s.Publish(t) == PublishResult::Late);
			Assert::IsTrue(s.StateOf(2) == SlotState::Empty);
			Assert::IsTrue(s.Claim(5, Provenance::AheadLane, kNoFence, nullptr) == ClaimResult::Claimed);
			Assert::IsFalse(s.Discard(2), L"discarding twice is an order error");
		}

		TEST_METHOD(OverrunIsCountedWhenFramesAreNotReleased)
		{
			Harness h(kA);   // ring 3
			h.Resolve(0);
			h.Resolve(1);
			h.Resolve(2);
			const auto& r = h.Resolve(3);
			Assert::IsTrue(h.Result(r, kA).final == SealOutcome::Unavailable);
			Assert::IsTrue(h.Result(r, kA).seal.reason == SealReason::Overrun);
			Assert::AreEqual(uint64_t(1), h.Set(kA).Counters().overruns.load());
			bool live = false;
			Assert::IsTrue(h.ReadBytes(kA, 0, &live) != nullptr, L"frame 0 is untouched");
		}

		TEST_METHOD(LivePoolExhaustionIsCounted)
		{
			Harness h(kA);   // live pool history 0 + 1 + R 0 = 1
			SlotSet& s = h.Set(kA);
			h.Resolve(0);   // live buffer 0 held by frame 0
			const auto& r = h.Resolve(1);
			Assert::IsTrue(h.Result(r, kA).finalReason == SealReason::NoLiveBuffer);
			Assert::AreEqual(uint64_t(1), s.Counters().noLiveBuffer.load());
			s.Release(0);
			Assert::IsTrue(s.BeginLive(1) == 0, L"freed on release");
		}

		TEST_METHOD(MissingInputIsAVisibleFallbackOrUnavailable)
		{
			Harness with(kB);
			const auto& r = with.Resolve(0);
			Assert::IsTrue(with.Result(r, kB).final == SealOutcome::Sealed);
			Assert::AreEqual(2u, with.Result(r, kB).missingInputs, L"input 1 (A at lag 1) missing");
			const Header* hb = with.Set(kB).Read(0).header;
			Assert::IsTrue(hb->prov == Provenance::LiveFallback);
			Assert::AreEqual(2, int(hb->ancestorCount), L"positional ancestors");
			Assert::AreEqual(0u, hb->ancestors[1].cgen);
			Assert::IsTrue(hb->ancestors[0].cgen != 0);
			Assert::AreEqual(uint64_t(1), with.Set(kB).Counters().liveMissingInputs.load());

			Harness without(kB, 11, false);
			const auto& r2 = without.Resolve(0);
			Assert::IsTrue(without.Result(r2, kB).final == SealOutcome::Unavailable);
			Assert::IsTrue(without.Result(r2, kB).finalReason == SealReason::InputMissing);
			Assert::AreEqual(uint64_t(1), without.Set(kB).Counters().inputMissing.load());
			Assert::AreEqual(uint64_t(0), without.fills - 1, L"only A was filled");
		}

		TEST_METHOD(AbandonWaitsForTheProducerFence)
		{
			Harness h(kA);
			SlotSet& s = h.Set(kA);
			LaneTicket t;
			Assert::IsTrue(s.Claim(0, Provenance::AheadOfa, kNoFence, &t) == ClaimResult::Claimed);
			h.Resolve(0);   // late: rejected, live
			Assert::IsFalse(s.LaneContinue(t));
			Assert::IsFalse(s.Abandon(t, 9, 8), L"submitted engine work has not landed");
			s.Release(0);
			Assert::IsTrue(s.StateOf(0) == SlotState::ReleasedLaneOwned);
			Assert::IsTrue(s.Claim(3, Provenance::AheadOfa, kNoFence, nullptr) == ClaimResult::TooEarly,
				L"no second writer while the engine may still write");
			Assert::IsTrue(s.Abandon(t, 9, 9));
			Assert::IsTrue(s.Claim(3, Provenance::AheadOfa, kNoFence, nullptr) == ClaimResult::Claimed);
		}

		TEST_METHOD(StaleTicketCopyNeverTouchesTheCurrentHeader)
		{
			Harness h(kA);
			SlotSet& s = h.Set(kA);
			LaneTicket t;
			s.Claim(0, Provenance::AheadLane, kNoFence, &t);
			s.LaneHeader(t).honoured = h.ind.StampOf(0);
			s.LaneHeader(t).reads = h.graph.nodes[0].reads;
			const LaneTicket copy = t;
			Assert::IsTrue(s.Publish(t) == PublishResult::Published);
			h.Resolve(0);
			const uint32_t cgen = s.Read(0).header->cgen;
			LaneTicket stale = copy;
			Assert::IsTrue(s.Publish(stale) == PublishResult::Late);
			Assert::AreEqual(cgen, s.Read(0).header->cgen);
			Assert::IsTrue(s.StateOf(0) == SlotState::Sealed);
		}

		TEST_METHOD(ReleaseAfterKeepsEachHistory)
		{
			Harness h(kB);   // A history 1, B history 0
			h.Resolve(0);
			h.table.ReleaseAfter(0);
			Assert::IsTrue(h.Set(kB).StateOf(0) == SlotState::Released);
			Assert::IsTrue(h.Set(kA).StateOf(0) == SlotState::Live, L"A(0) is B(1)'s lag-1 input");
			h.Resolve(1);
			h.table.ReleaseAfter(1);
			Assert::IsTrue(h.Set(kA).StateOf(0) == SlotState::Released);
			Assert::IsTrue(h.Set(kA).StateOf(1) == SlotState::Live);
		}

		TEST_METHOD(FillDeclinedLeavesTheProductUnavailable)
		{
			Harness h(kB);
			h.declineMask = 1u << kB;
			const auto& r = h.Resolve(0);
			Assert::IsTrue(h.Result(r, kA).final == SealOutcome::Sealed);
			Assert::IsTrue(h.Result(r, kB).final == SealOutcome::Unavailable);
			Assert::IsTrue(h.Result(r, kB).finalReason == SealReason::FillDeclined);
			Assert::IsTrue(h.Set(kB).Read(0).kind == ReadInfo::None);
			Assert::AreEqual(uint64_t(1), h.table.FillDeclines());
		}

		TEST_METHOD(WithoutALaneGrantAMissIsNotCounted)
		{
			Harness h(kA);
			h.Set(kA).SetLaneGranted(false);
			const auto& r = h.Resolve(0);
			Assert::IsTrue(h.Result(r, kA).seal.reason == SealReason::InRenderOnly);
			Assert::AreEqual(uint64_t(0), h.Set(kA).Counters().missing.load());
		}

		TEST_METHOD(FullResyncRejectsLaneWorkFromBeforeIt)
		{
			Harness h(kA);
			Assert::IsTrue(h.Lane(kA, 0) == PublishResult::Published);
			Assert::IsTrue(h.Lane(kA, 1) == PublishResult::Published);
			h.Resolve(0);
			h.Set(kA).Release(0);
			// A request-time FULL clamped above the seal (frame 1 on).
			Assert::AreEqual(uint64_t(1), h.ind.Advance(VpIndicator::kFull, Cause::RendererReset, 0));
			const auto& r = h.Resolve(1);
			Assert::IsTrue(h.Result(r, kA).seal.reason == SealReason::StampMismatch);
			Assert::IsTrue(h.Result(r, kA).liveFilled);
		}

		TEST_METHOD(SameScriptGivesTheSameTrace)
		{
			auto run = [](std::vector<uint64_t>& trace) {
				Harness h(kC, 5);
				for (uint64_t n = 0; n < 24; ++n) {
					if (n % 5 != 3)
						h.Lane(kA, n);
					if (n % 4 != 1)
						h.Lane(kB, n);
					if (n % 3 != 2)
						h.Lane(kC, n);
					if (n == 9)
						h.ind.Advance(VpIndicator::kContinuity, Cause::DriftDrop, n);
					if (n == 15)
						h.ind.Advance(VpIndicator::kSettingsAnalysis, Cause::SettingsApply, n);
					const auto& r = h.Resolve(n);
					for (const ProductFrameResult& p : r) {
						const ReadInfo ri = h.Set(p.id).Read(n);
						trace.push_back((uint64_t(p.id) << 48) | (uint64_t(p.seal.reason) << 40)
							| (uint64_t(p.finalReason) << 32) | (uint64_t(ri.kind) << 24)
							| (ri.header ? ri.header->cgen : 0u));
					}
					if (n >= 1)
						h.Set(kA).Release(n - 1);
					h.Set(kB).Release(n);
					h.Set(kC).Release(n);
				}
			};
			std::vector<uint64_t> a, b;
			run(a);
			run(b);
			Assert::AreEqual(size_t(24 * 3), a.size());
			Assert::IsTrue(a == b);
		}

		// 2.5 x 10^6 frames x 2 products = 5 x 10^6 seals, plus up to 5 x 10^6 publishes from a
		// concurrent lane, with slips. Every frame is either a complete lane result or a live fill;
		// a sealed buffer is never overwritten before its release; no ancestor is lost early.
		TEST_METHOD(SealPublishStressTenMillionOperations)
		{
			Harness h(kB);
			const uint64_t frames = 2500000;
			SlotSet& a = h.Set(kA);
			SlotSet& b = h.Set(kB);
			const size_t bytes = h.Buf(kA).Bytes();
			std::atomic<uint64_t> progress(0);
			std::atomic<bool> done(false);
			std::atomic<uint64_t> laneCorrupt(0), laneReads(0);

			auto produce = [&](SlotSet& s, ProductId p, uint64_t seq) -> bool {
				LaneTicket t;
				for (;;) {
					const ClaimResult c = s.Claim(seq, Provenance::AheadLane, kNoFence, &t);
					if (c == ClaimResult::Claimed)
						break;
					if (c == ClaimResult::Stale || done.load(std::memory_order_relaxed))
						return false;
					std::this_thread::yield();
				}
				Header& hd = s.LaneHeader(t);
				LaneInputs pins;
				if (!h.table.LaneAncestors(p, seq, hd, pins)) {
					s.Abandon(t);
					return false;
				}
				while (!s.Writable(t))
					std::this_thread::yield();
				// Read every pinned input (ring slot or live buffer): it must stay intact under the pin.
				for (size_t k = 0; k < pins.count; ++k) {
					const uint64_t is = pins.seqs[k];
					const int li = pins.liveIndex[k];
					const uint8_t* src = li >= 0 ? h.Buf(kA).Live(size_t(li)) : h.Buf(kA).Ring(a.SlotOf(is));
					if (!Filled(src, bytes, Pattern(is, kA, li >= 0)))
						laneCorrupt.fetch_add(1, std::memory_order_relaxed);
					laneReads.fetch_add(1, std::memory_order_relaxed);
				}
				hd.honoured = h.ind.StampOf(seq);
				uint8_t* ring = h.Buf(p).Ring(t.slot);
				const uint8_t v = Pattern(seq, p, false);
				std::memset(ring, v, bytes / 2);
				if (!s.LaneContinue(t)) {
					pins.Unpin();
					s.Abandon(t);
					return false;
				}
				std::memset(ring + bytes / 2, v, bytes - bytes / 2);
				const bool ok = s.Publish(t) == PublishResult::Published;
				pins.Unpin();
				return ok;
			};

			std::thread lane([&] {
				for (uint64_t s = 0; s < frames && !done.load(std::memory_order_relaxed); ++s) {
					if (produce(a, kA, s))
						produce(b, kB, s);
					progress.store(s + 1, std::memory_order_release);
				}
			});
			struct StressJoinGuard {
				std::atomic<bool>& stop;
				std::thread& t;
				~StressJoinGuard() {
					stop.store(true, std::memory_order_release);
					if (t.joinable())
						t.join();
				}
			} joinGuard{ done, lane };

			uint64_t corrupt = 0, unavailable = 0, slips = 0;
			for (uint64_t n = 0; n < frames; ++n) {
				for (int spin = 0; spin < 64 && progress.load(std::memory_order_acquire) <= n; ++spin) {
				}
				if (n % 100000 == 50000 && slips < 24) {
					h.ind.Advance(VpIndicator::kContinuity, Cause::DriftDrop, n);
					++slips;
				}
				const auto& r = h.Resolve(n);
				for (ProductId p : { kA, kB }) {
					if (h.Result(r, p).final != SealOutcome::Sealed) {
						++unavailable;
						continue;
					}
					bool live = false;
					const uint8_t* bytesRead = h.ReadBytes(p, n, &live);
					if (!bytesRead || !Filled(bytesRead, bytes, Pattern(n, p, live)))
						++corrupt;
				}
				// A(n-1) is B's lag-1 ancestor until now: re-check it (never overwritten), then release.
				if (n >= 1) {
					bool live = false;
					const uint8_t* prev = h.ReadBytes(kA, n - 1, &live);
					if (!prev || !Filled(prev, bytes, Pattern(n - 1, kA, live)))
						++corrupt;
				}
				bool live = false;
				const uint8_t* cur = h.ReadBytes(kB, n, &live);
				if (cur && !Filled(cur, bytes, Pattern(n, kB, live)))
					++corrupt;
				h.table.ReleaseAfter(n);   // A(n-1) and B(n): the N2 rule
			}
			done.store(true);
			lane.join();

			Assert::AreEqual(uint64_t(0), corrupt, L"no torn, partial or overwritten buffer");
			Assert::AreEqual(uint64_t(0), laneCorrupt.load(), L"pinned inputs stay intact for lane readers");
			Assert::IsTrue(laneReads.load() > 0);
			Assert::AreEqual(uint64_t(0), unavailable);
			for (SlotSet* s : { &a, &b }) {
				const SlotCounters& c = s->Counters();
				Assert::AreEqual(uint64_t(0), c.ancestorGone.load());
				Assert::AreEqual(uint64_t(0), c.overruns.load());
				Assert::AreEqual(uint64_t(0), c.orderErrors.load());
				Assert::AreEqual(uint64_t(0), c.noLiveBuffer.load());
				Assert::AreEqual(uint64_t(0), c.inputMissing.load());
				Assert::AreEqual(frames, c.sealed.load() + c.live.load());
				Assert::IsTrue(c.live.load() > 0);
			}
			Assert::IsTrue(a.Counters().sealed.load() > 0, L"the on-time path is exercised");
			Assert::IsTrue(b.Counters().sealed.load() > 0);
			Assert::AreEqual(uint64_t(1), b.Counters().liveMissingInputs.load(), L"only B(0) lacks A(-1)");
			Logger::WriteMessage((std::string("stress: A sealed ") + std::to_string(a.Counters().sealed.load())
				+ " live " + std::to_string(a.Counters().live.load()) + " late " + std::to_string(a.Counters().late.load())
				+ " lateDiscards " + std::to_string(a.Counters().lateDiscards.load()) + "; B sealed "
				+ std::to_string(b.Counters().sealed.load()) + " invalid " + std::to_string(b.Counters().invalid.load())
				+ "; lane input reads " + std::to_string(laneReads.load()) + " pinned live skips "
				+ std::to_string(a.Counters().pinnedLiveSkips.load()))
				.c_str());
		}

		// ---- B3 X1: per-product seal lag ----

		TEST_METHOD(OnTimeOrAbsentReadNeverInheritsLag)
		{
			LagHarness h(2);
			Assert::IsTrue(h.table.Valid());
			Assert::AreEqual(2, int(h.graph.Find(kB)->sealLag));
			Assert::AreEqual(0, int(h.graph.Find(kC)->sealLag), L"the reader declares no lag and inherits none");
			Assert::AreEqual(2, int(h.table.MaxSealLag()));
			// Frame 0: a and c have lane results, b does not (its lane is behind): b is PENDING at 0.
			Assert::IsTrue(h.Lane(kA, 0));
			const auto& res = h.Resolve(0);
			const ProductFrameResult& b = h.Result(res, kB);
			Assert::IsTrue(b.pending && b.final == SealOutcome::Pending && b.finalReason == SealReason::AwaitingFinalSeal);
			Assert::IsTrue(std::string(Token(SealReason::AwaitingFinalSeal)) == "awaiting_final_seal");
			// c is sealed ON TIME at frame 0 (never Pending): b is ABSENT for it, so c is its declared missing-input form.
			const ProductFrameResult& c = h.Result(res, kC);
			Assert::IsFalse(c.pending);
			Assert::AreEqual(0, int(c.sealLag));
			Assert::IsTrue(c.liveFilled && c.final == SealOutcome::Sealed && (c.missingInputs & 1u) != 0u);
			Assert::IsTrue(h.Set(kC).Read(0).header->prov == Provenance::LiveFallback, L"visible reduced form, not a full result");
			Assert::AreEqual(uint64_t(1), h.Set(kB).Counters().onTimeAbsent.load(), L"counted on the lagged product");
			Assert::IsTrue(h.Set(kB).Read(0).kind == ReadInfo::None, L"pending is not readable");
			// The final seal of b(0) at frame 2 does not change c(0).
			h.Resolve(1);
			h.Finalize(1);
			h.Resolve(2);
			const auto& fin = h.FinalSeal(2);   // read during the render of 2, before it retires
			const ProductFrameResult& bf = h.Result(fin, kB);
			Assert::AreEqual(uint64_t(0), bf.seq);
			Assert::IsTrue(bf.liveFilled && bf.final == SealOutcome::Sealed, L"no lane result: live-filled at the final seal");
			Assert::IsTrue(h.Set(kC).Read(0).header->prov == Provenance::LiveFallback, L"the reader's frame stays what it was");
		}

		TEST_METHOD(ALaggedSealCountsAheadLiveFilledLateAndAbsent)
		{
			LagHarness h(2);
			// Frame 0: b on time -> AHEAD.
			Assert::IsTrue(h.Lane(kA, 0));
			Assert::IsTrue(h.Lane(kB, 0));
			const auto& r0 = h.Resolve(0);
			Assert::IsTrue(h.Result(r0, kB).final == SealOutcome::Sealed && h.Result(r0, kB).seal.reason == SealReason::Accepted);
			Assert::IsTrue(h.Result(r0, kC).final == SealOutcome::Sealed && h.Result(r0, kC).missingInputs == 0u, L"an ahead frame is read in full");
			h.Finalize(0);
			// Frame 1: no b lane result at 1; it publishes after the render of 1 -> LATE at frame 3.
			Assert::IsTrue(h.Lane(kA, 1));
			Assert::IsTrue(h.Resolve(1)[h.IndexOf(kB)].pending);
			Assert::IsTrue(h.Lane(kB, 1), L"a pending frame keeps its slot for the late lane result");
			h.Finalize(1);
			// Frame 2: no b lane result at all -> LIVE-FILLED at frame 4.
			Assert::IsTrue(h.Lane(kA, 2));
			Assert::IsTrue(h.Resolve(2)[h.IndexOf(kB)].pending);
			h.Finalize(2);   // b(0) was ahead: nothing to finalise
			Assert::IsTrue(h.Lane(kA, 3));
			h.Resolve(3);
			const auto& f3 = h.FinalSeal(3);
			const ProductFrameResult& late = h.Result(f3, kB);
			Assert::IsTrue(late.late && late.seq == 1u && late.final == SealOutcome::Sealed && !late.liveFilled);
			Assert::IsTrue(h.Set(kB).Read(1).kind == ReadInfo::Ring, L"the late lane result is the frame");
			h.Retire(3);
			Assert::IsTrue(h.Lane(kA, 4));
			h.Resolve(4);
			const auto& f4 = h.Finalize(4);
			Assert::IsTrue(h.Result(f4, kB).liveFilled && h.Result(f4, kB).seq == 2u);
			// Frame 3 (pending, from Resolve(3)): a resync after 3 -> ABSENT, never live-filled from pre-resync state.
			h.ind.Advance(VpIndicator::kFull, Cause::RendererReset, 5);
			Assert::IsTrue(h.Lane(kA, 5));
			h.Resolve(5);
			const auto& f5 = h.Finalize(5);
			const ProductFrameResult& rej = h.Result(f5, kB);
			Assert::IsTrue(rej.seq == 3u && rej.final == SealOutcome::Unavailable && rej.finalReason == SealReason::StampMismatch);
			Assert::IsFalse(rej.liveFilled);
			const SlotCounters& k = h.Set(kB).Counters();
			Assert::AreEqual(uint64_t(1), k.sealAhead.load());
			Assert::AreEqual(uint64_t(1), k.sealLate.load());
			Assert::AreEqual(uint64_t(1), k.sealLiveFilled.load());
			Assert::AreEqual(uint64_t(1), k.sealAbsent.load());
			Assert::AreEqual(uint64_t(1), k.lateResyncRejected.load());
			Assert::AreEqual(uint64_t(5), k.sealPending.load(), L"frames 1..5 pending (0 was ahead)");
			// a and c (sealLag 0) never count a seal class.
			Assert::AreEqual(uint64_t(0), h.Set(kA).Counters().sealAhead.load() + h.Set(kC).Counters().sealPending.load());
		}

		TEST_METHOD(ADeterministicRunSealsALaggedProductAtTheFinalSealOnly)
		{
			LagHarness h(2);
			h.table.SetDeterministicSeal(true);
			Assert::IsTrue(h.Lane(kA, 0));
			Assert::IsTrue(h.Lane(kB, 0));
			Assert::IsTrue(h.Resolve(0)[h.IndexOf(kB)].pending, L"never ahead in a deterministic run");
			h.Resolve(1);
			h.Finalize(1);
			h.Resolve(2);
			const auto& f = h.Finalize(2);
			Assert::IsTrue(h.Result(f, kB).late && h.Result(f, kB).seq == 0u);
			Assert::AreEqual(uint64_t(0), h.Set(kB).Counters().sealAhead.load());
		}

		TEST_METHOD(ASkippedFinalSealIsCountedUnfinalisedWhenTheSlotIsReused)
		{
			LagHarness h(2);
			const uint64_t ring = h.Set(kB).Ring();
			const uint64_t last = 2u + ring + 1u;
			for (uint64_t s = 0; s <= last; ++s) {
				Assert::IsTrue(h.Lane(kA, s));
				Assert::IsTrue(h.Resolve(s)[h.IndexOf(kB)].pending, L"b has no lane result: pending at N");
				if (s != 4u)
					h.FinalSeal(s);   // render start 4 skipped: the final seal of b(2) never runs
				h.Retire(s);
			}
			const SlotCounters& k = h.Set(kB).Counters();
			Assert::AreEqual(uint64_t(1), k.sealUnfinalised.load(), L"b(2) found unfinalised when its slot was reused");
			const uint64_t inFlight = 2u;   // b(last - 1), b(last): their final seals are still ahead
			Assert::AreEqual(k.sealPending.load(), k.sealLiveFilled.load() + k.sealLate.load() + k.sealAbsent.load()
				+ k.sealUnfinalised.load() + inFlight, L"every pending frame is in exactly one class");
		}

		TEST_METHOD(CompetitiveLowLatencyRunsASealLagAtZero)
		{
			for (int m = 0; m < 2; ++m) {
				const Graph g = m == 0 ? LagGraph(2, QueueMode::Competitive) : LagGraph(2, QueueMode::Normal, 0);
				Assert::IsTrue(g.valid);
				Assert::AreEqual(0, int(g.Find(kB)->sealLag));
				Assert::AreEqual(2, int(g.Find(kB)->declaredSealLag));
				Assert::AreEqual(0, int(g.maxSealLag));
				Assert::IsTrue(g.sealLagForcedZero);
				SlotTable t(g);
				Assert::AreEqual(0, int(t.MaxSealLag()));
			}
			// Lag 0 (and the forced-0 graph): the same sizes as a graph that never declared a seal lag.
			const Graph none = LagGraph(0);
			const Graph forced = LagGraph(2, QueueMode::Competitive);
			const Graph lagged = LagGraph(2);
			Assert::IsFalse(none.sealLagForcedZero);
			for (size_t i = 0; i < none.nodes.size(); ++i) {
				Assert::AreEqual(int(none.nodes[i].ring), int(forced.nodes[i].ring));
				Assert::AreEqual(int(none.nodes[i].ring) + 2, int(lagged.nodes[i].ring), L"graph K = 2: every ring + 2");
			}
			Assert::AreEqual(none.framesInFlight + 2u, lagged.framesInFlight);
		}

		TEST_METHOD(TheRegistryRejectsAnInvalidSealLag)
		{
			const char* why = "";
			Assert::IsTrue(LagRegistry(kMaxSealLag).Validate(&why));
			Assert::IsFalse(LagRegistry(uint8_t(kMaxSealLag + 1)).Validate(&why));
			Assert::IsTrue(std::string(why).find("seal lag deeper") != std::string::npos);
			std::vector<ProductDecl> d = LagRegistry(2).All();
			d[kB].backend = Backend::RenderOnly;
			Assert::IsFalse(Registry(d).Validate(&why));
			d = LagRegistry(2).All();
			d[kA].singletonStore = true;
			Assert::IsFalse(Registry(d).Validate(&why));
		}

		TEST_METHOD(ReleaseRunsTheGraphSealLagLater)
		{
			LagHarness h(2);
			const uint64_t hist = h.graph.Find(kB)->history;
			// b(0) is finalised at frame 2; with K = 2 it is released only when frame history + 2 retires (today: frame history).
			for (uint64_t s = 0; s <= hist + 2u; ++s) {
				Assert::IsTrue(h.Lane(kA, s));
				h.Resolve(s);
				h.FinalSeal(s);
				if (s >= 2u)
					Assert::IsTrue(h.Set(kB).Read(0).kind != ReadInfo::None, L"kept until its final seal and history");
				h.Retire(s);
			}
			Assert::IsTrue(h.Set(kB).Read(0).kind == ReadInfo::None, L"released K frames after today's release point");
		}

		// R22 Fix 1a (Rule 8 Red-Team adversarial test): SlotSet::ReleaseThrough unwinds render-held history on backlog
		// drops without wedging the ring, preserves newer slots, respects lane-owned ack transitions, preserves release-
		// fence monotonicity, and frees live buffers. Includes in-test negative control proving Discard-only wedges the ring.
		TEST_METHOD(ReleaseThroughUnwedgesDroppedHistoryAndPreservesNewerSlots)
		{
			const auto acceptAll = [](const Header&) { return SealReason::Accepted; };
			const auto publishFrame = [](SlotSet& s, uint64_t seq) {
				LaneTicket t;
				Assert::IsTrue(s.Claim(seq, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Claimed, L"claim frame");
				Assert::IsTrue(s.Publish(t) == PublishResult::Published, L"publish frame");
			};

			// ---- 1. In-Test Negative Control: prove the R22 ring-wedging hazard is real ----
			// history = 8, ring = 10: bootstrap frame 0 (sealed & released so slot 0 advances from initial seq 0),
			// then seal & retire frames 1..8 (retiring 1..8 leaves 1..8 held in history 8), publish 9..10 ahead,
			// then drop d = 9..16 calling ONLY Discard(d) WITHOUT ReleaseThrough.
			{
				SlotSet naive(kA, 10, 10);
				publishFrame(naive, 0);
				Assert::IsTrue(naive.Seal(0, acceptAll).outcome == SealOutcome::Sealed);
				Assert::IsTrue(naive.Release(0, 0u));
				for (uint64_t s = 1; s <= 8; ++s) {
					publishFrame(naive, s);
					const SealResult sr = naive.Seal(s, acceptAll);
					Assert::IsTrue(sr.outcome == SealOutcome::Sealed && sr.reason == SealReason::Accepted);
				}
				publishFrame(naive, 9);
				publishFrame(naive, 10);
				for (uint64_t d = 9; d <= 16; ++d) {
					const bool ok = naive.Discard(d);
					if (d <= 10)
						Assert::IsTrue(ok, L"published ahead slots 9..10 discard cleanly");
					else
						Assert::IsFalse(ok, L"slots 1..6 still hold Sealed history 1..6 -> Discard hits Overrun");
				}
				Assert::AreEqual(uint64_t(6), naive.Counters().overruns.load(), L"6 wedged history slots caused Discard overruns");
				Assert::IsTrue(naive.Claim(17, Provenance::AheadLane, kNoFence, nullptr) == ClaimResult::TooEarly,
					L"negative control: Claim(17) wedges with TooEarly because slot 7 still holds Sealed frame 7");
				const SealResult wedged = naive.Seal(17, acceptAll);
				Assert::IsTrue(wedged.outcome == SealOutcome::Unavailable && wedged.reason == SealReason::Overrun,
					L"negative control: Seal(17) hits Overrun on the wedged ring");
				Assert::AreEqual(uint64_t(7), naive.Counters().overruns.load());
			}

			// ---- 2. Protected path: ReleaseThrough(d - 8, 0) before Discard(d) across ALL 5 render-held states ----
			SlotSet prot(kA, 10, 10);
			publishFrame(prot, 0);
			Assert::IsTrue(prot.Seal(0, acceptAll).outcome == SealOutcome::Sealed);
			Assert::IsTrue(prot.Release(0, 0u));
			// Frame 1: Sealed
			publishFrame(prot, 1);
			Assert::IsTrue(prot.Seal(1, acceptAll).outcome == SealOutcome::Sealed);
			// Frame 2: Live (consumes a live-pool buffer that ReleaseThrough must free)
			Assert::IsTrue(prot.Seal(2, acceptAll).outcome == SealOutcome::NeedsLive);
			Assert::IsTrue(prot.BeginLive(2) >= 0);
			Assert::IsTrue(prot.CommitLive(2, Header()));
			// Frame 3: Rejected (no live fill)
			Assert::IsTrue(prot.Seal(3, acceptAll).outcome == SealOutcome::NeedsLive);
			// Frame 4: LiveLaneOwned (lane holds ticket t4, seal saw Writing -> RejectedLaneOwned, render committed live)
			LaneTicket t4;
			Assert::IsTrue(prot.Claim(4, Provenance::AheadLane, kNoFence, &t4) == ClaimResult::Claimed);
			Assert::IsTrue(prot.Seal(4, acceptAll).reason == SealReason::LaneLate);
			Assert::IsTrue(prot.BeginLive(4) >= 0);
			Assert::IsTrue(prot.CommitLive(4, Header()));
			// Frame 5: RejectedLaneOwned (lane holds ticket t5, seal saw Writing -> RejectedLaneOwned, no live fill)
			LaneTicket t5;
			Assert::IsTrue(prot.Claim(5, Provenance::AheadLane, kNoFence, &t5) == ClaimResult::Claimed);
			Assert::IsTrue(prot.Seal(5, acceptAll).reason == SealReason::LaneLate);
			// Frames 6..8: Sealed; Frames 9..10: Published ahead by lane
			for (uint64_t s = 6; s <= 8; ++s) {
				publishFrame(prot, s);
				Assert::IsTrue(prot.Seal(s, acceptAll).outcome == SealOutcome::Sealed);
			}
			publishFrame(prot, 9);
			publishFrame(prot, 10);

			Assert::IsTrue(prot.StateOf(1) == SlotState::Sealed);
			Assert::IsTrue(prot.StateOf(2) == SlotState::Live);
			Assert::IsTrue(prot.StateOf(3) == SlotState::Rejected);
			Assert::IsTrue(prot.StateOf(4) == SlotState::LiveLaneOwned);
			Assert::IsTrue(prot.StateOf(5) == SlotState::RejectedLaneOwned);
			Assert::IsTrue(prot.StateOf(6) == SlotState::Sealed && prot.StateOf(8) == SlotState::Sealed);
			Assert::IsTrue(prot.StateOf(9) == SlotState::Published && prot.StateOf(10) == SlotState::Published);

			for (uint64_t d = 9; d <= 16; ++d) {
				const uint64_t upTo = d - 8u;
				const uint32_t rel = prot.ReleaseThrough(upTo, 0u);
				Assert::AreEqual(1u, rel, L"each drop releases exactly one aged history frame");
				if (upTo == 4u) {
					Assert::IsTrue(prot.StateOf(4) == SlotState::ReleasedLaneOwned,
						L"LiveLaneOwned must become ReleasedLaneOwned, never Released");
					Assert::IsTrue(prot.StateOf(5) == SlotState::RejectedLaneOwned, L"newer slot 5 preserved");
					Assert::IsTrue(prot.StateOf(6) == SlotState::Sealed && prot.StateOf(8) == SlotState::Sealed,
						L"newer Sealed slots preserved");
				} else if (upTo == 5u) {
					Assert::IsTrue(prot.StateOf(5) == SlotState::ReleasedLaneOwned,
						L"RejectedLaneOwned must become ReleasedLaneOwned, never Released");
					Assert::IsTrue(prot.StateOf(6) == SlotState::Sealed && prot.StateOf(8) == SlotState::Sealed,
						L"newer slots 6..8 remain intact");
				}
				Assert::IsTrue(prot.Discard(d), L"Discard succeeds cleanly after ReleaseThrough");
			}
			// Lane-owned slots 4 and 5 stayed ReleasedLaneOwned across ReleaseThrough + Discard(14/15);
			// the worker's late Publish / Abandon must Ack cleanly to Empty with 0 orderErrors.
			Assert::IsTrue(prot.StateOf(14) == SlotState::ReleasedLaneOwned);
			Assert::IsTrue(prot.StateOf(15) == SlotState::ReleasedLaneOwned);
			Assert::IsTrue(prot.Publish(t4) == PublishResult::Late);
			Assert::IsTrue(prot.Abandon(t5));
			Assert::IsTrue(prot.StateOf(14) == SlotState::Empty && prot.StateOf(15) == SlotState::Empty,
				L"worker Ack returned lane-owned buffers cleanly");
			Assert::AreEqual(uint64_t(0), prot.Counters().orderErrors.load());
			Assert::AreEqual(uint64_t(0), prot.Counters().overruns.load());

			// Subsequent Claim(17..30) + Seal(17..30) succeed 100% with normal history=8 retires.
			for (uint64_t s = 17; s <= 30; ++s) {
				LaneTicket t;
				Assert::IsTrue(prot.Claim(s, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Claimed,
					L"post-flush Claim succeeds");
				Assert::IsTrue(prot.Publish(t) == PublishResult::Published, L"post-flush Publish succeeds");
				const SealResult sr = prot.Seal(s, acceptAll);
				Assert::IsTrue(sr.outcome == SealOutcome::Sealed && sr.reason == SealReason::Accepted,
					L"post-flush Seal accepted");
				if (s >= 25)
					Assert::AreEqual(1u, prot.ReleaseThrough(s - 8u, 0u));
			}
			Assert::AreEqual(uint64_t(0), prot.Counters().orderErrors.load());
			Assert::AreEqual(uint64_t(0), prot.Counters().overruns.load());

			// Drain remaining held frames 23..30 and prove repeated ReleaseThrough is idempotent + live pool had zero leaks.
			Assert::AreEqual(8u, prot.ReleaseThrough(30, 0u), L"drains frames 23..30");
			Assert::AreEqual(0u, prot.ReleaseThrough(30, 0u), L"repeated ReleaseThrough is a 0-release no-op");
			Assert::AreEqual(0u, prot.ReleaseThrough(10, 0u), L"older ReleaseThrough is a 0-release no-op");
			for (uint64_t s = 31; s <= 40; ++s) {
				Assert::IsTrue(prot.Seal(s, acceptAll).outcome == SealOutcome::NeedsLive);
				Assert::IsTrue(prot.BeginLive(s) >= 0, L"all 10 live buffers available: frames 2 & 4 did not leak liveOwner_");
				Assert::IsTrue(prot.CommitLive(s, Header()));
			}
			Assert::AreEqual(uint64_t(0), prot.Counters().noLiveBuffer.load());
			Assert::AreEqual(uint64_t(0), prot.Counters().orderErrors.load());

			// ---- 3. Adversarial Edge Cases: empty ring, non-render-held states untouched, release-fence monotonicity ----
			SlotSet empty(kA, 8, 4);
			Assert::AreEqual(0u, empty.ReleaseThrough(0, 0u));
			Assert::AreEqual(0u, empty.ReleaseThrough(100, 0u));
			Assert::AreEqual(0u, empty.ReleaseThrough(kSlotSeqMask, 0u));
			Assert::AreEqual(uint64_t(0), empty.Counters().orderErrors.load());

			SlotSet edges(kA, 8, 4);
			LaneTicket t0, t2;
			Assert::IsTrue(edges.Claim(0, Provenance::AheadLane, kNoFence, &t0) == ClaimResult::Claimed); // Claimed
			Assert::IsTrue(edges.StateOf(0) == SlotState::Claimed, L"Claim enters Claimed before StartWriting");
			Assert::IsTrue(edges.StartWriting(t0), L"StartWriting transitions Claimed -> Writing");
			publishFrame(edges, 1);                                                                      // Published
			Assert::IsTrue(edges.Claim(2, Provenance::AheadLane, kNoFence, &t2) == ClaimResult::Claimed);
			Assert::IsTrue(edges.Abandon(t2));                                                           // Abandoned
			publishFrame(edges, 3);
			Assert::IsTrue(edges.Seal(3, acceptAll).outcome == SealOutcome::Sealed);                     // Sealed (<= upToSeq)
			publishFrame(edges, 4);
			Assert::IsTrue(edges.Seal(4, acceptAll).outcome == SealOutcome::Sealed);                     // Sealed (> upToSeq)

			Assert::AreEqual(1u, edges.ReleaseThrough(3, 50u), L"only render-held frame 3 released");
			Assert::IsTrue(edges.StateOf(0) == SlotState::Writing, L"Writing left untouched");
			Assert::IsTrue(edges.StateOf(1) == SlotState::Published, L"Published left untouched");
			Assert::IsTrue(edges.StateOf(2) == SlotState::Abandoned, L"Abandoned left untouched");
			Assert::IsTrue(edges.StateOf(3) == SlotState::Released, L"Sealed frame 3 released");
			Assert::IsTrue(edges.StateOf(4) == SlotState::Sealed, L"newer Sealed frame 4 preserved");

			// Fence gating and monotonicity on ReleaseThrough.
			Assert::IsTrue(edges.Claim(11, Provenance::AheadLane, 49u, nullptr) == ClaimResult::ReleasePending,
				L"releaseValue 50 gates reuse before fence 50");
			LaneTicket t11;
			Assert::IsTrue(edges.Claim(11, Provenance::AheadLane, 50u, &t11) == ClaimResult::Claimed);
			Assert::IsTrue(edges.Publish(t11) == PublishResult::Published);
			Assert::IsTrue(edges.Seal(11, acceptAll).outcome == SealOutcome::Sealed);
			Assert::AreEqual(2u, edges.ReleaseThrough(11, 10u),
				L"releases both previously preserved frame 4 and frame 11; lower releaseValue must not regress stored 50");
			Assert::IsTrue(edges.StateOf(4) == SlotState::Released && edges.StateOf(11) == SlotState::Released);
			Assert::IsTrue(edges.Claim(19, Provenance::AheadLane, 49u, nullptr) == ClaimResult::ReleasePending,
				L"monotonicity kept releaseValue 50");
			Assert::IsTrue(edges.Claim(19, Provenance::AheadLane, 50u, nullptr) == ClaimResult::Claimed);
			Assert::IsTrue(edges.Abandon(t0));
			Assert::AreEqual(uint64_t(0), edges.Counters().orderErrors.load());
			Assert::AreEqual(uint64_t(0), edges.Counters().overruns.load());
		}

		// R22: two-phase Claim() -> SlotState::Claimed -> StartWriting() -> SlotState::Writing contract,
		// Seal()/Discard() preemption on Claimed causing StartWriting() to return false, plus negative control
		// proving that skipping the StartWriting gate permits duplicate Begin + Live computes on the same frame.
		TEST_METHOD(TwoPhaseClaimStartWritingAndSealPreemption)
		{
			const auto acceptAll = [](const Header&) { return SealReason::Accepted; };

			// 1. Normal two-phase flow: Claim -> Claimed -> StartWriting -> Writing -> Publish.
			SlotSet s(kA, 8, 4);
			LaneTicket t0;
			Assert::IsTrue(s.Claim(0, Provenance::AheadLane, kNoFence, &t0) == ClaimResult::Claimed);
			Assert::IsTrue(s.StateOf(0) == SlotState::Claimed, L"Claim enters phase-1 Claimed");
			Assert::IsTrue(s.LaneContinue(t0), L"LaneContinue recognizes Claimed");
			Assert::IsTrue(s.StartWriting(t0), L"StartWriting transitions Claimed -> Writing");
			Assert::IsTrue(s.StateOf(0) == SlotState::Writing, L"StartWriting enters phase-2 Writing");
			Assert::IsFalse(s.StartWriting(t0), L"StartWriting CAS requires Claimed (idempotent failure on Writing)");
			Assert::IsTrue(s.Publish(t0) == PublishResult::Published);
			Assert::IsTrue(s.StateOf(0) == SlotState::Published);

			// 2. Pre-Begin Seal preemption: Seal on Claimed -> RejectedLaneOwned (never invokes onWriting); StartWriting returns false.
			LaneTicket t1;
			Assert::IsTrue(s.Claim(1, Provenance::AheadLane, kNoFence, &t1) == ClaimResult::Claimed);
			Assert::IsTrue(s.StateOf(1) == SlotState::Claimed);
			int onWritingCalls = 0;
			const SealResult sr = s.Seal(1, acceptAll, [&]() {
				++onWritingCalls;
				return false;
			});
			Assert::IsTrue(sr.outcome == SealOutcome::NeedsLive && sr.reason == SealReason::LaneLate,
				L"Seal preempts Claimed as LaneLate");
			Assert::AreEqual(0, onWritingCalls, L"Claimed preemption never triggers onWriting cooperative handoff");
			Assert::IsTrue(s.StateOf(1) == SlotState::RejectedLaneOwned);
			Assert::IsFalse(s.StartWriting(t1), L"StartWriting returns false after Seal preempted Claimed");
			Assert::IsFalse(s.LaneContinue(t1));
			Assert::IsTrue(s.BeginLive(1) >= 0 && s.CommitLive(1, Header()));
			Assert::IsTrue(s.StateOf(1) == SlotState::LiveLaneOwned);
			Assert::IsTrue(s.Abandon(t1));
			Assert::IsTrue(s.StateOf(1) == SlotState::Live, L"Abandon acknowledges Rejected/LiveLaneOwned buffer");

			// 3. CT-M1 in-test negative control: drive a real ILaneProducer through SlotSet::Claim / Seal / BeginLive /
			// StartWriting / Publish / Abandon on the exact same pre-Begin Seal preemption race.
			// Skipping StartWriting(tn) runs ILaneProducer::Begin/RunChunk twice (render live fill + wasted lane compute -> 2);
			// gating Begin on StartWriting(tn) prevents the duplicate compute (total == 1).
			{
				class CountingProducer : public ILaneProducer {
				public:
					int beginCalls = 0;
					int runChunkCalls = 0;
					ProductId Product() const override { return kA; }
					bool Begin(const LaneJobContext& job) override
					{
						++beginCalls;
						return job.ringSlot >= 0;
					}
					ChunkResult RunChunk(const LaneJobContext&, uint32_t) override
					{
						++runChunkCalls;
						return ChunkResult::Done;
					}
				};

				struct PreemptionRun {
					int beginCalls = 0;
					int runChunkCalls = 0;
					bool startWritingAllowed = false;
					PublishResult publishResult = PublishResult::Published;
					SlotState finalState = SlotState::Empty;
				};

				auto drivePreempted = [&](bool enforceStartWritingGate) -> PreemptionRun {
					SlotSet neg(kA, 8, 4);
					CountingProducer producer;
					LaneTicket tn;
					Assert::IsTrue(neg.Claim(1, Provenance::AheadLane, kNoFence, &tn) == ClaimResult::Claimed);
					Assert::IsTrue(neg.StateOf(1) == SlotState::Claimed);

					// Render thread preempts the Claimed slot before the lane calls StartWriting/Begin and live-fills frame 1.
					Assert::IsTrue(neg.Seal(1, acceptAll).outcome == SealOutcome::NeedsLive);
					const int liveSlot = neg.BeginLive(1);
					Assert::IsTrue(liveSlot >= 0);
					LaneJobContext liveJob;
					liveJob.seq = 1;
					liveJob.ringSlot = liveSlot;
					Assert::IsTrue(producer.Begin(liveJob));
					Assert::IsTrue(producer.RunChunk(liveJob, 100) == ChunkResult::Done);
					Assert::IsTrue(neg.CommitLive(1, Header()));

					// Lane worker wakes up with its phase-1 ticket and prepares to execute Begin/RunChunk.
					PreemptionRun out;
					LaneJobContext laneJob;
					laneJob.seq = 1;
					laneJob.ticket = tn;
					laneJob.ringSlot = static_cast<int>(tn.slot);
					if (enforceStartWritingGate)
					{
						out.startWritingAllowed = neg.StartWriting(tn);
						if (out.startWritingAllowed)
						{
							if (producer.Begin(laneJob))
								(void)producer.RunChunk(laneJob, 100);
							out.publishResult = neg.Publish(tn);
						}
						else
						{
							Assert::IsTrue(neg.Abandon(tn));
						}
						Assert::AreEqual(uint64_t(0), neg.Counters().lateDiscards.load(),
							L"gated lane never wastes a late Publish discard");
					}
					else
					{
						// Unprotected naive lane skips StartWriting(tn) and invokes ILaneProducer::Begin directly.
						if (producer.Begin(laneJob))
							(void)producer.RunChunk(laneJob, 100);
						out.publishResult = neg.Publish(tn);
						Assert::IsTrue(out.publishResult == PublishResult::Late,
							L"naive lane's late Publish is rejected after preemption (work was already wasted)");
						Assert::AreEqual(uint64_t(1), neg.Counters().lateDiscards.load(),
							L"naive lane recorded a late Publish discard after duplicate compute");
						Assert::IsTrue(neg.Abandon(tn));
					}
					out.beginCalls = producer.beginCalls;
					out.runChunkCalls = producer.runChunkCalls;
					out.finalState = neg.StateOf(1);
					return out;
				};

				const PreemptionRun naive = drivePreempted(false);
				Assert::AreEqual(2, naive.beginCalls,
					L"negative control: skipping StartWriting(tn) invokes ILaneProducer::Begin twice on the preempted frame");
				Assert::AreEqual(2, naive.runChunkCalls,
					L"negative control: skipping StartWriting(tn) runs ILaneProducer::RunChunk twice");
				Assert::IsTrue(naive.finalState == SlotState::Live);

				const PreemptionRun gated = drivePreempted(true);
				Assert::IsFalse(gated.startWritingAllowed, L"StartWriting rejects preempted Claimed slot");
				Assert::AreEqual(1, gated.beginCalls,
					L"two-phase StartWriting(tn) gate keeps ILaneProducer::Begin at exactly 1 on the preempted frame");
				Assert::AreEqual(1, gated.runChunkCalls,
					L"two-phase StartWriting(tn) gate keeps ILaneProducer::RunChunk at exactly 1");
				Assert::IsTrue(gated.finalState == SlotState::Live);

				// Liveness control: without Seal preemption, StartWriting(tn) admits the producer and Publish succeeds.
				SlotSet liveCtrl(kA, 8, 4);
				CountingProducer ctrlProducer;
				LaneTicket tc;
				Assert::IsTrue(liveCtrl.Claim(1, Provenance::AheadLane, kNoFence, &tc) == ClaimResult::Claimed);
				Assert::IsTrue(liveCtrl.StartWriting(tc), L"unpreempted Claimed slot admits StartWriting");
				LaneJobContext ctrlJob;
				ctrlJob.seq = 1;
				ctrlJob.ticket = tc;
				ctrlJob.ringSlot = static_cast<int>(tc.slot);
				Assert::IsTrue(ctrlProducer.Begin(ctrlJob));
				Assert::IsTrue(ctrlProducer.RunChunk(ctrlJob, 100) == ChunkResult::Done);
				Assert::IsTrue(liveCtrl.Publish(tc) == PublishResult::Published);
				Assert::AreEqual(1, ctrlProducer.beginCalls);
				Assert::AreEqual(1, ctrlProducer.runChunkCalls);
			}

			// 4. ReleaseThrough preserves Claimed; Discard preempts Claimed -> ReleasedLaneOwned so StartWriting fails.
			SlotSet d(kA, 8, 4);
			LaneTicket tc0, tc1, tc2;
			Assert::IsTrue(d.Claim(0, Provenance::AheadLane, kNoFence, &tc0) == ClaimResult::Claimed);
			Assert::IsTrue(d.Claim(1, Provenance::AheadLane, kNoFence, &tc1) == ClaimResult::Claimed);
			Assert::IsTrue(d.StartWriting(tc1));
			Assert::IsTrue(d.Publish(tc1) == PublishResult::Published);
			Assert::IsTrue(d.Seal(1, acceptAll).outcome == SealOutcome::Sealed);
			Assert::AreEqual(1u, d.ReleaseThrough(1, 0u));
			Assert::IsTrue(d.StateOf(0) == SlotState::Claimed, L"ReleaseThrough leaves Claimed untouched");
			Assert::IsTrue(d.StateOf(1) == SlotState::Released);
			Assert::IsTrue(d.Claim(2, Provenance::AheadLane, kNoFence, &tc2) == ClaimResult::Claimed);
			Assert::IsTrue(d.Discard(2));
			Assert::IsTrue(d.StateOf(2) == SlotState::ReleasedLaneOwned);
			Assert::IsFalse(d.StartWriting(tc2), L"Discard preempts Claimed so StartWriting returns false");
			Assert::IsTrue(d.Abandon(tc2));
			Assert::IsTrue(d.StateOf(2) == SlotState::Empty);
			Assert::IsTrue(d.Abandon(tc0));
		}

		// FIX3-D2: ReleaseThrough exact-slot fault injection increments releaseThroughExactOrderErrors > 0
		// while keeping orderErrors == 0; negative control proves valid Seal->ReleaseThrough and
		// Discard->ReleaseThrough record 0 exact-order errors (including Biased(seq) wrap-around check).
		TEST_METHOD(ReleaseThroughExactOrderFaultInjectionAndNegativeControl)
		{
			const auto acceptAll = [](const Header&) { return SealReason::Accepted; };
			auto publishAndSeal = [&](SlotSet& set, uint64_t seq) {
				LaneTicket t;
				Assert::IsTrue(set.Claim(seq, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Claimed);
				Assert::IsTrue(set.StartWriting(t));
				Assert::IsTrue(set.Publish(t) == PublishResult::Published);
				Assert::IsTrue(set.Seal(seq, acceptAll).outcome == SealOutcome::Sealed);
			};

			// 1. Negative control (valid sequences): normal Seal->ReleaseThrough, Discard->ReleaseThrough,
			//    and Live->ReleaseThrough MUST record 0 releaseThroughExactOrderErrors.
			SlotSet ok(kA, 8, 4);
			for (uint64_t f = 0; f < 4; ++f) {
				publishAndSeal(ok, f);
				Assert::AreEqual(1u, ok.ReleaseThrough(f, 0u));
			}
			Assert::IsTrue(ok.Discard(4));
			Assert::AreEqual(0u, ok.ReleaseThrough(4, 0u));
			Assert::IsTrue(ok.Seal(5, acceptAll).outcome == SealOutcome::NeedsLive);
			Assert::IsTrue(ok.BeginLive(5) >= 0 && ok.CommitLive(5, Header()));
			Assert::AreEqual(1u, ok.ReleaseThrough(5, 0u));
			Assert::AreEqual(uint64_t(0), ok.Counters().releaseThroughExactOrderErrors.load(),
				L"negative control: normal Seal/Live/Discard -> ReleaseThrough records 0 exact-order errors");
			Assert::AreEqual(uint64_t(0), ok.Counters().orderErrors.load());

			// 2. Fault injection: every invalid ReleaseThrough pattern increments releaseThroughExactOrderErrors.
			SlotSet bad(kA, 8, 4);
			publishAndSeal(bad, 0);
			Assert::AreEqual(1u, bad.ReleaseThrough(0, 0u));
			Assert::AreEqual(uint64_t(0), bad.Counters().releaseThroughExactOrderErrors.load());

			// Fault A: duplicate upToSeq == releasedThrough_.
			Assert::AreEqual(0u, bad.ReleaseThrough(0, 0u));
			Assert::AreEqual(uint64_t(1), bad.Counters().releaseThroughExactOrderErrors.load(),
				L"duplicate upToSeq == releasedThrough_ increments releaseThroughExactOrderErrors");

			// Advance cleanly through frames 1..2, then inject out-of-order upToSeq < releasedThrough_.
			publishAndSeal(bad, 1);
			publishAndSeal(bad, 2);
			Assert::AreEqual(2u, bad.ReleaseThrough(2, 0u));
			Assert::AreEqual(uint64_t(1), bad.Counters().releaseThroughExactOrderErrors.load());

			// Fault B: out-of-order upToSeq < releasedThrough_.
			Assert::AreEqual(0u, bad.ReleaseThrough(1, 0u));
			Assert::AreEqual(uint64_t(2), bad.Counters().releaseThroughExactOrderErrors.load(),
				L"out-of-order upToSeq < releasedThrough_ increments releaseThroughExactOrderErrors");

			// Fault C: exact slot 3 is Empty (neither render-held nor discarded).
			Assert::AreEqual(0u, bad.ReleaseThrough(3, 0u));
			Assert::AreEqual(uint64_t(3), bad.Counters().releaseThroughExactOrderErrors.load(),
				L"Empty exact slot increments releaseThroughExactOrderErrors");

			// Fault D: exact slot 4 is Published (never sealed or discarded).
			{
				LaneTicket t4;
				Assert::IsTrue(bad.Claim(4, Provenance::AheadLane, kNoFence, &t4) == ClaimResult::Claimed);
				Assert::IsTrue(bad.StartWriting(t4));
				Assert::IsTrue(bad.Publish(t4) == PublishResult::Published);
			}
			Assert::AreEqual(0u, bad.ReleaseThrough(4, 0u));
			Assert::AreEqual(uint64_t(4), bad.Counters().releaseThroughExactOrderErrors.load(),
				L"Published exact slot increments releaseThroughExactOrderErrors");
			Assert::IsTrue(bad.StateOf(4) == SlotState::Published);

			// Fault E: exact slot 5 is Claimed.
			LaneTicket t5;
			Assert::IsTrue(bad.Claim(5, Provenance::AheadLane, kNoFence, &t5) == ClaimResult::Claimed);
			Assert::AreEqual(0u, bad.ReleaseThrough(5, 0u));
			Assert::AreEqual(uint64_t(5), bad.Counters().releaseThroughExactOrderErrors.load(),
				L"Claimed exact slot increments releaseThroughExactOrderErrors");
			Assert::IsTrue(bad.StateOf(5) == SlotState::Claimed);
			Assert::IsTrue(bad.Abandon(t5));

			// Fault F: wrap-around stale discardedSeq check (frame 6 discarded, frame 6 + ring = 14 NOT discarded).
			Assert::IsTrue(bad.Discard(6));
			Assert::AreEqual(0u, bad.ReleaseThrough(6, 0u));
			Assert::AreEqual(uint64_t(5), bad.Counters().releaseThroughExactOrderErrors.load(),
				L"exact-match Discard(6) -> ReleaseThrough(6) records 0 additional errors");
			Assert::AreEqual(0u, bad.ReleaseThrough(14, 0u));
			Assert::AreEqual(uint64_t(6), bad.Counters().releaseThroughExactOrderErrors.load(),
				L"wrapped-around frame 14 on same slot MUST NOT falsely match frame 6 discardedSeq");
			Assert::AreEqual(uint64_t(0), bad.Counters().orderErrors.load(),
				L"ReleaseThrough exact-order faults stay on releaseThroughExactOrderErrors without polluting orderErrors");
		}

		// FIX3-D5: verify O(1) steady-state releasedThrough_ cursor across consecutive frames, small gaps (< ring),
		// large gaps (>= ring full-scan fallback), and post-gap resumption + regression negative control.
		TEST_METHOD(ReleaseThroughCursorSteadyStateAndLargeGaps)
		{
			const auto acceptAll = [](const Header&) { return SealReason::Accepted; };
			auto publishAndSeal = [&](SlotSet& set, uint64_t seq, uint64_t completedFence) {
				LaneTicket t;
				Assert::IsTrue(set.Claim(seq, Provenance::AheadLane, completedFence, &t) == ClaimResult::Claimed);
				Assert::IsTrue(set.StartWriting(t));
				Assert::IsTrue(set.Publish(t) == PublishResult::Published);
				Assert::IsTrue(set.Seal(seq, acceptAll).outcome == SealOutcome::Sealed);
			};

			constexpr uint16_t kRing = 8;
			SlotSet s(kA, kRing, 4);

			// 1. Steady-state consecutive frames 0..199 (O(1) 1-slot cursor advance per frame).
			for (uint64_t f = 0; f < 200; ++f) {
				publishAndSeal(s, f, f);
				Assert::AreEqual(1u, s.ReleaseThrough(f, f + 1u));
				Assert::IsTrue(s.StateOf(f) == SlotState::Released);
			}
			Assert::AreEqual(uint64_t(0), s.Counters().releaseThroughExactOrderErrors.load());
			Assert::AreEqual(uint64_t(0), s.Counters().orderErrors.load());
			Assert::AreEqual(uint64_t(0), s.Counters().overruns.load());

			// 2. Small multi-frame gap (< ring): incremental cursor lo..upToSeq releases 200..203 and preserves 204.
			for (uint64_t f = 200; f <= 204; ++f)
				publishAndSeal(s, f, 250u);
			Assert::AreEqual(4u, s.ReleaseThrough(203, 300u));
			Assert::IsTrue(s.StateOf(200) == SlotState::Released && s.StateOf(203) == SlotState::Released);
			Assert::IsTrue(s.StateOf(204) == SlotState::Sealed, L"frame beyond upToSeq preserved");
			Assert::AreEqual(uint64_t(0), s.Counters().releaseThroughExactOrderErrors.load());

			// 3. Large gap (>= ring): upToSeq - releasedThrough_ == 8 >= kRing triggers full-scan fallback and drains 204..206.
			publishAndSeal(s, 205, 300u);
			publishAndSeal(s, 206, 300u);
			const uint64_t jumpSeq = 203u + uint64_t(kRing);   // 211 (slot 3, which held Released frame 203)
			Assert::IsTrue(s.Discard(jumpSeq));
			Assert::AreEqual(3u, s.ReleaseThrough(jumpSeq, 400u),
				L"large gap >= ring falls back to full scan and releases all 3 held frames 204..206");
			Assert::IsTrue(s.StateOf(204) == SlotState::Released && s.StateOf(205) == SlotState::Released
				&& s.StateOf(206) == SlotState::Released && s.StateOf(jumpSeq) == SlotState::Released);
			Assert::AreEqual(uint64_t(0), s.Counters().releaseThroughExactOrderErrors.load());

			// 4. Resume O(1) steady-state after large gap: slot (212 % 8 == 4) held Released frame 204 with fence 400.
			Assert::IsTrue(s.Claim(212, Provenance::AheadLane, 399u, nullptr) == ClaimResult::ReleasePending,
				L"fence 400 propagated by large-gap ReleaseThrough still gates reuse");
			publishAndSeal(s, 212, 400u);
			Assert::AreEqual(1u, s.ReleaseThrough(212, 401u));
			Assert::AreEqual(uint64_t(0), s.Counters().releaseThroughExactOrderErrors.load());

			// 5. Negative control: cursor regression (upToSeq < releasedThrough_) is caught as 0-release fault.
			Assert::AreEqual(0u, s.ReleaseThrough(211, 401u));
			Assert::AreEqual(uint64_t(1), s.Counters().releaseThroughExactOrderErrors.load(),
				L"negative control: regression below releasedThrough_ cursor is detected visibly");
			Assert::AreEqual(uint64_t(0), s.Counters().orderErrors.load());
			Assert::AreEqual(uint64_t(0), s.Counters().overruns.load());
		}

		// Prod MED-2 regression: out-of-range upToSeq (> kSlotSeqMask - ring) must return 0 early,
		// count releaseThroughExactOrderErrors, leave held slots untouched, and never poison releasedThrough_.
		TEST_METHOD(ReleaseThroughOutOfRangeReturnsEarlyWithoutPoisoningCursor)
		{
			const auto acceptAll = [](const Header&) { return SealReason::Accepted; };
			auto publishAndSeal = [&](SlotSet& set, uint64_t seq) {
				LaneTicket t;
				Assert::IsTrue(set.Claim(seq, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Claimed);
				Assert::IsTrue(set.StartWriting(t));
				Assert::IsTrue(set.Publish(t) == PublishResult::Published);
				Assert::IsTrue(set.Seal(seq, acceptAll).outcome == SealOutcome::Sealed);
			};

			constexpr uint16_t kRing = 8;
			SlotSet s(kA, kRing, 4);
			publishAndSeal(s, 1u);
			publishAndSeal(s, 2u);
			publishAndSeal(s, 3u);

			// 1. In-test negative control: valid ReleaseThrough(1, 10) succeeds with 0 exact-order errors.
			Assert::AreEqual(uint32_t(1), s.ReleaseThrough(1u, 10u),
				L"negative control: valid ReleaseThrough(1, 10) releases frame 1");
			Assert::AreEqual(uint64_t(0), s.Counters().releaseThroughExactOrderErrors.load(),
				L"negative control: valid ReleaseThrough(1, 10) records 0 releaseThroughExactOrderErrors");
			Assert::IsTrue(s.StateOf(1u) == SlotState::Released);
			Assert::IsTrue(s.StateOf(2u) == SlotState::Sealed && s.StateOf(3u) == SlotState::Sealed);

			// 2. Out-of-range fault A: UINT64_MAX returns 0, increments error count, leaves held slots Sealed.
			Assert::AreEqual(uint32_t(0), s.ReleaseThrough(UINT64_MAX, 20u),
				L"UINT64_MAX out-of-range ReleaseThrough must return 0 early without releasing held slots");
			Assert::AreEqual(uint64_t(1), s.Counters().releaseThroughExactOrderErrors.load(),
				L"UINT64_MAX out-of-range must increment releaseThroughExactOrderErrors by 1");
			Assert::IsTrue(s.StateOf(2u) == SlotState::Sealed && s.StateOf(3u) == SlotState::Sealed,
				L"UINT64_MAX out-of-range must leave held slots 2 and 3 untouched (Sealed)");

			// 3. Out-of-range fault B: exact boundary kSlotSeqMask - ring + 1 returns 0, increments error count, leaves slots Sealed.
			const uint64_t boundaryOutOfRange = kSlotSeqMask - uint64_t(kRing) + 1u;
			Assert::AreEqual(uint32_t(0), s.ReleaseThrough(boundaryOutOfRange, 20u),
				L"kSlotSeqMask - ring + 1 out-of-range ReleaseThrough must return 0 early");
			Assert::AreEqual(uint64_t(2), s.Counters().releaseThroughExactOrderErrors.load(),
				L"kSlotSeqMask - ring + 1 out-of-range must increment releaseThroughExactOrderErrors by 1");
			Assert::IsTrue(s.StateOf(2u) == SlotState::Sealed && s.StateOf(3u) == SlotState::Sealed,
				L"boundary out-of-range must leave held slots 2 and 3 untouched (Sealed)");

			// 4. Cursor non-poisoning proof: subsequent valid ReleaseThrough(2, 30) succeeds with 0 additional errors.
			Assert::AreEqual(uint32_t(1), s.ReleaseThrough(2u, 30u),
				L"subsequent valid ReleaseThrough(2, 30) must succeed returning 1 (releasedThrough_ not poisoned)");
			Assert::AreEqual(uint64_t(2), s.Counters().releaseThroughExactOrderErrors.load(),
				L"subsequent valid ReleaseThrough(2, 30) must record 0 additional exact-order errors");
			Assert::IsTrue(s.StateOf(2u) == SlotState::Released, L"slot 2 released cleanly");
			Assert::IsTrue(s.StateOf(3u) == SlotState::Sealed, L"slot 3 remains Sealed until explicitly released");
			Assert::IsTrue(s.Claim(2u + uint64_t(kRing), Provenance::AheadLane, 29u, nullptr) == ClaimResult::ReleasePending,
				L"fence 30 from valid ReleaseThrough(2, 30) gates reuse");
			Assert::IsTrue(s.Claim(2u + uint64_t(kRing), Provenance::AheadLane, 30u, nullptr) == ClaimResult::Claimed);
			Assert::AreEqual(uint32_t(1), s.ReleaseThrough(3u, 31u));
			Assert::AreEqual(uint64_t(2), s.Counters().releaseThroughExactOrderErrors.load());
			Assert::AreEqual(uint64_t(0), s.Counters().orderErrors.load());

			// 5. Initial-state boundary: out-of-range before any valid ReleaseThrough must not set hasReleasedThrough_.
			SlotSet fresh(kA, kRing, 4);
			publishAndSeal(fresh, 0u);
			Assert::AreEqual(uint32_t(0), fresh.ReleaseThrough(UINT64_MAX, 20u),
				L"out-of-range on fresh SlotSet must return 0 early");
			Assert::AreEqual(uint64_t(1), fresh.Counters().releaseThroughExactOrderErrors.load());
			Assert::IsTrue(fresh.StateOf(0u) == SlotState::Sealed);
			Assert::AreEqual(uint32_t(1), fresh.ReleaseThrough(0u, 25u),
				L"first valid ReleaseThrough(0) after initial out-of-range fault succeeds");
			Assert::AreEqual(uint64_t(1), fresh.Counters().releaseThroughExactOrderErrors.load());
			Assert::AreEqual(uint64_t(0), fresh.Counters().orderErrors.load());
		}

		// K#3 (165): 4-slot concurrent ReadPublishedBytes stress using atomic PublishedViewOf (no PinRef,
		// no non-atomic header reads) must produce zero torn/mismatched reads, with a deterministic mid-pass
		// recycle negative control proving raw buffer corruption is caught as PublishedRead::Recycled.
		TEST_METHOD(ReadPublishedBytesFourSlotStressHasZeroTornReads)
		{
			static constexpr size_t kWords = 32u;
			static constexpr size_t kPayloadBytes = kWords * sizeof(uint64_t);   // 256 bytes
			const auto acceptAll = [](const Header&) { return SealReason::Accepted; };

			auto makeWord = [](uint64_t seq, size_t idx) -> uint64_t {
				return (seq * 0x9E3779B97F4A7C15ull) ^ (uint64_t(idx) * 0xBF58476D1CE4E5B9ull) ^ 0xA5A5A5A55A5A5A5Aull;
			};
			auto checksumWords = [](const uint64_t* words) -> uint64_t {
				uint64_t h = 14695981039346656037ull;
				for (size_t i = 0; i < kWords - 1u; ++i) {
					h ^= words[i];
					h *= 1099511628211ull;
				}
				return h;
			};
			auto writePayload = [&](uint8_t* dst, uint64_t seq) {
				uint64_t words[kWords];
				words[0] = seq;
				for (size_t i = 1u; i < kWords - 1u; ++i)
					words[i] = makeWord(seq, i);
				words[kWords - 1u] = checksumWords(words);
				std::memcpy(dst, words, kPayloadBytes);
			};
			auto verifyPayload = [&](const uint8_t* src, size_t bytes, uint64_t expectedSeq) -> bool {
				if (bytes != kPayloadBytes)
					return false;
				uint64_t words[kWords];
				std::memcpy(words, src, kPayloadBytes);
				if (words[0] != expectedSeq)
					return false;
				for (size_t i = 1u; i < kWords - 1u; ++i)
					if (words[i] != makeWord(expectedSeq, i))
						return false;
				return words[kWords - 1u] == checksumWords(words);
			};

			Node n;
			n.id = kA;
			n.ring = 4u;
			n.livePool = 2u;
			n.bufferBytes = uint32_t(kPayloadBytes);

			// 1. PublishedViewOf state transitions + deterministic mid-pass recycle negative control.
			{
				SlotSet ncSet(kA, n.ring, n.livePool);
				CpuBuffers ncBufs(n);
				Assert::IsFalse(ncSet.PublishedViewOf(0u).present, L"Empty slot is not present");

				LaneTicket t0;
				Assert::IsTrue(ncSet.Claim(0u, Provenance::AheadLane, kNoFence, &t0) == ClaimResult::Claimed);
				Assert::IsFalse(ncSet.PublishedViewOf(0u).present, L"negative control: Claimed slot is not present");
				Assert::IsTrue(ncSet.StartWriting(t0));
				Assert::IsFalse(ncSet.PublishedViewOf(0u).present, L"negative control: Writing slot is not present");
				writePayload(ncBufs.Ring(size_t(t0.slot)), 0u);
				Assert::IsTrue(ncSet.Publish(t0) == PublishResult::Published);

				const SlotSet::PublishedSlotView vPub = ncSet.PublishedViewOf(0u);
				Assert::IsTrue(vPub.present && vPub.cgen != 0u,
					L"PublishedViewOf reports present with non-zero cgen when Published");

				Assert::IsTrue(ncSet.Seal(0u, acceptAll).outcome == SealOutcome::Sealed);
				const SlotSet::PublishedSlotView vSeal = ncSet.PublishedViewOf(0u);
				Assert::IsTrue(vSeal.present && vSeal.cgen == vPub.cgen,
					L"PublishedViewOf stays present with matching cgen when Sealed");

				// Deterministic mid-pass recycle: writer reclaims slot 0 and overwrites with seq 4 while reader is halfway through.
				std::vector<uint8_t> tornCopy(kPayloadBytes, 0u);
				const PublishedRead pr = ReadPublishedBytes(ncSet, ncBufs, 0u, [&](const uint8_t* ptr, size_t sz) {
					Assert::AreEqual(kPayloadBytes, sz);
					std::memcpy(tornCopy.data(), ptr, kPayloadBytes / 2u);
					Assert::IsTrue(ncSet.Release(0u, 0u));
					LaneTicket t4;
					Assert::IsTrue(ncSet.Claim(4u, Provenance::AheadLane, kNoFence, &t4) == ClaimResult::Claimed);
					Assert::IsTrue(ncSet.StartWriting(t4));
					writePayload(ncBufs.Ring(size_t(t4.slot)), 4u);
					Assert::IsTrue(ncSet.Publish(t4) == PublishResult::Published);
					std::memcpy(tornCopy.data() + kPayloadBytes / 2u, ptr + kPayloadBytes / 2u, kPayloadBytes / 2u);
				});
				Assert::IsFalse(verifyPayload(tornCopy.data(), tornCopy.size(), 0u),
					L"negative control: raw buffer read across mid-pass slot recycle is genuinely torn");
				Assert::IsTrue(pr == PublishedRead::Recycled,
					L"seqlock ReadPublishedBytes MUST catch mid-pass recycle and return PublishedRead::Recycled");

				Assert::IsTrue(ncSet.Seal(4u, acceptAll).outcome == SealOutcome::Sealed);
				Assert::IsTrue(ncSet.Release(4u, 0u));
				Assert::IsFalse(ncSet.PublishedViewOf(4u).present,
					L"negative control: Released slot is not present in PublishedViewOf");
			}

			// 2. Concurrent 4-slot reader/writer stress: 1 writer cycles seq 0..4000, 2 readers hammer ReadPublishedBytes.
			SlotSet set(kA, n.ring, n.livePool);
			CpuBuffers bufs(n);
			std::atomic<int> readersReady{ 0 };
			std::atomic<bool> stop{ false };
			std::atomic<uint64_t> activeSeq{ 0 };
			std::atomic<uint64_t> copiedCount{ 0 };
			std::atomic<uint64_t> tornReads{ 0 };

			auto readerLoop = [&]() {
				std::vector<uint8_t> local(kPayloadBytes, 0u);
				readersReady.fetch_add(1, std::memory_order_release);
				while (!stop.load(std::memory_order_acquire)) {
					const uint64_t head = activeSeq.load(std::memory_order_acquire);
					const uint64_t lo = head >= 2u ? head - 2u : 0u;
					for (uint64_t target = lo; target <= head; ++target) {
						const PublishedRead pr = ReadPublishedBytes(set, bufs, target, [&](const uint8_t* ptr, size_t sz) {
							if (sz == local.size())
								std::memcpy(local.data(), ptr, sz);
						});
						if (pr == PublishedRead::Copied) {
							copiedCount.fetch_add(1, std::memory_order_relaxed);
							if (!verifyPayload(local.data(), local.size(), target))
								tornReads.fetch_add(1, std::memory_order_relaxed);
						}
					}
					std::this_thread::yield();
				}
			};

			struct ThreadJoinGuard {
				std::atomic<bool>& stopFlag;
				std::thread r1;
				std::thread r2;
				explicit ThreadJoinGuard(std::atomic<bool>& s) : stopFlag(s) {}
				~ThreadJoinGuard()
				{
					stopFlag.store(true, std::memory_order_release);
					if (r1.joinable())
						r1.join();
					if (r2.joinable())
						r2.join();
				}
			} readers(stop);

			readers.r1 = std::thread(readerLoop);
			readers.r2 = std::thread(readerLoop);
			while (readersReady.load(std::memory_order_acquire) < 2)
				std::this_thread::yield();

			for (uint64_t seq = 0u; seq <= 4000u; ++seq) {
				LaneTicket t;
				Assert::IsTrue(set.Claim(seq, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Claimed);
				Assert::IsTrue(set.StartWriting(t));
				writePayload(bufs.Ring(size_t(t.slot)), seq);
				Assert::IsTrue(set.Publish(t) == PublishResult::Published);
				activeSeq.store(seq, std::memory_order_release);
				Assert::IsTrue(set.Seal(seq, acceptAll).outcome == SealOutcome::Sealed);
				if (seq >= 2u)
					Assert::IsTrue(set.Release(seq - 2u, 0u));
				if ((seq & 31u) == 0u)
					std::this_thread::yield();
			}

			stop.store(true, std::memory_order_release);
			if (readers.r1.joinable())
				readers.r1.join();
			if (readers.r2.joinable())
				readers.r2.join();

			Assert::AreEqual(uint64_t(0), tornReads.load(),
				L"K#3 (165): zero torn or mismatched-seq reads across 4000-frame 4-slot concurrent stress");
			Assert::IsTrue(copiedCount.load() > 0u,
				L"concurrent readers observed real PublishedRead::Copied hits");
		}

		// K#3 (168): direct SlotSet::Unclaim restores initial Empty and previously Released slots (preserving
		// releaseValue gating) without burning the target seq, and cleanly acknowledges preempted slots.
		TEST_METHOD(UnclaimRestoresReleasedAndEmptySlotsWithoutBurningSeq)
		{
			const auto acceptAll = [](const Header&) { return SealReason::Accepted; };
			auto fillSealRelease = [&](SlotSet& s, uint64_t seq, uint64_t releaseFence) {
				LaneTicket t;
				Assert::IsTrue(s.Claim(seq, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Claimed);
				Assert::IsTrue(s.StartWriting(t));
				Assert::IsTrue(s.Publish(t) == PublishResult::Published);
				Assert::IsTrue(s.Seal(seq, acceptAll).outcome == SealOutcome::Sealed);
				Assert::IsTrue(s.Release(seq, releaseFence));
			};

			// Case A: initial Empty slot -> Claim(0) -> Unclaim(t) restores Empty -> Claim(0) succeeds and publishes.
			{
				SlotSet sA(kA, 4, 2);
				LaneTicket t0;
				Assert::IsTrue(sA.Claim(0u, Provenance::AheadLane, kNoFence, &t0) == ClaimResult::Claimed);
				Assert::IsTrue(sA.StateOf(0u) == SlotState::Claimed);
				Assert::IsTrue(sA.Unclaim(t0), L"Unclaim on still-Claimed initial Empty slot returns true");
				Assert::IsFalse(t0.valid, L"Unclaim invalidates ticket");
				Assert::IsTrue(sA.StateOf(0u) == SlotState::Empty, L"slot restored to Empty");

				LaneTicket t0b;
				Assert::IsTrue(sA.Claim(0u, Provenance::AheadLane, kNoFence, &t0b) == ClaimResult::Claimed,
					L"frame 0 is claimable again after Unclaim");
				Assert::IsTrue(sA.StartWriting(t0b));
				Assert::IsTrue(sA.Publish(t0b) == PublishResult::Published, L"re-claimed frame 0 publishes cleanly");
				Assert::IsTrue(sA.StateOf(0u) == SlotState::Published);
			}

			// Case B: Released slot with releaseValue = 55 -> Claim(4) -> Unclaim(t) restores Released(0) and keeps fence 55.
			{
				SlotSet sB(kA, 4, 2);
				fillSealRelease(sB, 0u, 55u);
				Assert::IsTrue(sB.StateOf(0u) == SlotState::Released);

				LaneTicket t4;
				Assert::IsTrue(sB.Claim(4u, Provenance::AheadLane, 55u, &t4) == ClaimResult::Claimed);
				Assert::IsTrue(sB.Unclaim(t4), L"Unclaim on still-Claimed previously-Released slot returns true");
				Assert::IsFalse(t4.valid);
				Assert::IsTrue(sB.StateOf(0u) == SlotState::Released, L"slot restored to Released(0)");
				Assert::IsTrue(sB.Claim(4u, Provenance::AheadLane, 54u, nullptr) == ClaimResult::ReleasePending,
					L"releaseValue 55 is STILL enforced after Unclaim");

				LaneTicket t4b;
				Assert::IsTrue(sB.Claim(4u, Provenance::AheadLane, 55u, &t4b) == ClaimResult::Claimed,
					L"frame 4 is claimable again once fence 55 completes");
				Assert::IsTrue(sB.StartWriting(t4b));
				Assert::IsTrue(sB.Publish(t4b) == PublishResult::Published);
				Assert::IsTrue(sB.StateOf(4u) == SlotState::Published);
			}

			// In-test negative control: Abandon(t) instead of Unclaim(t) burns seq 4 (subsequent Claim(4) returns Stale).
			{
				SlotSet sNeg(kA, 4, 2);
				fillSealRelease(sNeg, 0u, 55u);
				LaneTicket tNeg;
				Assert::IsTrue(sNeg.Claim(4u, Provenance::AheadLane, 55u, &tNeg) == ClaimResult::Claimed);
				Assert::IsTrue(sNeg.Abandon(tNeg));
				Assert::IsTrue(sNeg.Claim(4u, Provenance::AheadLane, 55u, nullptr) == ClaimResult::Stale,
					L"negative control: Abandon burns frame 4 so Claim(4) returns Stale");
			}

			// Case C: preempted by Seal -> Claim(5) -> Seal(5) (RejectedLaneOwned) -> Unclaim returns false and acknowledges.
			{
				SlotSet sC(kA, 4, 2);
				fillSealRelease(sC, 1u, 0u);   // slot 1 advances to Released(1) so frame 5 is claimable on slot 1
				LaneTicket t5;
				Assert::IsTrue(sC.Claim(5u, Provenance::AheadLane, kNoFence, &t5) == ClaimResult::Claimed);
				const SealResult sr = sC.Seal(5u, acceptAll);
				Assert::IsTrue(sr.outcome == SealOutcome::NeedsLive && sr.reason == SealReason::LaneLate);
				Assert::IsTrue(sC.StateOf(5u) == SlotState::RejectedLaneOwned);
				Assert::IsFalse(sC.Unclaim(t5), L"preempted Claimed slot cannot Unclaim (returns false and calls Ack)");
				Assert::IsFalse(t5.valid);
				Assert::IsTrue(sC.StateOf(5u) == SlotState::Rejected,
					L"failed Unclaim cleanly acknowledged RejectedLaneOwned -> Rejected");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ReleaseThroughCatchesUpSlotSeqAfterBurstDropOverrun)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReleaseThroughCatchesUpSlotSeqAfterBurstDropOverrun)
		{
			const auto acceptAll = [](const Header&) { return SealReason::Accepted; };
			auto publishAndSeal = [&](SlotSet& set, uint64_t seq) {
				LaneTicket t;
				Assert::IsTrue(set.Claim(seq, Provenance::AheadLane, kNoFence, &t) == ClaimResult::Claimed);
				Assert::IsTrue(set.StartWriting(t));
				Assert::IsTrue(set.Publish(t) == PublishResult::Published);
				Assert::IsTrue(set.Seal(seq, acceptAll).outcome == SealOutcome::Sealed);
			};

			constexpr uint16_t kRing = 8;

			// Case A: 1-revolution (>= ring_) burst drop hits active Sealed slot 0 (frame 0).
			SlotSet s(kA, kRing, 4);
			publishAndSeal(s, 0u);
			Assert::IsFalse(s.Discard(uint64_t(kRing)),
				L"Discard(ring_) on active Sealed slot 0 must fail as an overrun");
			Assert::AreEqual(uint64_t(1), s.Counters().overruns.load(),
				L"burst drop hitting active Sealed slot must increment overruns");
			// Negative control: BEFORE ReleaseThrough catches up w.seq, Claim(2 * ring_) is still TooEarly.
			Assert::IsTrue(s.Claim(uint64_t(kRing) * 2u, Provenance::AheadLane, kNoFence, nullptr) == ClaimResult::TooEarly,
				L"negative control: before ReleaseThrough, slot 0 still lags behind frame 2 * ring_");

			Assert::AreEqual(1u, s.ReleaseThrough(uint64_t(kRing), 50u),
				L"ReleaseThrough(ring_) releases Sealed slot 0 and advances its w.seq past the dropped revolution");
			Assert::IsTrue(s.StateOf(uint64_t(kRing)) == SlotState::Released,
				L"slot 0 w.seq caught up to Biased(ring_) in Released state");
			Assert::IsTrue(s.Claim(uint64_t(kRing) * 2u, Provenance::AheadLane, 49u, nullptr) == ClaimResult::ReleasePending,
				L"releaseValue 50 still gates reuse after w.seq catch-up");
			Assert::IsTrue(s.Claim(uint64_t(kRing) * 2u, Provenance::AheadLane, 50u, nullptr) == ClaimResult::Claimed,
				L"after ReleaseThrough(ring_), Claim(2 * ring_) succeeds on slot 0");
			Assert::AreEqual(uint64_t(0), s.Counters().orderErrors.load());

			// Case B: 2-revolution burst drop catches up both the active Sealed slot 0 and lagging Empty slot 1.
			SlotSet s2(kA, kRing, 4);
			publishAndSeal(s2, 0u);
			const uint64_t jumpSeq = uint64_t(kRing) * 2u;   // 16
			Assert::IsFalse(s2.Discard(jumpSeq),
				L"Discard(2 * ring_) on active Sealed slot 0 must fail as an overrun");
			Assert::AreEqual(uint64_t(1), s2.Counters().overruns.load());
			// Negative control: BEFORE ReleaseThrough, both Sealed slot 0 and Empty slot 1 return TooEarly.
			Assert::IsTrue(s2.Claim(jumpSeq + uint64_t(kRing), Provenance::AheadLane, kNoFence, nullptr) == ClaimResult::TooEarly,
				L"negative control: before ReleaseThrough, Sealed slot 0 returns TooEarly for frame 3 * ring_");
			Assert::IsTrue(s2.Claim(jumpSeq + 1u, Provenance::AheadLane, kNoFence, nullptr) == ClaimResult::TooEarly,
				L"negative control: before ReleaseThrough, Empty slot 1 returns TooEarly for frame 2 * ring_ + 1");

			Assert::AreEqual(1u, s2.ReleaseThrough(jumpSeq, 0u),
				L"ReleaseThrough(2 * ring_) releases Sealed slot 0 and advances lagging free slots");
			Assert::IsTrue(s2.Claim(jumpSeq + uint64_t(kRing), Provenance::AheadLane, 0u, nullptr) == ClaimResult::Claimed,
				L"after ReleaseThrough(2 * ring_), Claim(3 * ring_) succeeds on caught-up slot 0");
			Assert::IsTrue(s2.Claim(jumpSeq + uint64_t(kRing) + 1u, Provenance::AheadLane, ~uint64_t(0), nullptr) == ClaimResult::TooEarly,
				L"negative control: ReleaseThrough(2 * ring_) must not over-advance Empty slot 1 past frame 2 * ring_ + 1");
			Assert::IsTrue(s2.Claim(jumpSeq + 1u, Provenance::AheadLane, 0u, nullptr) == ClaimResult::Claimed,
				L"after ReleaseThrough(2 * ring_), Claim(2 * ring_ + 1) succeeds on caught-up Empty slot 1");
			Assert::AreEqual(uint64_t(0), s2.Counters().orderErrors.load());

			// Case C: lane-owned states (RejectedLaneOwned, LiveLaneOwned, pre-existing ReleasedLaneOwned)
			// must have w.seq caught up by ReleaseThrough so Abandon (via private Ack) immediately unlocks Claim.
			{
				// C1: RejectedLaneOwned on slot 0 (frame 0).
				SlotSet s3(kA, kRing, 4);
				LaneTicket t0;
				Assert::IsTrue(s3.Claim(0u, Provenance::AheadLane, kNoFence, &t0) == ClaimResult::Claimed);
				Assert::IsTrue(s3.StartWriting(t0));
				const SealResult sr = s3.Seal(0u, acceptAll);
				Assert::IsTrue(sr.outcome == SealOutcome::NeedsLive && sr.reason == SealReason::LaneLate);
				Assert::IsTrue(s3.StateOf(0u) == SlotState::RejectedLaneOwned);
				Assert::IsFalse(s3.Discard(uint64_t(kRing)),
					L"Discard(ring_) on RejectedLaneOwned slot 0 must fail as an overrun");
				Assert::AreEqual(uint64_t(1), s3.Counters().overruns.load());
				Assert::AreEqual(1u, s3.ReleaseThrough(uint64_t(kRing), 0u),
					L"ReleaseThrough(ring_) transitions RejectedLaneOwned slot 0 to ReleasedLaneOwned and advances w.seq");
				Assert::IsTrue(s3.StateOf(uint64_t(kRing)) == SlotState::ReleasedLaneOwned,
					L"RejectedLaneOwned slot 0 must advance w.seq to Biased(ring_) in ReleasedLaneOwned state");
				Assert::IsTrue(s3.Abandon(t0),
					L"Abandon (Ack) must release caught-up ReleasedLaneOwned slot 0 to Empty");
				Assert::IsTrue(s3.WordFor(uint64_t(kRing)).seq == uint64_t(kRing) * 2u &&
					s3.StateOf(uint64_t(kRing)) == SlotState::Empty,
					L"Abandon must leave slot 0 Empty at Biased(ring_)");
				Assert::IsTrue(s3.Claim(uint64_t(kRing) * 2u, Provenance::AheadLane, 0u, nullptr) == ClaimResult::Claimed,
					L"after ReleaseThrough + Abandon on RejectedLaneOwned, Claim(2 * ring_) succeeds immediately");
				Assert::AreEqual(uint64_t(0), s3.Counters().orderErrors.load());
			}
			{
				// C2: LiveLaneOwned on slot 0 (frame 0).
				SlotSet s4(kA, kRing, 4);
				LaneTicket t0;
				Assert::IsTrue(s4.Claim(0u, Provenance::AheadLane, kNoFence, &t0) == ClaimResult::Claimed);
				Assert::IsTrue(s4.StartWriting(t0));
				const SealResult sr = s4.Seal(0u, acceptAll);
				Assert::IsTrue(sr.outcome == SealOutcome::NeedsLive && sr.reason == SealReason::LaneLate);
				Assert::IsTrue(s4.BeginLive(0u) >= 0);
				Header liveHdr{};
				liveHdr.prov = Provenance::LiveRender;
				Assert::IsTrue(s4.CommitLive(0u, liveHdr));
				Assert::IsTrue(s4.StateOf(0u) == SlotState::LiveLaneOwned);
				Assert::IsFalse(s4.Discard(uint64_t(kRing)),
					L"Discard(ring_) on LiveLaneOwned slot 0 must fail as an overrun");
				Assert::AreEqual(uint64_t(1), s4.Counters().overruns.load());
				Assert::AreEqual(1u, s4.ReleaseThrough(uint64_t(kRing), 0u),
					L"ReleaseThrough(ring_) transitions LiveLaneOwned slot 0 to ReleasedLaneOwned and advances w.seq");
				Assert::IsTrue(s4.StateOf(uint64_t(kRing)) == SlotState::ReleasedLaneOwned,
					L"LiveLaneOwned slot 0 must advance w.seq to Biased(ring_) in ReleasedLaneOwned state");
				Assert::IsTrue(s4.Abandon(t0),
					L"Abandon (Ack) must release caught-up ReleasedLaneOwned slot 0 to Empty");
				Assert::IsTrue(s4.WordFor(uint64_t(kRing)).seq == uint64_t(kRing) * 2u &&
					s4.StateOf(uint64_t(kRing)) == SlotState::Empty,
					L"Abandon must leave slot 0 Empty at Biased(ring_)");
				Assert::IsTrue(s4.Claim(uint64_t(kRing) * 2u, Provenance::AheadLane, 0u, nullptr) == ClaimResult::Claimed,
					L"after ReleaseThrough + Abandon on LiveLaneOwned, Claim(2 * ring_) succeeds immediately");
				Assert::AreEqual(uint64_t(0), s4.Counters().orderErrors.load());
			}
			{
				// C3: pre-existing ReleasedLaneOwned on slot 1 (frame 1).
				SlotSet s5(kA, kRing, 4);
				LaneTicket t1;
				Assert::IsTrue(s5.Claim(1u, Provenance::AheadLane, kNoFence, &t1) == ClaimResult::Claimed);
				Assert::IsTrue(s5.StartWriting(t1));
				Assert::IsTrue(s5.Discard(1u));
				Assert::IsTrue(s5.StateOf(1u) == SlotState::ReleasedLaneOwned);
				// Negative control: before ReleaseThrough catches up w.seq, Claim(2 * ring_ + 1) is TooEarly.
				Assert::IsTrue(s5.Claim(uint64_t(kRing) * 2u + 1u, Provenance::AheadLane, kNoFence, nullptr) == ClaimResult::TooEarly,
					L"negative control: before ReleaseThrough, pre-existing ReleasedLaneOwned slot 1 lags behind 2 * ring_ + 1");
				Assert::AreEqual(0u, s5.ReleaseThrough(uint64_t(kRing) + 1u, 0u),
					L"Case C3: catching up an already-ReleasedLaneOwned slot must not count as a fresh release");
				Assert::IsTrue(s5.StateOf(uint64_t(kRing) + 1u) == SlotState::ReleasedLaneOwned,
					L"pre-existing ReleasedLaneOwned slot 1 must advance w.seq to Biased(ring_ + 1)");
				Assert::IsTrue(s5.Abandon(t1),
					L"Abandon (Ack) must release caught-up pre-existing ReleasedLaneOwned slot 1 to Empty");
				Assert::IsTrue(s5.WordFor(uint64_t(kRing) + 1u).seq == uint64_t(kRing) * 2u + 1u &&
					s5.StateOf(uint64_t(kRing) + 1u) == SlotState::Empty,
					L"Abandon must leave slot 1 Empty at Biased(ring_ + 1)");
				Assert::IsTrue(s5.Claim(uint64_t(kRing) * 2u + 1u, Provenance::AheadLane, 0u, nullptr) == ClaimResult::Claimed,
					L"after ReleaseThrough + Abandon on pre-existing ReleasedLaneOwned, Claim(2 * ring_ + 1) succeeds immediately");
				Assert::AreEqual(uint64_t(0), s5.Counters().orderErrors.load());
			}
		}
	};
}
