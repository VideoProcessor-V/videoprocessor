// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "ResyncCause.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// The central Indicator: a small ring of "something changed from frame N on" events, plus a
// derived per-sequence Stamp (a vector of change counters). Frames and copies store NO stamp;
// StampOf(seq) is the only source, so a late event (a slip found after enqueue) re-stamps every
// queued frame at or after its fromSeq, including copies, without touching any frame.
//
// Pure C++14, deterministic. Writers (Advance, Seal, Observe bookkeeping) are
// serialised by one mutex that readers never take. StampOf and Snapshot are lock-free seqlock
// reads over relaxed std::atomic words (Boehm pattern), so there is no data race and no UB.
namespace VpIndicator {

enum Counter : uint8_t {
    kFull,
    kContinuity,
    kTiming,
    kRebaseH,
    kRebaseV,
    kGraph,
    kSettingsMotion,
    kSettingsRebase,
    kSettingsAnalysis,
    kSettingsOutput,
    kCounterCount
};

using CounterMask = uint32_t;

// 0 for an out-of-range counter (no undefined shift).
constexpr CounterMask Bit(Counter c)
{
    return static_cast<unsigned>(c) < static_cast<unsigned>(kCounterCount)
               ? (CounterMask(1u) << static_cast<unsigned>(c))
               : CounterMask(0);
}

constexpr CounterMask kAllCounters = (CounterMask(1u) << static_cast<unsigned>(kCounterCount)) - 1u;

// Implication: an event on kFull also moves continuity, rebaseH and rebaseV. Nothing else implies
// anything; kTiming never moves continuity.
constexpr CounterMask MovedBy(Counter c)
{
    return c == kFull ? (Bit(kFull) | Bit(kContinuity) | Bit(kRebaseH) | Bit(kRebaseV)) : Bit(c);
}

struct Stamp {
    uint32_t era = 0;
    bool ancient = false;
    std::array<uint32_t, kCounterCount> v{};
};

// True when both stamps are from the same Indicator era, neither is ancient, and every masked
// counter is equal.
bool SameFor(const Stamp& a, const Stamp& b, CounterMask m);

// The counters that differ; all bits when the eras differ or either stamp is ancient.
CounterMask Changed(const Stamp& a, const Stamp& b);

struct Event {
    uint64_t serial = 0;
    uint32_t era = 0;
    uint64_t fromSeq = 0;
    Counter counter = kFull;
    VpResync::Cause cause = VpResync::Cause::None;
    uint8_t detail = 0;
    uint32_t gapFrames = 0;
    uint64_t actedReaders = 0;   // bit i = reader i was called for a change this event contributed to
};

enum class Policy : uint8_t { Ignore, Reset, Hold, Absorb, Relatch, Crossfade };

// Process-wide era source; never 0.
uint32_t NextEra();

class Indicator {
public:
    static constexpr size_t kMinCapacity = 64;       // Ctrl+Alt+D shows the last 64
    static constexpr size_t kMaxEventsPerFrame = 4;  // content + overflow successor + timing + one render-thread writer
    static constexpr size_t kMaxReaders = 64;

    struct Change {
        uint64_t seq;
        CounterMask changed;
        CounterMask relevant;   // changed & the reader's mask
        const std::array<Policy, kCounterCount>* policies;
    };

    static size_t NextPow2(size_t n);

    // framesInFlight = queue capacity + look-ahead walk + history + render-ahead depth + lane lead
    // + 1. The graph supplies it from S0 on; R1 passes the queue's hard capacity + motion
    // look-ahead + render-ahead max.
    static size_t RequiredCapacity(size_t framesInFlight, size_t maxEventsPerFrame = kMaxEventsPerFrame);

    Indicator(uint32_t era, size_t capacity);

    Indicator(const Indicator&) = delete;
    Indicator& operator=(const Indicator&) = delete;

