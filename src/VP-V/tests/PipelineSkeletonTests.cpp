#include "CppUnitTest.h"

#include <VP-V/core/ChromaSiting.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/DelayBudgetLadder.h>
#include <VP-V/core/EntranceEpoch.h>
#include <VP-V/core/OriginalPathway.h>
#include <RendererProfileConfig.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <vprenderer/AlphaQueuePolicy.h>
#include <VP-V/modules/input/queue_timing/VpQueueRules.h>
#include <VP-V/core/EntranceStages.h>
#include <VP-V/core/OutputHookOrder.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/core/SlotTiming.h>
#include <VP-V/core/VectorScale.h>
#include <VP-V/modules/scaling/rebase/EntranceGpuDrain.h>
#include <VP-V/modules/output/presentation/PresentationOwner.h>
#include <VP-V/modules/motion/consumers/TemporalHistoryPolicy.h>

#include <cstring>
#include <set>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// The pipeline skeleton (design freeze 2026-10-24, docs/design/VP-pipeline-final.md): the slot
// registry, the zero-cost placeholder rule, the once-per-source-frame entrance stage list, the
// corrected output-hook order and per-axis vector scaling. CPU only; the frame type is a small
// pixel buffer so byte-identity is checked exactly.
namespace PipelineSkeletonTestsNs
{
	using PipelineSlots::Id;

	struct Frame
	{
		std::vector<uint16_t> pixels;
		int width = 0;
		int height = 0;
		std::string trail;   // which stages touched it, in order
		bool operator==(const Frame& o) const
		{
			return pixels == o.pixels && width == o.width && height == o.height && trail == o.trail;
		}
	};

	inline Frame Ramp()
	{
		Frame f;
		f.width = 8;
		f.height = 2;
		for (int i = 0; i < f.width * f.height; ++i)
			f.pixels.push_back(static_cast<uint16_t>(64 + i * 50));
		return f;
	}

	// A stage that changes the picture and records itself.
	inline EntranceStages::StageList<Frame>::Stage Marker(const char* tag, int* calls = nullptr)
	{
		return [tag, calls](const Frame& in, Frame& out)
		{
			if (calls) ++*calls;
			out = in;
			for (uint16_t& p : out.pixels) p = static_cast<uint16_t>(p + 1);
			out.trail += tag;
			return true;
		};
	}

	struct Hook { int id; };

