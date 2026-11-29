// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD v2 build item K (2026-11-29, brief K-td-reference-selector.md): the reference selector, the generalised A1 partner, the
// per-band reference count and the neighbours-off-H rule, peaks as targets and the look-ahead depth option (4 | 6).
// Intent: every policy picks the documented candidates (Step-0 harness sets rsK4a4 / rsAdj2 / rsMix3 / rsMix4 / rsAdj4) under
// lead E 0..6, cuts and missing inputs, with a visible, counted reason for every skip (never guessed); the Peaks policy keeps
// today's path (P0 byte-identical, unlimited reach); a peak target never references itself; depth 6 raises the ahead request
// to 6 and never above kAheadCeiling. CPU only (no GPU, no footage).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/modules/motion/estimation/LaneAheadPolicy.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2RefSelector.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2RefSelectorNs
{
	using namespace TdV2;

	constexpr double kPi = 3.14159265358979323846;
	constexpr int kW = 96;
	constexpr int kH = 64;
	constexpr int kCellPx = 16;
	constexpr int kCw = kW / kCellPx;
	constexpr int kCh = kH / kCellPx;

	// ---- pure selector helpers ----
	static RefCandidate Peak(int source, RefSide side, int span, const void* id)
	{
		RefCandidate c;
		c.present = true;
		c.source = source;
		c.side = side;
		c.kind = RefKind::Peak;
		c.span = span;
		c.identity = id;
		c.role = source == kRefSourcePrevPeak ? RefRole::PrevPeak
			: (source == kRefSourceNextPeak ? RefRole::NextPeak
			: (source == kRefSourcePrevPeak2 ? RefRole::PrevPeak2 : RefRole::NextPeak2));
		return c;
	}
	static RefCandidate Nb(int i, RefSide side, int span, const void* id, RefKind kind = RefKind::Neighbour)
	{
		RefCandidate c;
		c.present = true;
		c.source = kRefSourceNeighbour0 + i;
		c.side = side;
		c.kind = kind;
		c.span = span;
		c.identity = id;
		c.role = side == RefSide::Past ? RefRole::PastNeighbour : RefRole::FutureNeighbour;
		return c;
	}
	static int Skipped(const RefSelection& s, RefSkipReason r) { return s.skipped[static_cast<size_t>(r)]; }
	static RefSelectorLimits Lim(int leadE = -1, int maxRefs = 4, int back = 8, int reach = 4)
	{
		RefSelectorLimits l;
		l.leadE = leadE;
		l.maxRefs = maxRefs;
		l.maxBackRefs = back;
		l.aheadReach = reach;
		return l;
	}

	// ---- engine scene: a static fine texture; references = low-error copies, the target = a coarsely quantised valley ----
	static double Texture(double x, double y)
	{
		return 512.0 + 120.0 * std::sin(2.0 * kPi * x / 23.0) * std::cos(2.0 * kPi * y / 17.0) +
		       60.0 * std::sin(2.0 * kPi * (x + y) / 11.0) + 25.0 * std::cos(2.0 * kPi * (x - 2.0 * y) / 5.0);
	}
	static TdV2Plane Noisy(uint32_t seed, double amp, double quant)
	{
		TdV2Plane p(kW, kH, 0.0);
		uint32_t s = 2654435761u * (seed + 17u);
		for (int y = 0; y < kH; ++y)
			for (int x = 0; x < kW; ++x)
			{
				s = s * 1664525u + 1013904223u;
				const double u = (static_cast<double>(s >> 8) / 16777216.0) * 2.0 - 1.0;
				const double m = Texture(x, y);
				const double base = quant > 0.0 ? quant * std::round(m / quant) : m;
				p.at(x, y) = base + amp * u;
			}
		return p;
	}

	struct Scene
	{
		TdV2Plane valley = Noisy(1u, 3.0, 16.0);
		TdV2Plane refA = Noisy(2u, 0.5, 0.0);
		TdV2Plane refB = Noisy(3u, 0.5, 0.0);
		TdV2Plane refC = Noisy(4u, 0.5, 0.0);
		TdV2Plane refD = Noisy(5u, 0.5, 0.0);
		CellMotionField still = CellMotionField::Uniform(kCw, kCh, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
	};

	static Config SceneConfig()
	{
		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.pixelBoundKappa = 2.5;
		return cfg;
	}

	static FrameProcessInput SceneInput(const Scene& sc, uint64_t seq = 10u)
	{
		FrameProcessInput in;
		in.seq = seq;
		in.receivedY = sc.valley;
		in.hasCleanSplit = true;
		in.cleanY = sc.valley;
		in.hasStepPrior = true;
		in.estimatedStepDelta = 16.0;
		return in;
	}
	static void SetRef(ReferenceInput& r, const TdV2Plane& p, const CellMotionField& mf, int span, uint64_t seq = ReferenceInput::kUnknownRefSeq)
	{
		r.cleanPlane = &p;
		r.motion = &mf;
		r.frameSpan = span;
		r.sourceSeq = seq;
	}
	static void AddNb(FrameProcessInput& in, const TdV2Plane& p, const CellMotionField& mf, RefSide side, int span, bool cut = false)
	{
		FrameProcessInput::NeighbourInput nb;
		SetRef(nb.ref, p, mf, span);
		nb.side = side;
		nb.kind = RefKind::Neighbour;
		nb.crossesCut = cut;
		in.neighbours.push_back(nb);
	}
	static double SumWeights(const FrameProcessResult& r, int band, int slot)
	{
		double s = 0.0;
		for (double v : r.lumaCellWeights[static_cast<size_t>(band)][static_cast<size_t>(slot)])
			s += v;
		return s;
	}
}

TEST_CLASS(TdV2RefSelectorTests)
{
public:
	// ---------------- pure selection law ----------------
	TEST_METHOD(RefSel_Peaks4_PicksFourPeaksNearerFirst)
	{
		using namespace TdV2RefSelectorNs;
		int a, b, c, d;
		std::vector<RefCandidate> cands = { Peak(kRefSourcePrevPeak, RefSide::Past, 2, &a), Peak(kRefSourceNextPeak, RefSide::Future, 2, &b),
		                                    Peak(kRefSourcePrevPeak2, RefSide::Past, 6, &c), Peak(kRefSourceNextPeak2, RefSide::Future, 4, &d) };
		const RefSelection s = SelectReferences(RefSelectorPolicy::Peaks4, cands, Lim(6));
		Assert::AreEqual(4, s.count);
		Assert::AreEqual(0, s.pick[0], L"prev peak (2, past) first");
		Assert::AreEqual(1, s.pick[1], L"next peak (2, future) second (tie: past first)");
		Assert::AreEqual(3, s.pick[2], L"next peak 2 (4)");
		Assert::AreEqual(2, s.pick[3], L"prev peak 2 (6) last");
		Assert::AreEqual(0, s.SkippedVisible());
	}

	TEST_METHOD(RefSel_Peaks4_LeadLadder0to6)
	{
		using namespace TdV2RefSelectorNs;
		int a, b, c, d;
		std::vector<RefCandidate> cands = { Peak(kRefSourcePrevPeak, RefSide::Past, 2, &a), Peak(kRefSourceNextPeak, RefSide::Future, 2, &b),
		                                    Peak(kRefSourcePrevPeak2, RefSide::Past, 6, &c), Peak(kRefSourceNextPeak2, RefSide::Future, 4, &d) };
		for (int e = 0; e <= 6; ++e)
		{
			const RefSelection s = SelectReferences(RefSelectorPolicy::Peaks4, cands, Lim(e));
			const int wantFuture = (e >= 2 ? 1 : 0) + (e >= 4 ? 1 : 0);
			Assert::AreEqual(2 + wantFuture, s.count, (L"E=" + std::to_wstring(e)).c_str());
			Assert::AreEqual(2 - wantFuture, Skipped(s, RefSkipReason::BeyondLead), (L"BeyondLead at E=" + std::to_wstring(e)).c_str());
			Assert::AreEqual(2 - wantFuture == 0, s.firstReason.empty(), L"a skip names its reason");
		}
	}

	TEST_METHOD(RefSel_LookAheadDepth6_RaisesReachNeverAboveCeiling)
	{
		using namespace TdV2RefSelectorNs;
		Config cfg;
		Assert::AreEqual(4, ResolvedAheadReach(cfg), L"default reach = the design 4");
		ApplyLookAheadDepth(cfg, 6);
		Assert::AreEqual(6, cfg.lookAheadDepth);
		Assert::AreEqual(6, ResolvedAheadReach(cfg), L"depth 6 -> reach 6");
		ApplyLookAheadDepth(cfg, 9);
		Assert::AreEqual(6, cfg.maxAheadRefs, L"never above the ceiling");
		Assert::IsTrue(ResolvedAheadReach(cfg) <= static_cast<int>(VpSkeleton::kAheadCeiling));
		Config low;
		low.aheadCeiling = 5;
		ApplyLookAheadDepth(low, 6);
		Assert::AreEqual(5, ResolvedAheadReach(low), L"aheadCeiling bounds the request");
		ApplyLookAheadDepth(cfg, 4);
		Assert::AreEqual(4, ResolvedAheadReach(cfg));

		int a, b, d;
		std::vector<RefCandidate> cands = { Peak(kRefSourcePrevPeak, RefSide::Past, 1, &a), Peak(kRefSourceNextPeak, RefSide::Future, 3, &b),
		                                    Peak(kRefSourceNextPeak2, RefSide::Future, 6, &d) };
		Config c4, c6;
		ApplyLookAheadDepth(c6, 6);
		const RefSelection s4 = SelectReferences(RefSelectorPolicy::Peaks4, cands, MakeRefSelectorLimits(c4, 6, 4));
		const RefSelection s6 = SelectReferences(RefSelectorPolicy::Peaks4, cands, MakeRefSelectorLimits(c6, 6, 4));
		Assert::AreEqual(2, s4.count);
		Assert::AreEqual(1, Skipped(s4, RefSkipReason::BeyondAhead), L"next peak 2 at t+6 beyond the 4-ahead reach");
		Assert::AreEqual(3, s6.count, L"depth 6 takes next peak 2 at t+6");
	}

	TEST_METHOD(RefSel_LaneAheadRequestAndLeadLadder)
	{
		using namespace TdV2RefSelectorNs;
		VpMotion::LaneAhead::Input li;
		li.key = VpMotion::LaneAhead::SpareKey::On;
		li.matcherActive = true;
		li.queuedAfterNext = 12;
		const VpMotion::LaneAhead::Decision d4 = VpMotion::LaneAhead::Decide(li);
		Assert::AreEqual(4, d4.depth, L"default request = the design 4 (unchanged)");
		ApplyLookAheadDepthToLaneRequest(6, li);
		const VpMotion::LaneAhead::Decision d6 = VpMotion::LaneAhead::Decide(li);
		Assert::AreEqual(6, d6.depth, L"depth 6 raises the lane's ahead request to 6");
		ApplyLookAheadDepthToLaneRequest(13, li);
		Assert::IsTrue(VpMotion::LaneAhead::Decide(li).depth <= static_cast<int>(VpSkeleton::kAheadCeiling), L"never above kAheadCeiling");

		const LeadLadderState l4 = EvaluateLeadLadder(4);
		Assert::IsFalse(l4.reduced, L"default target 4: E=4 is full (today)");
		const LeadLadderState l46 = EvaluateLeadLadder(4, nullptr, 6);
		Assert::IsTrue(l46.reduced && l46.nextPeak && l46.anchorPreShow, L"target 6, E=4: design features, reduced (visible)");
		Assert::IsTrue(l46.statusNote.find("4/6") != std::string::npos);
		const LeadLadderState l66 = EvaluateLeadLadder(6, nullptr, 6);
		Assert::IsFalse(l66.reduced);
		const LeadLadderState l26 = EvaluateLeadLadder(2, nullptr, 6);
		Assert::IsTrue(l26.reduced && l26.nextPeak && !l26.anchorPreShow, L"E=2 keeps today's E=2 rung");
	}

	TEST_METHOD(RefSel_LookAheadLatencyText_DerivedFromMeasuredRate)
	{
		using namespace TdV2RefSelectorNs;
		const std::string t24 = LookAheadLatencyText(6, 24000.0 / 1001.0);
		Assert::IsTrue(t24.find("+83 ms") != std::string::npos, std::wstring(t24.begin(), t24.end()).c_str());
		const std::string t60 = LookAheadLatencyText(6, 60.0);
		Assert::IsTrue(t60.find("+33 ms") != std::string::npos);
		const std::string t50 = LookAheadLatencyText(6, 50.0);
		Assert::IsTrue(t50.find("+40 ms") != std::string::npos);
		Assert::IsTrue(LookAheadLatencyText(6, 0.0).find("rate not measured") != std::string::npos);
		Assert::IsTrue(LookAheadLatencyText(4, 60.0).find("(design)") != std::string::npos);
	}

	TEST_METHOD(RefSel_Neighbours2_MissingAndLead)
	{
		using namespace TdV2RefSelectorNs;
		int a, b, p;
		std::vector<RefCandidate> cands = { Peak(kRefSourcePrevPeak, RefSide::Past, 3, &p), Nb(0, RefSide::Past, 1, &a), Nb(1, RefSide::Future, 1, &b) };
		RefSelection s = SelectReferences(RefSelectorPolicy::Neighbours2, cands, Lim(4));
		Assert::AreEqual(2, s.count);
		Assert::AreEqual(1, s.pick[0]);
		Assert::AreEqual(2, s.pick[1]);
		s = SelectReferences(RefSelectorPolicy::Neighbours2, cands, Lim(0));
		Assert::AreEqual(1, s.count, L"E=0: t+1 is beyond the lead");
		Assert::AreEqual(1, Skipped(s, RefSkipReason::BeyondLead));
		cands.pop_back();
		s = SelectReferences(RefSelectorPolicy::Neighbours2, cands, Lim(4));
		Assert::AreEqual(1, s.count, L"t+1 missing: skipped, never replaced by the peak");
		Assert::AreEqual(1, Skipped(s, RefSkipReason::Missing));
		Assert::IsTrue(s.firstReason.find("future neighbour") != std::string::npos);
	}

	TEST_METHOD(RefSel_Mix3_NextElsePrevAndFill)
	{
		using namespace TdV2RefSelectorNs;
		int a, b, p, n, f2, p2;
		std::vector<RefCandidate> cands = { Peak(kRefSourcePrevPeak, RefSide::Past, 3, &p), Peak(kRefSourceNextPeak, RefSide::Future, 5, &n),
		                                    Nb(0, RefSide::Past, 1, &a), Nb(1, RefSide::Future, 1, &b), Nb(2, RefSide::Future, 2, &f2), Nb(3, RefSide::Past, 2, &p2) };
		RefSelection s = SelectReferences(RefSelectorPolicy::Mix3, cands, Lim(6));
		Assert::AreEqual(3, s.count);
		Assert::AreEqual(1, Skipped(s, RefSkipReason::BeyondAhead), L"next peak at t+5 beyond the 4 reach");
		bool hasPrev = false;
		for (int i = 0; i < s.count; ++i)
			hasPrev = hasPrev || s.pick[static_cast<size_t>(i)] == 0;
		Assert::IsTrue(hasPrev, L"next peak not usable -> prev peak");
		cands[1].span = 3;
		s = SelectReferences(RefSelectorPolicy::Mix3, cands, Lim(6));
		Assert::AreEqual(3, s.count);
		Assert::AreEqual(0, s.SkippedVisible());
		cands.erase(cands.begin(), cands.begin() + 2); // no peaks: filled with t+2 (first) to 3
		s = SelectReferences(RefSelectorPolicy::Mix3, cands, Lim(6));
		Assert::AreEqual(3, s.count);
		Assert::AreEqual(2, Skipped(s, RefSkipReason::Missing), L"next and prev peak missing, both named");
		bool hasF2 = false;
		for (int i = 0; i < s.count; ++i)
			hasF2 = hasF2 || cands[static_cast<size_t>(s.pick[static_cast<size_t>(i)])].identity == &f2;
		Assert::IsTrue(hasF2, L"fill order t+2 before t-2");
	}

	TEST_METHOD(RefSel_Mix4_DeduplicatesAndFills)
	{
		using namespace TdV2RefSelectorNs;
		int a, b, n, f2, p2;
		// prev peak IS t-1 (same plane): de-duplicated; the free slot is filled with t+2.
		std::vector<RefCandidate> cands = { Peak(kRefSourcePrevPeak, RefSide::Past, 1, &a), Peak(kRefSourceNextPeak, RefSide::Future, 3, &n),
		                                    Nb(0, RefSide::Past, 1, &a, RefKind::Peak), Nb(1, RefSide::Future, 1, &b), Nb(2, RefSide::Future, 2, &f2), Nb(3, RefSide::Past, 2, &p2) };
		const RefSelection s = SelectReferences(RefSelectorPolicy::Mix4, cands, Lim(6));
		Assert::AreEqual(4, s.count);
		Assert::AreEqual(1, Skipped(s, RefSkipReason::Duplicate));
		Assert::AreEqual(0, s.SkippedVisible(), L"a duplicate is not a content skip");
		std::vector<int> spans;
		for (int i = 0; i < s.count; ++i)
			spans.push_back(cands[static_cast<size_t>(s.pick[static_cast<size_t>(i)])].span);
		Assert::IsTrue(spans == std::vector<int>({ 1, 1, 2, 3 }), L"t-1, t+1, t+2, next peak t+3 (nearer first)");
	}

	TEST_METHOD(RefSel_Adj4_CutSelfAndCap)
	{
		using namespace TdV2RefSelectorNs;
		int a, b, c, d;
		std::vector<RefCandidate> cands = { Nb(0, RefSide::Past, 1, &a), Nb(1, RefSide::Future, 1, &b), Nb(2, RefSide::Past, 2, &c), Nb(3, RefSide::Future, 2, &d) };
		RefSelection s = SelectReferences(RefSelectorPolicy::Adj4, cands, Lim(6));
		Assert::AreEqual(4, s.count);
		cands[2].crossesCut = true;
		cands[1].isSelf = true;
		s = SelectReferences(RefSelectorPolicy::Adj4, cands, Lim(6));
		Assert::AreEqual(2, s.count);
		Assert::AreEqual(1, Skipped(s, RefSkipReason::AcrossCut));
		Assert::AreEqual(1, Skipped(s, RefSkipReason::Self));
		cands[2].crossesCut = false;
		cands[1].isSelf = false;
		s = SelectReferences(RefSelectorPolicy::Adj4, cands, Lim(6, 1));
		Assert::AreEqual(1, s.count, L"K cap 1");
		Assert::AreEqual(3, Skipped(s, RefSkipReason::SlotsFull));
		s = SelectReferences(RefSelectorPolicy::Adj4, cands, Lim(6, 4, 1));
		Assert::AreEqual(1, Skipped(s, RefSkipReason::BeyondBack), L"t-2 beyond maxBackRefs 1");
		Assert::AreEqual(0, SelectReferences(RefSelectorPolicy::Peaks, cands, Lim(6)).count, L"Peaks never routes through the law");
	}

	TEST_METHOD(RefSel_GeneralA1Partner_PerSide)
	{
		using namespace TdV2RefSelectorNs;
		{
			const RefRole r[3] = { RefRole::PastNeighbour, RefRole::FutureNeighbour, RefRole::PrevPeak };
			const int sp[3] = { 1, 1, 3 };
			Assert::AreEqual(1, GeneralA1Partner(r, sp, 3, 0, 7), L"opposite side first");
			Assert::AreEqual(2, GeneralA1Partner(r, sp, 3, 0, 5), L"then the same side further away");
			Assert::AreEqual(1, GeneralA1Partner(r, sp, 3, 2, 3), L"a past peak target: the future neighbour (opposite side) first");
		}
		{
			// t-1 neighbour target: opposite side offers a neighbour t+1 and a peak t+3 -> the peak (independent error) first.
			const RefRole r[3] = { RefRole::PastNeighbour, RefRole::FutureNeighbour, RefRole::NextPeak };
			const int sp[3] = { 1, 1, 3 };
			Assert::AreEqual(2, GeneralA1Partner(r, sp, 3, 0, 7), L"within the tier: peaks before neighbours");
		}
		{
			// same side nearer only (today's prev peak 2 -> prev peak) and Carry never a partner.
			const RefRole r[3] = { RefRole::NextPeak2, RefRole::NextPeak, RefRole::Carry };
			const int sp[3] = { 5, 2, 1 };
			Assert::AreEqual(1, GeneralA1Partner(r, sp, 3, 0, 7), L"same side nearer as last resort");
			Assert::AreEqual(-1, GeneralA1Partner(r, sp, 3, 0, 5), L"Carry is never a partner");
			Assert::AreEqual(1, GeneralA1Partner(r, sp, 3, 2, 7), L"Carry target: the future side only");
		}
		{
			const RefRole r[2] = { RefRole::Carry, RefRole::PastNeighbour };
			const int sp[2] = { 1, 1 };
			Assert::AreEqual(-1, GeneralA1Partner(r, sp, 2, 0, 3), L"Carry target: no past partner");
		}
	}

	TEST_METHOD(RefSel_BandAllowedSlotMask)
	{
		using namespace TdV2RefSelectorNs;
		Config cfg;
		const RefRole r[3] = { RefRole::PastNeighbour, RefRole::PrevPeak, RefRole::FutureNeighbour };
		Assert::IsFalse(BandRefMaskingActive(cfg, 3), L"defaults: all slots on all bands");
		Assert::AreEqual(7, BandAllowedSlotMask(cfg, 2, r, 3));
		cfg.bandRefCount[0] = 2; cfg.bandRefCount[1] = 2; cfg.bandRefCount[2] = 1;
		Assert::IsTrue(BandRefMaskingActive(cfg, 3));
		Assert::AreEqual(3, BandAllowedSlotMask(cfg, 0, r, 3));
		Assert::AreEqual(3, BandAllowedSlotMask(cfg, 1, r, 3));
		Assert::AreEqual(1, BandAllowedSlotMask(cfg, 2, r, 3));
		Config nh;
		nh.neighboursOffHBand = true;
		Assert::AreEqual(2, BandAllowedSlotMask(nh, 2, r, 3), L"H keeps the peak only");
		Assert::AreEqual(7, BandAllowedSlotMask(nh, 1, r, 3), L"L / M keep the neighbours");
		Assert::IsTrue(ShouldProcessFrameAsTarget(cfg, false));
		Assert::IsFalse(ShouldProcessFrameAsTarget(cfg, true), L"peaks pass through by default");
		cfg.processPeakFrames = true;
		Assert::IsTrue(ShouldProcessFrameAsTarget(cfg, true));
	}

	// ---------------- CPU engine ----------------
	TEST_METHOD(RefSelEngine_PeaksIgnoresNewInputs_ByteIdentical)
	{
		using namespace TdV2RefSelectorNs;
		const Scene sc;
		FrameProcessInput base = SceneInput(sc);
		SetRef(base.prevPeak, sc.refA, sc.still, 1);
		SetRef(base.nextPeak, sc.refB, sc.still, 1);
		FrameProcessInput ext = base;
		SetRef(ext.nextPeak2, sc.refC, sc.still, 3);
		AddNb(ext, sc.refD, sc.still, RefSide::Past, 2);
		TdV2ReferenceEngine e0(SceneConfig()), e1(SceneConfig());
		StandInRegistry si;
		const FrameProcessResult r0 = e0.ProcessFrame(base);
		const FrameProcessResult r1 = e1.ProcessFrame(ext, &si);
		Assert::IsTrue(r0.outputY.v == r1.outputY.v, L"Peaks: nextPeak2 / neighbours are not read (byte-identical)");
		Assert::AreEqual(static_cast<size_t>(2), r1.activeRefCount);
		Assert::IsFalse(si.IsActive(StandInKind::RefSelectorActive));
		Assert::IsFalse(si.IsActive(StandInKind::RefSelectorCandidateSkipped));
		Assert::IsFalse(si.IsActive(StandInKind::BandRefCountActive));
		Assert::AreEqual(static_cast<size_t>(0), r1.bandMaskedRefSlots);
	}

	TEST_METHOD(RefSelEngine_C19_PrevPeakBeyondMaxBack_PeaksUses_Peaks4Skips)
	{
		using namespace TdV2RefSelectorNs;
		const Scene sc;
		FrameProcessInput in = SceneInput(sc);
		SetRef(in.prevPeak, sc.refA, sc.still, kContractBackRefs + 1);
		Config cfgP = SceneConfig();
		Config cfgK = cfgP;
		cfgK.refSelectorPolicy = RefSelectorPolicy::Peaks4;
		TdV2ReferenceEngine eP(cfgP), eK(cfgK);
		StandInRegistry siP, siK;
		const FrameProcessResult rP = eP.ProcessFrame(in, &siP);
		const FrameProcessResult rK = eK.ProcessFrame(in, &siK);
		Assert::AreEqual(static_cast<size_t>(1), rP.activeRefCount, L"Peaks keeps today's unlimited reach (P0 byte-identical)");
		Assert::AreEqual(static_cast<size_t>(0), rK.activeRefCount, L"Peaks4 reads maxBackRefs (C19)");
		Assert::AreEqual(1, rK.selectorSkipped[static_cast<size_t>(RefSkipReason::BeyondBack)]);
		Assert::IsTrue(siK.IsActive(StandInKind::RefSelectorCandidateSkipped), L"the skip is visible");
		Assert::IsTrue(siK.IsActive(StandInKind::RefSelectorActive));
		Assert::IsFalse(siP.IsActive(StandInKind::RefSelectorCandidateSkipped));
		Assert::IsTrue(rK.outputY.v == in.receivedY.v, L"no reference -> received (never guessed)");
	}

	TEST_METHOD(RefSelEngine_Neighbours2_RolesSpansAndLead)
	{
		using namespace TdV2RefSelectorNs;
		const Scene sc;
		FrameProcessInput in = SceneInput(sc);
		SetRef(in.prevPeak, sc.refC, sc.still, 3);
		AddNb(in, sc.refA, sc.still, RefSide::Past, 1);
		AddNb(in, sc.refB, sc.still, RefSide::Future, 1);
		Config cfg = SceneConfig();
		cfg.refSelectorPolicy = RefSelectorPolicy::Neighbours2;
		TdV2ReferenceEngine e(cfg);
		const FrameProcessResult r = e.ProcessFrame(in);
		Assert::AreEqual(static_cast<size_t>(2), r.activeRefCount);
		Assert::IsTrue(r.lumaRefRoles[0] == RefRole::PastNeighbour && r.lumaRefRoles[1] == RefRole::FutureNeighbour);
		Assert::AreEqual(1, r.selectorSpans[0]);
		Assert::AreEqual(2, r.selectorPicked);
		Assert::IsFalse(r.outputY.v == in.receivedY.v, L"the neighbours are imported");

		in.usableLeadE = 0;
		TdV2ReferenceEngine e0(cfg);
		StandInRegistry si;
		const FrameProcessResult r0 = e0.ProcessFrame(in, &si);
		Assert::AreEqual(static_cast<size_t>(1), r0.activeRefCount, L"E=0: t+1 skipped");
		Assert::AreEqual(1, r0.selectorSkipped[static_cast<size_t>(RefSkipReason::BeyondLead)]);
		Assert::IsTrue(si.IsActive(StandInKind::RefSelectorCandidateSkipped));
	}

	TEST_METHOD(RefSelEngine_NeighboursOffH_AndBandRefCount)
	{
		using namespace TdV2RefSelectorNs;
		const Scene sc;
		FrameProcessInput in = SceneInput(sc);
		SetRef(in.prevPeak, sc.refC, sc.still, 2);
		AddNb(in, sc.refA, sc.still, RefSide::Past, 1);
		AddNb(in, sc.refB, sc.still, RefSide::Future, 1);
		Config cfg = SceneConfig();
		cfg.refSelectorPolicy = RefSelectorPolicy::Mix3; // t-1, t+1, prev peak (no next peak)
		Config cfgH = cfg;
		cfgH.neighboursOffHBand = true;
		Config cfgK = cfg;
		cfgK.bandRefCount[0] = 2; cfgK.bandRefCount[1] = 2; cfgK.bandRefCount[2] = 1;
		TdV2ReferenceEngine e(cfg), eH(cfgH), eK(cfgK);
		StandInRegistry siH;
		const FrameProcessResult r = e.ProcessFrame(in);
		const FrameProcessResult rH = eH.ProcessFrame(in, &siH);
		const FrameProcessResult rK = eK.ProcessFrame(in);
		Assert::AreEqual(static_cast<size_t>(3), r.activeRefCount);
		// slot order nearer first: 0 = t-1, 1 = t+1, 2 = prev peak (t-2)
		Assert::IsTrue(r.lumaRefRoles[2] == RefRole::PrevPeak);
		const double hNbOff = SumWeights(r, 2, 0) + SumWeights(r, 2, 1);
		Assert::IsTrue(hNbOff > 0.0, L"precondition: neighbours carry H weight without the rule");
		Assert::AreEqual(0.0, SumWeights(rH, 2, 0) + SumWeights(rH, 2, 1), 0.0, L"neighbours never on H");
		Assert::IsTrue(SumWeights(rH, 1, 0) + SumWeights(rH, 1, 1) > 0.0, L"neighbours stay on M");
		Assert::AreEqual(static_cast<size_t>(2), rH.bandMaskedRefSlots);
		Assert::IsTrue(siH.IsActive(StandInKind::BandRefCountActive));
		Assert::AreEqual(static_cast<size_t>(1 + 1 + 2), rK.bandMaskedRefSlots, L"221: slot 2 off L and M, slots 1-2 off H");
		Assert::AreEqual(0.0, SumWeights(rK, 0, 2) + SumWeights(rK, 1, 2) + SumWeights(rK, 2, 1) + SumWeights(rK, 2, 2), 0.0);
		Assert::IsTrue(SumWeights(rK, 2, 0) > 0.0, L"H keeps its first slot");
	}

	TEST_METHOD(RefSelEngine_PeakTarget_NeverItself)
	{
		using namespace TdV2RefSelectorNs;
		const Scene sc;
		FrameProcessInput in = SceneInput(sc, 20u);
		in.isConfirmedPeak = true;
		in.frameRole = QualityPattern::FrameRole::Peak;
		SetRef(in.prevPeak, sc.refA, sc.still, 4, 16u);
		SetRef(in.nextPeak, sc.refB, sc.still, 4, 24u);
		SetRef(in.prevPeak2, sc.refC, sc.still, 1, 20u); // the frame itself (sequence identity)
		Config cfg = SceneConfig();
		cfg.enableRoleAdaptiveK = true;
		TdV2ReferenceEngine eOff(cfg);
		const FrameProcessResult rOff = eOff.ProcessFrame(in);
		Assert::IsFalse(rOff.peakTargetFrame);
		Assert::AreEqual(static_cast<size_t>(0), rOff.activeRefCount, L"default: a peak passes through (role-adaptive K=0)");

		cfg.processPeakFrames = true;
		TdV2ReferenceEngine eOn(cfg);
		StandInRegistry si;
		const FrameProcessResult rOn = eOn.ProcessFrame(in, &si);
		Assert::IsTrue(rOn.peakTargetFrame);
		Assert::AreEqual(static_cast<size_t>(2), rOn.activeRefCount, L"its own references, never itself");
		Assert::AreEqual(static_cast<size_t>(2), rOn.peakTargetRefCount);
		Assert::AreEqual(static_cast<size_t>(1), rOn.selfRefsRejected);
		Assert::IsTrue(si.IsActive(StandInKind::PeakTargetFrame));
		Assert::IsTrue(si.IsActive(StandInKind::RefSelectorCandidateSkipped));

		// the same through the selector (Adj4 with the frame itself offered as t+1 by plane identity)
		Config cfgA = cfg;
		cfgA.refSelectorPolicy = RefSelectorPolicy::Adj4;
		FrameProcessInput ia = SceneInput(sc, 20u);
		ia.isConfirmedPeak = true;
		AddNb(ia, sc.refA, sc.still, RefSide::Past, 1);
		FrameProcessInput::NeighbourInput self;
		self.ref.cleanPlane = &ia.receivedY;
		self.ref.motion = &sc.still;
		self.ref.frameSpan = 1;
		self.side = RefSide::Future;
		ia.neighbours.push_back(self);
		TdV2ReferenceEngine eA(cfgA);
		const FrameProcessResult rA = eA.ProcessFrame(ia);
		Assert::AreEqual(static_cast<size_t>(1), rA.activeRefCount);
		Assert::AreEqual(1, rA.selectorSkipped[static_cast<size_t>(RefSkipReason::Self)]);
	}

	TEST_METHOD(RefSelEngine_AlignedSharpness_NearestPastPeakElseVisible)
	{
		using namespace TdV2RefSelectorNs;
		const Scene sc;
		Config cfg = SceneConfig();
		cfg.refSelectorPolicy = RefSelectorPolicy::Neighbours2;
		{
			// t-1 and t+1 are B frames: no past peak slot -> aligned sharpness not measured, visibly.
			FrameProcessInput in = SceneInput(sc);
			AddNb(in, sc.refA, sc.still, RefSide::Past, 1);
			AddNb(in, sc.refB, sc.still, RefSide::Future, 1);
			TdV2ReferenceEngine e(cfg);
			StandInRegistry si;
			const FrameProcessResult r = e.ProcessFrame(in, &si);
			Assert::AreEqual(static_cast<size_t>(2), r.activeRefCount);
			Assert::IsFalse(r.alignedSharpnessFromNeighbourPeak);
			Assert::IsTrue(si.IsActive(StandInKind::AlignedSharpnessNoPastPeak), L"no past peak: visible");
		}
		{
			// t-1 is itself a peak: the measurement uses it.
			FrameProcessInput in = SceneInput(sc);
			AddNb(in, sc.refA, sc.still, RefSide::Past, 1);
			in.neighbours.back().kind = RefKind::Peak;
			AddNb(in, sc.refB, sc.still, RefSide::Future, 1);
			TdV2ReferenceEngine e(cfg);
			StandInRegistry si;
			const FrameProcessResult r = e.ProcessFrame(in, &si);
			Assert::IsTrue(r.alignedSharpnessFromNeighbourPeak, L"nearest past slot of kind Peak");
			Assert::IsFalse(si.IsActive(StandInKind::AlignedSharpnessNoPastPeak));
		}
		{
			// Peaks policy: today's behaviour (no new stand-in without a prev peak).
			FrameProcessInput in = SceneInput(sc);
			SetRef(in.nextPeak, sc.refB, sc.still, 1);
			TdV2ReferenceEngine e(SceneConfig());
			StandInRegistry si;
			e.ProcessFrame(in, &si);
			Assert::IsFalse(si.IsActive(StandInKind::AlignedSharpnessNoPastPeak), L"Peaks: unchanged");
		}
	}

	TEST_METHOD(RefSelEngine_Peaks4_FourSlotsAndGeneralPartner)
	{
		using namespace TdV2RefSelectorNs;
		const Scene sc;
		FrameProcessInput in = SceneInput(sc);
		SetRef(in.prevPeak, sc.refA, sc.still, 2);
		SetRef(in.prevPeak2, sc.refB, sc.still, 5);
		SetRef(in.nextPeak, sc.refC, sc.still, 2);
		SetRef(in.nextPeak2, sc.refD, sc.still, 4);
		in.usableLeadE = 4;
		Config cfg = SceneConfig();
		cfg.refSelectorPolicy = RefSelectorPolicy::Peaks4;
		TdV2ReferenceEngine e(cfg);
		const FrameProcessResult r = e.ProcessFrame(in);
		Assert::AreEqual(static_cast<size_t>(4), r.activeRefCount, L"K4: all four peak slots (the second NEXT slot)");
		Assert::IsTrue(r.lumaRefRoles[0] == RefRole::PrevPeak && r.lumaRefRoles[1] == RefRole::NextPeak &&
		               r.lumaRefRoles[2] == RefRole::NextPeak2 && r.lumaRefRoles[3] == RefRole::PrevPeak2, L"nearer first");
		for (int k = 0; k < 4; ++k)
			Assert::IsTrue(SumWeights(r, 0, k) + SumWeights(r, 1, k) > 0.0, (L"slot " + std::to_wstring(k) + L" imports").c_str());
		for (double v : r.outputY.v)
			Assert::IsTrue(std::isfinite(v));
	}
};
}
