// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// CFA-3B (owner OD:1176; conformance MO-11): the vector engine's side of the P3 slot job. LaneAheadSpareWork.h is the ISpareWork adapter of the
// matcher top-up (kP3AnalysisField, Core class, graph order); this header is the ILaneAheadEngine it runs through, plus the per-engine state that
// registers it with the renderer's SpareHost while the policy (LaneAheadPolicy.h Decide) says Ahead and withdraws it otherwise.
//
// One matcher, one ring, one arbiter: the estimate is the renderer's own matcher call (bound by the host: VectorEngine::BindLaneAheadEstimate),
// the chain bookkeeping is the engine's AheadRing (the renderer's Dejudder::AheadSchedule ring in production, bound by BindLaneAheadRing; the
// engine's own ring in tests). The pair's source planes are Acquired from P13 (kP13SourceRing) by the adapter, never copied (rule 1).
// The slot estimates from the P13 LUMA views only: the P3 matcher reads luma (CFA-3A finding); the render keeps uploading whatever B / C
// textures the synthesis and the occlusion fill read, exactly as without the slot (a render hit skips only the estimate).
// Capacity 1 (the schedule's ring today) keeps the live set: the pair's outputs are the matcher's live outputs until the render takes them.

#include <VP-V/core/AdmissionTable.h>
#include <VP-V/core/JobRegistry.h>
#include <VP-V/core/PostPresentSpare.h>
#include <VP-V/modules/motion/estimation/LaneAheadPolicy.h>
#include <VP-V/modules/motion/estimation/LaneAheadSpareWork.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace VpMotion {
namespace LaneAhead {

// The matcher on one pair from the P13 luma views Acquired for it. Returns the measured ms (>= 0) or < 0 on failure.
using EstimateFn = std::function<double(const EntryKey&, int, const VpSkeleton::AcquireResult&, const VpSkeleton::AcquireResult&)>;
// The queued pair that starts at frame `from` (0 = the render frame's next), stamped with the current epoch; false = none queued.
using PairFn = std::function<bool(uint64_t from, EntryKey* out)>;

// Whether the matcher runs for the slot (R8-M5 / RA1-M5): the de-judder's matcher exists and its policy is engaged or acquiring (the facts
// RunDejudderEstimate runs under), outside the low-latency path without a queue ahead and outside the Original pathway. Independent of
// whether optical-flow pairs are expected (the matcher estimates the slot's pair itself).
inline bool MatcherRunsForSlot(bool dejudderMatcherPresent, bool dejudderEngagedOrAcquiring, bool lowLatency,
    int queueAheadCapacity, bool originalPathway,
    VpSkeleton::Admission::LatencyMode mode = VpSkeleton::Admission::LatencyMode::Standard)
{
    if (mode == VpSkeleton::Admission::LatencyMode::Competitive)
        return false;
    return dejudderMatcherPresent && dejudderEngagedOrAcquiring && !(lowLatency && queueAheadCapacity == 0) && !originalPathway;
}

// Legacy 6-argument overload kept while P3SlotWiringTests passes the ignored `pairsExpected` parameter (RA1-M5).
inline bool MatcherRunsForSlot(bool dejudderMatcherPresent, bool dejudderEngagedOrAcquiring, bool pairsExpected, bool lowLatency,
    int queueAheadCapacity, bool originalPathway,
    VpSkeleton::Admission::LatencyMode mode = VpSkeleton::Admission::LatencyMode::Standard)
{
    (void)pairsExpected;
    return MatcherRunsForSlot(dejudderMatcherPresent, dejudderEngagedOrAcquiring, lowLatency, queueAheadCapacity, originalPathway, mode);
}

// CFA-3B (#1131 #1): the matcher holds one live output set; running the post-present ahead slot
// while more draws of the current source frame remain clobbers (A, B) for Stage B refreshes 2..K
// and queued cadence repeats (and source-warp mode reads the live field directly).
inline bool LiveOutputsSafeForAheadSlot(
    bool warpRendered,
    bool vpTimelineActive,
    size_t vpPlannedDrawIndex,
    size_t vpPlannedPhaseCount,
    bool repeatNextQueued)
{
    if (!warpRendered || repeatNextQueued)
        return false;
    if (vpTimelineActive && (vpPlannedPhaseCount == 0 || vpPlannedDrawIndex < vpPlannedPhaseCount))
        return false;
    return true;
}

// What the status and the tests read (unsigned long long, as every counter of the engine).
struct P3AheadTally {
    unsigned long long slotMade = 0;          // pairs the slot estimated (one matcher call each)
    unsigned long long renderMade = 0;        // render-time estimates the slot did not cover (the visible fallback)
    unsigned long long sourceNotServed = 0;   // slot runs that found a pair's P13 planes Unavailable (the render then estimates)
};

// The ILaneAheadEngine of the vector engine. Facts and the frame key are set by the engine once per frame (render thread).
class VectorEngineLaneAhead : public ILaneAheadEngine {
public:
    void SetFacts(const Input& facts, uint64_t sourceFrame)
    {
        m_facts = facts;
        m_frame = sourceFrame;
    }
    void SetPairSource(PairFn pair) { m_pair = std::move(pair); }
    void SetEstimate(EstimateFn estimate) { m_estimate = std::move(estimate); }
    bool EstimateBound() const { return static_cast<bool>(m_estimate); }

