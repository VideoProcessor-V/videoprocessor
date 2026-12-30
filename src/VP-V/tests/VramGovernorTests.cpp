// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Skeleton S2 VRAM governor (src/VP-V/core/VramGovernor.h): one budget and one shed order for every
// VRAM user, the skeleton products included (PlanTiers). Synthetic 4 GB card at 4K with all
// features on (figures from bug hunt doc 38, high case), the transient 2x early-upload pool, a
// 3090, own usage re-planned, pressure/headroom over time and determinism. CPU only.

#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/motion/estimation/NvOpticalFlow.h>
#include <VP-V/modules/scaling/chroma_upscale/basic/BasicChromaGpu.h>

#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VramGovernorTestsNs
{
	using namespace VpSkeleton;

	constexpr uint64_t kMB = 1024ull * 1024ull;

	VramUser User(uint16_t id, const char* name, Tier tier, uint8_t order, std::vector<uint64_t> mb,
		std::vector<const char*> text = {}, bool lossless = false)
	{
		VramUser u;
		u.id = id;
		u.name = name;
		u.tier = tier;
		u.shedOrder = order;
		u.lossless = lossless;
		for (uint64_t m : mb)
			u.levels.push_back(m * kMB);
		u.levelText = text;
		return u;
	}

	// The 4K feature set (every non-skeleton VRAM user), high case of doc 38.
	std::vector<VramUser> OtherUsers4k()
	{
		std::vector<VramUser> u;
		u.push_back(User(kUserLibplacebo, "libplacebo intermediates", Tier::T0, 0, { 660 }));
		u.push_back(User(kUserCapturePlanes, "capture planes", Tier::T0, 0, { 200 }));
		u.push_back(User(kUserNvofProducer, "vector engine", Tier::T0, 0, { 200, 120 },
			{ nullptr, "at quarter input" }));
		u.push_back(User(kUserRenderAhead, "render-ahead", Tier::T2, 0, { 200, 133, 67, 0 },
			{ nullptr, "depth 6 -> 4", "depth 6 -> 2", "off" }, true));
		u.push_back(User(kUserEarlyUpload, "early upload", Tier::T2, 1, { 800, 600, 400, 200 },
			{ nullptr, "slots 16 -> 12", "slots 16 -> 8", "slots 16 -> 4" }, true));
		u.push_back(User(kUserInterpolator, "interpolator", Tier::T2, 3, { 300, 0 }));
		u.push_back(User(kUserTemporalDetail, "temporal detail", Tier::T1, 0, { 400, 224, 0 },
			{ nullptr, "without future slots", "off" }));
		u.push_back(User(kUserCameraModel, "camera model", Tier::T1, 1, { 100, 50 }));
		u.push_back(User(kUserEnhancers, "texture restore / detail pulse", Tier::T1, 2, { 300, 150, 0 }));
		return u;
	}

	Registry R4b()
	{
		std::vector<ProductDecl> d = FirstProducts().All();
		d[kP0RebaseDecision].backend = Backend::Cpu;
		return Registry(std::move(d));
	}

	// Every skeleton product at 4K, render-ahead 2.
	Graph Products4k(const Registry& reg)
	{
		ConsumerDecl c;
		c.id = 1;
		AddConsume(c, kP6EntranceAhead);
		AddConsume(c, kP5MonitorTiles);
		AddConsume(c, kP4SourceStats);
		GraphSettings gs;
		gs.dims.width = 3840;
		gs.dims.height = 2160;
		gs.renderAhead = 2;
		return BuildGraph(reg, { c }, gs);
	}

	TierInput AllFeatures()
	{
		TierInput in;
		in.otherUsers = OtherUsers4k();
		return in;
	}

	CardProfile Card4GB()
	{
		CardProfile c;
		c.key.luid = 9;
		c.vramBudgetBytes = 3300 * kMB;   // WDDM budget on the 4 GB 3050 Ti
		c.vramUsageBytes = 450 * kMB;     // desktop and other apps; VP not started
		c.systemRamFreeBytes = 8000 * kMB;
		c.uploadGBps = 12.0;
		c.ofaPresent = true;
		c.ofaMsPerPairRef = 11.0;
		return c;
	}

	TEST_CLASS(VramGovernorTests)
	{
	public:
		TEST_METHOD(FourGigabyteCardAt4kAllFeaturesFitsByShedding)
		{
			const Registry reg = R4b();
			const Graph g = Products4k(reg);
			const TierPlan p = PlanTiers(reg, g, Card4GB(), AllFeatures());
			const GovernorPlan& gov = p.governor;
			uint64_t want = 0;
			for (const VramUser& u : OtherUsers4k())
				want += u.levels[0];
			Assert::IsTrue(want > gov.budgetBytes, L"the features alone exceed the budget at full need");
			Assert::IsTrue(gov.fits);
			Assert::IsTrue(gov.totalBytes <= gov.budgetBytes);
			// Fixed users are never cut; render-ahead goes first, then early upload.
			Assert::AreEqual(size_t(0), gov.Find(kUserLibplacebo)->level);
			Assert::AreEqual(size_t(0), gov.Find(kUserCapturePlanes)->level);
			Assert::IsTrue(gov.Find(kUserRenderAhead)->shed);
			Assert::IsTrue(gov.Find(kUserEarlyUpload)->reduced);
			// Within T1 the entrance output's identical in-render level goes before temporal detail
			// loses anything.
			const UserGrant* p6 = gov.Find(uint16_t(kUserProductBase + kP6EntranceAhead));
			Assert::IsNotNull(p6);
			if (gov.Find(kUserTemporalDetail)->reduced)
				Assert::AreEqual(size_t(1), p6->level);
			// Product grants follow the governor levels; system-RAM stats are not VRAM users.
			for (const TierEntry& e : p.entries) {
				const UserGrant* u = gov.Find(uint16_t(kUserProductBase + e.id));
				if (e.residency == Residency::SystemRam) {
					Assert::IsNull(u);
					continue;
				}
				Assert::IsNotNull(u);
				if (e.grant == Grant::Lane)
					Assert::AreEqual(size_t(0), u->level);
				else if (e.why == GrantWhy::OverBudget)
					Assert::AreEqual(size_t(1), u->level);
			}
			Assert::IsTrue(p.Laned(kP4SourceStats));
			// Every cutback is visible, one line each, and in the notice.
			size_t reduced = 0;
			for (const UserGrant& u : gov.grants)
				reduced += u.reduced ? 1u : 0u;
			Assert::AreEqual(reduced, gov.lines.size());
			for (const std::string& l : gov.lines)
				Assert::AreNotEqual(std::string::npos, p.notice.find(l));
			bool sawSlots = false;
			for (const std::string& l : gov.lines)
				sawSlots = sawSlots || l.find("early upload slots 16 -> ") != std::string::npos;
			Assert::IsTrue(sawSlots);
			Logger::WriteMessage(p.notice.c_str());
		}

		TEST_METHOD(ShedOrderIsTierThenLosslessThenOrder)
		{
			GovernorInput in;
			in.card = Card4GB();
			in.users = OtherUsers4k();
			std::vector<size_t> level;
			const GovernorPlan p = PlanVram(in, &level);
			for (size_t i = 0; i < in.users.size(); ++i) {
				if (level[i] == 0)
					continue;
				for (size_t j = 0; j < in.users.size(); ++j) {
					const VramUser& a = in.users[j];
					const VramUser& b = in.users[i];
					const bool first = uint8_t(a.tier) > uint8_t(b.tier)
						|| (a.tier == b.tier && a.lossless && !b.lossless)
						|| (a.tier == b.tier && a.lossless == b.lossless
							&& (a.shedOrder < b.shedOrder || (a.shedOrder == b.shedOrder && a.id < b.id)));
					if (first)
						Assert::AreEqual(a.levels.size() - 1, level[j], L"an earlier user is at its minimum");
				}
			}
			Assert::IsTrue(p.fits);
		}

		TEST_METHOD(ASingleStoreLaneDropRanksAsLossyNotLossless)
		{
			// S2: a single-store product has no live fill, so its lane-drop level is "not kept" (its readers lose the store and run their own
			// fallback): a reduced, NON-identical mode. It must rank as lossy: an ordinary product of the same tier, whose lane drop is an
			// identical in-render recompute, sheds first even though the store would otherwise come earlier in the reverse topological order.
			using namespace VpIndicator;
			constexpr ProductId kPlain = 0, kStore = 1, kReader = 2;
			const CounterMask content = Bit(kFull) | Bit(kContinuity);
			std::vector<ProductDecl> d;
			d.push_back(detail::Make(kPlain, "plain", "plain product", Backend::GpuCompute, 0, Tier::T0, content, 0));
			ProductDecl store = detail::Make(kStore, "store", "single store", Backend::GpuCompute, 0, Tier::T0, content, 0);
			store.singletonStore = true;
			d.push_back(store);
			ProductDecl reader = detail::Make(kReader, "reader", "store reader", Backend::RenderOnly, 0, Tier::T0, content, 0);
			detail::AddInput(reader, kStore, 1);
			d.push_back(reader);
			d[kPlain].size.fixedBytes = 64u * 1024u * 1024u;
			d[kStore].size.fixedBytes = 64u * 1024u * 1024u;
			d[kReader].size.fixedBytes = 64u;
			const Registry reg(d);
			ConsumerDecl c;
			c.id = 1;
			AddConsume(c, kPlain);
			AddConsume(c, kReader);
			GraphSettings gs;
			gs.dims.width = 64;
			gs.dims.height = 64;
			gs.renderAhead = 0;
			gs.laneLead = 1;
			gs.queueDepth = 4;
			const Graph g = BuildGraph(reg, { c }, gs);
			Assert::IsTrue(g.valid);
			Assert::AreEqual(2, int(g.Find(kStore)->ring), L"the store is a two-buffer ping-pong with no live pool");
			Assert::AreEqual(0, int(g.Find(kStore)->livePool));
			// Full need: plain 3 ring + 1 live buffers, store 2 buffers = 6 x 64 MiB. One step is enough at 300 MiB, whichever sheds first.
			CardProfile card = Card4GB();
			card.vramUsageBytes = 0;
			card.vramBudgetBytes = 375 * kMB;   // x the starting headroom 0.80 = 300 MiB
			TierInput in;
			const TierPlan p = PlanTiers(reg, g, card, in);
			const UserGrant* plain = p.governor.Find(uint16_t(kUserProductBase + kPlain));
			const UserGrant* st = p.governor.Find(uint16_t(kUserProductBase + kStore));
			Assert::IsNotNull(plain);
			Assert::IsNotNull(st);
			Assert::AreEqual(size_t(1), plain->level, L"the lossless in-render drop of the ordinary product goes first");
			Assert::AreEqual(size_t(0), st->level, L"the single store keeps its lane: dropping it changes the picture (lossy)");
			Assert::IsTrue(p.governor.fits);
			// With the budget cut further the store is shed too, after the ordinary product, and says so visibly.
			card.vramBudgetBytes = 100 * kMB;   // 80 MiB
			const TierPlan tight = PlanTiers(reg, g, card, in);
			Assert::AreEqual(size_t(1), tight.governor.Find(uint16_t(kUserProductBase + kPlain))->level);
			Assert::AreEqual(size_t(1), tight.governor.Find(uint16_t(kUserProductBase + kStore))->level);
			bool said = false;
			for (const std::string& l : tight.governor.lines)
				said = said || l.find("not kept (no live fill") != std::string::npos;
			Assert::IsTrue(said, L"the store's drop is on the status lines");
		}

		TEST_METHOD(TransientPoolAtASizeChangeShedsMoreButStaysVisible)
		{
			const Registry reg = R4b();
			const Graph g = Products4k(reg);
			TierInput in = AllFeatures();
			const TierPlan calm = PlanTiers(reg, g, Card4GB(), in);
			in.transientBytes = 800 * kMB;   // the old pool alongside the new one (doc 38 M3)
			const TierPlan tr = PlanTiers(reg, g, Card4GB(), in);
			Assert::IsTrue(tr.governor.steps > calm.governor.steps);
			Assert::IsTrue(tr.governor.lines.size() >= calm.governor.lines.size());
			if (!tr.governor.fits)
				Assert::AreEqual(std::string("Video memory: over budget even at minimum settings"),
					tr.governor.lines.back());
		}

		TEST_METHOD(OwnUsageIsReplannedNotCountedTwice)
		{
			GovernorInput in;
			in.card = Card4GB();
			in.users = OtherUsers4k();
			const GovernorPlan before = PlanVram(in);
			in.card.vramUsageBytes += 1500 * kMB;   // VP running: CurrentUsage includes its own memory
			in.ownUsageBytes = 1500 * kMB;
			const GovernorPlan running = PlanVram(in);
			Assert::AreEqual(before.budgetBytes, running.budgetBytes);
			Assert::AreEqual(before.steps, running.steps);
		}

		TEST_METHOD(BigCardShedsNothing)
		{
			const Registry reg = R4b();
			CardProfile big = Card4GB();
			big.vramBudgetBytes = 23000 * kMB;
			const TierPlan p = PlanTiers(reg, Products4k(reg), big, AllFeatures());
			Assert::IsTrue(p.governor.fits);
			Assert::AreEqual(uint32_t(0), p.governor.steps);
			Assert::IsTrue(p.notice.empty());
			Assert::IsTrue(p.Laned(kP6EntranceAhead));
		}

		TEST_METHOD(ImpossibleBudgetSaysSo)
		{
			GovernorInput in;
			in.card = Card4GB();
			in.card.vramBudgetBytes = 900 * kMB;   // fixed users alone exceed it
			in.users = OtherUsers4k();
			std::vector<size_t> level;
			const GovernorPlan p = PlanVram(in, &level);
			Assert::IsFalse(p.fits);
			Assert::AreEqual(std::string("Video memory: over budget even at minimum settings"), p.lines.back());
			for (size_t i = 0; i < in.users.size(); ++i)
				Assert::AreEqual(in.users[i].levels.size() - 1, level[i], L"every user at its minimum");
		}

		TEST_METHOD(GovernorShrinksOnPressureAndRecoversAfterADwell)
		{
			const Registry reg = R4b();
			const Graph g = Products4k(reg);
			VramGovernor gov;
			const uint32_t calmSteps = gov.Update(reg, g, Card4GB(), AllFeatures()).governor.steps;
			const double h0 = gov.Headroom();
			CardProfile pressed = Card4GB();
			pressed.vramUsageBytes = pressed.vramBudgetBytes + kMB;   // over the WDDM budget
			TierInput in = AllFeatures();
			in.ownUsageBytes = pressed.vramUsageBytes - 450 * kMB;
			gov.Update(reg, g, pressed, in);
			Assert::IsTrue(gov.Headroom() < h0);
			const uint32_t tight = gov.Update(reg, g, Card4GB(), AllFeatures()).governor.steps;
			Assert::IsTrue(tight >= calmSteps, L"the smaller headroom keeps more shed");
			for (int i = 0; i < 200; ++i)
				gov.Update(reg, g, Card4GB(), AllFeatures());
			Assert::IsTrue(gov.Headroom() >= h0);
		}

		TEST_METHOD(SameInputsGiveTheSameGovernorPlan)
		{
			const Registry reg = R4b();
			const Graph g = Products4k(reg);
			TierInput in = AllFeatures();
			in.transientBytes = 300 * kMB;
			const TierPlan a = PlanTiers(reg, g, Card4GB(), in);
			const TierPlan b = PlanTiers(reg, g, Card4GB(), in);
			Assert::AreEqual(a.governor.grants.size(), b.governor.grants.size());
			for (size_t i = 0; i < a.governor.grants.size(); ++i)
				Assert::AreEqual(a.governor.grants[i].level, b.governor.grants[i].level);
			Assert::AreEqual(a.notice, b.notice);
		}

		// Pass A MED-5 regression: when TierInput::otherUsers contains an entry whose id equals ProductVramUserId(kEdgeMap)
		// (e.g. EdgeMapCpuReadback's staging declaration) on a graph where kEdgeMap is active, PlanTiers merges both into
		// EXACTLY ONE UserGrant with bytes == productBytes + readbackBytes (never duplicate grants with the same id).
		TEST_METHOD(PlanTiersMergesOtherUserWithSameProductVramUserIdWithoutDuplicate)
		{
			const Registry reg = SkeletonProducts();
			ConsumerDecl c;
			c.id = 1;
			AddConsume(c, kEdgeMap);
			GraphSettings gs;
			gs.dims.width = 1920;
			gs.dims.height = 1080;
			gs.renderAhead = 2;
			gs.laneLead = 1;
			const Graph g = BuildGraph(reg, { c }, gs);
			Assert::IsTrue(g.valid, L"graph with active kEdgeMap is valid");
			Assert::IsNotNull(g.Find(kEdgeMap), L"kEdgeMap node is active in graph");

			CardProfile big = Card4GB();
			big.vramBudgetBytes = 23000 * kMB;
			const uint16_t edgeUserId = ProductVramUserId(kEdgeMap);
			const uint64_t readbackBytes = 3ull * 1920ull * 1080ull * 4ull * 2ull;   // 3 R32F staging + GPU copy slots at 1080p

			// Mandatory same-input negative control #1: without otherUsers, kEdgeMap grant is strictly smaller by readbackBytes.
			const TierPlan baseline = PlanTiers(reg, g, big, TierInput());
			size_t baselineCount = 0;
			const UserGrant* baselineGrant = nullptr;
			for (const UserGrant& gr : baseline.governor.grants) {
				if (gr.id == edgeUserId) {
					++baselineCount;
					baselineGrant = &gr;
				}
			}
			Assert::AreEqual(size_t(1), baselineCount, L"negative control: baseline has exactly one kEdgeMap grant");
			Assert::IsNotNull(baselineGrant);
			const uint64_t productBytes = baselineGrant->bytes;
			Assert::IsTrue(productBytes > 0u, L"kEdgeMap product VRAM grant is positive");

			VramUser rbUser;
			rbUser.id = edgeUserId;
			rbUser.name = "edge_map CPU readback";
			rbUser.tier = Tier::T1;
			rbUser.lossless = false;
			rbUser.levels = { readbackBytes };
			rbUser.levelText = { nullptr };

			// Mandatory same-input negative control #2: raw PlanVram without PlanTiers's id-merge emits 2 duplicate grants.
			GovernorInput dupIn;
			dupIn.card = big;
			dupIn.users.push_back(rbUser);
			VramUser prodOnly = rbUser;
			prodOnly.name = "edge_map";
			prodOnly.levels = { productBytes };
			dupIn.users.push_back(prodOnly);
			const GovernorPlan dupPlan = PlanVram(dupIn);
			size_t dupCount = 0;
			for (const UserGrant& gr : dupPlan.grants)
				if (gr.id == edgeUserId)
					++dupCount;
			Assert::AreEqual(size_t(2), dupCount,
				L"negative control: unmerged duplicate ProductVramUserId(kEdgeMap) entries produce 2 grants in PlanVram");

			// Production PlanTiers with otherUsers entry sharing ProductVramUserId(kEdgeMap): merged into EXACTLY ONE grant.
			TierInput withReadback;
			withReadback.otherUsers.push_back(rbUser);
			const TierPlan merged = PlanTiers(reg, g, big, withReadback);
			size_t mergedCount = 0;
			const UserGrant* mergedGrant = nullptr;
			for (const UserGrant& gr : merged.governor.grants) {
				if (gr.id == edgeUserId) {
					++mergedCount;
					mergedGrant = &gr;
				}
			}
			Assert::AreEqual(size_t(1), mergedCount,
				L"MED-5: PlanTiers produces EXACTLY ONE grant with id == ProductVramUserId(kEdgeMap)");
			Assert::IsNotNull(mergedGrant);
			Assert::AreEqual(productBytes + readbackBytes, mergedGrant->bytes,
				L"MED-5: merged grant bytes == productBytes + readbackBytes");
			Assert::IsTrue(baselineGrant->bytes < mergedGrant->bytes
				&& (mergedGrant->bytes - baselineGrant->bytes) == readbackBytes,
				L"negative control: without otherUsers, grant bytes are strictly smaller by exact readbackBytes");
			Assert::AreEqual(baseline.governor.totalBytes + readbackBytes, merged.governor.totalBytes,
				L"MED-5: governor totalBytes increases by exact readbackBytes");

			// Tight-budget check: when kEdgeMap drops to its minimum level, readbackBytes remains added with still 1 grant.
			CardProfile tight = Card4GB();
			tight.vramUsageBytes = 0;
			tight.vramBudgetBytes = 10 * kMB;
			const TierPlan baseTight = PlanTiers(reg, g, tight, TierInput());
			const TierPlan mergedTight = PlanTiers(reg, g, tight, withReadback);
			size_t mergedTightCount = 0;
			const UserGrant* mergedTightGrant = nullptr;
			for (const UserGrant& gr : mergedTight.governor.grants) {
				if (gr.id == edgeUserId) {
					++mergedTightCount;
					mergedTightGrant = &gr;
				}
			}
			const UserGrant* baseTightGrant = baseTight.governor.Find(edgeUserId);
			Assert::IsNotNull(baseTightGrant);
			Assert::AreEqual(size_t(1), mergedTightCount,
				L"MED-5: tight-budget PlanTiers still produces EXACTLY ONE grant for ProductVramUserId(kEdgeMap)");
			Assert::IsNotNull(mergedTightGrant);
			Assert::AreEqual(baseTightGrant->bytes + readbackBytes, mergedTightGrant->bytes,
				L"MED-5: shed level bytes still include merged readbackBytes");
		}
	};

	// MV7: the VRAM users outside the product catalog are declared to the governor (core/VramUsers.h). CPU only.
	TEST_CLASS(VramUsersTests)
	{
	public:
		// W2-C1: the shared budget reading is used only for the same adapter and while fresh.
		TEST_METHOD(TheSharedBudgetReadingIsUsedOnlyForTheSameAdapterWhileFresh)
		{
			struct ScopedVramUsersReset
			{
				ScopedVramUsersReset() { VramUsers::Instance().ResetForTesting(); }
				~ScopedVramUsersReset() { VramUsers::Instance().ResetForTesting(); }
			} vramResetGuard;
			VramUsers& r = VramUsers::Instance();
			uint64_t usage = 7, budget = 9;
			Assert::IsFalse(r.LastBudget(5, usage, budget, 10.0), L"no reading yet");
			Assert::AreEqual(uint64_t(7), usage, L"untouched when refused");
			r.NoteBudget(5, 300 * kMB, 4000 * kMB, 10.0);
			Assert::IsTrue(r.LastBudget(5, usage, budget, 10.5));
			Assert::AreEqual(300 * kMB, usage);
			Assert::AreEqual(4000 * kMB, budget);
			Assert::IsTrue(r.LastBudget(5, usage, budget, 11.0), L"exactly maxAge old: still used");
			Assert::IsFalse(r.LastBudget(5, usage, budget, 11.01), L"stale: query DXGI");
			Assert::IsTrue(r.LastBudget(5, usage, budget, 12.0, 3.0), L"a longer maxAge accepts it");
			Assert::IsFalse(r.LastBudget(6, usage, budget, 10.5), L"another adapter's reading is never used");
			Assert::IsFalse(r.LastBudget(5, usage, budget, 9.0), L"a reading from the future (clock reset) is refused");
			r.NoteBudget(5, 300 * kMB, 0, 20.0);
			Assert::IsFalse(r.LastBudget(5, usage, budget, 20.0), L"a zero budget is no reading");
			r.ResetForTesting();
		}

		TEST_METHOD(ADeclaredUserReachesThePlanAndItsMemoryIsNotCountedTwice)
		{
			struct ScopedVramUsersReset
			{
				ScopedVramUsersReset() { VramUsers::Instance().ResetForTesting(); }
				~ScopedVramUsersReset() { VramUsers::Instance().ResetForTesting(); }
			} vramResetGuard;
			int owner = 0;
			VramUsers::Instance().DeclareFixed(&owner, kUserNvofProducer, 200 * kMB);
			const VramUsers::Snapshot s = VramUsers::Instance().Take();
			Assert::AreEqual(size_t(1), s.users.size());
			Assert::AreEqual(200 * kMB, s.heldBytes);
			Assert::AreEqual(std::string("optical-flow engines"), std::string(s.users[0].name));
			const Registry reg = R4b();
			const Graph g = Products4k(reg);
			TierInput in;
			in.otherUsers = s.users;
			in.ownUsageBytes = s.heldBytes;
			CardProfile card = Card4GB();
			card.vramUsageBytes += s.heldBytes;   // what the user holds is inside the adapter's CurrentUsage
			const TierPlan plan = PlanTiers(reg, g, card, in);
			const UserGrant* u = plan.governor.Find(kUserNvofProducer);
			Assert::IsNotNull(u);
			Assert::AreEqual(200 * kMB, u->bytes);
			Assert::AreEqual(size_t(0), u->level, L"a fixed user is never shed");
			// Counted once: declared as own usage the budget is larger than if it were counted as somebody else's.
			TierInput other = in;
			other.ownUsageBytes = 0;
			Assert::IsTrue(plan.governor.budgetBytes > PlanTiers(reg, g, card, other).governor.budgetBytes);
			VramUsers::Instance().ResetForTesting();
		}

		TEST_METHOD(DeclarationsOfOneIdAreSummedAndTheVersionMovesOnlyOnAChange)
		{
			struct ScopedVramUsersReset
			{
				ScopedVramUsersReset() { VramUsers::Instance().ResetForTesting(); }
				~ScopedVramUsersReset() { VramUsers::Instance().ResetForTesting(); }
			} vramResetGuard;
			int a = 0, b = 0;
			VramUsers& r = VramUsers::Instance();
			r.DeclareFixed(&a, kUserNvofProducer, 100 * kMB);
			const uint64_t v1 = r.Version();
			r.DeclareFixed(&a, kUserNvofProducer, 100 * kMB);
			Assert::AreEqual(v1, r.Version(), L"the same declaration again is not a change");
			r.DeclareFixed(&b, kUserNvofProducer, 50 * kMB);
			Assert::IsTrue(r.Version() != v1);
			VramUsers::Snapshot s = r.Take();
			Assert::AreEqual(size_t(1), s.users.size(), L"one governor user per id");
			Assert::AreEqual(150 * kMB, s.users[0].levels[0]);
			Assert::AreEqual(150 * kMB, s.heldBytes);
			r.Withdraw(&a, kUserNvofProducer);
			s = r.Take();
			Assert::AreEqual(50 * kMB, s.users[0].levels[0]);
			r.WithdrawAll(&b);
			Assert::IsTrue(r.Take().users.empty());
			r.ResetForTesting();
		}

		TEST_METHOD(AnActiveModuleWithoutADeclarationIsNamedForEveryDeclarableId)
		{
			struct ScopedVramUsersReset
			{
				ScopedVramUsersReset() { VramUsers::Instance().ResetForTesting(); }
				~ScopedVramUsersReset() { VramUsers::Instance().ResetForTesting(); }
			} vramResetGuard;
			// MV7 must-land check 3: a declared kUser* id whose module is active but populated no entry is reported (and shown by the
			// skeleton as skeleton_vram_users); once the module declares, the report clears.
			size_t n = 0;
			const uint16_t* ids = DeclarableVramUsers(&n);
			// coordinator-approved 2026-11-08 (long-pair T2 user): kUserLongPair is the 7th declarable user (6 -> 7).
			// WAIVER-C1-05 (W2-C1 C1-3, approved by the coordinator): kUserMotionMatcher is the 8th (7 -> 8), declared at the matcher's create site.
			// P-NVOF-SPLIT (owner decision 2026-12-05): kUserNvofCamera is the 9th (8 -> 9): the camera fit's own optical-flow session holds its
			// own flow / cost rings while open (a sheddable T1 user, declared and withdrawn with that session), so it must declare while active.
                        Assert::AreEqual(size_t(11), n,
                                L"the five motion / repair users, BasicChroma, long-pair T2, motion engine matcher, camera session, and the two chroma users");
			const uint16_t expected[] = { kUserNvofProducer, kUserTemporalDetail, kUserCameraModel, kUserInterpolator, kUserEnhancers,
				kUserBasicChroma, kUserLongPair, kUserMotionMatcher,
                                kUserNvofCamera, kUserChromaUndo, kUserSteadyChroma };
			for (size_t i = 0; i < n; ++i)
				Assert::AreEqual(int(expected[i]), int(ids[i]));
			VramUsers& r = VramUsers::Instance();
			for (size_t i = 0; i < n; ++i)
			{
				r.ResetForTesting();
				int module = 0;
				Assert::AreNotEqual(std::string(), std::string(VramUserName(ids[i])), L"every declarable id has a plain name");
				r.MarkActive(&module, ids[i], true);
				VramUsers::Snapshot s = r.Take();
				Assert::AreEqual(size_t(1), s.unpopulated.size());
				Assert::AreEqual(int(ids[i]), int(s.unpopulated[0]));
				Assert::AreEqual(std::string(VramUserName(ids[i])), UnpopulatedUserNames(s.unpopulated));
				r.DeclareFixed(&module, ids[i], 1 * kMB);
				Assert::IsTrue(r.Take().unpopulated.empty(), L"declared: nothing is unpopulated");
				r.MarkActive(&module, ids[i], false);
				r.Withdraw(&module, ids[i]);
			}
			r.ResetForTesting();
		}

		TEST_METHOD(TheHeldBytesDropOnlyWhenTheModuleFreesTheTexture)
		{
			struct ScopedVramUsersReset
			{
				ScopedVramUsersReset() { VramUsers::Instance().ResetForTesting(); }
				~ScopedVramUsersReset() { VramUsers::Instance().ResetForTesting(); }
			} vramResetGuard;
			// A shed BasicChroma output is planned at 0 but the texture stays allocated until its module frees it: the registry's held bytes (VP's own usage)
			// follow Declare / Withdraw, never the plan.
			VramUsers& r = VramUsers::Instance();
			int owner = 0;
			const uint64_t bytes = BasicChroma::Gpu::TextureBytes(3840, 2160);
			r.Declare(&owner, BasicChroma::Gpu::DeclaredUser(3840, 2160), bytes);
			VramUsers::Snapshot s = r.Take();
			Assert::AreEqual(bytes, s.heldBytes);
			Assert::AreEqual(size_t(1), s.heldById.size());
			Assert::AreEqual(int(kUserBasicChroma), int(s.heldById[0].first));
			GovernorInput tight;
			tight.card = Card4GB();
			tight.ownUsageBytes = s.heldBytes;
			tight.users.push_back(User(kUserLibplacebo, "libplacebo intermediates", Tier::T0, 0, { 3000 }));
			tight.users.push_back(s.users[0]);
			const GovernorPlan plan = PlanVram(tight);
			Assert::IsTrue(plan.Find(kUserBasicChroma)->shed, L"planned off");
			Assert::AreEqual(bytes, r.Take().heldBytes, L"still held: the plan did not free it");
			r.Withdraw(&owner, kUserBasicChroma);
			Assert::AreEqual(uint64_t(0), r.Take().heldBytes, L"freed by the module");
			r.ResetForTesting();
		}


		TEST_METHOD(NvofRingBytesFollowTheEngineFormats)
		{
			// 1920 x 1080 (the half size of a 4K source): grid 480 x 270 = 129600 blocks; R8 input 2073600 B; flow R16G16 4 B and cost R8 1 B
			// per block.
			const uint64_t perSet = 1920ull * 1080ull + 129600ull * 4ull + 129600ull;
			Assert::AreEqual(uint64_t(2) * perSet, NvOpticalFlow::RingBytes(1920, 1080, false, false));
			Assert::AreEqual(uint64_t(2) * perSet + 129600ull * 4ull, NvOpticalFlow::RingBytes(1920, 1080, false, true), L"the long pair adds one flow-sized hint texture");
			// The readback staging copies are system RAM: only the explicit argument counts them, and the VRAM declarations never pass it.
			Assert::AreEqual(uint64_t(2) * (perSet + 129600ull * 5ull), NvOpticalFlow::RingBytes(1920, 1080, true, false));
			// Plausibility: a few MB per engine at 4K (the driver's own session memory is not counted and not visible).
			Assert::IsTrue(NvOpticalFlow::RingBytes(1920, 1080, false, true) < 10 * kMB);
			Assert::AreEqual(uint64_t(0), NvOpticalFlow::RingBytes(0, 1080, true, true));
			// A size that is not a multiple of the grid rounds the grid up.
			Assert::AreEqual(uint64_t(2) * (7ull * 3ull + 2ull * 1ull * 4ull + 2ull * 1ull), NvOpticalFlow::RingBytes(7, 3, false, false));
		}

		TEST_METHOD(BasicChromaOutputIsAGovernorUserWithAVisibleShed)
		{
			// m_out: luma-size rg16 (4 B/px): 33.2 MB at 3840 x 2160. Declared BEFORE any call site exists.
			Assert::AreEqual(uint64_t(3840) * 2160ull * 4ull, BasicChroma::Gpu::TextureBytes(3840, 2160));
			Assert::AreEqual(uint64_t(0), BasicChroma::Gpu::TextureBytes(0, 2160));
			const VramUser u = BasicChroma::Gpu::DeclaredUser(3840, 2160);
			Assert::AreEqual(int(kUserBasicChroma), int(u.id));
			Assert::AreEqual(size_t(2), u.levels.size());
			Assert::AreEqual(uint64_t(0), u.levels[1]);
			// Enough memory: granted, no notice.
			GovernorInput roomy;
			roomy.card = Card4GB();
			roomy.users.push_back(u);
			GovernorPlan plan = PlanVram(roomy);
			Assert::IsTrue(BasicChroma::Gpu::Granted(plan));
			Assert::IsTrue(plan.lines.empty());
			// Over budget (a big fixed user takes the rest): the output texture is shed first and the notice says what runs instead.
			GovernorInput tight;
			tight.card = Card4GB();
			tight.users.push_back(User(kUserLibplacebo, "libplacebo intermediates", Tier::T0, 0, { 3000 }));
			tight.users.push_back(u);
			plan = PlanVram(tight);
			const UserGrant* g = plan.Find(kUserBasicChroma);
			Assert::IsNotNull(g);
			Assert::IsTrue(g->shed);
			Assert::IsFalse(BasicChroma::Gpu::Granted(plan));
			bool said = false;
			for (const std::string& l : plan.lines)
				said = said || (l.find("basic chroma upscale output") != std::string::npos && l.find("off: the libplacebo chroma upscale runs") != std::string::npos);
			Assert::IsTrue(said, L"the shed is visible and names the reduced mode");
			// The ledger row exists for it (VramLedgerLines lists every grant).
			Assert::IsNotNull(plan.Find(kUserBasicChroma));
		}

		// W5-4c (Row 31): MakeMotionMatcherVramUser derives 3 strictly monotonic stepped VRAM levels from Dims + block shifts
		// {D*(P3 + P3b + P3r) > 1*P3 > 0}, scales strictly with resolution (1080p vs 4K), and steps down visibly in PlanVram.
		TEST_METHOD(MotionMatcherVramUserDerivesMonotonicSteppedLevelsAndScalesWithDims)
		{
			const Dims hd{ 1920u, 1080u };
			const Dims uhd{ 3840u, 2160u };
			const int ringDepth = 6;
			const VramUser uHd = MakeMotionMatcherVramUser(hd, ringDepth);
			const VramUser uUhd = MakeMotionMatcherVramUser(uhd, ringDepth);

			Assert::AreEqual(int(kUserMotionMatcher), int(uHd.id));
			Assert::AreEqual(std::string("motion engine matcher"), std::string(uHd.name));
			Assert::IsTrue(uHd.tier == Tier::T1);
			Assert::IsFalse(uHd.lossless);
			Assert::AreEqual(size_t(3), uHd.levels.size());
			Assert::AreEqual(size_t(3), uHd.levelText.size());
			Assert::IsNull(uHd.levelText[0]);
			Assert::IsNotNull(uHd.levelText[1]);
			Assert::IsNotNull(uHd.levelText[2]);

			// Strict monotonicity: D*(P3 + P3b + P3r) > 1*P3 > 0 at both 1080p and 4K.
			Assert::IsTrue(uHd.levels[0] > uHd.levels[1] && uHd.levels[1] > uHd.levels[2] && uHd.levels[2] == 0u,
				L"1080p levels strictly decrease to 0");
			Assert::IsTrue(uUhd.levels[0] > uUhd.levels[1] && uUhd.levels[1] > uUhd.levels[2] && uUhd.levels[2] == 0u,
				L"4K levels strictly decrease to 0");
			Assert::IsTrue(uUhd.levels[0] > uHd.levels[0] && uUhd.levels[1] > uHd.levels[1],
				L"4K non-zero reserve levels strictly exceed 1080p");

			// Exact derived byte accounting from CellsAt(dims, shift=4/3) * 8 B/block (zero magic constants).
			const uint64_t hdP3 = CellsAt(hd, 4) * 8ull;     // ceil(1920/16)*ceil(1080/16)*8 = 120*68*8 = 65,280 B
			const uint64_t hdP3r = CellsAt(hd, 3) * 8ull;    // ceil(1920/8)*ceil(1080/8)*8   = 240*135*8 = 259,200 B
			Assert::AreEqual(uint64_t(ringDepth) * (hdP3 + hdP3 + hdP3r), uHd.levels[0]);
			Assert::AreEqual(hdP3, uHd.levels[1]);
			Assert::AreEqual(uint64_t(0), uHd.levels[2]);

			const uint64_t uhdP3 = CellsAt(uhd, 4) * 8ull;   // 240*135*8 = 259,200 B
			const uint64_t uhdP3r = CellsAt(uhd, 3) * 8ull;  // 480*270*8 = 1,036,800 B
			Assert::AreEqual(uint64_t(ringDepth) * (uhdP3 + uhdP3 + uhdP3r), uUhd.levels[0]);
			Assert::AreEqual(uhdP3, uUhd.levels[1]);
			Assert::AreEqual(uint64_t(0), uUhd.levels[2]);

			// Negative control: empty dims or non-positive ringDepth produces 0-byte levels.
			const VramUser uEmpty = MakeMotionMatcherVramUser(Dims{ 0u, 1080u }, ringDepth);
			Assert::AreEqual(uint64_t(0), uEmpty.levels[0]);
			Assert::AreEqual(uint64_t(0), uEmpty.levels[1]);
			Assert::AreEqual(uint64_t(0), uEmpty.levels[2]);

			// PlanVram stepped shedding: level 0 (roomy) -> level 1 (ring 1) -> level 2 (released).
			CardProfile card;
			card.key.luid = 17;
			card.vramUsageBytes = 0;

			// (a) Roomy negative control: stays at level 0 with no notice lines.
			card.vramBudgetBytes = 64 * kMB;
			GovernorInput inRoomy;
			inRoomy.card = card;
			inRoomy.users.push_back(uUhd);
			const GovernorPlan pRoomy = PlanVram(inRoomy);
			Assert::AreEqual(size_t(0), pRoomy.Find(kUserMotionMatcher)->level);
			Assert::AreEqual(uUhd.levels[0], pRoomy.Find(kUserMotionMatcher)->bytes);
			Assert::IsFalse(pRoomy.Find(kUserMotionMatcher)->reduced);
			Assert::IsTrue(pRoomy.lines.empty(), L"negative control: roomy budget sheds nothing");

			// (b) Mid budget (headroom 0.80 -> 1 MiB * 0.80 = 838,860 B: < level 0 (9.33 MB), > level 1 (259.2 KB)): steps to level 1.
			card.vramBudgetBytes = 1 * kMB;
			GovernorInput inMid;
			inMid.card = card;
			inMid.users.push_back(uUhd);
			const GovernorPlan pMid = PlanVram(inMid);
			const UserGrant* gMid = pMid.Find(kUserMotionMatcher);
			Assert::IsNotNull(gMid);
			Assert::AreEqual(size_t(1), gMid->level);
			Assert::AreEqual(uUhd.levels[1], gMid->bytes);
			Assert::IsTrue(gMid->reduced && !gMid->shed);
			Assert::AreEqual(size_t(1), pMid.lines.size());
			Assert::IsTrue(pMid.lines[0].find("motion engine matcher") != std::string::npos
				&& pMid.lines[0].find("reduced to ring 1") != std::string::npos, L"level 1 notice names reduced ring 1 mode");

			// (c) Tight budget (128 KiB * 0.80 = 104,857 B < level 1 (259,200 B)): steps to level 2 (0 bytes, shed).
			card.vramBudgetBytes = 128ull * 1024ull;
			GovernorInput inTight;
			inTight.card = card;
			inTight.users.push_back(uUhd);
			const GovernorPlan pTight = PlanVram(inTight);
			const UserGrant* gTight = pTight.Find(kUserMotionMatcher);
			Assert::IsNotNull(gTight);
			Assert::AreEqual(size_t(2), gTight->level);
			Assert::AreEqual(uint64_t(0), gTight->bytes);
			Assert::IsTrue(gTight->shed);
			Assert::AreEqual(size_t(1), pTight.lines.size());
			Assert::IsTrue(pTight.lines[0].find("motion engine matcher") != std::string::npos
				&& pTight.lines[0].find("released") != std::string::npos, L"level 2 notice names released mode");
		}
	};

	TEST_CLASS(VramGovernorLeadLosslessAndCoOwnerMergeTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(LookAheadConsumerKeepsLaneGrantWhenAncestorIsInRender)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LookAheadConsumerKeepsLaneGrantWhenAncestorIsInRender)
		{
			std::vector<ProductDecl> decls(4);
			decls[0].id = 0;
			decls[0].token = "render_only_anc";
			decls[0].name = "render_only_anc";
			decls[0].backend = Backend::RenderOnly;
			decls[0].residency = Residency::Vram;
			decls[0].sourceFrame = true;
			decls[0].size.fixedBytes = uint32_t(4u * kMB);

			decls[1].id = 1;
			decls[1].token = "lead_lane_reader";
			decls[1].name = "lead_lane_reader";
			decls[1].backend = Backend::GpuCompute;
			decls[1].tier = Tier::T1;
			decls[1].residency = Residency::Vram;
			decls[1].refRenderMs = 2.0f;
			detail::AddLead(decls[1], ProductId(0), 1);
			decls[1].shortQueueSubstitute = ProductId(3);
			decls[1].size.fixedBytes = uint32_t(4u * kMB);

			decls[2].id = 2;
			decls[2].token = "same_frame_reader";
			decls[2].name = "same_frame_reader";
			decls[2].backend = Backend::GpuCompute;
			decls[2].tier = Tier::T1;
			decls[2].residency = Residency::Vram;
			decls[2].refRenderMs = 2.0f;
			detail::AddInput(decls[2], ProductId(0), 0);
			decls[2].size.fixedBytes = uint32_t(4u * kMB);

			decls[3].id = 3;
			decls[3].token = "lead_lane_reader_causal";
			decls[3].name = "lead_lane_reader_causal";
			decls[3].backend = Backend::GpuCompute;
			decls[3].tier = Tier::T1;
			decls[3].residency = Residency::Vram;
			decls[3].refRenderMs = 2.0f;
			detail::AddInput(decls[3], ProductId(0), 0);
			decls[3].size.fixedBytes = uint32_t(4u * kMB);

			const Registry reg(decls);

			ConsumerDecl c1{}; c1.id = 1; AddConsume(c1, ProductId(1));
			ConsumerDecl c2{}; c2.id = 2; AddConsume(c2, ProductId(2));
			GraphSettings gs;
			gs.dims = { 1920, 1080 };
			gs.queueDepth = 4;
			gs.laneLead = 2;
			const Graph g = BuildGraph(reg, { c1, c2 }, gs);
			Assert::IsTrue(g.valid);

			CardProfile card;
			card.vramBudgetBytes = 2048 * kMB;
			card.computeScale = 1.0;
			const TierPlan tp = PlanTiers(reg, g, card, TierInput{});
			const TierEntry* eLead = tp.Find(ProductId(1));
			const TierEntry* eSame = tp.Find(ProductId(2));
			Assert::IsNotNull(eLead);
			Assert::IsNotNull(eSame);
			Assert::IsTrue(eLead->grant == Grant::Lane,
				L"look-ahead (lead > 0) consumer must not be forced InRender by an InRender ancestor");
			Assert::IsTrue(eSame->grant == Grant::InRender && eSame->why == GrantWhy::InputInRender,
				L"negative control: same-frame (lag=0, lead=0) consumer follows InRender ancestor");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GovernedProductShedsLosslessLaneRingBeforeLossyPeerAndHistoryAfter)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GovernedProductShedsLosslessLaneRingBeforeLossyPeerAndHistoryAfter)
		{
			VramUser governed;
			governed.id = 0x101;
			governed.name = "governed_t1";
			governed.tier = Tier::T1;
			governed.shedOrder = 5;
			governed.lossless = false;
			governed.losslessSteps = 1;   // step 0->1 is lossless lane-ring drop; 1->2.. are lossy history steps
			governed.levels = { 100 * kMB, 60 * kMB, 30 * kMB };

			VramUser lossyPeer;
			lossyPeer.id = 0x102;
			lossyPeer.name = "lossy_singleton_t1";
			lossyPeer.tier = Tier::T1;
			lossyPeer.shedOrder = 0;   // lower shedOrder, but lossy!
			lossyPeer.lossless = false;
			lossyPeer.levels = { 50 * kMB, 0 };

			// 1. Mild pressure (total 150 MB > budget 120 MB): governed's lossless step 0->1 sheds FIRST (110 MB <= 120 MB),
			//    leaving lossyPeer intact at level 0!
			GovernorInput mild;
			mild.card.vramBudgetBytes = 150 * kMB;
			mild.headroom = 0.80;   // budget = 120 MB
			mild.users = { governed, lossyPeer };
			const GovernorPlan pMild = PlanVram(mild);
			Assert::AreEqual(size_t(1), pMild.Find(0x101)->level, L"lossless lane-ring step must shed before lossy peer");
			Assert::AreEqual(size_t(0), pMild.Find(0x102)->level, L"lossy peer must stay at level 0 when lossless step suffices");

			// 2. Deeper pressure (budget 80 MB): after governed steps 0->1 (110 MB), governed's next step 1->2 is LOSSY
			//    (shedOrder 5), so lossyPeer (shedOrder 0) sheds FIRST (60 MB <= 80 MB), keeping governed's full history at level 1!
			GovernorInput deep = mild;
			deep.card.vramBudgetBytes = 100 * kMB;   // budget = 80 MB
			const GovernorPlan pDeep = PlanVram(deep);
			Assert::AreEqual(size_t(1), pDeep.Find(0x101)->level, L"governed history must stay at level 1 while lower-order lossy peer can shed");
			Assert::AreEqual(size_t(1), pDeep.Find(0x102)->level, L"lossy peer sheds before governed product loses history");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VramUsersTakeMergesCoOwnersAndNamesEarlyUpload)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VramUsersTakeMergesCoOwnersAndNamesEarlyUpload)
		{
			struct ScopedVramUsersReset
			{
				ScopedVramUsersReset() { VramUsers::Instance().ResetForTesting(); }
				~ScopedVramUsersReset() { VramUsers::Instance().ResetForTesting(); }
			} vramResetGuard;
			Assert::AreEqual(std::string("early-upload pool"), std::string(VramUserName(kUserEarlyUpload)));

			VramUsers& reg = VramUsers::Instance();
			int ownerA = 0, ownerB = 0;

			VramUser uA;
			uA.id = kUserNvofCamera;
			uA.tier = Tier::T2;
			uA.lossless = true;
			uA.shedOrder = 1;
			uA.levels = { 40 * kMB, 0 };
			uA.heldBytes = 15 * kMB;
			uA.holdLevel = VramUser::kNoHold;
			reg.Declare(&ownerA, uA, uA.heldBytes);

			VramUser uB;
			uB.id = kUserNvofCamera;
			uB.tier = Tier::T1;
			uB.lossless = false;
			uB.shedOrder = 4;
			uB.levels = { 60 * kMB, 20 * kMB, 0 };
			uB.heldBytes = 25 * kMB;
			uB.holdLevel = 1;
			reg.Declare(&ownerB, uB, uB.heldBytes);

			const VramUsers::Snapshot snap = reg.Take();
			Assert::AreEqual(size_t(1), snap.users.size());
			const VramUser& m = snap.users[0];
			Assert::IsTrue(m.tier == Tier::T1, L"co-owner merge must keep stricter min(tier)");
			Assert::IsFalse(m.lossless, L"co-owner merge is lossless only when all co-owners are lossless");
			Assert::AreEqual(uint8_t(4), m.shedOrder);
			Assert::AreEqual(40 * kMB, m.heldBytes, L"co-owner heldBytes must sum");
			Assert::AreEqual(size_t(1), m.holdLevel, L"co-owner holdLevel must preserve active hold floor");
			Assert::AreEqual(size_t(3), m.levels.size());
			Assert::AreEqual(100 * kMB, m.levels[0]);
			Assert::AreEqual(20 * kMB, m.levels[1]);
			Assert::AreEqual(uint64_t(0), m.levels[2]);

			reg.ResetForTesting();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CoOwnerLosslessStepsMergeIsCommutativeAndNeverUpgradesLossyStep)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CoOwnerLosslessStepsMergeIsCommutativeAndNeverUpgradesLossyStep)
		{
			struct VramUsersResetGuard
			{
				~VramUsersResetGuard() { VramUsers::Instance().ResetForTesting(); }
			} resetGuard;
			VramUsers& vr = VramUsers::Instance();
			vr.ResetForTesting();

			int ownerA = 0, ownerB = 0;
			VramUser uLossless;
			uLossless.id = kUserNvofProducer;
			uLossless.name = "co-lossless";
			uLossless.tier = Tier::T1;
			uLossless.lossless = true;
			uLossless.losslessSteps = 0;
			uLossless.levels = { 60 * kMB, 40 * kMB, 20 * kMB };
			uLossless.levelText = { nullptr, "s1", "s2" };

			VramUser uPartial;
			uPartial.id = kUserNvofProducer;
			uPartial.name = "co-partial";
			uPartial.tier = Tier::T1;
			uPartial.lossless = false;
			uPartial.losslessSteps = 1;
			uPartial.levels = { 60 * kMB, 40 * kMB, 20 * kMB };
			uPartial.levelText = { nullptr, "s1", "s2" };

			vr.Declare(&ownerA, uLossless, 60 * kMB);
			vr.Declare(&ownerB, uPartial, 60 * kMB);
			const VramUsers::Snapshot ab1 = vr.Take();
			vr.ResetForTesting();

			vr.Declare(&ownerB, uPartial, 60 * kMB);
			vr.Declare(&ownerA, uLossless, 60 * kMB);
			const VramUsers::Snapshot ba1 = vr.Take();
			vr.ResetForTesting();

			Assert::AreEqual(size_t(1), ab1.users.size());
			Assert::AreEqual(size_t(1), ba1.users.size());
			Assert::IsFalse(ab1.users[0].lossless);
			Assert::IsFalse(ba1.users[0].lossless);
			Assert::AreEqual(uint8_t(1), ab1.users[0].losslessSteps);
			Assert::AreEqual(ab1.users[0].losslessSteps, ba1.users[0].losslessSteps, L"(A,B) and (B,A) must be 100% commutative");

			VramUser uLossy0 = uPartial;
			uLossy0.lossless = false;
			uLossy0.losslessSteps = 0;

			vr.Declare(&ownerA, uPartial, 60 * kMB);
			vr.Declare(&ownerB, uLossy0, 60 * kMB);
			const VramUsers::Snapshot ab2 = vr.Take();
			vr.ResetForTesting();

			vr.Declare(&ownerB, uLossy0, 60 * kMB);
			vr.Declare(&ownerA, uPartial, 60 * kMB);
			const VramUsers::Snapshot ba2 = vr.Take();
			vr.ResetForTesting();

			Assert::IsFalse(ab2.users[0].lossless);
			Assert::IsFalse(ba2.users[0].lossless);
			Assert::AreEqual(uint8_t(0), ab2.users[0].losslessSteps);
			Assert::AreEqual(ab2.users[0].losslessSteps, ba2.users[0].losslessSteps);

			const Registry reg = SkeletonProducts();
			ConsumerDecl c;
			c.id = 1;
			AddConsume(c, kEdgeMap);
			GraphSettings gs;
			gs.dims.width = 1920;
			gs.dims.height = 1080;
			gs.renderAhead = 2;
			gs.laneLead = 2;
			const Graph g = BuildGraph(reg, { c }, gs);
			Assert::IsTrue(g.valid);
			const uint16_t edgeId = ProductVramUserId(kEdgeMap);

			VramUser coLossy;
			coLossy.id = edgeId;
			coLossy.name = "edge co-owner lossy";
			coLossy.tier = Tier::T1;
			coLossy.lossless = false;
			coLossy.losslessSteps = 0;
			coLossy.shedOrder = 9;
			coLossy.levels = { 40 * kMB, 0 };
			coLossy.levelText = { nullptr, "shed" };

			VramUser coPartial;
			coPartial.id = edgeId;
			coPartial.name = "edge co-owner partial";
			coPartial.tier = Tier::T1;
			coPartial.lossless = false;
			coPartial.losslessSteps = 1;
			coPartial.shedOrder = 9;
			coPartial.levels = { 40 * kMB, 20 * kMB, 0 };
			coPartial.levelText = { nullptr, "step1", "step2" };

			VramUser lowerShedPeer;
			lowerShedPeer.id = 0x777;
			lowerShedPeer.name = "lower_shed_lossy_peer";
			lowerShedPeer.tier = Tier::T1;
			lowerShedPeer.lossless = false;
			lowerShedPeer.losslessSteps = 0;
			lowerShedPeer.shedOrder = 0;
			lowerShedPeer.levels = { 60 * kMB, 0 };
			lowerShedPeer.levelText = { nullptr, "shed" };

			CardProfile tightCard = Card4GB();
			const TierPlan baseBig = PlanTiers(reg, g, Card4GB(), TierInput());
			const uint64_t edgeFullBytes = baseBig.governor.Find(edgeId)->bytes;
			const uint64_t fullTotal = edgeFullBytes + 40 * kMB + 40 * kMB + 60 * kMB;
			tightCard.vramUsageBytes = 0;
			tightCard.vramBudgetBytes = ((fullTotal - 30 * kMB) * 5ull) / 4ull;

			TierInput inOrder1, inOrder2;
			inOrder1.otherUsers = { coLossy, coPartial, lowerShedPeer };
			inOrder2.otherUsers = { coPartial, coLossy, lowerShedPeer };
			const TierPlan plan1 = PlanTiers(reg, g, tightCard, inOrder1);
			const TierPlan plan2 = PlanTiers(reg, g, tightCard, inOrder2);
			Assert::IsNotNull(plan1.governor.Find(edgeId));
			Assert::IsNotNull(plan2.governor.Find(edgeId));
			Assert::AreEqual(plan1.governor.Find(edgeId)->level, plan2.governor.Find(edgeId)->level);
			Assert::AreEqual(plan1.governor.Find(edgeId)->bytes, plan2.governor.Find(edgeId)->bytes);
			Assert::AreEqual(size_t(0), plan1.governor.Find(edgeId)->level);
			Assert::AreEqual(size_t(1), plan1.governor.Find(0x777)->level);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(PlanVramHoldLevelHigherPeerReducedAndMultiHostGovernorPlanIsolation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PlanVramHoldLevelHigherPeerReducedAndMultiHostGovernorPlanIsolation)
		{
			struct VramUsersResetGuard
			{
				VramUsersResetGuard() { VramUsers::Instance().ResetForTesting(); }
				~VramUsersResetGuard() { VramUsers::Instance().ResetForTesting(); }
			} resetGuard;

			// Part 1: PlanVram holdLevel step-by-step recovery with higherPeerReduced blocking T2 leapfrog.
			VramUser uT1 = User(kUserTemporalDetail, "held_t1", Tier::T1, 0, { 100, 50, 0 }, { nullptr, "half", "off" });
			uT1.holdLevel = 1;
			uT1.heldBytes = 50 * kMB;

			VramUser uT2 = User(kUserInterpolator, "held_t2", Tier::T2, 0, { 70, 40, 0 }, { nullptr, "half", "off" });
			uT2.holdLevel = 1;
			uT2.heldBytes = 40 * kMB;

			auto runAtBudget = [&](uint64_t budgetMb) -> GovernorPlan {
				GovernorInput in;
				in.card.vramUsageBytes = 0;
				// GovernorBudget clamps headroom to [kHeadroomMin=0.50, kHeadroomMax=0.90];
				// use exact 0.50 headroom with 2x budgetMb so plan.budgetBytes == budgetMb * kMB exactly.
				in.card.vramBudgetBytes = 2u * budgetMb * kMB;
				in.headroom = kHeadroomMin;
				in.users = { uT1, uT2 };
				const GovernorPlan p = PlanVram(in);
				Assert::AreEqual(budgetMb * kMB, p.budgetBytes, L"GAP-08: GovernorBudget must equal exact budgetMb * kMB");
				return p;
			};

			// Negative control at 125 MiB (+35 MiB headroom: uT2's +30 MiB fits, uT1's +50 MiB does not):
			// higherPeerReduced must block uT2 from recovering ahead of reduced higher-tier uT1.
			const GovernorPlan p125 = runAtBudget(125);
			Assert::AreEqual(size_t(1), p125.Find(kUserTemporalDetail)->level, L"125 MiB: uT1 stays held at level 1");
			Assert::AreEqual(size_t(1), p125.Find(kUserInterpolator)->level,
				L"GAP-08 negative control: higherPeerReduced must block uT2 from leapfrogging reduced uT1");

			// At 140 MiB: uT1 (100 MiB) + uT2 (40 MiB) fits -> uT1 recovers to level 0, uT2 stays at level 1.
			const GovernorPlan p140 = runAtBudget(140);
			Assert::AreEqual(size_t(0), p140.Find(kUserTemporalDetail)->level, L"140 MiB: uT1 recovers to level 0");
			Assert::AreEqual(size_t(1), p140.Find(kUserInterpolator)->level, L"140 MiB: uT2 remains at level 1");

			// At 180 MiB: both recover to level 0 (100 + 70 = 170 MiB).
			const GovernorPlan p180 = runAtBudget(180);
			Assert::AreEqual(size_t(0), p180.Find(kUserTemporalDetail)->level, L"180 MiB: uT1 at level 0");
			Assert::AreEqual(size_t(0), p180.Find(kUserInterpolator)->level, L"180 MiB: uT2 recovers to level 0");

			// Part 2: Multi-host SetGovernorPlan / IsShed / FindGrant isolation and stricter unscoped merge.
			auto shedPlan = std::make_shared<GovernorPlan>();
			UserGrant gShed;
			gShed.id = kUserTemporalDetail;
			gShed.tier = Tier::T1;
			gShed.level = 2;
			gShed.bytes = 0;
			gShed.reduced = true;
			gShed.shed = true;
			shedPlan->grants.push_back(gShed);

			auto fullPlan = std::make_shared<GovernorPlan>();
			UserGrant gFull;
			gFull.id = kUserTemporalDetail;
			gFull.tier = Tier::T1;
			gFull.level = 0;
			gFull.bytes = 100 * kMB;
			gFull.reduced = false;
			gFull.shed = false;
			fullPlan->grants.push_back(gFull);

			const int ownerA = 1, ownerB = 2, hostA = 10, hostB = 20;
			auto& vr = VramUsers::Instance();
			vr.SetGovernorPlan(&ownerA, shedPlan, &hostA);
			vr.SetGovernorPlan(&ownerB, fullPlan, &hostB);

			Assert::IsTrue(vr.IsShed(kUserTemporalDetail, &hostA), L"hostA must observe ownerA's shed plan");
			Assert::IsFalse(vr.IsShed(kUserTemporalDetail, &hostB), L"hostB must observe ownerB's full plan");
			Assert::IsTrue(vr.IsShed(kUserTemporalDetail, nullptr), L"unscoped query must take the stricter merged grant");

			vr.WithdrawAll(&ownerA);
			Assert::IsFalse(vr.IsShed(kUserTemporalDetail, nullptr),
				L"WithdrawAll(&ownerA) must clear ownerA's shed plan so unscoped query sees fullPlan");
		}

		// EarlyUpload Tier::T2 lossless shed ordering + VramUsers quiet lazy growth (zero version thrash)
		// + WithdrawAll stale adapter-budget invalidation (prevents a closed renderer's usage poisoning the next).
		TEST_METHOD(EarlyUploadTierT2ShedsBeforeTdAndQuietLazyGrowthAvoidsVersionThrash)
		{
			struct ResetGuard
			{
				ResetGuard() { VramUsers::Instance().ResetForTesting(); }
				~ResetGuard() { VramUsers::Instance().ResetForTesting(); }
			} resetGuard;

			auto& vr = VramUsers::Instance();
			const int euOwner = 1, tdOwner = 2;

			// 1. Declare EarlyUpload (Tier::T2 lossless, [256 MiB, 0], held=0) + TD (Tier::T1 lossy, [400 MiB, 0], held=400 MiB).
			VramUser eu = User(kUserEarlyUpload, "early-upload pool", Tier::T2, 1, { 256, 0 },
				{ nullptr, "early upload shed by VRAM governor" }, true);
			VramUser td = User(kUserTemporalDetail, "temporal detail", Tier::T1, 0, { 400, 0 },
				{ nullptr, "off" }, false);
			vr.MarkActive(&euOwner, kUserEarlyUpload, true);
			vr.Declare(&euOwner, eu, 0u);
			vr.MarkActive(&tdOwner, kUserTemporalDetail, true);
			vr.Declare(&tdOwner, td, 400 * kMB);

			// Quiet lazy growth inside granted levels[0] (0 -> 24 -> 48 -> 256 MiB) updates Take().heldBytes
			// accurately WITHOUT bumping VramUsers::Version() (avoids 11x startup Configure() storms).
			const uint64_t verAfterOpen = vr.Version();
			for (uint64_t mb : { uint64_t(24), uint64_t(48), uint64_t(256) })
			{
				vr.Declare(&euOwner, eu, mb * kMB);
				Assert::AreEqual(verAfterOpen, vr.Version(),
					L"lazy slot fill inside declared levels[0] must not bump VramUsers::Version()");
				Assert::AreEqual((400 + mb) * kMB, vr.Take().heldBytes,
					L"Take().heldBytes must still reflect live allocated bytes accurately");
			}

			// Negative control 1: decreasing heldBytes (shed release 256 -> 0 MiB) MUST bump Version() so shortfall clears.
			vr.Declare(&euOwner, eu, 0u);
			Assert::IsTrue(vr.Version() > verAfterOpen,
				L"negative control: releasing heldBytes on shed must bump VramUsers::Version()");
			const uint64_t verAfterDrop = vr.Version();

			// Under tight budget (500 MiB effective = 625 MiB * 0.80): EarlyUpload (T2 lossless) sheds BEFORE TD (T1).
			GovernorInput gin;
			gin.card = Card4GB();
			gin.card.vramUsageBytes = 400 * kMB;
			gin.card.vramBudgetBytes = 625 * kMB; // 625 * 0.80 = 500 MiB >= 400 MiB TD, < 656 MiB TD+EU
			gin.ownUsageBytes = 400 * kMB;
			gin.users = vr.Take().users;
			const GovernorPlan tightPlan = PlanVram(gin);
			Assert::IsTrue(tightPlan.fits);
			Assert::IsTrue(tightPlan.Find(kUserEarlyUpload)->shed, L"Tier::T2 EarlyUpload must shed first");
			Assert::IsFalse(tightPlan.Find(kUserTemporalDetail)->shed, L"Tier::T1 Temporal Detail must survive when shedding EarlyUpload suffices");
			Assert::AreEqual(size_t(0), tightPlan.Find(kUserTemporalDetail)->level);

			// 2. WithdrawAll invalidates stale shared DXGI budget reading (negative control: without WithdrawAll, LastBudget succeeds).
			constexpr uint64_t kLuid = 0x55AAu;
			vr.NoteBudget(kLuid, 1200 * kMB, 3584 * kMB, 10.0);
			uint64_t u = 0, b = 0;
			Assert::IsTrue(vr.LastBudget(kLuid, u, b, 10.1), L"negative control: fresh budget readable before WithdrawAll");
			Assert::AreEqual(1200 * kMB, u);
			vr.WithdrawAll(&euOwner);
			Assert::IsTrue(vr.Version() > verAfterDrop);
			Assert::IsFalse(vr.LastBudget(kLuid, u, b, 10.1),
				L"WithdrawAll releasing a closing renderer's VRAM must invalidate stale LastBudget()");
		}

		// Team 3: SetGovernorAttached / IsGovernorAttached / HasGovernorPlan lifecycle and WithdrawAll cleanup.
		BEGIN_TEST_METHOD_ATTRIBUTE(VramUsersGovernorAttachedAndHasPlanLifecycle)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VramUsersGovernorAttachedAndHasPlanLifecycle)
		{
			struct ResetGuard
			{
				ResetGuard() { VramUsers::Instance().ResetForTesting(); }
				~ResetGuard() { VramUsers::Instance().ResetForTesting(); }
			} resetGuard;

			auto& vr = VramUsers::Instance();
			const int owner = 1, host = 10, otherHost = 20;

			// Negative control: clean registry reports neither attached governor nor plan.
			Assert::IsFalse(vr.IsGovernorAttached(), L"clean registry: no governor attached");
			Assert::IsFalse(vr.HasGovernorPlan(), L"clean registry: no plan published");

			vr.SetGovernorAttached(&owner, true, &host);
			Assert::IsTrue(vr.IsGovernorAttached(&host), L"attached governor visible on its host");
			Assert::IsTrue(vr.IsGovernorAttached(nullptr), L"attached governor visible unscoped");
			Assert::IsFalse(vr.IsGovernorAttached(&otherHost), L"other host unaffected");
			Assert::IsFalse(vr.HasGovernorPlan(&host), L"attached != plan published yet");

			auto plan = std::make_shared<GovernorPlan>();
			vr.SetGovernorPlan(&owner, plan, &host);
			Assert::IsTrue(vr.HasGovernorPlan(&host), L"published plan visible on its host");
			Assert::IsFalse(vr.HasGovernorPlan(&otherHost), L"other host sees no plan");

			vr.WithdrawAll(&owner);
			Assert::IsFalse(vr.IsGovernorAttached(), L"WithdrawAll clears attached governor");
			Assert::IsFalse(vr.HasGovernorPlan(), L"WithdrawAll clears published plan");
		}
	};
}
