// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/Indicator.h>
#include <VP-V/core/ResyncCause.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

// resync_event = on (R3 / L1 / R4a): the central Indicator DRIVES the resets of the parts listed
// below. Each part is a READER: it declares which Indicator counters it reads and its policy per
// counter (design 25 v2, table A5), and keeps no epoch of its own.
//
// Two reader forms:
// - Render-thread readers are registered with the Indicator. The render loop seals each dequeued
//   frame and observes it (SealAndObserve); the Indicator tells every reader which of its counters
//   changed for that frame, and the reader's pending mask collects them. The part takes its mask
//   (Take) at its own call site, so every action happens where the part already runs, on the frame
//   that carries the change, before that frame is rendered.
// - Readers that run before the seal (the pulldown detector on the capture thread) keep a Cursor:
//   the stamp of the last frame they applied, compared with the stamp of the frame they use.
//
// Pair validity (the sigma-delta carry) compares StampOf(from) and StampOf(to) directly.
//
// Pure C++14. Render-thread only, except Cursor (one owner thread) and the static
// helpers (any thread: StampOf is a lock-free seqlock read).
namespace VpResync {

enum class Reader : uint8_t {
    RenderAhead,     // output.presentation: the render-ahead gate, its schedule and the de-judder phase
    Timeline,        // the VP interpolation timeline (one picture per refresh)
    SigmaDelta,      // the sigma-delta's next-frame vectors carried from A's field into B
    SceneDetector,   // the renderer's scene detector (Bill's component; on = an either/or option)
    SourceMonitor,   // the source-resolution monitor's evidence and worker jobs
    LedDrive,        // Dynamic Drive: look-ahead, gain, CNTR, frame-period smoothing
    Libplacebo,      // libplacebo's frame-mix cache and detected peak (L1, VP pathway only)
    RebaseDecision,  // the re-base decision product P0 (per-axis fade state)
    Count
};

using VpIndicator::Bit;
using VpIndicator::CounterMask;
using VpIndicator::Policy;

struct ReaderSpec {
    const char* name;
    CounterMask reads;
    std::array<Policy, VpIndicator::kCounterCount> policies;
};

// The policy table (design 25 v2, A5). Policies are declarative: they name what the part does on
// each counter; the part's call site implements it.
const ReaderSpec& SpecOf(Reader r);

class Drive {
public:
    static constexpr size_t kReaders = static_cast<size_t>(Reader::Count);

    // Render thread: the frame is about to be rendered. Registers the readers on a new Indicator
    // (a new era: Configure built one), seals the frame and observes it. Returns the changed mask
    // (0 without an Indicator). The callbacks only collect pending masks.
    // Standalone path (today's renderer). With a FrameSeal use RegisterOn + OnObserved instead: the
    // FrameSeal owns the one seal per frame.
    CounterMask SealAndObserve(const std::shared_ptr<VpIndicator::Indicator>& indicator, uint64_t seq);

    // FrameSeal provider entry (render thread, before the Indicator's first Observe): registers the
    // readers on `indicator` and arms the entering-`on` latch. A no-op when already registered on it.
    // Readers that cannot be registered (the Indicator refused: already observed) keep id -1 and never
    // act; Indicator::RejectedReaders() counts them.
    void RegisterOn(const std::shared_ptr<VpIndicator::Indicator>& indicator);

    // FrameSeal subscriber entry (render thread): the frame `seq` was sealed and observed by the
    // FrameSeal (no second seal). Applies the entering-`on` latch exactly like SealAndObserve and
    // returns `changed`. Ignored (returns `changed`) when `indicator` is not the one registered.
    CounterMask OnObserved(const std::shared_ptr<VpIndicator::Indicator>& indicator, uint64_t seq, CounterMask changed);

    // Render thread: the counters this reader saw change since its last Take (then cleared).
    CounterMask Take(Reader r);

    // Without clearing (tests, status).
    CounterMask Peek(Reader r) const;

    // Render thread: resync_event left `on`. Pending masks are dropped; the registration is kept
    // (an Indicator accepts readers only before its first Observe, and the callbacks stay valid for
    // this Drive), so a return to `on` on the same Indicator observes from where it stopped (and latches: only the changes AT that frame act).
    void Detach();

    const std::shared_ptr<VpIndicator::Indicator>& Registered() const { return m_registered; }
    uint64_t LastSealed() const { return m_lastSealed; }
    int ReaderIndex(Reader r) const;

    // A generation key for parts that compare a generation number: the era and the `full` counter
    // of seq (any FULL, any era change gives a new key). Never 0.
    static uint64_t FullKey(const VpIndicator::Indicator& indicator, uint64_t seq);

    // True when the frames a and b carry the same masked counters (same era, neither ancient).
    static bool PairValid(const VpIndicator::Indicator& indicator, uint64_t a, uint64_t b, CounterMask mask);

    // A reader that runs before the seal (one owner thread): the counters that changed between the
    // stamp it applied last and the stamp of seq. The first call, a new era or an ancient seq report
    // every counter.
    class Cursor {
    public:
        CounterMask Advance(const VpIndicator::Indicator& indicator, uint64_t seq);
        void Reset() { m_have = false; }
        bool Has() const { return m_have; }

    private:
        VpIndicator::Stamp m_stamp;
        bool m_have = false;
    };

private:
    void ApplyLatch(const VpIndicator::Indicator& indicator, uint64_t seq);

    std::shared_ptr<VpIndicator::Indicator> m_registered;
    std::array<CounterMask, kReaders> m_pending{};
    std::array<int, kReaders> m_ids{};
    uint64_t m_lastSealed = 0;
    bool m_latch = true;
    uint64_t m_latchBaseline = 0;
};

} // namespace VpResync