	inline std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	TEST_CLASS(PipelineSkeletonTests)
	{
	public:
		TEST_METHOD(SlotTableIsInIdOrderWithUniqueOrders)
		{
			std::set<int> orders;
			std::set<std::string> names;
			for (size_t i = 0; i < PipelineSlots::Slots().size(); ++i)
			{
				const PipelineSlots::Info& info = PipelineSlots::Slots()[i];
				Assert::AreEqual(i, static_cast<size_t>(info.id), L"kSlots must be indexed by Id");
				Assert::IsTrue(orders.insert(info.order).second, L"duplicate order");
				Assert::IsTrue(names.insert(info.name).second, L"duplicate name");
				Assert::IsTrue(PipelineSlots::FromName(info.name) == info.id);
			}
			// Ids are append-only (StageAfter keys use uint8(slot id)), so the pipeline order is the
			// `order` field: DefaultOrder() lists every slot once, strictly increasing in it, ordered by
			// side: input < processing < output < control.
			const std::vector<Id> designed = PipelineSlots::DefaultOrder();
			Assert::AreEqual(PipelineSlots::Slots().size(), designed.size(), L"DefaultOrder must list every slot once");
			int previous = 0;
			for (Id id : designed)
			{
				const PipelineSlots::Info& info = PipelineSlots::Get(id);
				Assert::IsTrue(info.order > previous, L"default order not in pipeline order");
				previous = info.order;
			}
			// The slots that existed before the appended ones keep their table position (except ScalingChromaUpscale,
			// which CF-D item 2 moved to pipeline order 120 ahead of ScalingRoute4k 125 / ScalingRefine 127).
			int lastOld = 0;
			for (size_t i = 0; i < static_cast<size_t>(Id::ColourDmPre); ++i)
			{
				if (PipelineSlots::Slots()[i].id == Id::ScalingChromaUpscale)
				{
					Assert::AreEqual(120, PipelineSlots::Slots()[i].order, L"ScalingChromaUpscale order is 120 (CF-D item 2)");
					continue;
				}
				Assert::IsTrue(PipelineSlots::Slots()[i].order > lastOld, L"original slots out of order");
				lastOld = PipelineSlots::Slots()[i].order;
			}
		}

		TEST_METHOD(PlaceholdersDefaultOffAndNeverRun)
		{
			PipelineSlots::Registry registry;
			for (const auto& info : PipelineSlots::Slots())
			{
				const bool placeholder = info.status == PipelineSlots::Status::Placeholder;
				Assert::AreEqual(!placeholder, registry.Runs(info.id), std::wstring(info.name, info.name + strlen(info.name)).c_str());
				// Enabling a placeholder alone never makes it run: it has no component.
				registry.SetEnabled(info.id, true);
				Assert::AreEqual(!placeholder, registry.Runs(info.id));
			}
		}

		TEST_METHOD(EntranceOrderIsTheAgreedInputSide)
		{
			PipelineSlots::Registry registry;
			for (Id id : { Id::RepairEncoding, Id::ScalingRoute4k, Id::ScalingRefine, Id::ScalingChromaUpscale })
			{
				registry.SetComponent(id, true);
				registry.SetEnabled(id, true);
			}
			// CF-D item 2: the 4K route runs after the chroma rebuild and before refine (120 < 125 < 127).
			const std::vector<Id> expected = { Id::ScalingRebase, Id::RepairEncoding, Id::RepairDeband,
				Id::RepairTextureRestore, Id::ScalingChromaUpscale, Id::ScalingRoute4k, Id::ScalingRefine };
			Assert::IsTrue(registry.ActiveEntrance() == expected);
			// ADR-0005 alternative: re-base after repair, before deband.
			registry.SetRebaseFirst(false);
			const std::vector<Id> swapped = { Id::RepairEncoding, Id::ScalingRebase, Id::RepairDeband,
				Id::RepairTextureRestore, Id::ScalingChromaUpscale, Id::ScalingRoute4k, Id::ScalingRefine };
			Assert::IsTrue(registry.ActiveEntrance() == swapped);
			// Motion estimation is a prepass but never an entrance stage (it reads the original).
			Assert::IsFalse(PipelineSlots::IsEntranceStage(Id::MotionEstimation));
		}

		TEST_METHOD(DefaultOrderRunsTheRouteAfterTheChromaRebuild)
		{
			// CF-D item 2 (91 tail F 11-11; 115 SCALING 13; refs/104 U0): chroma_upscale 120 < route_4k 125 <
			// refine 127; the host placeholder scaling.shared moves to 129 (motion.vector_delivery keeps 130).
			const std::vector<Id> designed = PipelineSlots::DefaultOrder();
			const auto from = std::find(designed.begin(), designed.end(), Id::RepairTextureRestore);
			Assert::IsTrue(from != designed.end() && designed.end() - from >= 6, L"texture restore and five slots after it");
			const std::vector<Id> run(from, from + 6);
			const std::vector<Id> expected = { Id::RepairTextureRestore, Id::ScalingChromaUpscale, Id::ScalingRoute4k,
				Id::ScalingRefine, Id::ScalingShared, Id::MotionVectorDelivery };
			Assert::IsTrue(run == expected, L"DefaultOrder: texture_restore > chroma_upscale > route_4k > refine > shared > vector_delivery");

			// The validator accepts the designed order ...
			std::string reason;
			Assert::IsTrue(PipelineSlots::Validate(designed, &reason), W(reason).c_str());
			// ... and still guards this segment: refine needs the processing resolution the route gives (negative control).
			std::vector<Id> refineFirst = designed;
			refineFirst.erase(std::find(refineFirst.begin(), refineFirst.end(), Id::ScalingRefine));
			refineFirst.insert(std::find(refineFirst.begin(), refineFirst.end(), Id::ScalingRoute4k), Id::ScalingRefine);
			Assert::IsFalse(PipelineSlots::Validate(refineFirst, &reason), L"refine before the route must be rejected");
			Assert::IsTrue(reason.find("scaling.refine") != std::string::npos, W(reason).c_str());

			// The entrance stage list walks the same order (IsEntranceStage + the registry's effective order).
			PipelineSlots::Registry registry;
			for (Id id : { Id::ScalingRoute4k, Id::ScalingRefine, Id::ScalingChromaUpscale })
			{
				registry.SetComponent(id, true);
				registry.SetEnabled(id, true);
			}
			EntranceStages::StageList<Frame> list;
			list.Set(Id::ScalingRoute4k, Marker("4"));
			list.Set(Id::ScalingRefine, Marker("R"));
			list.Set(Id::ScalingChromaUpscale, Marker("C"));
			Frame out;
			const auto result = list.Run(registry, Ramp(), out);
			Assert::AreEqual(std::string("C4R"), out.trail, L"chroma rebuild, then the 4K route, then refine");
			Assert::AreEqual(3, result.applied);
		}

		TEST_METHOD(OffSlotsAreByteIdenticalAndCostNoCall)
		{
			PipelineSlots::Registry registry;
			EntranceStages::StageList<Frame> list;
			int calls = 0;
			// Placeholders wired with a callable still never run: no component.
			list.Set(Id::RepairEncoding, Marker("A", &calls));
			list.Set(Id::ScalingRefine, Marker("R", &calls));
			list.Set(Id::ScalingChromaUpscale, Marker("C", &calls));
			const Frame in = Ramp();
			Frame out;
			auto result = list.Run(registry, in, out);
			Assert::AreEqual(0, calls);
			Assert::AreEqual(0, result.applied);
			Assert::IsTrue(out == in);

			// Built slots disabled at slot level: skipped as well.
			list.Set(Id::RepairDeband, Marker("D", &calls));
			registry.SetEnabled(Id::RepairDeband, false);
			list.Set(Id::ScalingRoute4k, Marker("4", &calls));
			registry.SetEnabled(Id::ScalingRoute4k, false);
			result = list.Run(registry, in, out);
			Assert::AreEqual(0, calls);
			Assert::IsTrue(out == in);
		}

		TEST_METHOD(ActiveStagesRunInOrderAndDeclinesPassThrough)
		{
			PipelineSlots::Registry registry;
			registry.SetComponent(Id::RepairEncoding, true);
			registry.SetEnabled(Id::RepairEncoding, true);
			EntranceStages::StageList<Frame> list;
			list.Set(Id::ScalingRebase, Marker("B"));
			list.Set(Id::RepairEncoding, [](const Frame&, Frame&) { return false; });   // e.g. fingerprint bypass
			list.Set(Id::RepairDeband, Marker("D"));
			list.Set(Id::RepairTextureRestore, Marker("T"));
			Frame out;
			const auto result = list.Run(registry, Ramp(), out);
			Assert::AreEqual(std::string("BDT"), out.trail);
			Assert::AreEqual(3, result.applied);
			Assert::AreEqual(size_t(1), result.declined.size());
			Assert::IsTrue(result.declined[0] == Id::RepairEncoding);
		}

		TEST_METHOD(CacheRunsTheInputSideOncePerSourceFrame)
		{
			PipelineSlots::Registry registry;
			EntranceStages::StageList<Frame> list;
			int calls = 0;
			list.Set(Id::ScalingRebase, Marker("B", &calls));
			EntranceStages::Cache<Frame> cache;
			const Frame source = Ramp();
			bool computed = false;
			// 24p in 60: 2-3 refreshes (and extras/crossfade reads) per source frame.
			for (int refresh = 0; refresh < 5; ++refresh)
			{
				const uint64_t sequence = 1 + refresh / 3;
				cache.Get(list, registry, sequence, 7, source, &computed);
				Assert::AreEqual(refresh % 3 == 0, computed);
			}
			Assert::AreEqual(2, calls);
			// A settings change (new epoch) recomputes the same sequence.
			cache.Get(list, registry, 2, 8, source, &computed);
			Assert::IsTrue(computed);
			// Sequence 0 (unknown) is never served from the cache.
			cache.Store(0, 8, source);
			Assert::IsNull(cache.Find(0, 8));
		}

		TEST_METHOD(OutputHooksTakeTheCorrectedOrder)
		{
			using OutputHookOrder::Kind;
			using T = OutputHookOrder::Tagged<Hook>;
			// Collected in today's order, with the calibration LUT added and Stage 13 + black level present.
			std::vector<T> tagged = {
				{ { 9 }, Kind::Quantiser },
				{ { 1 }, Kind::Slot, Id::ColourSdrToneShape },
				{ { 5 }, Kind::Slot, Id::OutputCalibrationLut },
				{ { 3 }, Kind::Slot, Id::DriveLedMeasure },
				{ { 4 }, Kind::Slot, Id::DriveLedCompensation },
				{ { 6 }, Kind::UserPreOutput },
				{ { 2 }, Kind::Slot, Id::ColourAppearance },
				{ { 7 }, Kind::DejudderCache },
				{ { 41 }, Kind::Slot, Id::DriveBlackLevel },
				{ { 0 }, Kind::EncodingRepair },
				{ { 99 }, Kind::Other },
				{ { 8 }, Kind::OutputStage },
			};
			Assert::IsFalse(OutputHookOrder::InOrder(tagged));
			const std::vector<Hook> ordered = OutputHookOrder::Order(tagged);
			const std::vector<int> expected = { 99, 0, 1, 2, 3, 4, 41, 6, 5, 7, 8, 9 };
			Assert::AreEqual(expected.size(), ordered.size());
			for (size_t i = 0; i < expected.size(); ++i)
				Assert::AreEqual(expected[i], ordered[i].id);
		}

		TEST_METHOD(OutputHookOrderIsStableForTodaysChain)
		{
			using OutputHookOrder::Kind;
			// Today's chain (no Stage 13 / black level / VP LUT): already in order, so the
			// skeleton's ordering leaves the rendered output unchanged.
			std::vector<OutputHookOrder::Tagged<Hook>> tagged = {
				{ { 0 }, Kind::EncodingRepair },
				{ { 1 }, Kind::Slot, Id::ColourSdrToneShape },
				{ { 2 }, Kind::Slot, Id::ColourSdrToneShape },   // DV trims share the slot
				{ { 3 }, Kind::Slot, Id::DriveLedMeasure },
				{ { 4 }, Kind::Slot, Id::DriveLedCompensation },
				{ { 5 }, Kind::UserPreOutput },
				{ { 6 }, Kind::DejudderCache },
				{ { 7 }, Kind::Quantiser },
			};
			Assert::IsTrue(OutputHookOrder::InOrder(tagged));
			const auto ordered = OutputHookOrder::Order(tagged);
			for (int i = 0; i < 8; ++i)
				Assert::AreEqual(i, ordered[static_cast<size_t>(i)].id);
		}

		TEST_METHOD(SlotHooksReorderInPlaceOnly)
		{
			using OutputHookOrder::Kind;
			using T = OutputHookOrder::Tagged<Hook>;
			// Plumbing and user hooks keep their positions; slot hooks take the registry order.
			std::vector<T> tagged = {
				{ { 0 }, Kind::Other },
				{ { 2 }, Kind::Slot, Id::DriveLedMeasure },
				{ { 1 }, Kind::Slot, Id::ColourSdrToneShape },
				{ { 7 }, Kind::Other },
				{ { 3 }, Kind::Slot, Id::DriveLedCompensation },
			};
			PipelineSlots::Registry registry;
			const auto rank = [&registry](Id id) { return registry.Order(id); };
			const std::vector<Hook> ordered = OutputHookOrder::OrderSlotsInPlace(tagged, rank);
			const std::vector<int> expected = { 0, 1, 2, 7, 3 };
			for (size_t i = 0; i < expected.size(); ++i)
				Assert::AreEqual(expected[i], ordered[i].id);
			// Today's chain (already in order) comes back unchanged.
			std::vector<T> today = { { { 0 }, Kind::Other }, { { 1 }, Kind::Slot, Id::ColourSdrToneShape },
				{ { 2 }, Kind::Slot, Id::DriveLedMeasure }, { { 3 }, Kind::Slot, Id::DriveLedCompensation }, { { 4 }, Kind::Other } };
			const std::vector<Hook> same = OutputHookOrder::OrderSlotsInPlace(today, rank);
			for (int i = 0; i < 5; ++i)
				Assert::AreEqual(i, same[static_cast<size_t>(i)].id);
		}

		TEST_METHOD(VectorsScalePerAxis)
		{
			// Single-axis re-base: 1920x1080 delivered from a 1440x1080 encode (x only).
			const VectorScale rebase = VectorScale::FromSizes(1920, 1080, 1440, 1080);
			Assert::IsTrue(rebase.Anisotropic());
			// 4K route from the encoded grid: 1440 -> 3840, 1080 -> 2160.
			const VectorScale route = VectorScale::FromSizes(1440, 1080, 3840, 2160);
			const VectorScale chain = rebase.Then(route);
			Assert::AreEqual(2.0, chain.sx, 1e-12);
			Assert::AreEqual(2.0, chain.sy, 1e-12);
			float dx = 3.0f, dy = -1.5f;
			rebase.Apply(dx, dy);
			Assert::AreEqual(2.25f, dx);
			Assert::AreEqual(-1.5f, dy);
			Assert::IsTrue(rebase.Then(rebase.Inverse()).Identity());
			struct V { float x, y; };
			const V v = VectorScale{ 0.25, 0.5 }.Apply(V{ 8.0f, 8.0f });
			Assert::AreEqual(2.0f, v.x);
			Assert::AreEqual(4.0f, v.y);
			Assert::IsTrue(VectorScale::FromSizes(0, 0, 10, 10).Identity());
		}

		TEST_METHOD(DelayBudgetRoundsDownInsideTheBudget)
		{
			// 24p (23.976) at 200 ms on a 60 Hz output with libplacebo's 2-frame swapchain, the display
			// phase and a 20 ms processing allowance: 200 - 50 - 20 = 130 ms -> 3 frames (degraded).
			DelayBudget::Inputs in;
			in.budgetMs = 200.0; in.sourceFps = 24000.0 / 1001.0; in.refreshHz = 60.0;
			in.swapchainFrames = 2; in.processingMs = 20.0;
			DelayBudget::Plan plan = DelayBudget::Compute(in);
			Assert::IsTrue(plan.feasible);
			Assert::AreEqual(3, plan.queueFrames);
			Assert::IsTrue(plan.degraded);
			Assert::AreEqual(200.0, plan.fixedMs + plan.queueMs + plan.paddingMs, 1e-9);
			Assert::IsTrue(plan.paddingMs >= 0.0);
			// The 250 ms margin fits the design depth of 4.
			in.budgetMs = 250.0;
			plan = DelayBudget::Compute(in);
			Assert::AreEqual(4, plan.queueFrames);
			Assert::IsFalse(plan.degraded);
			// A 1-frame swapchain, no display phase (an exact-present display) and 15 ms processing
			// fit 4 frames at 200 ms.
			in.budgetMs = 200.0; in.swapchainFrames = 1; in.displayPhaseRefreshes = 0; in.processingMs = 15.0;
			Assert::AreEqual(4, DelayBudget::Compute(in).queueFrames);
			// Never more than the design depth (60p).
			in.sourceFps = 60.0;
			Assert::AreEqual(4, DelayBudget::Compute(in).queueFrames);
			// Render-ahead is inside the budget: it costs queue frames, never extra delay.
			in.sourceFps = 24.0; in.renderAheadMs = 50.0;
			plan = DelayBudget::Compute(in);
			Assert::AreEqual(2, plan.queueFrames);
			Assert::IsTrue(plan.fixedMs + plan.queueMs <= 200.0);
			// F8 (Owner 2026-12-25): timed hold stays ACTIVE whenever budget > fixedCosts (allowing 1 or 0 ahead
			// frames with padding so total delay stays exact, marked degraded). Here fixedMs = 16.6667 + 15 + 50 = 81.6667 ms.
			in.budgetMs = 100.0;
			plan = DelayBudget::Compute(in);
			Assert::IsTrue(plan.feasible);
			Assert::AreEqual(0, plan.queueFrames);
			Assert::IsTrue(plan.degraded);
			Assert::AreEqual(100.0, plan.fixedMs + plan.queueMs + plan.paddingMs, 1e-9);
			Assert::IsTrue(plan.paddingMs > 0.0);
			// Only when budget <= fixedCosts is timed hold infeasible (nothing left for hold or padding).
			in.budgetMs = 80.0;
			plan = DelayBudget::Compute(in);
			Assert::IsFalse(plan.feasible);
			Assert::AreEqual(0, plan.queueFrames);
			// kMinimumDepth (2) remains the memory-ladder floor (NextLowerQueueFrames), not the feasibility cutoff.
			in.budgetMs = 200.0;
			Assert::IsFalse(DelayBudget::NextLowerQueueFrames(in, DelayBudget::kMinimumDepth, nullptr));
			// ADR-0020: the recommended single total delay gives 4 frames at the slowest rate and
			// the SAME total at every rate (faster rates padded).
			DelayBudget::Inputs base;
			base.refreshHz = 60.0; base.swapchainFrames = 2; base.processingMs = 30.0;
			const double rates[] = { 24000.0 / 1001.0, 25.0, 30000.0 / 1001.0, 50.0, 60000.0 / 1001.0 };
			const double recommended = DelayBudget::RecommendedBudgetMs(base, rates);
			Assert::IsTrue(recommended >= 230.0 && recommended <= 260.0);   // ~230-250 ms at 24p
			for (double fps : rates)
			{
				DelayBudget::Inputs at = base;
				at.budgetMs = recommended; at.sourceFps = fps;
				const DelayBudget::Plan p = DelayBudget::Compute(at);
				Assert::AreEqual(4, p.queueFrames);
				Assert::AreEqual(recommended, p.fixedMs + p.queueMs + p.paddingMs, 1e-9);
			}
			// Unknown rate: no plan.
			in.sourceFps = 0.0;
			Assert::IsFalse(DelayBudget::Compute(in).feasible);
		}

		TEST_METHOD(HeldQueueShedsABacklogBeyondItsHold)
		{
			// Gate 5 (2026-10-24): a held queue's head waits the hold by design; only a head older than
			// the hold by more than two frames (and a queue above target) is a backlog to shed.
			const double hold = 192.5;
			Assert::IsFalse(VpQueueRules::ShouldShedHeldBacklog(14, 11, hold + 10.0, hold, 60.0));    // jitter
			Assert::IsTrue(VpQueueRules::ShouldShedHeldBacklog(16, 11, hold + 40.0, hold, 60.0));     // 2.4 frames late
			Assert::IsFalse(VpQueueRules::ShouldShedHeldBacklog(11, 11, hold + 400.0, hold, 60.0));   // at target
			Assert::IsFalse(VpQueueRules::ShouldShedHeldBacklog(16, 11, hold + 400.0, 0.0, 60.0));    // no hold
			Assert::IsFalse(VpQueueRules::ShouldShedHeldBacklog(8, 4, 167.0 + 80.0, 167.0, 23.976));  // < 2 film frames
			Assert::IsTrue(VpQueueRules::ShouldShedHeldBacklog(8, 4, 167.0 + 90.0, 167.0, 23.976));
			// One frame behind for good: shed after half a second of late heads, never on jitter.
			unsigned run = 0;
			for (int i = 0; i < 29; ++i)
				Assert::IsFalse(VpQueueRules::ShouldShedHeldExcess(14, 11, hold + 22.0, hold, 60.0, run));
			Assert::IsTrue(VpQueueRules::ShouldShedHeldExcess(14, 11, hold + 22.0, hold, 60.0, run));
			Assert::AreEqual(0u, run);
			for (int i = 0; i < 100; ++i)   // jitter: late every other frame (at the normal depth)
				Assert::IsFalse(VpQueueRules::ShouldShedHeldExcess(13, 11, hold + (i % 2 ? 22.0 : 5.0), hold, 60.0, run));
			// Jitter at depth 14 where 14 is the normal depth (a 210 ms hold: 13 hold frames + 1 arriving).
			run = 0;
			for (int i = 0; i < 100; ++i)
				Assert::IsFalse(VpQueueRules::ShouldShedHeldExcess(14, 11, 210.0 + (i % 2 ? 22.0 : 5.0), 210.0, 60.0, run));
			// Audit MED 6: by depth too (an extra frame at a locked rate, due at once): 12 hold frames
			// + 1 arriving = 13 normal, 14 = one too many.
			run = 0;
			for (int i = 0; i < 29; ++i)
				Assert::IsFalse(VpQueueRules::ShouldShedHeldExcess(14, 11, hold + 2.0, hold, 60.0, run));
			Assert::IsTrue(VpQueueRules::ShouldShedHeldExcess(14, 11, hold + 2.0, hold, 60.0, run));
			run = 0;
			for (int i = 0; i < 60; ++i)
				Assert::IsFalse(VpQueueRules::ShouldShedHeldExcess(13, 11, hold + 2.0, hold, 60.0, run));
			// The shed drops exactly the late frames, at least one, never below the target.
			Assert::AreEqual(static_cast<size_t>(1), VpQueueRules::HeldShedFrames(14, 11, hold + 22.0, hold, 60.0));
			Assert::AreEqual(static_cast<size_t>(3), VpQueueRules::HeldShedFrames(16, 11, hold + 55.0, hold, 60.0));
			Assert::AreEqual(static_cast<size_t>(1), VpQueueRules::HeldShedFrames(12, 11, hold + 200.0, hold, 60.0));
			Assert::AreEqual(static_cast<size_t>(0), VpQueueRules::HeldShedFrames(11, 11, hold + 200.0, hold, 60.0));
		}

		TEST_METHOD(TransferCountedOnceWhateverTheTimestampMarks)
		{
			// Re-audit MED 1: a hardware frame-start time waits the transfer, then the hold; a callback /
			// enqueue / film-clock time (the frame already received) waits the hold alone.
			Assert::AreEqual(150.0 + 41.7, DelayBudget::WaitAfterTimestampMs(150.0, 41.7, true), 1e-9);
			Assert::AreEqual(150.0, DelayBudget::WaitAfterTimestampMs(150.0, 41.7, false), 1e-9);
			Assert::AreEqual(0.0, DelayBudget::WaitAfterTimestampMs(-5.0, -1.0, true), 1e-9);
		}

		TEST_METHOD(DelayBudgetQueueCapacityCoversTheHold)
		{
			// Gate 4 (2026-10-24): the FIFO must hold every frame that arrives during the hold plus two
			// slots; a queue_size below that gets the hold cut to HoldForCapacity (visibly, in the renderer).
			const double p60 = 1000.0 / 60.0;
			Assert::AreEqual(static_cast<size_t>(14), DelayBudget::QueueCapacityFor(192.5, p60));   // 11.55 -> 12 + 2
			Assert::AreEqual(static_cast<size_t>(5), DelayBudget::QueueCapacityFor(3.0 * p60, p60)); // exact fit: 3 + 2
			Assert::AreEqual(static_cast<size_t>(1), DelayBudget::QueueCapacityFor(0.0, p60));
			Assert::AreEqual(6.0 * p60, DelayBudget::HoldForCapacity(8, p60), 1e-9);
			Assert::AreEqual(0.0, DelayBudget::HoldForCapacity(2, p60), 1e-9);
			// The inverse never asks for more slots than it was given.
			for (size_t capacity = 2; capacity <= 32; ++capacity)
				Assert::IsTrue(DelayBudget::QueueCapacityFor(DelayBudget::HoldForCapacity(capacity, p60), p60) <= capacity);
		}

		TEST_METHOD(OriginalPathwayTurnsEveryVpAdditionOff)
		{
			// ADR-0019: the baseline reproduces Bill's original pathway: no VP slot runs, every
			// slot that exists upstream runs in its upstream form, and the entrance is identity.
			PipelineSlots::Registry registry;
			for (const auto& info : PipelineSlots::Slots())
			{
				registry.SetComponent(info.id, true);
				registry.SetEnabled(info.id, true);
			}
			registry.ApplyOriginalPathway();
			Assert::IsTrue(registry.OriginalPathway());
			for (const auto& info : PipelineSlots::Slots())
			{
				const bool vp = info.origin == PipelineSlots::Origin::Vp;
				Assert::AreEqual(!vp, registry.Runs(info.id));
				Assert::AreEqual(!vp, registry.UpstreamForm(info.id));
			}
			Assert::IsTrue(registry.ActiveEntrance().empty());
			EntranceStages::StageList<Frame> list;
			list.Set(Id::ScalingRebase, Marker("B"));
			list.Set(Id::RepairDeband, Marker("D"));
			list.Set(Id::RepairTextureRestore, Marker("T"));
			const Frame in = Ramp();
			Frame out;
			Assert::AreEqual(0, list.Run(registry, in, out).applied);
			Assert::IsTrue(out == in);
			// Bill's pathway had no VP output hooks: the only upstream-origin output-side slots are
			// the calibration LUT (libplacebo target LUT upstream), dither and presentation.
			for (Id id : registry.Active(PipelineSlots::HookPoint::PreOutput))
				Assert::IsTrue(id == Id::OutputCalibrationLut);
		}

		TEST_METHOD(SlotTimingProjectsFromMeasuredRatios)
		{
			SlotTiming::Accumulator acc;
			acc.Record(Id::ScalingRebase, 2.0);
			acc.Record(Id::ScalingRebase, 4.0);
			acc.Record(Id::RepairDeband, 6.0);
			std::array<double, SlotTiming::kSlots> ratio{};
			ratio[static_cast<size_t>(Id::ScalingRebase)] = 0.25;
			const SlotTiming::Projection p = SlotTiming::Project(acc, ratio, 0.4, 41.7);
			Assert::AreEqual(9.0, p.laptopMs, 1e-12);
			Assert::AreEqual(3.0 * 0.25 + 6.0 * 0.4, p.projectedMs, 1e-12);
			Assert::AreEqual(1, p.unmeasuredRatios);
			Assert::IsTrue(p.fitsFrame);
			Assert::AreEqual(4.0, acc.MaxMs(Id::ScalingRebase));
		}

		TEST_METHOD(DesignedOrderIsValid)
		{
			std::string reason;
			Assert::IsTrue(PipelineSlots::Validate(PipelineSlots::DefaultOrder(), &reason), W(reason).c_str());
			PipelineSlots::Registry registry;
			Assert::IsTrue(registry.IsDefaultOrder());
		}

		TEST_METHOD(ValidReorderMovesTheModule)
		{
			// ADR-0021: the re-base/repair experiment and a deband move are valid orders.
			PipelineSlots::Registry registry;
			for (Id id : { Id::RepairEncoding, Id::ScalingRoute4k })
			{
				registry.SetComponent(id, true);
				registry.SetEnabled(id, true);
			}
			std::string reason;
			Assert::IsTrue(registry.SetOrderByNames("repair.encoding, scaling.rebase", &reason), W(reason).c_str());
			Assert::IsFalse(registry.RebaseFirst());
			Assert::IsFalse(registry.IsDefaultOrder());
			// Deband before repair (an experiment the owner named) is valid too.
			Assert::IsTrue(registry.SetOrderByNames("repair.deband > repair.encoding", &reason), W(reason).c_str());
			const std::vector<Id> expected = { Id::ScalingRebase, Id::RepairDeband, Id::RepairEncoding,
				Id::RepairTextureRestore, Id::ScalingRoute4k };
			Assert::IsTrue(registry.ActiveEntrance() == expected);
			// The stage list follows the data.
			EntranceStages::StageList<Frame> list;
			list.Set(Id::ScalingRebase, Marker("B"));
			list.Set(Id::RepairDeband, Marker("D"));
			list.Set(Id::RepairEncoding, Marker("A"));
			list.Set(Id::RepairTextureRestore, Marker("T"));
			list.Set(Id::ScalingRoute4k, Marker("4"));
			Frame out;
			list.Run(registry, Ramp(), out);
			Assert::AreEqual(std::string("BDAT4"), out.trail);
			// An empty setting returns to the designed order.
			Assert::IsTrue(registry.SetOrderByNames("", &reason));
			Assert::IsTrue(registry.IsDefaultOrder());
		}

		TEST_METHOD(InvalidReordersAreRejectedWithAPlainReason)
		{
			PipelineSlots::Registry registry;
			std::string reason;
			auto rejected = [&](const char* order, const char* expect)
			{
				const std::vector<Id> before = registry.CurrentOrder();
				Assert::IsFalse(registry.SetOrderByNames(order, &reason), W(order).c_str());
				Assert::IsTrue(reason.find(expect) != std::string::npos, W(reason).c_str());
				Assert::IsTrue(registry.CurrentOrder() == before, L"a rejected order must change nothing");
			};
			// Deband would see the processing resolution after the 4K route.
			rejected("scaling.route_4k, repair.deband", "processing resolution");
			// Re-base needs the delivered resolution.
			rejected("scaling.route_4k, scaling.rebase", "needs the delivered");
			// Motion estimation must see the original frame.
			rejected("scaling.rebase, motion.estimation", "original delivered frame");
			// Texture restore needs vectors.
			rejected("repair.texture_restore, motion.estimation", "motion vectors");
			// The calibration LUT gives projector codes: nothing that needs target light may follow it.
			rejected("output.calibration_lut, drive.black_level", "target light");
			// Hard rule: LED measurement before compensation.
			rejected("drive.led_compensation, drive.led_measure", "must run before");
			// Zones: a front-end module cannot move into the output hooks.
			rejected("colour.appearance, repair.deband", "out of its zone");
			// Libplacebo-internal slots are fixed.
			rejected("colour.tone_gamut, scaling.output", "fixed in its zone");
			rejected("scaling.nonexistent", "unknown slot");
		}

		// GAP G19 / SKELETON #90 (PROD-8.8): OrderValidator rejects undocumented stateful stages downstream of frame-varying stages.
		TEST_METHOD(StatefulStageAfterFrameVaryingRequiresDocumentedException)
		{
			const std::vector<Id> def = PipelineSlots::DefaultOrder();
			std::string reason;
			Assert::IsTrue(PipelineSlots::Validate(def, &reason), L"default production pipeline order passes G19 validation");
			Assert::IsTrue(reason.empty());

			// Negative control 1: mark an output-zone stage downstream of frame-varying stages as undocumented stateful -> REJECTED.
			auto undocumentedStateful = [](Id id) {
				PipelineSlots::Contract c = PipelineSlots::ContractOf(id);
				if (id == Id::DriveBlackLevel)
				{
					c.stateful = true;
					c.allowAfterFrameVarying = false;
					c.statefulExceptionReason = nullptr;
				}
				return c;
			};
			Assert::IsFalse(PipelineSlots::ValidateWithContracts(def, undocumentedStateful, &reason),
				L"undocumented stateful stage downstream of frame-varying stage must be rejected");
			Assert::IsTrue(reason.find("drive.black_level") != std::string::npos, L"reason names offending stateful stage");
			Assert::IsTrue(reason.find("frame-varying") != std::string::npos, L"reason names frame-varying rule");

			// Negative control 2: allowAfterFrameVarying = true with empty reason string -> STILL REJECTED.
			auto emptyException = [](Id id) {
				PipelineSlots::Contract c = PipelineSlots::ContractOf(id);
				if (id == Id::DriveBlackLevel)
				{
					c.stateful = true;
					c.allowAfterFrameVarying = true;
					c.statefulExceptionReason = "";
				}
				return c;
			};
			Assert::IsFalse(PipelineSlots::ValidateWithContracts(def, emptyException, &reason),
				L"allowAfterFrameVarying with empty rationale must be rejected");

			// Positive control 1: non-empty documented rationale -> ACCEPTED.
			auto documentedException = [](Id id) {
				PipelineSlots::Contract c = PipelineSlots::ContractOf(id);
				if (id == Id::DriveBlackLevel)
				{
					c.stateful = true;
					c.allowAfterFrameVarying = true;
					c.statefulExceptionReason = "documented test exception for post-compensation black floor";
				}
				return c;
			};
			Assert::IsTrue(PipelineSlots::ValidateWithContracts(def, documentedException, &reason),
				L"documented stateful exception must be accepted");

			// Positive control 2: an undocumented stateful stage UPSTREAM of all frame-varying stages -> ACCEPTED.
			Assert::IsTrue(PipelineSlots::ContractOf(Id::RepairTextureRestore).stateful,
				L"repair.texture_restore is stateful in FrontEnd");
			Assert::IsFalse(PipelineSlots::ContractOf(Id::RepairTextureRestore).allowAfterFrameVarying,
				L"repair.texture_restore needs no exception because it runs upstream of frame-varying stages");
		}

		TEST_METHOD(MovingAModuleChangesDownstreamFingerprints)
		{
			// Net fingerprints include the upstream order: a move changes the key of the nets
			// after it (they bypass visibly), and leaves the keys before it unchanged.
			PipelineSlots::Registry registry;
			for (Id id : { Id::RepairEncoding, Id::ScalingRoute4k, Id::ScalingRefine })
			{
				registry.SetComponent(id, true);
				registry.SetEnabled(id, true);
			}
			const std::string refineKey = registry.UpstreamKey(Id::ScalingRefine);
			const std::string motionKey = registry.UpstreamKey(Id::MotionEstimation);
			Assert::IsTrue(refineKey.find("scaling.rebase>repair.encoding>repair.deband") != std::string::npos, W(refineKey).c_str());
			std::string reason;
			Assert::IsTrue(registry.SetOrderByNames("repair.deband, repair.encoding", &reason));
			Assert::AreNotEqual(refineKey, registry.UpstreamKey(Id::ScalingRefine));
			Assert::AreEqual(motionKey, registry.UpstreamKey(Id::MotionEstimation));
			// Switching an upstream module off changes the key too.
			registry.ResetOrder();
			registry.SetEnabled(Id::RepairDeband, false);
			Assert::AreNotEqual(refineKey, registry.UpstreamKey(Id::ScalingRefine));
		}

		TEST_METHOD(OriginalPathwayRestoresTheDesignedOrder)
		{
			PipelineSlots::Registry registry;
			std::string reason;
			Assert::IsTrue(registry.SetOrderByNames("repair.encoding, scaling.rebase", &reason));
			registry.ApplyOriginalPathway();
			Assert::IsTrue(registry.IsDefaultOrder());
		}

		TEST_METHOD(EntranceEpochCoversCropRangeAndColour)
		{
			// Audit blocker 1: a cached entrance result must never come back for a frame with another
			// crop, range, bit depth or colour (the renderer keys its cache with this function).
			struct Plane { const void* texture; int components; int component_mapping[4]; };
			struct Rect { float x0, y0, x1, y1; };
			struct Bits { int sample_depth, color_depth, bit_shift; };
			struct Repr { int sys, levels, alpha; Bits bits; };
			struct Hdr { float min_luma, max_luma; };
			struct Color { int primaries, transfer; Hdr hdr; };
			struct FakeFrame { int num_planes; Plane planes[4]; Rect crop; Repr repr; Color color; };
			int textureA = 0, textureB = 0;
			FakeFrame base{};
			base.num_planes = 2;
			base.planes[0] = { &textureA, 1, { 0, -1, -1, -1 } };
			base.planes[1] = { &textureB, 2, { 1, 2, -1, -1 } };
			base.crop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
			base.repr = { 1, 1, 0, { 16, 10, 6 } };
			base.color = { 1, 1, { 0.0f, 100.0f } };
			auto key = [](const FakeFrame& f) { EntranceEpoch::Key k; EntranceEpoch::AddFrame(k, f); return k.Value(); };
			const uint64_t same = key(base);
			Assert::AreEqual(same, key(base));
			FakeFrame crop = base; crop.crop.y0 = 132.0f;          // a start-up crop hold releasing
			FakeFrame levels = base; levels.repr.levels = 2;       // range re-detection
			FakeFrame depth = base; depth.repr.bits.color_depth = 12;
			FakeFrame color = base; color.color.transfer = 2;
			FakeFrame texture = base; texture.planes[1].texture = &textureA;
			for (const FakeFrame* f : { &crop, &levels, &depth, &color, &texture })
				Assert::AreNotEqual(same, key(*f));
			// B3's ring (owned copies keyed by the unique source sequence): the texture a frame was
			// uploaded into is left out, everything else still counts.
			auto ringKey = [](const FakeFrame& f) { EntranceEpoch::Key k; EntranceEpoch::AddFrame(k, f, false); return k.Value(); };
			Assert::AreEqual(ringKey(base), ringKey(texture));
			for (const FakeFrame* f : { &crop, &levels, &depth, &color })
				Assert::AreNotEqual(ringKey(base), ringKey(*f));
		}

		TEST_METHOD(EntranceRingKeepsAAndBByRoleAndReplacesTheOldest)
		{
			// B3 (ADR-0024): the processed A and B are kept as the ring's own copies, by sequence, key
			// and role; a claimed entry is valid only once committed; the least recently used goes.
			EntranceStages::Ring<int, 3> ring;
			using EntranceStages::Role;
			Assert::IsNull(ring.Find(1, 7, Role::A));
			ring.Claim(1, 7, Role::A) = 101;
			Assert::IsNull(ring.Find(1, 7, Role::A));           // not committed yet
			ring.Commit();
			Assert::AreEqual(101, *ring.Find(1, 7, Role::A));
			Assert::IsNull(ring.Find(1, 7, Role::B));           // another role
			Assert::IsNull(ring.Find(1, 8, Role::A));           // another key (parameters changed)
			Assert::IsNull(ring.Find(0, 7, Role::A));           // sequence 0 is never cached
			ring.Claim(2, 7, Role::B) = 202; ring.Commit();
			ring.Claim(2, 7, Role::A) = 203; ring.Commit();
			Assert::AreEqual(static_cast<size_t>(3), ring.ValidCount());
			(void)ring.Find(1, 7, Role::A);                     // A of 1 used again: 2/B is the oldest now
			ring.Claim(3, 7, Role::A) = 303; ring.Commit();
			Assert::IsNull(ring.Find(2, 7, Role::B));
			Assert::AreEqual(101, *ring.Find(1, 7, Role::A));
			Assert::AreEqual(203, *ring.Find(2, 7, Role::A));
			Assert::AreEqual(303, *ring.Find(3, 7, Role::A));
			// The same sequence and role refills its own entry (new parameters), never a second one.
			ring.Claim(3, 9, Role::A) = 304; ring.Commit();
			Assert::IsNull(ring.Find(3, 7, Role::A));
			Assert::AreEqual(304, *ring.Find(3, 9, Role::A));
			Assert::AreEqual(static_cast<size_t>(3), ring.ValidCount());
			// A failed copy (claimed, never committed) leaves nothing behind.
			ring.Claim(4, 7, Role::B) = 404;
			Assert::IsNull(ring.Find(4, 7, Role::B));
			ring.Invalidate();
			Assert::AreEqual(static_cast<size_t>(0), ring.ValidCount());
		}

		TEST_METHOD(NothingThatChangesThePictureBetweenLedMeasureAndCompensation)
		{
			// Audit item 8: the compensation must act on exactly the measured picture.
			PipelineSlots::Registry registry;
			std::string reason;
			// Moving Stage 13 after drive.led_measure is refused by the CF-1 P3 hard rule
			// (colour.appearance must run before drive.led_measure).
			Assert::IsFalse(registry.SetOrderByNames("drive.led_measure, colour.appearance", &reason));
			Assert::IsTrue(reason.find("colour.appearance must run before drive.led_measure") != std::string::npos, W(reason).c_str());
			// Moving a picture-modifying PreOutput slot without a drive.led_measure hard rule
			// (output.calibration_lut) between measure and compensation is refused by Step 3b.
			reason.clear();
			Assert::IsFalse(registry.SetOrderByNames("drive.led_measure, output.calibration_lut, drive.led_compensation, drive.black_level", &reason));
			Assert::IsTrue(reason.find("between drive.led_measure and drive.led_compensation") != std::string::npos, W(reason).c_str());
		}

		TEST_METHOD(OnlyHonouredSlotSwitchesAreAccepted)
		{
			// Audit item 4: a switch for a slot the renderer never consults would be silently ignored.
			Assert::IsTrue(PipelineSlots::SwitchHonoured(Id::RepairDeband));
			Assert::IsTrue(PipelineSlots::SwitchHonoured(Id::DriveProjectorControl));
			Assert::IsTrue(PipelineSlots::SwitchHonoured(Id::OutputDither));   // S3 PrepareDither honours it (segments)
			Assert::IsFalse(PipelineSlots::SwitchHonoured(Id::ScalingGeometry));
			Assert::IsFalse(PipelineSlots::SwitchHonoured(Id::ColourToneGamut));
			// WP-13: extended range, dither and output scaling honour pipeline_slots_off.
			Assert::IsTrue(PipelineSlots::SwitchHonoured(Id::ColourExtendedRange));
			Assert::IsTrue(PipelineSlots::SwitchHonoured(Id::OutputDither));
			Assert::IsTrue(PipelineSlots::SwitchHonoured(Id::ScalingOutput));
			// Owner 2026-10-25: the motion and queue/timing slots are switchable (SlotSwitchSettings).
			for (Id id : { Id::InputQueueTiming, Id::MotionEstimation, Id::MotionVectorDelivery, Id::MotionConsumers,
				Id::OutputPresentation })
				Assert::IsTrue(PipelineSlots::SwitchHonoured(id), W(PipelineSlots::Get(id).name).c_str());
		}

		TEST_METHOD(MotionAndQueueSlotsOffAreHonouredAndOriginalIsUpstream)
		{
			// A switched-off motion/queue slot stops running in the registry (zero-cost rule), and the
			// Original pathway puts input.queue_timing in its upstream form (Bill's queue policy).
			for (Id id : { Id::InputQueueTiming, Id::MotionEstimation, Id::MotionVectorDelivery, Id::MotionConsumers,
				Id::OutputPresentation })
			{
				PipelineSlots::Registry registry;
				Assert::IsTrue(registry.Runs(id), W(PipelineSlots::Get(id).name).c_str());
				registry.SetEnabled(id, false);
				Assert::IsFalse(registry.Runs(id), W(PipelineSlots::Get(id).name).c_str());
			}
			PipelineSlots::Registry original;
			original.ApplyOriginalPathway();
			Assert::IsTrue(original.UpstreamForm(Id::InputQueueTiming));
			Assert::IsFalse(original.Runs(Id::MotionEstimation));
			Assert::IsFalse(original.Runs(Id::MotionConsumers));
		}

		TEST_METHOD(OriginalPathwayOverridesAreRealKeysAndValues)
		{
			// Audit item 7: every override names a real renderer key with a value the configuration
			// validator accepts, and belongs to a slot that is not upstream-only.
			auto isValidRendererSetting = [](const std::string& key, const std::string& value) {
				if (RendererProfileConfig::ValidateBaseSetting(key, value))
					return true;
				using Verdict = RendererProfileConfig::ProfileSchemaHooks::Verdict;
				for (const char* group : { "input", "scaling", "motion", "display", "output", "viewport", "base" })
				{
					if (RendererProfileConfig::ProfileSchemaHooks::Validate(group, key, value) == Verdict::Valid)
						return true;
				}
				return false;
			};
			Assert::IsFalse(RendererProfileConfig::ValidateBaseSetting("pipeline_original_pathway", "off"),
				L"Bill purity negative control: Bill's base validator must not accept VP-V pipeline keys");
			std::set<std::string> keys;
			for (const OriginalPathway::Override& o : OriginalPathway::Overrides())
			{
				Assert::IsNotNull(o.key, L"a null key: the table size does not match its initialiser list");
				Assert::IsTrue(keys.insert(o.key).second, W(std::string("duplicate ") + o.key).c_str());
				Assert::IsTrue(isValidRendererSetting(o.key, o.value),
					W(std::string(o.key) + ": " + o.value + " is not a valid renderer setting").c_str());
				const Id slot = PipelineSlots::FromName(o.slot);
				Assert::IsTrue(slot != Id::Count, W(std::string(o.key) + ": unknown slot " + o.slot).c_str());
				Assert::IsTrue(PipelineSlots::Get(slot).origin != PipelineSlots::Origin::Upstream,
					W(std::string(o.key) + ": an upstream-only slot has no VP additions to remove").c_str());
			}
			// Settings audit 2026-10-24: the VP additions the first table missed are switched off too.
			for (const char* key : { "active_picture_startup_hold", "low_bitrate_handling", "ssim_residual_stabilise",
				"cnn_residual_stabilise", "residual_stabilise_grain_guard", "dejudder_estimate_ahead", "interpolation_fallback",
				"output_segments_merged", "dejudder_est_still_zero", "entrance_gpu_drain", "frame_analysis_store", "resync_event", "dither_need",
					"source_geometry_detect" })
				Assert::IsTrue(keys.count(key) == 1, W(std::string(key) + " is not in the Original pathway").c_str());
		}

		TEST_METHOD(EntranceDeviceDrainOnceAfterTheLastEntranceRun)
		{
			// entrance_gpu_drain (scaling.rebase): one drain before a render, after the last entrance
			// run; nothing without an entrance run, when off, or with the slot not running; finish and
			// flush issue their own call; a mode change starts the statistics over.
			EntranceGpuDrain::Mode mode = EntranceGpuDrain::Mode::Off;
			Assert::IsTrue(EntranceGpuDrain::Parse("finish", mode) && mode == EntranceGpuDrain::Mode::Finish);
			Assert::IsTrue(EntranceGpuDrain::Parse("flush", mode) && mode == EntranceGpuDrain::Mode::Flush);
			Assert::IsTrue(EntranceGpuDrain::Parse("off", mode) && mode == EntranceGpuDrain::Mode::Off);
			Assert::IsFalse(EntranceGpuDrain::Parse("wait", mode));
			int flushes = 0, finishes = 0;
			const auto flush = [&]() { ++flushes; };
			const auto finish = [&]() { ++finishes; };
			EntranceGpuDrain::Drain drain;
			using M = EntranceGpuDrain::Mode;
			Assert::IsFalse(drain.BeforeRender(M::Finish, true, flush, finish), L"no entrance run: no drain");
			drain.NoteEntranceRun();
			drain.NoteEntranceRun();   // the main frame and the crossfade's path left
			Assert::IsTrue(drain.BeforeRender(M::Finish, true, flush, finish), L"after the last entrance run");
			Assert::IsFalse(drain.BeforeRender(M::Finish, true, flush, finish), L"once per run (the note is consumed)");
			Assert::AreEqual(1, finishes);
			Assert::AreEqual(static_cast<size_t>(1), drain.Samples());
			drain.NoteEntranceRun();
			Assert::IsTrue(drain.BeforeRender(M::Flush, true, flush, finish), L"flush");
			Assert::AreEqual(1, flushes);
			Assert::AreEqual(static_cast<size_t>(1), drain.Samples(), L"a mode change starts the statistics over");
			drain.NoteEntranceRun();
			Assert::IsFalse(drain.BeforeRender(M::Flush, false, flush, finish), L"slot not running: nothing");
			drain.NoteEntranceRun();
			Assert::IsFalse(drain.BeforeRender(M::Off, true, flush, finish), L"off: nothing");
			Assert::AreEqual(1, flushes);
			Assert::AreEqual(1, finishes);
		}

		TEST_METHOD(UpstreamKeyCountsTheMotionConsumersWithB3)
		{
			// ADR-0024 (B3 default since 2026-10-24): the consumers warp the processed frames, after the
			// entrance - at their real position in a downstream net's fingerprint. With B3 off (the
			// diagnostic path) they run before the entrance: left out.
			PipelineSlots::Registry registry;
			Assert::IsTrue(registry.EntranceOnce(), L"B3 is the default");
			const std::string withB3 = registry.UpstreamKey(Id::ScalingOutput);
			Assert::IsTrue(withB3.find("motion.consumers") != std::string::npos, W(withB3).c_str());
			Assert::IsTrue(withB3.find("repair.deband") != std::string::npos, W(withB3).c_str());
			registry.SetEntranceOnce(false);
			const std::string without = registry.UpstreamKey(Id::ScalingOutput);
			Assert::IsTrue(without.find("motion.consumers") == std::string::npos, W(without).c_str());
			Assert::AreNotEqual(withB3, without);
		}

		TEST_METHOD(ChromaShiftScalesWithAnEdgeAlignedResample)
		{
			// research/chroma 2026-10-24: a 2:1 re-base of LEFT-sited 4:2:x keeps the colour in place
			// only when the plane shift scales with it (-0.5 -> -0.25); 1:1 leaves it unchanged.
			Assert::AreEqual(-0.25f, ChromaSiting::ShiftAfterResample(-0.5f, 0.5));
			Assert::AreEqual(-0.5f, ChromaSiting::ShiftAfterResample(-0.5f, 1.0));
			Assert::AreEqual(0.0f, ChromaSiting::ShiftAfterResample(0.0f, 0.75));
			Assert::AreEqual(-0.375f, ChromaSiting::ShiftAfterResample(-0.5f, 0.75));   // 1440 -> 1080 class
		}

		// S6-M3 (DVDM / CF-DV P5 + CF-1 P3): all three DV display mapping slots (ColourDmPre, ColourDmCurve,
		// ColourDmTrims) are Built; verify Status::Built, ZoneOf(id), and exact ContractOf(id) across all three.
		TEST_METHOD(DvDisplayMappingSlotsAreBuiltWithExpectedContracts)
		{
			for (PipelineSlots::Id id : { PipelineSlots::Id::ColourDmPre, PipelineSlots::Id::ColourDmCurve, PipelineSlots::Id::ColourDmTrims })
			{
				const PipelineSlots::Contract c = PipelineSlots::ContractOf(id);
				Assert::IsTrue(PipelineSlots::Get(id).status == PipelineSlots::Status::Built,
					L"every DV display-mapping slot must have Status::Built");
				Assert::IsTrue(c.modifies, L"every DV display-mapping slot modifies the picture");
				Assert::IsFalse(c.needsVectors, L"DV display-mapping slots do not require motion vectors");
				Assert::IsFalse(c.needsOriginal, L"DV display-mapping slots do not require untouched original frame");
				if (id == PipelineSlots::Id::ColourDmPre)
				{
					Assert::IsTrue(PipelineSlots::ZoneOf(id) == PipelineSlots::Zone::Host);
					Assert::AreEqual(PipelineSlots::Light::Any, c.needLight);
					Assert::IsFalse(c.movable, L"ColourDmPre is a fixed Host-zone slot");
				}
				else if (id == PipelineSlots::Id::ColourDmCurve)
				{
					Assert::IsTrue(PipelineSlots::ZoneOf(id) == PipelineSlots::Zone::Libplacebo);
					Assert::AreEqual(PipelineSlots::Light::Target, c.needLight);
					Assert::IsFalse(c.movable, L"ColourDmCurve is a fixed Libplacebo-zone slot (SlotContracts.h:26,81)");
				}
				else
				{
					Assert::IsTrue(PipelineSlots::ZoneOf(id) == PipelineSlots::Zone::OutputHooks);
					Assert::AreEqual(PipelineSlots::Light::Target, c.needLight);
					Assert::IsTrue(c.movable, L"ColourDmTrims is movable within OutputHooks");
				}
			}
			std::string reason;
			Assert::IsTrue(PipelineSlots::Validate(PipelineSlots::DefaultOrder(), &reason), W(reason).c_str());
			PipelineSlots::Registry registry;
			Assert::IsTrue(registry.SetOrder({ PipelineSlots::Id::ColourDmTrims, PipelineSlots::Id::ColourSdrToneShape,
				PipelineSlots::Id::ColourAppearance, PipelineSlots::Id::DriveLedMeasure, PipelineSlots::Id::DriveLedCompensation }, &reason), W(reason).c_str());
		}
	};

