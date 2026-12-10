// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "Indicator.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace VpIndicator {

constexpr size_t Indicator::kMinCapacity;
constexpr size_t Indicator::kMaxEventsPerFrame;
constexpr size_t Indicator::kMaxReaders;

bool SameFor(const Stamp& a, const Stamp& b, CounterMask m)
{
    if (a.era != b.era || a.ancient || b.ancient)
        return false;
    for (size_t i = 0; i < size_t(kCounterCount); ++i)
        if ((m & (CounterMask(1u) << i)) != 0 && a.v[i] != b.v[i])
            return false;
    return true;
}

CounterMask Changed(const Stamp& a, const Stamp& b)
{
    if (a.era != b.era || a.ancient || b.ancient)
        return kAllCounters;
    CounterMask out = 0;
    for (size_t i = 0; i < size_t(kCounterCount); ++i)
        if (a.v[i] != b.v[i])
            out |= CounterMask(1u) << i;
    return out;
}

uint32_t NextEra()
{
    static std::atomic<uint32_t> counter(0);
    uint32_t e = counter.fetch_add(1, std::memory_order_relaxed) + 1u;
    while (e == 0)
        e = counter.fetch_add(1, std::memory_order_relaxed) + 1u;
    return e;
}

size_t Indicator::NextPow2(size_t n)
{
    size_t p = 1;
    while (p < n)
        p <<= 1;
    return p;
}

size_t Indicator::RequiredCapacity(size_t framesInFlight, size_t maxEventsPerFrame)
{
    const size_t want = NextPow2(framesInFlight * maxEventsPerFrame);
    return want < kMinCapacity ? kMinCapacity : want;
}

Indicator::Indicator(uint32_t era, size_t capacity)
    : era_(era)
    , capacity_(NextPow2(capacity < kMinCapacity ? kMinCapacity : capacity))
    , mask_(capacity_ - 1)
    , ring_(capacity_)
{
    for (Entry& e : ring_) {
        e.serial.store(0, std::memory_order_relaxed);
        e.fromSeq.store(0, std::memory_order_relaxed);
        e.meta.store(0, std::memory_order_relaxed);
        e.acted.store(0, std::memory_order_relaxed);
    }
    for (size_t i = 0; i < size_t(kCounterCount); ++i) {
        base_[i].store(0, std::memory_order_relaxed);
        total_[i].store(0, std::memory_order_relaxed);
    }
    version_.store(0, std::memory_order_relaxed);
    written_.store(0, std::memory_order_relaxed);
    ancientBelow_.store(0, std::memory_order_relaxed);
    sealedNext_.store(0, std::memory_order_relaxed);
    outOfOrder_.store(0, std::memory_order_relaxed);
    rejectedReaders_.store(0, std::memory_order_relaxed);
    prematureFolds_.store(0, std::memory_order_relaxed);
    unsealedObserves_.store(0, std::memory_order_relaxed);
    rejectedAdvances_.store(0, std::memory_order_relaxed);
    clampedAdvances_.store(0, std::memory_order_relaxed);
}