    uint32_t Era() const { return era_; }
    size_t Capacity() const { return capacity_; }
    uint64_t AncientBelow() const { return ancientBelow_.load(std::memory_order_relaxed); }
    uint32_t Total(Counter c) const { return total_[size_t(c)].load(std::memory_order_relaxed); }
    uint32_t OutOfOrderObserves() const { return outOfOrder_.load(std::memory_order_relaxed); }
    uint32_t RejectedReaders() const { return rejectedReaders_.load(std::memory_order_relaxed); }
    int ReaderCount() const { return readerCount_.load(std::memory_order_acquire); }
    // Events folded out of the ring that still applied to unsealed frames (ring undersized).
    uint32_t PrematureFolds() const { return prematureFolds_.load(std::memory_order_relaxed); }
    // Observe(seq) calls for a seq that is not sealed yet (ignored).
    uint32_t UnsealedObserves() const { return unsealedObserves_.load(std::memory_order_relaxed); }
    // Advance calls with an out-of-range counter (ignored).
    uint32_t RejectedAdvances() const { return rejectedAdvances_.load(std::memory_order_relaxed); }
    // Advance calls whose fromSeq was raised above the last sealed frame.
    uint32_t ClampedAdvances() const { return clampedAdvances_.load(std::memory_order_relaxed); }

    // Last sealed sequence (0 when nothing is sealed yet; see HasSealed).
    uint64_t LastSealed() const
    {
        const uint64_t n = sealedNext_.load(std::memory_order_acquire);
        return n == 0 ? 0 : n - 1;
    }
    bool HasSealed() const { return sealedNext_.load(std::memory_order_acquire) != 0; }

    // Any thread. Returns the effective fromSeq (clamped above the last sealed frame), or 0 with
    // nothing written when the counter is out of range (counted in RejectedAdvances).
    uint64_t Advance(Counter counter, VpResync::Cause cause, uint64_t fromSeq,
                     uint32_t gapFrames = 0, uint8_t detail = 0);

    // Lock-free, any thread. Frames and copies store only their seq; this is the only stamp source.
    Stamp StampOf(uint64_t seq) const;

    // Render thread: the frame is sealed; later events can no longer reach it.
    // seq == UINT64_MAX is not a valid sequence (seq + 1 would wrap); it is ignored.
    Stamp Seal(uint64_t seq);

    // Era handover (Shadow::Configure, before the new Indicator is published). Atomic with respect to
    // every writer of THIS Indicator (one critical section on its writer mutex):
    //   1. every retained event whose fromSeq is above this era's last sealed frame (it still applies to
    //      queued, unsealed frames) is re-written into `next`, oldest first, with its counter, cause,
    //      detail and gap; events for sealed frames stay here (they can no longer reach a frame);
    //   2. `next` inherits this era's seal floor (LastSealed() + 1), so HasSealed / LastSealed agree;
    //   3. from then on every Advance on this Indicator (an enqueue thread or a settings writer still
    //      holding it) is forwarded to `next`, clamped above this era's seal.
    // Returns the number of events carried. A second handover, a null or self `next` does nothing (0).
    // Lock order is always older era -> newer era. Events already folded out of the ring before the
    // handover cannot be carried; they are counted in PrematureFolds() as before.
    size_t HandOverTo(const std::shared_ptr<Indicator>& next);

    // True once HandOverTo ran: this era is dead, its writers are forwarded.
    bool HandedOver() const { return hasSuccessor_.load(std::memory_order_acquire); }
    // Lock-free, any thread: the era this one handed over to (null when it has not).
    std::shared_ptr<Indicator> Successor() const;
    // The newest era reachable from `ind` through handovers (ind itself when it was never handed over).
    static std::shared_ptr<Indicator> Latest(std::shared_ptr<Indicator> ind);

