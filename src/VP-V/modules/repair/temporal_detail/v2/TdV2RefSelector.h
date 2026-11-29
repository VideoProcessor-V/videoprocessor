// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD v2 build item K (2026-11-29, brief D:\codex\vp-handover\td-briefs\K-td-reference-selector.md): the reference selector.
// ONE selection law shared by the CPU engine (TdV2ReferenceEngine.h), the GPU engine (TdV2Gpu.h) and chroma. It fills the
// existing <= 4 blend slots (the per-cell solve is not touched) from the candidates the caller supplies:
//   peaks      prevPeak, prevPeak2, nextPeak, nextPeak2 (the second NEXT slot is new),
//   neighbours an ordered list of any-type frames t-2, t-1, t+1, t+2 (each with its own motion, span, side, kind).
// The policies mirror the Step-0 harness sets (td_step0_harness.cpp rsK4a4, rsAdj2, rsMix3, rsMix4, rsAdj4) so the lead's
// measurements transfer. Every candidate is limited by maxBackRefs (past), the ahead reach min(maxAheadRefs, aheadCeiling,
// kContractAheadCeiling) and the lead E (future), cuts and self-reference; a skipped candidate is COUNTED with its reason and the
// caller engages StandInKind::RefSelectorCandidateSkipped (no silent fallback); nothing is ever guessed in its place.
// RefSelectorPolicy::Peaks is NOT routed through this law: the engines keep today's code path (P0 byte-identical).
// Header-only, C++14.
#pragma once