uint64_t Indicator::Advance(Counter counter, VpResync::Cause cause, uint64_t fromSeq,
                            uint32_t gapFrames, uint8_t detail)
{
    if (static_cast<unsigned>(counter) >= static_cast<unsigned>(kCounterCount)) {
        rejectedAdvances_.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    std::unique_lock<std::mutex> lock(writeMutex_);
    const uint64_t floorSeq = sealedNext_.load(std::memory_order_relaxed);   // LastSealed() + 1, or 0
    if (successor_) {
        // Handed over (HandOverTo): the event belongs to the successor era. Clamped above THIS era's
        // seal (those frames were sealed here), then written there; never lost in a dead era.
        const std::shared_ptr<Indicator> next = successor_;
        lock.unlock();
        forwardedAdvances_.fetch_add(1, std::memory_order_relaxed);
        if (fromSeq < floorSeq)
            clampedAdvances_.fetch_add(1, std::memory_order_relaxed);
        return next->Advance(counter, cause, fromSeq < floorSeq ? floorSeq : fromSeq, gapFrames, detail);
    }
    const uint64_t effective = fromSeq < floorSeq ? floorSeq : fromSeq;
    if (effective != fromSeq)
        clampedAdvances_.fetch_add(1, std::memory_order_relaxed);

    const uint64_t v = version_.load(std::memory_order_relaxed);
    version_.store(v + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);

    const uint64_t written = written_.load(std::memory_order_relaxed);
    Entry& slot = ring_[size_t(written) & mask_];
    if (written >= capacity_) {
        // Fold the oldest entry (by write order) into the base counters.
        const uint64_t oldFrom = slot.fromSeq.load(std::memory_order_relaxed);
        if (oldFrom >= floorSeq)
            prematureFolds_.fetch_add(1, std::memory_order_relaxed);   // still applies to unsealed frames
        const Counter oldCounter = CounterOf(slot.meta.load(std::memory_order_relaxed));
        const CounterMask moved = MovedBy(oldCounter);
        for (size_t i = 0; i < size_t(kCounterCount); ++i)
            if ((moved & (CounterMask(1u) << i)) != 0)
                base_[i].store(base_[i].load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
        if (oldFrom > ancientBelow_.load(std::memory_order_relaxed))
            ancientBelow_.store(oldFrom, std::memory_order_relaxed);
    }
    slot.serial.store(written + 1, std::memory_order_relaxed);
    slot.fromSeq.store(effective, std::memory_order_relaxed);
    slot.meta.store(PackMeta(counter, cause, detail, gapFrames), std::memory_order_relaxed);
    slot.acted.store(0, std::memory_order_relaxed);
    written_.store(written + 1, std::memory_order_relaxed);
    total_[size_t(counter)].store(total_[size_t(counter)].load(std::memory_order_relaxed) + 1u,
                                  std::memory_order_relaxed);

    version_.store(v + 2, std::memory_order_release);
    return effective;
}

Stamp Indicator::StampOf(uint64_t seq) const
{
    for (unsigned attempt = 0;; ++attempt) {
        const uint64_t v1 = version_.load(std::memory_order_acquire);
        if ((v1 & 1u) != 0) {
            Backoff(attempt);
            continue;
        }
        Stamp s;
        s.era = era_;
        for (size_t i = 0; i < size_t(kCounterCount); ++i)
            s.v[i] = base_[i].load(std::memory_order_relaxed);
        const uint64_t ancientBelow = ancientBelow_.load(std::memory_order_relaxed);
        const uint64_t written = written_.load(std::memory_order_relaxed);
        const size_t n = written < capacity_ ? size_t(written) : capacity_;
        for (size_t k = 0; k < n; ++k) {
            const Entry& e = ring_[k];   // order-independent sum: slot order is irrelevant
            const uint64_t from = e.fromSeq.load(std::memory_order_relaxed);
            if (from > seq)
                continue;
            const CounterMask moved = MovedBy(CounterOf(e.meta.load(std::memory_order_relaxed)));
            for (size_t i = 0; i < size_t(kCounterCount); ++i)
                if ((moved & (CounterMask(1u) << i)) != 0)
                    ++s.v[i];
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (version_.load(std::memory_order_relaxed) != v1) {
            Backoff(attempt);
            continue;
        }
        s.ancient = seq < ancientBelow;
        return s;
    }
}

Stamp Indicator::Seal(uint64_t seq)
{
    {
        std::lock_guard<std::mutex> lock(writeMutex_);
        if (seq != ~uint64_t(0) && sealedNext_.load(std::memory_order_relaxed) < seq + 1)
            sealedNext_.store(seq + 1, std::memory_order_release);
    }
    return StampOf(seq);
}

size_t Indicator::HandOverTo(const std::shared_ptr<Indicator>& next)
{
    // `next` must be a fresh era (never handed over itself): a handover cycle would make Latest and
    // the forwarded Advance loop forever.
    if (!next || next.get() == this || next->HandedOver())
        return 0;
    std::lock_guard<std::mutex> lock(writeMutex_);
    if (successor_)
        return 0;
    const uint64_t floorSeq = sealedNext_.load(std::memory_order_relaxed);
    {
        // The new era inherits the seal floor: frames sealed here stay sealed (a writer that asks
        // for "the first unsealed frame", LastSealed() + 1, gets the same answer in both eras, and
        // an advance can never land on - or uniformly below - a frame already rendered).
        // Frames before the last sealed one are ANCIENT in the new era (single-frame use only): the
        // new era's stamps no longer carry the events between them, so a pair reaching back across
        // the swap is refused instead of read as valid. The last sealed frame itself stays a normal
        // stamp: it is the baseline the readers latch from (LatchBaseline).
        std::lock_guard<std::mutex> nextLock(next->writeMutex_);
        if (next->sealedNext_.load(std::memory_order_relaxed) < floorSeq)
            next->sealedNext_.store(floorSeq, std::memory_order_release);
        const uint64_t ancient = floorSeq > 0 ? floorSeq - 1 : 0;
        if (next->ancientBelow_.load(std::memory_order_relaxed) < ancient) {
            const uint64_t v = next->version_.load(std::memory_order_relaxed);
            next->version_.store(v + 1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            next->ancientBelow_.store(ancient, std::memory_order_relaxed);
            next->version_.store(v + 2, std::memory_order_release);
        }
    }
    const uint64_t written = written_.load(std::memory_order_relaxed);
    const uint64_t retained = written < capacity_ ? written : uint64_t(capacity_);
    size_t carried = 0;
    for (uint64_t w = written - retained; w < written; ++w) {   // write order: oldest first
        const Entry& e = ring_[size_t(w) & mask_];
        const uint64_t from = e.fromSeq.load(std::memory_order_relaxed);
        if (from < floorSeq)
            continue;
        const uint64_t meta = e.meta.load(std::memory_order_relaxed);
        next->Advance(CounterOf(meta), static_cast<VpResync::Cause>((meta >> 8) & 0xFFFFu), from,
                      uint32_t(meta >> 32), uint8_t((meta >> 24) & 0xFFu));
        ++carried;
    }
    successor_ = next;
    std::atomic_store(&successorRead_, next);
    hasSuccessor_.store(true, std::memory_order_release);
    carriedEvents_.store(uint32_t(carried), std::memory_order_relaxed);
    return carried;
}

std::shared_ptr<Indicator> Indicator::Successor() const
{
    return hasSuccessor_.load(std::memory_order_acquire) ? std::atomic_load(&successorRead_)
                                                         : std::shared_ptr<Indicator>();
}

std::shared_ptr<Indicator> Indicator::Latest(std::shared_ptr<Indicator> ind)
{
    while (ind) {
        std::shared_ptr<Indicator> next = ind->Successor();
        if (!next)
            break;
        ind = std::move(next);
    }
    return ind;
}

int Indicator::Register(const char* name, CounterMask reads, const std::array<Policy, kCounterCount>& policies,
                        std::function<void(const Change&)> onChange)
{
    std::lock_guard<std::mutex> lock(writeMutex_);
    const int n = readerCount_.load(std::memory_order_relaxed);
    if (n >= int(kMaxReaders) || observed_) {
        rejectedReaders_.fetch_add(1, std::memory_order_relaxed);
        return -1;
    }
    Reader& r = readers_[size_t(n)];
    r.name = name;
    r.reads = reads;
    r.policies = policies;
    r.onChange = std::move(onChange);
    readerCount_.store(n + 1, std::memory_order_release);   // the reader is complete before it is counted
    return n;
}

const char* Indicator::ReaderName(int i) const
{
    return (i >= 0 && i < readerCount_.load(std::memory_order_acquire)) ? readers_[size_t(i)].name : "";
}

CounterMask Indicator::SealAndObserve(uint64_t seq)
{
    Seal(seq);
    return Observe(seq);
}

CounterMask Indicator::Observe(uint64_t seq)
{
    if (!HasSealed() || seq > LastSealed()) {
        unsealedObserves_.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    if (observed_ && seq < lastObservedSeq_) {
        outOfOrder_.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const Stamp stamp = StampOf(seq);
    const CounterMask changed = observed_ ? Changed(lastObservedStamp_, stamp) : kAllCounters;
    const int readerCount = readerCount_.load(std::memory_order_acquire);

    uint64_t acting = 0;
    for (int i = 0; i < readerCount; ++i)
        if ((readers_[size_t(i)].reads & changed) != 0)
            acting |= uint64_t(1) << unsigned(i);

    if (acting != 0) {
        std::lock_guard<std::mutex> lock(writeMutex_);
        const uint64_t written = written_.load(std::memory_order_relaxed);
        const size_t n = written < capacity_ ? size_t(written) : capacity_;
        for (size_t k = 0; k < n; ++k) {
            Entry& e = ring_[k];
            const uint64_t from = e.fromSeq.load(std::memory_order_relaxed);
            if (from > seq || (observed_ && from <= lastObservedSeq_))
                continue;
            const CounterMask moved = MovedBy(CounterOf(e.meta.load(std::memory_order_relaxed)));
            uint64_t bits = 0;
            for (int i = 0; i < readerCount; ++i)
                if (((acting >> unsigned(i)) & 1u) != 0 && (readers_[size_t(i)].reads & moved) != 0)
                    bits |= uint64_t(1) << unsigned(i);
            if (bits != 0)
                e.acted.fetch_or(bits, std::memory_order_relaxed);
        }
    }

    observed_ = true;
    lastObservedSeq_ = seq;
    lastObservedStamp_ = stamp;

    // Callbacks run outside the writer mutex so a reader may call Advance.
    for (int i = 0; i < readerCount; ++i) {
        Reader& r = readers_[size_t(i)];
        const CounterMask relevant = r.reads & changed;
        if (relevant == 0 || !r.onChange)
            continue;
        const Change c{ seq, changed, relevant, &r.policies };
        r.onChange(c);
    }
    return changed;
}

size_t Indicator::Snapshot(Event* out, size_t max) const
{
    if (out == nullptr || max == 0)
        return 0;
    for (unsigned attempt = 0;; ++attempt) {
        const uint64_t v1 = version_.load(std::memory_order_acquire);
        if ((v1 & 1u) != 0) {
            Backoff(attempt);
            continue;
        }
        const uint64_t written = written_.load(std::memory_order_relaxed);
        const size_t retained = written < capacity_ ? size_t(written) : capacity_;
        const size_t count = retained < max ? retained : max;
        const uint64_t first = written - count;   // write index of the first event returned
        for (size_t k = 0; k < count; ++k) {
            const Entry& e = ring_[size_t(first + k) & mask_];
            Event& ev = out[k];
            ev.serial = e.serial.load(std::memory_order_relaxed);
            ev.era = era_;
            ev.fromSeq = e.fromSeq.load(std::memory_order_relaxed);
            const uint64_t meta = e.meta.load(std::memory_order_relaxed);
            ev.counter = CounterOf(meta);
            ev.cause = static_cast<VpResync::Cause>((meta >> 8) & 0xFFFFu);
            ev.detail = uint8_t((meta >> 24) & 0xFFu);
            ev.gapFrames = uint32_t(meta >> 32);
            ev.actedReaders = e.acted.load(std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (version_.load(std::memory_order_relaxed) != v1) {
            Backoff(attempt);
            continue;
        }
        return count;
    }
}

bool Indicator::LastCauseIn(Counter counter, uint64_t fromSeqExclusive, uint64_t toSeqInclusive,
                            VpResync::Cause& cause, uint8_t* detail) const
{
    if (static_cast<unsigned>(counter) >= static_cast<unsigned>(kCounterCount)
        || toSeqInclusive <= fromSeqExclusive)
        return false;
    for (unsigned attempt = 0;; ++attempt) {
        const uint64_t v1 = version_.load(std::memory_order_acquire);
        if ((v1 & 1u) != 0) {
            Backoff(attempt);
            continue;
        }
        const uint64_t ancientBelow = ancientBelow_.load(std::memory_order_relaxed);
        const uint64_t written = written_.load(std::memory_order_relaxed);
        const size_t n = written < capacity_ ? size_t(written) : capacity_;
        bool found = false;
        uint64_t bestSerial = 0;
        VpResync::Cause bestCause = VpResync::Cause::None;
        uint8_t bestDetail = 0;
        for (size_t k = 0; k < n; ++k) {
            const Entry& e = ring_[k];
            const uint64_t from = e.fromSeq.load(std::memory_order_relaxed);
            if (from <= fromSeqExclusive || from > toSeqInclusive)
                continue;
            const uint64_t meta = e.meta.load(std::memory_order_relaxed);
            if (CounterOf(meta) != counter)
                continue;
            const uint64_t serial = e.serial.load(std::memory_order_relaxed);
            if (!found || serial > bestSerial) {
                found = true;
                bestSerial = serial;
                bestCause = static_cast<VpResync::Cause>((meta >> 8) & 0xFFFFu);
                bestDetail = uint8_t((meta >> 24) & 0xFFu);
            }
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (version_.load(std::memory_order_relaxed) != v1) {
            Backoff(attempt);
            continue;
        }
        if (ancientBelow > fromSeqExclusive)
            return false;
        if (!found)
            return false;
        cause = bestCause;
        if (detail != nullptr)
            *detail = bestDetail;
        return true;
    }
}

bool Indicator::AnyCauseOtherThanIn(Counter counter, VpResync::Cause except, uint64_t fromSeqExclusive,
                                    uint64_t toSeqInclusive) const
{
    if (static_cast<unsigned>(counter) >= static_cast<unsigned>(kCounterCount)
        || toSeqInclusive <= fromSeqExclusive)
        return false;
    for (unsigned attempt = 0;; ++attempt) {
        const uint64_t v1 = version_.load(std::memory_order_acquire);
        if ((v1 & 1u) != 0) {
            Backoff(attempt);
            continue;
        }
        const uint64_t ancientBelow = ancientBelow_.load(std::memory_order_relaxed);
        const uint64_t written = written_.load(std::memory_order_relaxed);
        const size_t n = written < capacity_ ? size_t(written) : capacity_;
        bool other = false;
        for (size_t k = 0; k < n && !other; ++k) {
            const Entry& e = ring_[k];
            const uint64_t from = e.fromSeq.load(std::memory_order_relaxed);
            if (from <= fromSeqExclusive || from > toSeqInclusive)
                continue;
            const uint64_t meta = e.meta.load(std::memory_order_relaxed);
            if (CounterOf(meta) != counter)
                continue;
            if (static_cast<VpResync::Cause>((meta >> 8) & 0xFFFFu) != except)
                other = true;
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (version_.load(std::memory_order_relaxed) != v1) {
            Backoff(attempt);
            continue;
        }
        return other || ancientBelow > fromSeqExclusive;
    }
}

void Indicator::Backoff(unsigned attempt)
{
    // Spin briefly, yield every 16th attempt, and past 1024 attempts yield on every spin.
    if (attempt >= 1024 || (attempt >= 16 && (attempt & 15u) == 0))
        std::this_thread::yield();
}

CounterMask ChangedSinceLatch(const Indicator& ind, uint64_t baseline, uint64_t seq)
{
    if (seq == 0)
        return kAllCounters;
    const uint64_t from = (baseline != 0 && baseline < seq) ? baseline : seq - 1;
    return Changed(ind.StampOf(from), ind.StampOf(seq));
}

bool TemporalValid(const Indicator& ind, uint64_t seqA, uint64_t seqB, CounterMask m)
{
    return SameFor(ind.StampOf(seqA), ind.StampOf(seqB), m);
}

} // namespace VpIndicator