    // The frame a reader registered on this Indicator latches against at its first observe: the last
    // frame sealed before the registration when the seal floor was inherited from a predecessor era
    // (HandOverTo), else 0 (= the frame before the observed one). Call at registration (before the
    // first Observe). With it, a carried event on a frame that was never sealed (dropped from the
    // queue) still differs from the baseline and acts, instead of being swallowed by the latch.
    uint64_t LatchBaseline() const { return HasSealed() ? LastSealed() : 0; }
    uint32_t CarriedEvents() const { return carriedEvents_.load(std::memory_order_relaxed); }
    uint32_t ForwardedAdvances() const { return forwardedAdvances_.load(std::memory_order_relaxed); }

    // Setup only (before the first Observe). Returns the reader index, or -1 beyond the limit
    // (counted in RejectedReaders).
    int Register(const char* name, CounterMask reads, const std::array<Policy, kCounterCount>& policies,
                 std::function<void(const Change&)> onChange);

    const char* ReaderName(int i) const;

    // Render thread: seal seq, then observe it.
    CounterMask SealAndObserve(uint64_t seq);

    // Render thread, at the seal of seq. Returns the changed mask (0 when out of order, or when
    // seq is not sealed yet: counted in UnsealedObserves, no callbacks).
    // A reader callback may call Advance (it is clamped above the seal) but must NOT call Observe
    // or SealAndObserve: re-entrant Observe is not guarded.
    // Note: PrematureFolds also counts folds made before the first Seal (nothing sealed yet means
    // every folded event still applies to unsealed frames).
    CounterMask Observe(uint64_t seq);

    // Retained events, oldest first, newest last (the newest `max` when more are retained).
    // Seqlock-consistent. Returns the number written.
    size_t Snapshot(Event* out, size_t max) const;

    // Lock-free, any thread (seqlock read like Snapshot). Among retained events whose counter is
    // exactly `counter` (a kFull event is NOT returned for kContinuity) and whose fromSeq lies in
    // (fromSeqExclusive, toSeqInclusive], returns the cause (and detail, when non-null) of the one
    // with the highest serial. False when none is retained. Also false when the interval is older
    // than the ring (AncientBelow() > fromSeqExclusive: events there may have been folded away, so
    // "none" would be unreliable); callers can compare AncientBelow() to tell the two apart.
    bool LastCauseIn(Counter counter, uint64_t fromSeqExclusive, uint64_t toSeqInclusive,
                     VpResync::Cause& cause, uint8_t* detail = nullptr) const;

    // Lock-free, any thread. True when ANY retained event of exactly `counter` with fromSeq in
    // (fromSeqExclusive, toSeqInclusive] has a cause other than `except`, or when the interval is
    // older than the ring (AncientBelow() > fromSeqExclusive: an event there may have been folded
    // away, so "only `except`" cannot be proven; the conservative answer). False for an empty
    // interval, an out-of-range counter, or when every event in the interval has cause `except`
    // (or there are none and the interval is within the ring). Used by the pulldown reader: absorb
    // only when EVERY FULL between two stamps was a LiveQueueReset.
    bool AnyCauseOtherThanIn(Counter counter, VpResync::Cause except, uint64_t fromSeqExclusive,
                             uint64_t toSeqInclusive) const;

private:
    struct Entry {
        std::atomic<uint64_t> serial;
        std::atomic<uint64_t> fromSeq;
        std::atomic<uint64_t> meta;    // counter | cause << 8 | detail << 24 | gapFrames << 32
        std::atomic<uint64_t> acted;
    };

    struct Reader {
        const char* name = "";
        CounterMask reads = 0;
        std::array<Policy, kCounterCount> policies{};
        std::function<void(const Change&)> onChange;
    };

    static uint64_t PackMeta(Counter c, VpResync::Cause cause, uint8_t detail, uint32_t gap)
    {
        return uint64_t(c) | (uint64_t(static_cast<uint16_t>(cause)) << 8) | (uint64_t(detail) << 24)
               | (uint64_t(gap) << 32);
    }
    static Counter CounterOf(uint64_t meta) { return static_cast<Counter>(meta & 0xFFu); }