	// Bill v1.4.02 merge (owner decisions 1 and 2): the either/or decisions, CPU-pinned.
	TEST_CLASS(BillMergeEitherOrTests)
	{
	public:
		TEST_METHOD(PresentationIsBillsUnlessRenderAheadOwnsIt)
		{
			const auto bill = PresentationOwner::Decide(false, true);   // render_ahead off (Original always)
			Assert::IsFalse(bill.vpOwns);
			Assert::IsTrue(bill.presentEveryVsync);
			Assert::IsFalse(bill.presentEveryVsyncWithheld);
			const auto vp = PresentationOwner::Decide(true, true);
			Assert::IsTrue(vp.vpOwns);
			Assert::IsFalse(vp.presentEveryVsync);
			Assert::IsTrue(vp.presentEveryVsyncWithheld);   // shown under Fallbacks engaged
			Assert::IsFalse(PresentationOwner::Decide(true, false).presentEveryVsyncWithheld);
		}
		TEST_METHOD(LatencyAndDelayBudgetFollowThePresentationOwner)
		{
			Assert::AreEqual(4u, PresentationOwner::MaximumFrameLatency(false, 2u, 4u));   // Bill's configured depth
			Assert::AreEqual(3u, PresentationOwner::MaximumFrameLatency(true, 3u, 4u));    // VP's chain
			Assert::AreEqual(2u, PresentationOwner::MaximumFrameLatency(false, 2u, 0u));   // device not made yet
			Assert::AreEqual(4, PresentationOwner::DelaySwapchainFrames(false, 2u, 4u));
			DelayBudget::Model a, b;
			a.swapchainFrames = 2; b.swapchainFrames = 4;
			const double fa = DelayBudget::FixedCostsMs(DelayBudget::InputsFor(250.0, 24.0, a));
			const double fb = DelayBudget::FixedCostsMs(DelayBudget::InputsFor(250.0, 24.0, b));
			Assert::IsTrue(fb > fa);   // a deeper presentation queue is counted inside the total
		}
		TEST_METHOD(TemporalHistoryOwnsItsDrawsAndThePauseIsVisible)
		{
			const auto temporal = TemporalHistoryPolicy::Decide(true, true);
			Assert::IsFalse(temporal.runEntrance);
			Assert::IsTrue(temporal.showPause);
			const auto noStages = TemporalHistoryPolicy::Decide(true, false);   // Original: no entrance stages
			Assert::IsFalse(noStages.runEntrance);
			Assert::IsFalse(noStages.showPause);
			const auto vp = TemporalHistoryPolicy::Decide(false, true);
			Assert::IsTrue(vp.runEntrance);
			Assert::IsFalse(vp.showPause);
		}
	};
}
