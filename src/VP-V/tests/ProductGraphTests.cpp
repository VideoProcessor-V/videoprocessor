// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Skeleton S0 (src/VP-V/core/Products.h, ProductGraph.h): registry validation, closures over
// inputs (each product once), substitution without an optical-flow engine, slot counts, rebuild
// triggers, the graph counter, Indicator ring sizing (N6) and determinism. CPU only.

#include <VP-V/core/ProductGraph.h>

#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace ProductGraphTestsNs
{
	using namespace VpSkeleton;
	using VpIndicator::Bit;
	using VpIndicator::Indicator;
	using VpIndicator::Stamp;
	using VpResync::Cause;

	ConsumerDecl Consumer(uint16_t id, ProductId p, uint8_t lag = 0, bool span = false)
	{
		ConsumerDecl c;
		c.id = id;
		c.name = "test consumer";
		AddConsume(c, p, lag);
		c.holdsSpan = span;
		return c;
	}

	GraphSettings Settings(uint8_t r = 0, uint8_t l = 1)
	{
		GraphSettings gs;
		gs.dims.width = 1920;
		gs.dims.height = 1080;
		gs.renderAhead = r;
		gs.laneLead = l;
		gs.queueDepth = 6;
		gs.lookAheadWalk = 2;
		return gs;
	}

	std::vector<ProductId> Order(const Graph& g)
	{
		std::vector<ProductId> o;
		for (const Node& n : g.nodes)
			o.push_back(n.id);
		return o;
	}

	TEST_CLASS(ProductGraphTests)
	{
	public:
		TEST_METHOD(FirstProductsRegistryIsValid)
		{
			const Registry reg = FirstProducts();
			const char* why = nullptr;
			Assert::IsTrue(reg.Validate(&why), L"first products validate");
			Assert::AreEqual(size_t(kFirstProductCount), reg.Size());
			for (ProductId p = 0; p < kFirstProductCount; ++p)
				Assert::IsTrue(reg.Has(p));
		}

		TEST_METHOD(RegistryRejectsUnknownInputsCyclesAndBadSubstitutes)
		{
			std::vector<ProductDecl> d(2);
			d[0].id = 0;
			d[1].id = 1;
			detail::AddInput(d[0], 5, 0);
			const char* why = nullptr;
			Assert::IsFalse(Registry(d).Validate(&why));
			Assert::AreEqual(std::string("unknown input product"), std::string(why));

			d[0].inputCount = 0;
			detail::AddInput(d[0], 1, 0);
			detail::AddInput(d[1], 0, 0);
			Assert::IsFalse(Registry(d).Validate(&why));
			Assert::AreEqual(std::string("lag-0 cycle between products"), std::string(why));

			// A lag-1 back edge (a temporal recursion) is fine.
			d[1].inputs[0].lag = 1;
			Assert::IsTrue(Registry(d).Validate(&why));

			d[0].noOfaSubstitute = 1;   // product 0 is not an optical-flow product
			Assert::IsFalse(Registry(d).Validate(&why));
			Assert::AreEqual(std::string("bad optical-flow substitute"), std::string(why));
		}

		TEST_METHOD(ClosurePullsInputsOnceInTopologicalOrder)
		{
			const Registry reg = FirstProducts();
			std::vector<ConsumerDecl> cs{ Consumer(1, kP3AnalysisField), Consumer(2, kP2VectorPair),
				Consumer(3, kP3AnalysisField) };
			const Graph g = BuildGraph(reg, cs, Settings());
			Assert::IsTrue(g.valid);
			const std::vector<ProductId> expect{ kP1HalfLuma, kP2VectorPair, kP3AnalysisField };
			Assert::IsTrue(expect == Order(g), L"P1, P2, P3 once each, inputs first");
			Assert::IsFalse(g.Has(kP4SourceStats));
			Assert::IsFalse(g.Has(kP2mMatcherPair));
			// Every node honours the graph counter.
			for (const Node& n : g.nodes)
				Assert::IsTrue((n.reads & Bit(VpIndicator::kGraph)) != 0);
		}

		TEST_METHOD(NoConsumerMeansAnEmptyGraph)
		{
			const Graph g = BuildGraph(FirstProducts(), {}, Settings());
			Assert::IsTrue(g.valid);
			Assert::AreEqual(size_t(0), g.nodes.size());
			Assert::AreEqual(uint64_t(0), g.totalRingBytes);
		}

		TEST_METHOD(EntranceAheadPullsTheRebaseDecisionAndTheFieldChain)
		{
			const Graph g = BuildGraph(FirstProducts(), { Consumer(1, kP6EntranceAhead) }, Settings());
			Assert::IsTrue(g.valid);
			const std::vector<ProductId> expect{ kP0RebaseDecision, kP1HalfLuma, kP2VectorPair, kP3AnalysisField,
				kP6EntranceAhead };
			Assert::IsTrue(expect == Order(g));
			Assert::IsTrue(g.hasRebasedPlane);
		}

		TEST_METHOD(WithoutAnEngineTheMatcherPairReplacesTheVectorPair)
		{
			GraphSettings gs = Settings();
			gs.ofaPresent = false;
			const Graph g = BuildGraph(FirstProducts(), { Consumer(1, kP3AnalysisField) }, gs);
			Assert::IsTrue(g.valid);
			Assert::IsFalse(g.Has(kP2VectorPair));
			Assert::IsTrue(g.Has(kP2mMatcherPair));
			const Node* p3 = g.Find(kP3AnalysisField);
			Assert::IsNotNull(p3);
			bool readsMatcher = false;
			for (size_t k = 0; k < p3->inputCount; ++k)
				readsMatcher = readsMatcher || p3->inputs[k].product == kP2mMatcherPair;
			Assert::IsTrue(readsMatcher, L"P3's input redirects to the matcher pair");
			Assert::AreEqual(ProductId(kP2VectorPair), g.Find(kP2mMatcherPair)->declared);
		}

		TEST_METHOD(RingSizesFollowTheDesignFormula)
		{
			const Registry reg = FirstProducts();
			// Design example: P2 (history 1, R 0-1, L 1) -> 4-5.
			for (uint8_t r = 0; r <= 1; ++r) {
				const Graph g = BuildGraph(reg, { Consumer(1, kP2VectorPair) }, Settings(r, 1));
				const Node* p2 = g.Find(kP2VectorPair);
				Assert::AreEqual(int(4 + r), int(p2->ring));
				Assert::AreEqual(int(1 + 1 + r), int(p2->livePool), L"history + 1 + R");
				Assert::AreEqual(p2->bufferBytes * p2->ring, p2->ringBytes);
			}
			// A pair consumer holding the next frame's product through the span adds one.
			const Graph span = BuildGraph(reg, { Consumer(1, kP2VectorPair, 0, true) }, Settings(0, 1));
			Assert::AreEqual(5, int(span.Find(kP2VectorPair)->ring));
			Assert::AreEqual(4, int(span.Find(kP1HalfLuma)->ring), L"the span slot is only for the held product");
			// One spare live buffer per input reference lane jobs hold; a render-only product has no ring memory.
			const Graph field = BuildGraph(reg, { Consumer(1, kP3AnalysisField) }, Settings(0, 1));
			Assert::AreEqual(1 + 1 + 0 + 4, int(field.Find(kP1HalfLuma)->livePool), L"P2 and P3 each read P1 twice");
			Assert::AreEqual(1 + 1 + 0 + 1, int(field.Find(kP2VectorPair)->livePool));
			Assert::AreEqual(1 + 1 + 0, int(field.Find(kP3AnalysisField)->livePool));
			// Render-only: no lane lead, no rejected spare. P0 history 1 + 1 + R.
			const Graph p0 = BuildGraph(reg, { Consumer(1, kP0RebaseDecision) }, Settings(2, 1));
			Assert::AreEqual(int(1 + 1 + 2), int(p0.Find(kP0RebaseDecision)->ring));
			Assert::AreEqual(uint64_t(0), p0.Find(kP0RebaseDecision)->ringBytes);
			// A consumer reading at lag 3 raises the history.
			const Graph lag = BuildGraph(reg, { Consumer(1, kP4SourceStats, 3) }, Settings(0, 1));
			Assert::AreEqual(3, int(lag.Find(kP4SourceStats)->history));
			Assert::AreEqual(3 + 1 + 0 + 1 + 1, int(lag.Find(kP4SourceStats)->ring));
		}

		TEST_METHOD(BufferBytesScaleWithDims)
		{
			GraphSettings gs = Settings();
			gs.dims.width = 3840;
			gs.dims.height = 2160;
			const Graph g = BuildGraph(FirstProducts(), { Consumer(1, kP6EntranceAhead) }, gs);
			Assert::AreEqual(uint64_t(3840) * 2160 * 8, g.Find(kP6EntranceAhead)->bufferBytes);
			// Half + quarter luma (16-bit R16 + 8-bit engine view per A5).
			Assert::AreEqual(uint64_t(1920) * 1080 * 3 + uint64_t(960) * 540 * 3, g.Find(kP1HalfLuma)->bufferBytes);
			// Odd sizes round up per cell.
			Dims odd{ 1921, 1081 };
			Assert::AreEqual(uint64_t(961) * 541, CellsAt(odd, 1));
		}

		TEST_METHOD(FramesInFlightSizeTheIndicatorRing)
		{
			GraphSettings gs = Settings(2, 1);
			gs.queueDepth = 40;
			gs.lookAheadWalk = 8;
			const Graph g = BuildGraph(FirstProducts(), { Consumer(1, kP3AnalysisField) }, gs);
			// queue 40 + walk 8 + max history 1 + R 2 + L 1 + 1.
			Assert::AreEqual(size_t(53), g.framesInFlight);
			Assert::AreEqual(Indicator::RequiredCapacity(53), g.IndicatorCapacity());
			Assert::IsTrue(g.IndicatorCapacity() >= 53 * Indicator::kMaxEventsPerFrame);
		}

		TEST_METHOD(UnknownConsumedProductMakesAnInvalidGraph)
		{
			const Graph g = BuildGraph(FirstProducts(), { Consumer(1, 99) }, Settings());
			Assert::IsFalse(g.valid);
			Assert::AreEqual(std::string("a consumer asks for an unknown product"), std::string(g.error));
		}

		// A CPU store of history `h` read at lag 0 by a CPU reader: the smallest shape that can overflow the slot counts.
		static Registry DeepHistoryRegistry(uint8_t h)
		{
			std::vector<ProductDecl> d;
			ProductDecl deep = detail::Make(0, "deep", "deep history", Backend::Cpu, h, Tier::T0, Bit(VpIndicator::kFull), 0);
			deep.size.fixedBytes = 64;
			d.push_back(deep);
			ProductDecl reader = detail::Make(1, "reader", "reader", Backend::Cpu, 0, Tier::T0, Bit(VpIndicator::kFull), 0);
			detail::AddInput(reader, 0, 0);
			reader.size.fixedBytes = 64;
			d.push_back(reader);
			return Registry(d);
		}

		TEST_METHOD(RingSlotOverflowIsRejectedVisiblyNeverClamped)
		{
			// ring = 250 + 1 + R 5 + L 1 + q 1 = 258 > 255: an invalid graph with a plain reason, not a ring smaller than history + 1.
			const Graph g = BuildGraph(DeepHistoryRegistry(250), { Consumer(1, 1) }, Settings(5, 1));
			Assert::IsFalse(g.valid);
			Assert::IsTrue(std::string(g.error).find("ring slots") != std::string::npos);
			Assert::IsTrue(g.nodes.empty() && g.errorProduct == 0);
			Assert::IsTrue(g.ErrorText().find("(deep)") != std::string::npos, L"the reason names the product");
			// The same product with room is built, and its ring is exactly the formula (no clamp involved).
			const Graph ok = BuildGraph(DeepHistoryRegistry(250), { Consumer(1, 1) }, Settings(2, 1));
			Assert::IsTrue(ok.valid);
			Assert::AreEqual(250 + 1 + 2 + 1 + 1, int(ok.Find(0)->ring));
			Assert::IsTrue(ok.errorProduct == kNoProduct);
		}

		TEST_METHOD(LivePoolOverflowIsRejectedVisiblyNeverClamped)
		{
			// laneLead 0: ring = 250 + 1 + 0 + 0 + q 1 = 252 fits; live = 250 + 1 + R 0 + one reader x 8 jobs = 259 does not.
			GraphSettings gs = Settings(0, 0);
			gs.laneJobsInFlight = 8;
			const Graph g = BuildGraph(DeepHistoryRegistry(250), { Consumer(1, 1) }, gs);
			Assert::IsFalse(g.valid);
			Assert::IsTrue(std::string(g.error).find("live-pool buffers") != std::string::npos);
			Assert::IsTrue(g.nodes.empty() && g.errorProduct == 0);
			Assert::IsTrue(g.ErrorText().find("(deep)") != std::string::npos, L"the reason names the product");
			gs.laneJobsInFlight = 1;
			const Graph ok = BuildGraph(DeepHistoryRegistry(250), { Consumer(1, 1) }, gs);
			Assert::IsTrue(ok.valid);
			Assert::AreEqual(250 + 1 + 1, int(ok.Find(0)->livePool));
		}

		TEST_METHOD(RebuildTriggersEachReportTheirReason)
		{
			Indicator ind(7, 64);
			const std::vector<ConsumerDecl> cs{ Consumer(1, kP3AnalysisField) };
			const GraphSettings gs = Settings();
			const GraphKey k0 = KeyOf(ind.StampOf(0), gs, cs);
			Assert::AreEqual(uint32_t(kRebuildFirst), RebuildReasons(GraphKey(), k0, false));
			Assert::AreEqual(uint32_t(0), RebuildReasons(k0, k0, true));

			auto after = [&](VpIndicator::Counter c) {
				Indicator i2(7, 64);
				i2.Advance(c, Cause::SettingsApply, 0);
				return KeyOf(i2.StampOf(0), gs, cs);
			};
			Assert::AreEqual(uint32_t(kRebuildSettings), RebuildReasons(k0, after(VpIndicator::kSettingsMotion), false));
			Assert::AreEqual(uint32_t(kRebuildSettings), RebuildReasons(k0, after(VpIndicator::kSettingsOutput), false));
			// FULL moves both rebase counters too, but reports FULL only.
			Assert::AreEqual(uint32_t(kRebuildFull), RebuildReasons(k0, after(VpIndicator::kFull), true));
			// An axis change rebuilds only a graph with re-based-plane products.
			Assert::AreEqual(uint32_t(kRebuildAxis), RebuildReasons(k0, after(VpIndicator::kRebaseH), true));
			Assert::AreEqual(uint32_t(0), RebuildReasons(k0, after(VpIndicator::kRebaseV), false));
			// Continuity, timing and the graph counter itself never rebuild.
			Assert::AreEqual(uint32_t(0), RebuildReasons(k0, after(VpIndicator::kContinuity), true));
			Assert::AreEqual(uint32_t(0), RebuildReasons(k0, after(VpIndicator::kTiming), true));
			Assert::AreEqual(uint32_t(0), RebuildReasons(k0, after(VpIndicator::kGraph), true));

			GraphSettings q = gs;
			q.renderAhead = 2;
			Assert::AreEqual(uint32_t(kRebuildQueue), RebuildReasons(k0, KeyOf(ind.StampOf(0), q, cs), false));
			q = gs;
			q.queueMode = QueueMode::Competitive;
			Assert::AreEqual(uint32_t(kRebuildQueue), RebuildReasons(k0, KeyOf(ind.StampOf(0), q, cs), false));
			q = gs;
			q.cardProfileKey = 42;
			Assert::AreEqual(uint32_t(kRebuildCard), RebuildReasons(k0, KeyOf(ind.StampOf(0), q, cs), false));
			q = gs;
			q.dims.width = 3840;
			Assert::AreEqual(uint32_t(kRebuildDims), RebuildReasons(k0, KeyOf(ind.StampOf(0), q, cs), false));
			const std::vector<ConsumerDecl> more{ Consumer(1, kP3AnalysisField), Consumer(2, kP4SourceStats) };
			Assert::AreEqual(uint32_t(kRebuildConsumers), RebuildReasons(k0, KeyOf(ind.StampOf(0), gs, more), false));
			Indicator other(8, 64);
			Assert::AreEqual(uint32_t(kRebuildEra), RebuildReasons(k0, KeyOf(other.StampOf(0), gs, cs), false));
		}

		TEST_METHOD(GraphOwnerAdvancesTheGraphCounterOncePerRebuild)
		{
			const Registry reg = FirstProducts();
			Indicator ind(3, 64);
			GraphOwner owner;
			const std::vector<ConsumerDecl> cs{ Consumer(1, kP6EntranceAhead) };
			const GraphSettings gs = Settings();
			Assert::AreEqual(uint32_t(kRebuildFirst), owner.Update(reg, cs, gs, ind.StampOf(0), &ind, 0));
			Assert::AreEqual(1u, ind.Total(VpIndicator::kGraph));
			// The graph counter moved; that alone is not a trigger.
			Assert::AreEqual(uint32_t(0), owner.Update(reg, cs, gs, ind.StampOf(1), &ind, 1));
			Assert::AreEqual(1u, ind.Total(VpIndicator::kGraph));
			// A re-base axis change from frame 5 (P6 is on the re-based plane).
			ind.Advance(VpIndicator::kRebaseV, Cause::RebaseDecision, 5);
			Assert::AreEqual(uint32_t(0), owner.Update(reg, cs, gs, ind.StampOf(4), &ind, 4), L"not yet at frame 4");
			Assert::AreEqual(uint32_t(kRebuildAxis), owner.Update(reg, cs, gs, ind.StampOf(5), &ind, 5));
			Assert::AreEqual(2u, ind.Total(VpIndicator::kGraph));
			Assert::AreEqual(2u, owner.Rebuilds());
			// The graph event applies from frame 5 on.
			Assert::AreEqual(ind.StampOf(4).v[VpIndicator::kGraph] + 1u, ind.StampOf(5).v[VpIndicator::kGraph]);
		}

		TEST_METHOD(SameInputsGiveTheSameGraph)
		{
			const Registry reg = FirstProducts();
			const std::vector<ConsumerDecl> cs{ Consumer(4, kP6EntranceAhead), Consumer(1, kP4SourceStats),
				Consumer(2, kP5MonitorTiles), Consumer(3, kP2VectorPair, 0, true) };
			const Graph a = BuildGraph(reg, cs, Settings(1, 1));
			const Graph b = BuildGraph(reg, cs, Settings(1, 1));
			Assert::IsTrue(Order(a) == Order(b));
			Assert::AreEqual(a.nodes.size(), b.nodes.size());
			for (size_t i = 0; i < a.nodes.size(); ++i) {
				Assert::AreEqual(int(a.nodes[i].ring), int(b.nodes[i].ring));
				Assert::AreEqual(a.nodes[i].bufferBytes, b.nodes[i].bufferBytes);
			}
			// Ancestors always before readers.
			for (size_t i = 0; i < a.nodes.size(); ++i)
				for (size_t k = 0; k < a.nodes[i].inputCount; ++k)
					if (a.nodes[i].inputs[k].lag == 0)
						Assert::IsTrue(a.IndexOf(a.nodes[i].inputs[k].product) < int(i));
			// Smallest ready id first: P0 and P1 lead.
			Assert::AreEqual(ProductId(kP0RebaseDecision), a.nodes[0].id);
			Assert::AreEqual(ProductId(kP1HalfLuma), a.nodes[1].id);
			Assert::AreEqual(ConsumerFingerprint(cs), ConsumerFingerprint(cs));
		}

		TEST_METHOD(LaneVisibleViewInputsDoNotInflateLivePoolOrCauseOverflow)
		{
			// 1. Real-catalog check on SkeletonProducts() (kP13SourceRing is laneVisible = true, read by lane readers P10 and P11).
			const Registry catalog = SkeletonProducts();
			Assert::IsTrue(catalog.Has(kP13SourceRing) && catalog.Get(kP13SourceRing).laneVisible,
				L"P13 source ring is a lane-visible zero-copy view in the real catalog");
			const std::vector<ConsumerDecl> catalogConsumers{
				Consumer(1, kP10GrainSplit),
				Consumer(2, kP11RegionBlockStats)
			};
			GraphSettings gs8 = Settings(1, 1);
			gs8.laneJobsInFlight = 8;
			const Graph g8 = BuildGraph(catalog, catalogConsumers, gs8);
			Assert::IsTrue(g8.valid, L"real-catalog graph with multiple P13 lane readers builds cleanly");
			const Node* p13_8 = g8.Find(kP13SourceRing);
			Assert::IsNotNull(p13_8);
			Assert::IsTrue(p13_8->laneVisible);
			const uint8_t expectedP13Live = uint8_t(p13_8->history + 1u + gs8.renderAhead
				+ (p13_8->holdsSpan ? 1u : 0u) + g8.maxSealLag);
			Assert::AreEqual(int(expectedP13Live), int(p13_8->livePool),
				L"lane-visible P13 livePool must not be inflated by laneReaders * laneJobsInFlight");

			GraphSettings gs1 = Settings(1, 1);
			gs1.laneJobsInFlight = 1;
			const Graph g1 = BuildGraph(catalog, catalogConsumers, gs1);
			Assert::IsTrue(g1.valid);
			const Node* p13_1 = g1.Find(kP13SourceRing);
			Assert::IsNotNull(p13_1);
			Assert::AreEqual(int(p13_1->livePool), int(p13_8->livePool),
				L"lane-visible P13 livePool must be identical at laneJobsInFlight = 1 and 8");
			// Contrast in the same real-catalog graph: buffer-backed P4 (laneVisible = false, also read by P10 and P11) still scales.
			const Node* p4_1 = g1.Find(kP4SourceStats);
			const Node* p4_8 = g8.Find(kP4SourceStats);
			Assert::IsNotNull(p4_1);
			Assert::IsNotNull(p4_8);
			Assert::IsFalse(p4_8->laneVisible);
			Assert::AreEqual(int(p4_1->livePool) + 2 * (8 - 1), int(p4_8->livePool),
				L"non-view P4 still reserves laneReadRefs * laneJobsInFlight live-pool spares");

			// 2. Same-topology negative control vs. laneVisible = true fix proof.
			auto makeTopology = [](uint8_t baseHistory, bool laneVisible, unsigned readerCount) {
				std::vector<ProductDecl> d;
				ProductDecl base = detail::Make(0, "base_view", "base product", Backend::RenderOnly, baseHistory,
					Tier::T0, Bit(VpIndicator::kFull), 0);
				base.size.fixedBytes = 64;
				base.laneVisible = laneVisible;
				d.push_back(base);
				for (unsigned i = 0; i < readerCount; ++i) {
					const ProductId id = ProductId(1u + i);
					ProductDecl reader = detail::Make(id, i == 0 ? "lane_reader_0" : "lane_reader_1", "lane reader",
						Backend::Cpu, 0, Tier::T0, Bit(VpIndicator::kFull), 0);
					detail::AddInput(reader, 0, 0);
					reader.size.fixedBytes = 64;
					d.push_back(reader);
				}
				return Registry(d);
			};

			GraphSettings gsOverflow = Settings(0, 0);
			gsOverflow.laneJobsInFlight = 8;
			const std::vector<ConsumerDecl> oneReader{ Consumer(1, 1) };

			// Negative control: laneVisible = false (real buffer-backed input) overflows livePool (250 + 1 + 1*8 = 259 > 255).
			const Graph negOverflow = BuildGraph(makeTopology(250, false, 1), oneReader, gsOverflow);
			Assert::IsFalse(negOverflow.valid, L"negative control: non-view input must overflow livePool at 259 > 255");
			Assert::IsTrue(std::string(negOverflow.error).find("live-pool buffers") != std::string::npos,
				L"negative control must report live-pool buffers overflow");
			Assert::IsTrue(negOverflow.nodes.empty() && negOverflow.errorProduct == 0);
			Assert::IsTrue(negOverflow.ErrorText().find("(base_view)") != std::string::npos);

			// Fix proof: exact same topology with laneVisible = true succeeds with livePool == 251 (250 + 1 + 0, not 259).
			const Graph posView = BuildGraph(makeTopology(250, true, 1), oneReader, gsOverflow);
			Assert::IsTrue(posView.valid, L"laneVisible = true view input must not overflow livePool");
			Assert::IsNotNull(posView.Find(0));
			Assert::AreEqual(251, int(posView.Find(0)->livePool), L"250 + 1 + 0 (no +1*8 inflation)");

			// Adding a second lane reader: laneVisible = true stays at livePool == 251.
			const std::vector<ConsumerDecl> twoReaders{ Consumer(1, 1), Consumer(2, 2) };
			const Graph posViewTwo = BuildGraph(makeTopology(250, true, 2), twoReaders, gsOverflow);
			Assert::IsTrue(posViewTwo.valid, L"second lane reader on laneVisible view still does not overflow");
			Assert::IsNotNull(posViewTwo.Find(0));
			Assert::AreEqual(251, int(posViewTwo.Find(0)->livePool), L"still 250 + 1 + 0 with two lane readers");

			// Same two-reader topology at history = 10, laneJobsInFlight = 2:
			// laneVisible = false grows by 2 * 2 = 4 -> 15; laneVisible = true stays at 11.
			GraphSettings gsTwo = Settings(0, 0);
			gsTwo.laneJobsInFlight = 2;
			const Graph negTwo = BuildGraph(makeTopology(10, false, 2), twoReaders, gsTwo);
			Assert::IsTrue(negTwo.valid);
			Assert::IsNotNull(negTwo.Find(0));
			Assert::AreEqual(10 + 1 + 2 * 2, int(negTwo.Find(0)->livePool),
				L"negative control: non-view input with 2 lane readers x 2 jobs grows to 15");

			const Graph posTwo = BuildGraph(makeTopology(10, true, 2), twoReaders, gsTwo);
			Assert::IsTrue(posTwo.valid);
			Assert::IsNotNull(posTwo.Find(0));
			Assert::AreEqual(10 + 1, int(posTwo.Find(0)->livePool),
				L"laneVisible = true view with 2 lane readers x 2 jobs stays at 11");
		}
	};

	TEST_CLASS(ProductGraphCollapsedLeadTopologicalTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(LeadEdgeClampedToZeroOrdersAfterAncestorAndCatchesCollapsedCycle)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LeadEdgeClampedToZeroOrdersAfterAncestorAndCatchesCollapsedCycle)
		{
			// Product 0 reads Product 1 with declared lead=1 (and shortQueueSubstitute=2 which reads Product 1 at lag=0).
			// When laneLead=0 clamps effective lead to 0, Product 0 resolves to substitute 2 and ancestor 1 MUST be ordered before 2.
			// When laneLead=2 supplies effective lead=1, Product 0 stays active at lead=1 without a lag-0 edge on Product 1.
			std::vector<ProductDecl> decls(3);
			decls[0].id = 0;
			decls[0].token = "lead_reader";
			decls[0].name = "lead_reader";
			decls[0].backend = Backend::Cpu;
			decls[0].residency = Residency::SystemRam;
			detail::AddLead(decls[0], ProductId(1), 1);
			decls[0].shortQueueSubstitute = ProductId(2);
			decls[0].size.fixedBytes = 64;

			decls[1].id = 1;
			decls[1].token = "lead_ancestor";
			decls[1].name = "lead_ancestor";
			decls[1].backend = Backend::Cpu;
			decls[1].residency = Residency::SystemRam;
			decls[1].sourceFrame = true;
			decls[1].size.fixedBytes = 64;

			decls[2].id = 2;
			decls[2].token = "lead_reader_causal";
			decls[2].name = "lead_reader_causal";
			decls[2].backend = Backend::Cpu;
			decls[2].residency = Residency::SystemRam;
			detail::AddInput(decls[2], ProductId(1), 0);
			decls[2].size.fixedBytes = 64;

			const Registry reg(decls);
			const std::vector<ConsumerDecl> consumers = { Consumer(1, ProductId(0)) };
			GraphSettings gsCollapsed = Settings(0, 0);
			gsCollapsed.laneLead = 0;
			const Graph g = BuildGraph(reg, consumers, gsCollapsed);
			Assert::IsTrue(g.valid, L"DAG with lead=1 clamped to 0 must build");
			Assert::AreEqual(size_t(2), g.nodes.size());
			Assert::AreEqual(int(1), int(g.nodes[0].id), L"ancestor (id 1) must be ordered before causal reader (id 2) when lead clamps to 0");
			Assert::AreEqual(int(2), int(g.nodes[1].id));
			Assert::IsTrue(g.nodes[1].shortQueue, L"collapsed lead resolves to short-queue substitute");

			GraphSettings gsAhead = Settings(4, 2);
			gsAhead.laneLead = 2;
			const Graph gAhead = BuildGraph(reg, consumers, gsAhead);
			Assert::IsTrue(gAhead.valid, L"negative control: lead=1 reader at laneLead=2 builds with effective lead 1");
			Assert::IsNotNull(gAhead.Find(ProductId(0)));
			Assert::AreEqual(int(1), int(gAhead.Find(ProductId(0))->lead));

			// Collapsed cycle check: mutual lead=1 cycle 0 <-> 1 must always be rejected fail-closed.
			std::vector<ProductDecl> cyclicDecls(3);
			for (uint16_t id = 0; id < 2; ++id)
			{
				cyclicDecls[id].id = id;
				cyclicDecls[id].token = id == 0 ? "cyc_a" : "cyc_b";
				cyclicDecls[id].name = id == 0 ? "cyc_a" : "cyc_b";
				cyclicDecls[id].backend = Backend::Cpu;
				cyclicDecls[id].residency = Residency::SystemRam;
				detail::AddLead(cyclicDecls[id], ProductId(1u - id), 1);
				cyclicDecls[id].shortQueueSubstitute = ProductId(2);
				cyclicDecls[id].size.fixedBytes = 64;
			}
			cyclicDecls[2].id = 2;
			cyclicDecls[2].token = "cyc_sub";
			cyclicDecls[2].name = "cyc_sub";
			cyclicDecls[2].backend = Backend::Cpu;
			cyclicDecls[2].residency = Residency::SystemRam;
			cyclicDecls[2].sourceFrame = true;
			cyclicDecls[2].size.fixedBytes = 64;

			const Registry cyclic(cyclicDecls);
			const Graph collapsedCycle = BuildGraph(cyclic, consumers, gsCollapsed);
			Assert::IsFalse(collapsedCycle.valid, L"mutual lead=1 cycle must fail closed");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(UnsubstitutedLeadReaderClampedToZeroTopologicallyOrdersAfterAncestorAndRejectsMutualCycle)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(UnsubstitutedLeadReaderClampedToZeroTopologicallyOrdersAfterAncestorAndRejectsMutualCycle)
		{
			{
				std::vector<ProductDecl> noSub(2);
				noSub[0].id = 0;
				noSub[0].token = "no_sub_lead_reader";
				noSub[0].name = "no_sub_lead_reader";
				noSub[0].backend = Backend::Cpu;
				noSub[0].residency = Residency::SystemRam;
				detail::AddLead(noSub[0], ProductId(1), 1);
				noSub[0].shortQueueSubstitute = kNoProduct;
				noSub[0].size.fixedBytes = 64;

				noSub[1].id = 1;
				noSub[1].token = "no_sub_ancestor";
				noSub[1].name = "no_sub_ancestor";
				noSub[1].backend = Backend::Cpu;
				noSub[1].residency = Residency::SystemRam;
				noSub[1].sourceFrame = true;
				noSub[1].size.fixedBytes = 64;

				GraphSettings gs0 = Settings(0, 0);
				gs0.laneLead = 0;
				const Graph gNoSub = BuildGraph(Registry(noSub), { Consumer(1, ProductId(0)) }, gs0);
				Assert::IsFalse(gNoSub.valid, L"look-ahead product with shortQueueSubstitute == kNoProduct fails closed");
				Assert::IsTrue(gNoSub.error != nullptr &&
					std::string(gNoSub.error).find("short-queue substitute") != std::string::npos);
			}

			std::vector<ProductDecl> decls(5);
			decls[0].id = 0;
			decls[0].token = "entry_lead";
			decls[0].name = "entry_lead";
			decls[0].backend = Backend::Cpu;
			decls[0].residency = Residency::SystemRam;
			detail::AddLead(decls[0], ProductId(3), 1);
			decls[0].shortQueueSubstitute = ProductId(1);
			decls[0].size.fixedBytes = 64;

			decls[1].id = 1;
			decls[1].token = "ofa_short_sub";
			decls[1].name = "ofa_short_sub";
			decls[1].backend = Backend::Ofa;
			decls[1].residency = Residency::SystemRam;
			detail::AddInput(decls[1], ProductId(3), 0);
			decls[1].noOfaSubstitute = ProductId(2);
			decls[1].size.fixedBytes = 64;

			decls[2].id = 2;
			decls[2].token = "clamped_lead_reader";
			decls[2].name = "clamped_lead_reader";
			decls[2].backend = Backend::Cpu;
			decls[2].residency = Residency::SystemRam;
			detail::AddLead(decls[2], ProductId(3), 1);
			decls[2].shortQueueSubstitute = ProductId(4);
			decls[2].size.fixedBytes = 64;

			decls[3].id = 3;
			decls[3].token = "higher_id_ancestor";
			decls[3].name = "higher_id_ancestor";
			decls[3].backend = Backend::Cpu;
			decls[3].residency = Residency::SystemRam;
			decls[3].sourceFrame = true;
			decls[3].size.fixedBytes = 64;

			decls[4].id = 4;
			decls[4].token = "leaf_fallback";
			decls[4].name = "leaf_fallback";
			decls[4].backend = Backend::Cpu;
			decls[4].residency = Residency::SystemRam;
			detail::AddInput(decls[4], ProductId(3), 0);
			decls[4].size.fixedBytes = 64;

			const Registry reg(decls);
			const char* regWhy = nullptr;
			Assert::IsTrue(reg.Validate(&regWhy), L"registry validates cleanly");
			const std::vector<ConsumerDecl> consumers = { Consumer(1, ProductId(0)) };

			GraphSettings gsCollapsed = Settings(0, 0);
			gsCollapsed.laneLead = 0;
			gsCollapsed.ofaPresent = false;
			const Graph gCollapsed = BuildGraph(reg, consumers, gsCollapsed);
			Assert::IsTrue(gCollapsed.valid, L"clamped lead=1 reader in needed[] at laneLead=0 must build");
			Assert::AreEqual(size_t(2), gCollapsed.nodes.size());
			Assert::AreEqual(int(3), int(gCollapsed.nodes[0].id),
				L"higher-id ancestor (id 3) must be topologically ordered before clamped lead=1 reader (id 2)");
			Assert::AreEqual(int(2), int(gCollapsed.nodes[1].id));
			Assert::AreEqual(int(1), int(gCollapsed.nodes[1].declaredLead), L"reader node still has declaredLead == 1");
			Assert::AreEqual(int(0), int(gCollapsed.nodes[1].lead), L"effective lead clamped to 0 at laneLead=0");

			GraphSettings gsAhead = Settings(4, 2);
			gsAhead.laneLead = 2;
			gsAhead.ofaPresent = false;
			const Graph gAhead = BuildGraph(reg, { Consumer(1, ProductId(2)) }, gsAhead);
			Assert::IsTrue(gAhead.valid);
			Assert::IsNotNull(gAhead.Find(ProductId(2)));
			Assert::AreEqual(int(1), int(gAhead.Find(ProductId(2))->lead));

			std::vector<ProductDecl> cyc(6);
			cyc[0].id = 0;
			cyc[0].token = "entry_cyc";
			cyc[0].name = "entry_cyc";
			cyc[0].backend = Backend::Cpu;
			cyc[0].residency = Residency::SystemRam;
			detail::AddLead(cyc[0], ProductId(5), 1);
			cyc[0].shortQueueSubstitute = ProductId(1);
			cyc[0].size.fixedBytes = 64;

			cyc[1].id = 1;
			cyc[1].token = "ofa_to_2";
			cyc[1].name = "ofa_to_2";
			cyc[1].backend = Backend::Ofa;
			cyc[1].residency = Residency::SystemRam;
			cyc[1].sourceFrame = true;
			cyc[1].noOfaSubstitute = ProductId(2);
			cyc[1].size.fixedBytes = 64;

			cyc[2].id = 2;
			cyc[2].token = "cyc_lead_2";
			cyc[2].name = "cyc_lead_2";
			cyc[2].backend = Backend::Cpu;
			cyc[2].residency = Residency::SystemRam;
			detail::AddLead(cyc[2], ProductId(4), 1);
			cyc[2].shortQueueSubstitute = ProductId(5);
			cyc[2].size.fixedBytes = 64;

			cyc[3].id = 3;
			cyc[3].token = "cyc_lag0_3";
			cyc[3].name = "cyc_lag0_3";
			cyc[3].backend = Backend::Cpu;
			cyc[3].residency = Residency::SystemRam;
			detail::AddInput(cyc[3], ProductId(0), 0);
			cyc[3].size.fixedBytes = 64;

			cyc[4].id = 4;
			cyc[4].token = "ofa_to_3";
			cyc[4].name = "ofa_to_3";
			cyc[4].backend = Backend::Ofa;
			cyc[4].residency = Residency::SystemRam;
			cyc[4].sourceFrame = true;
			cyc[4].noOfaSubstitute = ProductId(3);
			cyc[4].size.fixedBytes = 64;

			cyc[5].id = 5;
			cyc[5].token = "cyc_leaf";
			cyc[5].name = "cyc_leaf";
			cyc[5].backend = Backend::Cpu;
			cyc[5].residency = Residency::SystemRam;
			cyc[5].sourceFrame = true;
			cyc[5].size.fixedBytes = 64;

			const Registry cycReg(cyc);
			Assert::IsTrue(cycReg.Validate(&regWhy), L"substituted cycle registry passes raw Registry::Validate");
			const Graph gCycle = BuildGraph(cycReg, consumers, gsCollapsed);
			Assert::IsFalse(gCycle.valid, L"clamped mutual lead=1 cycle in needed[] must fail closed");
			Assert::IsTrue(gCycle.error != nullptr &&
				std::string(gCycle.error).find("lag-0 cycle between products") != std::string::npos,
				L"clamped mutual lead=1 cycle must report lag-0 cycle between products");
		}
	};
}
