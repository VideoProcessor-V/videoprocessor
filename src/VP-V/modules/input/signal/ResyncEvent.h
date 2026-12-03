// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/ResyncCause.h>
#include <VP-V/modules/input/queue_timing/WindowedRate.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

// Resync detector (R0). Pure, deterministic, C++14. It classifies every enqueued frame
// into at most one content event (FULL or MINOR), an optional overflow-successor MINOR and an
// optional Timing event. Nothing here knows a rate, a resolution or a cadence: every threshold is
// derived from the facts (measured rate, last normal timestamp delta) or from DetectorSettings.
namespace VpResync {

struct EnqueueFacts {
    uint64_t sequence = 0;        // the frame's sourceSequence (>0, strictly increasing per renderer)
    uint64_t queueGeneration = 0; // enqueueGeneration
    uint64_t stateKey = 0;        // identity of the frame's VideoState object (pointer value)
    uint64_t formatKey = 0;       // AlphaSourceFormatKey(state) (raster/encoding/colour contract)
    uint64_t frameCounter = 0;    // the capture/file frame counter
    int64_t  timestampTicks = 0;  // frame timing timestamp; 0 = unknown
    int64_t  ticksPerSecond = 0;  // 0 = unknown (then no timestamp grading)
    bool     gapBefore = false;
    uint32_t gapFrames = 0;       // whole missed frames if known
    const char* gapCause = nullptr;
    bool     sourceDiscontinuity = false;  // VideoFrame::IsSourceDiscontinuity() or file discontinuity
    bool     fileFrame = false;
    double   measuredRateHz = 0.0;         // 0 = not measured (file frames pass 0)
    uint64_t overflowSuccessorSeq = 0;     // != 0: an already-queued frame got an overflow-drop gap
};

struct Event {
    Level level = Level::None;
    Cause cause = Cause::None;
    uint64_t fromSeq = 0;
    uint32_t gapFrames = 0;
    uint8_t detail = 0;   // RefusalReason for StartAfterSourceChange, else 0
};

// content (FULL or MINOR) + overflow successor MINOR + timing
struct Decision {
    uint8_t count = 0;
    Event events[3];
};

struct DetectorSettings {
    double breakFullSeconds = 2.0;
    double rateStepPpm = 500.0;
    // Bug hunt 35 #3 / audit 25a R5: the RateStep reference. With timestamps (capture frames), the
    // step is judged on a windowed least-squares rate over this many seconds (VpTiming::WindowedRate)
    // against the rate latched when the window last filled - never on the cumulative average, which
    // stops moving after minutes. Without timestamps the measured rate as before.
    double rateWindowSeconds = VpTiming::WindowedRate::kDefaultWindowSeconds;
};

// ---------------------------------------------------------------------------------------------
// ArmBox: lock-free, never blocks, never allocates. Two slots, each a seqlock built from atomic
// words (version odd while writing; the reader retries a bounded number of times and otherwise
// reports "nothing readable now", it never spins forever).
// Precondition: ONE writer at a time per slot (Queue-slot writers hold the renderer's
// m_queueMutex, State-slot writers hold m_stateMutex). The reader is the Detector.
// A new arm replaces a pending one in the same slot.
// ---------------------------------------------------------------------------------------------
class ArmBox {
public:
    enum Slot { Queue = 0, State = 1 };

    struct Snapshot {
        bool ok = false;          // consistent read obtained
        uint64_t version = 0;     // even; 0 = never armed
        uint64_t key = 0;
        Cause cause = Cause::None;
    };

    void ArmQueue(uint64_t generation, Cause cause) { Write(m_slots[Queue], generation, cause); }
    void ArmState(uint64_t stateKey, Cause cause) { Write(m_slots[State], stateKey, cause); }

    Snapshot Read(Slot slot) const;

private:
    struct Seq {
        std::atomic<uint64_t> version{0};
        std::atomic<uint64_t> key{0};
        std::atomic<uint32_t> cause{0};
    };

    static void Write(Seq& s, uint64_t key, Cause cause);

    Seq m_slots[2];
};

// ---------------------------------------------------------------------------------------------
// RefusalNote: process-global. A refused OnVideoState change is noted here so that the rebuilt
// renderer's first FULL (StartAfterSourceChange) can say why.
// ---------------------------------------------------------------------------------------------
class RefusalNote {
public:
    static void Set(RefusalReason r);
    static RefusalReason Take();

private:
    static std::atomic<uint8_t>& Cell();
};

// ---------------------------------------------------------------------------------------------
// Literal tables
// ---------------------------------------------------------------------------------------------
Cause CauseFromGapText(const char* text);
Cause CauseFromQueueReason(const char* reason);

// ---------------------------------------------------------------------------------------------
// Detector: state guarded by the caller's queue mutex; not thread-safe itself.
// ---------------------------------------------------------------------------------------------
class Detector {
public:
    void SetSettings(const DetectorSettings& s);

    // The next frame is a FULL Start.
    void Restart();

    // The windowed measured rate (bug hunt 35 #3): 0 until the window has filled since the last break.
    double WindowedRateHz() const { return m_window.Valid() ? m_window.RateHz() : 0.0; }

    Decision OnEnqueue(const EnqueueFacts& f, ArmBox& arms);

    // A late MINOR (drift drop / kept-run hole) at the slip point.
    Event Late(Cause cause, uint64_t slipSeq, uint32_t gapFrames) const;

private:
    static Event MakeFull(Cause c, uint64_t seq, uint8_t detail);
    static Event MakeMinor(Cause c, uint64_t seq, uint32_t frames);

    void RestartWindow();

    // True when the break is FULL: backwards beyond one period, or a jump beyond breakFullSeconds.
    bool GradeTimestampBreak(const EnqueueFacts& f) const;

    DetectorSettings m_settings;
    bool m_first = true;
    uint64_t m_lastGeneration = 0;
    uint64_t m_lastCounter = 0;
    uint64_t m_lastFormat = 0;
    bool m_haveLastTs = false;
    int64_t m_lastTs = 0;
    int64_t m_lastNormalDeltaTicks = 0;
    double m_prevRateHz = 0.0;
    VpTiming::WindowedRate m_window;
    double m_refRateHz = 0.0;
    uint64_t m_consumedQueue = 0;
    uint64_t m_consumedState = 0;
};

// ---------------------------------------------------------------------------------------------
// StormWindow: more than `threshold` FULL events within `windowSeconds`, calibration excluded.
// Fixed capacity (oldest overwritten); no growth.
// ---------------------------------------------------------------------------------------------
class StormWindow {
public:
    explicit StormWindow(int threshold = 3, double windowSeconds = 10.0)
        : m_threshold(threshold), m_window(windowSeconds) {}

    void Note(Cause cause, double seconds);

    int FullCount(double seconds) const;

    bool Engaged(double seconds) const { return FullCount(seconds) > m_threshold; }

private:
    static const int kCapacity = 64;
    int m_threshold;
    double m_window;
    double m_times[kCapacity] = {};
    int m_next = 0;
    int m_size = 0;
};

} // namespace VpResync