    Input Facts() const override { return m_facts; }
    bool PairFrom(uint64_t from, EntryKey* out) const override { return m_pair && out != nullptr && m_pair(from, out); }
    double Estimate(const EntryKey& pair, int slot, const VpSkeleton::AcquireResult& fromPlanes, const VpSkeleton::AcquireResult& toPlanes) override
    {
        if (!m_estimate) return -1.0;
        const double ms = m_estimate(pair, slot, fromPlanes, toPlanes);
        if (ms >= 0.0) {
            m_made[m_next % kMade] = pair;
            ++m_next;
        }
        return ms;
    }
    uint64_t SourceFrame() const override { return m_frame; }

    // True when the slot made (from, to): an entry of the ring that the slot did not make is the render-side ahead path's, left to it.
    bool MadeHere(uint64_t from, uint64_t to) const
    {
        for (const EntryKey& k : m_made)
            if (k.from == from && k.to == to) return true;
        return false;
    }
    // Epoch-checked match against a held ring EntryKey (prevents cross-epoch collision on sequence reuse).
    bool MadeHere(const EntryKey& key) const
    {
        if (!key.Valid()) return false;
        for (const EntryKey& k : m_made)
            if (k == key) return true;
        return false;
    }
    void ClearMade()
    {
        for (EntryKey& k : m_made) k = EntryKey();
        m_next = 0;
    }

private:
    static constexpr unsigned kMade = 8;   // the ring holds at most kAheadCeiling pairs; 8 covers every pair that can still be held
    Input m_facts;
    uint64_t m_frame = 0;
    PairFn m_pair;
    EstimateFn m_estimate;
    EntryKey m_made[kMade];
    unsigned m_next = 0;
};

// The per-engine state of the slot job (VectorEngine owns one, made on first use).
struct LaneAheadState {
    AheadRing ownRing;                  // the engine's ring when the host binds none (tests)
    AheadRing* ring = &ownRing;         // production: the renderer's Dejudder::AheadSchedule ring
    VectorEngineLaneAhead engine;
    std::unique_ptr<LaneAheadSpareWork> work;
    VpSkeleton::Jobs::JobRegistry jobs;
    VpSkeleton::SpareHost* registeredOn = nullptr;
    bool registered = false;
    // Test seam (BindLaneAheadForTesting): stands in for SpareOf(host), the memo Acquire and the product graph.
    bool testBound = false;
    VpSkeleton::SpareHost* testSpare = nullptr;
    AcquireFn testAcquire;
    std::string key = "auto";           // motion_estimate_ahead_spare as the host last noted it
    bool raiseHeld = false;             // the analysis-lane raise (reason "P3 ahead") is declared
    const void* raiseHost = nullptr;
    uint64_t raiseErasures = 0;
    std::string lastRefusal;            // why the last registration was refused (shown on the status line)
    unsigned long long privateHeldBack = 0;   // private ahead attempts skipped while the slot owned the pairs
    P3AheadTally carried;               // the counters of adapters replaced by a graph rebuild
};

}   // namespace LaneAhead
}   // namespace VpMotion