    static void Backoff(unsigned attempt);

    const uint32_t era_;
    const size_t capacity_;
    const size_t mask_;
    std::vector<Entry> ring_;

    mutable std::mutex writeMutex_;
    std::atomic<uint64_t> version_;
    std::atomic<uint64_t> written_;
    std::atomic<uint64_t> ancientBelow_;
    std::array<std::atomic<uint32_t>, kCounterCount> base_;
    std::array<std::atomic<uint32_t>, kCounterCount> total_;
    std::atomic<uint64_t> sealedNext_;   // LastSealed() + 1; 0 = nothing sealed
    std::atomic<uint32_t> outOfOrder_;
    std::atomic<uint32_t> rejectedReaders_;
    std::atomic<uint32_t> prematureFolds_;
    std::atomic<uint32_t> unsealedObserves_;
    std::atomic<uint32_t> rejectedAdvances_;
    std::atomic<uint32_t> clampedAdvances_;
    std::atomic<uint32_t> carriedEvents_{0};
    std::atomic<uint32_t> forwardedAdvances_{0};
    std::shared_ptr<Indicator> successor_;       // writeMutex_
    std::shared_ptr<Indicator> successorRead_;   // atomic_load / atomic_store only (lock-free readers)
    std::atomic<bool> hasSuccessor_{false};

    // Readers: registered at setup, called from the render thread only.
    std::array<Reader, kMaxReaders> readers_;
    std::atomic<int> readerCount_{0};   // written by Register (setup), read by status threads
    bool observed_ = false;
    uint64_t lastObservedSeq_ = 0;
    Stamp lastObservedStamp_;
};

// The counters a latching reader acts on at its first observe of `seq`: the stamp of seq against the
// stamp of `baseline` (Indicator::LatchBaseline at registration) when it is an earlier frame, else
// against seq - 1 (every counter for seq 0).
CounterMask ChangedSinceLatch(const Indicator& ind, uint64_t baseline, uint64_t seq);

// Ancient seqs are valid for single-frame use only: never temporal.
bool TemporalValid(const Indicator& ind, uint64_t seqA, uint64_t seqB, CounterMask m);

// Same as SameFor(honoured, cur, reads), except also accepts the sole start-of-stream
// Cause::Start kFull (0 -> 1) transition on the same era (which implies kContinuity/kRebaseH/kRebaseV
// also moving 0 -> 1 via MovedBy(kFull)). Proved lock-free via Indicator::AnyCauseOtherThanIn.
// Any non-Start kFull (LiveQueueReset, SourceFormatChanged, StartAfterSourceChange, etc.), any
// subsequent kFull (1 -> 2), any additional counter event, or any ring wrap (where
// AnyCauseOtherThanIn conservatively returns true) still returns false and forces recomputation.
inline bool SameOrStartupFullOnly(const Indicator* indicator, uint64_t seq,
                                  const Stamp& honoured, const Stamp& cur, CounterMask reads)
{
    if (SameFor(honoured, cur, reads))
        return true;
    const CounterMask fullMoved = MovedBy(kFull);
    if (indicator == nullptr || (reads & fullMoved) == 0u)
        return false;
    if (honoured.ancient || cur.ancient || honoured.era != cur.era)
        return false;
    if (honoured.v[kFull] != 0u || cur.v[kFull] != 1u)
        return false;
    for (Counter c : { kFull, kContinuity, kRebaseH, kRebaseV }) {
        if ((reads & Bit(c)) != 0u && (honoured.v[c] != 0u || cur.v[c] != 1u))
            return false;
    }
    const CounterMask otherMask = reads & ~fullMoved;
    if (otherMask != 0u && !SameFor(honoured, cur, otherMask))
        return false;
    return !indicator->AnyCauseOtherThanIn(kFull, VpResync::Cause::Start, 0u, seq);
}

} // namespace VpIndicator