#include "TdV2Config.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace TdV2
{
	// Candidate sources: the four peak slots, then neighbour i at kRefSourceNeighbour0 + i.
	enum RefSource : int
	{
		kRefSourcePrevPeak = 0,
		kRefSourceNextPeak = 1,
		kRefSourcePrevPeak2 = 2,
		kRefSourceNextPeak2 = 3,
		kRefSourceNeighbour0 = 4
	};

	enum class RefSkipReason : uint8_t
	{
		None = 0,
		Missing,       // not supplied (or no frame at that offset)
		BeyondBack,    // past span > maxBackRefs
		BeyondAhead,   // future span > ahead reach (maxAheadRefs / aheadCeiling / lookAheadDepth)
		BeyondLead,    // future span > the usable lead E
		AcrossCut,     // a cut lies between the target and the candidate
		Self,          // the candidate is the target frame itself (peak targets)
		Duplicate,     // same frame as an already selected reference (not a skip of content)
		SlotsFull,     // no slot left (K cap)
		Count
	};

	inline const char* RefSkipReasonToken(RefSkipReason r)
	{
		switch (r)
		{
		case RefSkipReason::None: return "none";
		case RefSkipReason::Missing: return "missing";
		case RefSkipReason::BeyondBack: return "beyond maxBackRefs";
		case RefSkipReason::BeyondAhead: return "beyond the ahead reach";
		case RefSkipReason::BeyondLead: return "beyond lead E";
		case RefSkipReason::AcrossCut: return "across a cut";
		case RefSkipReason::Self: return "the frame itself";
		case RefSkipReason::Duplicate: return "duplicate";
		case RefSkipReason::SlotsFull: return "slots full";
		default: return "?";
		}
	}

	struct RefCandidate
	{
		bool present = false;          // a plane / texture is supplied
		RefRole role = RefRole::PrevPeak;
		RefSide side = RefSide::Past;
		RefKind kind = RefKind::Peak;
		int span = 1;                  // |frames| between the target and the candidate (>= 1)
		bool crossesCut = false;
		bool isSelf = false;           // the caller found it is the target frame (pointer or sequence identity)
		const void* identity = nullptr; // plane / texture pointer for de-duplication
		int source = -1;               // RefSource
	};

	constexpr int kRefSelectorMaxSlots = 4; // == TdV2BlendMath.h kMaxBlendRefs (static_assert in TdV2ReferenceEngine.h)

	struct RefSelectorLimits
	{
		int maxBackRefs = kContractBackRefs;
		int aheadReach = kContractAheadRefs;
		int leadE = -1;                // < 0 = not supplied (no lead limit beyond the reach)
		int maxRefs = kRefSelectorMaxSlots;
	};

	// The ahead reach every non-Peaks policy reads (design note C19): min(maxAheadRefs, aheadCeiling, kContractAheadCeiling).
	inline int ResolvedAheadReach(const Config& cfg)
	{
		int reach = cfg.maxAheadRefs;
		const int ceil = (std::min)(cfg.aheadCeiling, kContractAheadCeiling);
		if (reach > ceil)
			reach = ceil;
		return reach < 0 ? 0 : reach;
	}

	// TD K item 5: the look-ahead option onto the TD reach. 6 is a request inside the existing ceiling, never a new cap.
	inline void ApplyLookAheadDepth(Config& cfg, int depth)
	{
		const int d = NormalizeLookAheadDepth(depth);
		cfg.lookAheadDepth = d;
		const int ceil = (std::min)(cfg.aheadCeiling, kContractAheadCeiling);
		cfg.maxAheadRefs = d > ceil ? ceil : d;
	}

	inline RefSelectorLimits MakeRefSelectorLimits(const Config& cfg, int leadE, int maxRefs)
	{
		RefSelectorLimits l;
		l.maxBackRefs = cfg.maxBackRefs < 0 ? 0 : cfg.maxBackRefs;
		l.aheadReach = ResolvedAheadReach(cfg);
		l.leadE = leadE;
		l.maxRefs = (std::max)(0, (std::min)(maxRefs, kRefSelectorMaxSlots));
		return l;
	}

	struct RefSelection
	{
		int count = 0;
		std::array<int, 4> pick = { { -1, -1, -1, -1 } };   // indices into the candidate vector, slot order (nearer first)
		std::array<int, static_cast<size_t>(RefSkipReason::Count)> skipped = {};
		int wanted = 0;
		int SkippedVisible() const
		{
			int n = 0;
			for (size_t r = static_cast<size_t>(RefSkipReason::Missing); r <= static_cast<size_t>(RefSkipReason::Self); ++r)
				n += skipped[r];
			return n;
		}
		std::string firstReason;       // "<role> <reason>" of the first visible skip (stand-in detail)
	};

	namespace RefSelectorDetail
	{
		struct Want
		{
			int peakSource = -1;        // >= 0: a peak slot
			int peakElse = -1;          // Mix3: the fallback peak slot when peakSource is not usable
			RefSide side = RefSide::Past;
			int span = 0;               // > 0: the neighbour at that side / span
			bool fill = false;          // only when a slot is free after the primary wants
		};

		inline const char* RoleToken(RefRole r)
		{
			switch (r)
			{
			case RefRole::PrevPeak: return "prev peak";
			case RefRole::NextPeak: return "next peak";
			case RefRole::PrevPeak2: return "prev peak 2";
			case RefRole::Carry: return "carry";
			case RefRole::NextPeak2: return "next peak 2";
			case RefRole::PastNeighbour: return "past neighbour";
			case RefRole::FutureNeighbour: return "future neighbour";
			default: return "ref";
			}
		}

		inline std::vector<Want> WantsFor(RefSelectorPolicy p)
		{
			std::vector<Want> w;
			auto peak = [&](int s) { Want x; x.peakSource = s; w.push_back(x); };
			auto nb = [&](RefSide sd, int sp, bool fill) { Want x; x.side = sd; x.span = sp; x.fill = fill; w.push_back(x); };
			switch (p)
			{
			case RefSelectorPolicy::Peaks4:
				// Priority (a K cap keeps today's order first): prev, next, prev 2, next 2.
				peak(kRefSourcePrevPeak); peak(kRefSourceNextPeak); peak(kRefSourcePrevPeak2); peak(kRefSourceNextPeak2);
				break;
			case RefSelectorPolicy::Neighbours2:
				nb(RefSide::Past, 1, false); nb(RefSide::Future, 1, false);
				break;
			case RefSelectorPolicy::Mix3:
			{
				nb(RefSide::Past, 1, false); nb(RefSide::Future, 1, false);
				Want x; x.peakSource = kRefSourceNextPeak; x.peakElse = kRefSourcePrevPeak; w.push_back(x);
				nb(RefSide::Future, 2, true); nb(RefSide::Past, 2, true);
				break;
			}
			case RefSelectorPolicy::Mix4:
				nb(RefSide::Past, 1, false); nb(RefSide::Future, 1, false);
				peak(kRefSourcePrevPeak); peak(kRefSourceNextPeak);
				nb(RefSide::Future, 2, true); nb(RefSide::Past, 2, true);
				break;
			case RefSelectorPolicy::Adj4:
				nb(RefSide::Past, 1, false); nb(RefSide::Future, 1, false);
				nb(RefSide::Past, 2, false); nb(RefSide::Future, 2, false);
				break;
			default:
				break;
			}
			return w;
		}

		inline size_t PolicyTarget(RefSelectorPolicy p)
		{
			return p == RefSelectorPolicy::Mix3 ? 3u : (p == RefSelectorPolicy::Neighbours2 ? 2u : 4u);
		}
	}

	// The selection law. `cands` holds every supplied candidate (peaks at their RefSource, neighbours after).
	inline RefSelection SelectReferences(RefSelectorPolicy policy, const std::vector<RefCandidate>& cands, const RefSelectorLimits& lim)
	{
		using namespace RefSelectorDetail;
		RefSelection sel;
		if (policy == RefSelectorPolicy::Peaks || policy >= RefSelectorPolicy::Count)
			return sel;
		const std::vector<Want> wants = WantsFor(policy);
		const size_t target = (std::min)(PolicyTarget(policy), static_cast<size_t>(lim.maxRefs < 0 ? 0 : lim.maxRefs));

		auto findPeak = [&](int source) -> int
		{
			for (size_t i = 0; i < cands.size(); ++i)
				if (cands[i].source == source && cands[i].present)
					return static_cast<int>(i);
			return -1;
		};
		auto findNeighbour = [&](RefSide side, int span) -> int
		{
			for (size_t i = 0; i < cands.size(); ++i)
				if (cands[i].source >= kRefSourceNeighbour0 && cands[i].present && cands[i].side == side && cands[i].span == span)
					return static_cast<int>(i);
			return -1;
		};
		auto usable = [&](int ci) -> RefSkipReason
		{
			if (ci < 0)
				return RefSkipReason::Missing;
			const RefCandidate& c = cands[static_cast<size_t>(ci)];
			if (c.isSelf)
				return RefSkipReason::Self;
			if (c.crossesCut)
				return RefSkipReason::AcrossCut;
			const int span = c.span < 1 ? 1 : c.span;
			if (c.side == RefSide::Past)
			{
				if (span > lim.maxBackRefs)
					return RefSkipReason::BeyondBack;
			}
			else
			{
				if (span > lim.aheadReach)
					return RefSkipReason::BeyondAhead;
				if (lim.leadE >= 0 && span > lim.leadE)
					return RefSkipReason::BeyondLead;
			}
			for (int s = 0; s < sel.count; ++s)
			{
				const RefCandidate& o = cands[static_cast<size_t>(sel.pick[static_cast<size_t>(s)])];
				if ((c.identity != nullptr && c.identity == o.identity) || (c.side == o.side && span == (o.span < 1 ? 1 : o.span)))
					return RefSkipReason::Duplicate;
			}
			return RefSkipReason::None;
		};
		auto note = [&](RefSkipReason r, RefRole role)
		{
			++sel.skipped[static_cast<size_t>(r)];
			if (sel.firstReason.empty() && r >= RefSkipReason::Missing && r <= RefSkipReason::Self)
				sel.firstReason = std::string(RoleToken(role)) + ": " + RefSkipReasonToken(r);
		};
		auto wantRole = [&](const Want& w, int source) -> RefRole
		{
			if (source >= 0)
			{
				return source == kRefSourcePrevPeak ? RefRole::PrevPeak
					: (source == kRefSourceNextPeak ? RefRole::NextPeak
					: (source == kRefSourcePrevPeak2 ? RefRole::PrevPeak2 : RefRole::NextPeak2));
			}
			return w.side == RefSide::Past ? RefRole::PastNeighbour : RefRole::FutureNeighbour;
		};

		for (const Want& w : wants)
		{
			if (w.fill && static_cast<size_t>(sel.count) >= target)
				break;
			++sel.wanted;
			if (static_cast<size_t>(sel.count) >= target)
			{
				note(RefSkipReason::SlotsFull, wantRole(w, w.peakSource));
				continue;
			}
			int ci = (w.peakSource >= 0) ? findPeak(w.peakSource) : findNeighbour(w.side, w.span);
			RefSkipReason r = usable(ci);
			if (r != RefSkipReason::None && w.peakElse >= 0)
			{
				note(r, wantRole(w, w.peakSource));
				ci = findPeak(w.peakElse);
				r = usable(ci);
				if (r != RefSkipReason::None)
					note(r, wantRole(w, w.peakElse));
			}
			else if (r != RefSkipReason::None)
			{
				note(r, wantRole(w, w.peakSource));
			}
			if (r == RefSkipReason::None)
				sel.pick[static_cast<size_t>(sel.count++)] = ci;
		}

		// Slot order = nearer first (tie: past first), so a band that keeps only its first k slots keeps the nearest.
		std::stable_sort(sel.pick.begin(), sel.pick.begin() + sel.count, [&](int a, int b)
		{
			const RefCandidate& ca = cands[static_cast<size_t>(a)];
			const RefCandidate& cb = cands[static_cast<size_t>(b)];
			const int sa = ca.span < 1 ? 1 : ca.span;
			const int sb = cb.span < 1 ? 1 : cb.span;
			if (sa != sb)
				return sa < sb;
			return ca.side == RefSide::Past && cb.side == RefSide::Future;
		});
		return sel;
	}

	// TD K item 2: the generalised A1 instrument partner (used when a role outside today's four is involved; today's roles keep
	// today's fixed table in the engines). Rule: Carry is never a partner; a Carry target takes the future side only (today:
	// next peak). Otherwise: the opposite side first, then the same side further away, then the same side nearer (today's
	// prev peak 2 -> prev peak); within a tier peaks before any-type neighbours (independent coding error), then the nearer.
	inline int GeneralA1Partner(const RefRole* roles, const int* spans, int K, int k, int activeMask)
	{
		const RefRole my = roles[k];
		const RefSide mySide = RefRoleSide(my);
		const int mySpan = spans[k] < 1 ? 1 : spans[k];
		int best = -1;
		int bestKey = 0x7fffffff;
		for (int j = 0; j < K; ++j)
		{
			if (j == k || (activeMask & (1 << j)) == 0)
				continue;
			const RefRole o = roles[j];
			if (RefRoleKind(o) == RefKind::Carry)
				continue;
			const RefSide oSide = RefRoleSide(o);
			const int oSpan = spans[j] < 1 ? 1 : spans[j];
			int tier;
			if (my == RefRole::Carry)
			{
				if (oSide != RefSide::Future)
					continue;
				tier = 0;
			}
			else if (oSide != mySide)
				tier = 0;
			else if (oSpan > mySpan)
				tier = 1;
			else
				tier = 2;
			const int kindRank = (RefRoleKind(o) == RefKind::Peak) ? 0 : 1;
			const int key = tier * 100000 + kindRank * 10000 + (oSpan < 9999 ? oSpan : 9999);
			if (key < bestKey)
			{
				bestKey = key;
				best = j;
			}
		}
		return best;
	}

	// TD K item 4: whether the caller runs TD on a frame. Peak frames pass through unless processPeakFrames (default OFF).
	inline bool ShouldProcessFrameAsTarget(const Config& cfg, bool isPeakFrame)
	{
		return !isPeakFrame || cfg.processPeakFrames;
	}

	// TD K item 3: the slots band b may use. Slot k is allowed on band b when k < bandRefCount[b]; on H, an any-type neighbour
	// is never allowed when neighboursOffHBand. Returns the allowed bitmask (bit k = slot k).
	inline int BandAllowedSlotMask(const Config& cfg, int band, const RefRole* roles, int K)
	{
		int n = cfg.bandRefCount[band < 0 ? 0 : (band > 2 ? 2 : band)];
		if (n < 0)
			n = 0;
		int mask = 0;
		for (int k = 0; k < K && k < 4; ++k)
		{
			if (k >= n)
				continue;
			if (band == 2 && cfg.neighboursOffHBand && RefRoleKind(roles[k]) == RefKind::Neighbour)
				continue;
			mask |= (1 << k);
		}
		return mask;
	}

	inline bool BandRefMaskingActive(const Config& cfg, int K)
	{
		for (int b = 0; b < 3; ++b)
			if (cfg.bandRefCount[b] < K)
				return true;
		return cfg.neighboursOffHBand;
	}

	// TD K item 5: the extra latency of the look-ahead option, derived from the MEASURED source rate (never a fixed rate).
	// Returns e.g. "look-ahead 6 frames (+2 frames = +83 ms at 23.976 Hz)"; "rate not measured" without a finite rate.
	inline std::string LookAheadLatencyText(int depth, double measuredSourceHz)
	{
		const int d = NormalizeLookAheadDepth(depth);
		const int extra = d - kLookAheadDepthDesign;
		std::string s = "look-ahead " + std::to_string(d) + " frames";
		if (extra <= 0)
			return s + " (design)";
		if (!(measuredSourceHz > 0.0) || measuredSourceHz > 1000.0)
			return s + " (+" + std::to_string(extra) + " frames, rate not measured)";
		const double ms = static_cast<double>(extra) * 1000.0 / measuredSourceHz;
		char buf[96];
		std::snprintf(buf, sizeof(buf), " (+%d frames = +%.0f ms at %.3f Hz)", extra, ms, measuredSourceHz);
		return s + buf;
	}
}
