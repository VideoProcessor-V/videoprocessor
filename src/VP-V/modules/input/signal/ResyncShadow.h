// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/Indicator.h>
#include <VP-V/core/ResyncCause.h>
#include <VP-V/modules/control/diagnostics/VpEventLine.h>
#include <VP-V/modules/input/signal/ResyncEvent.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Resync shadow mode (R1). The renderer's enqueue path feeds every frame's facts to the R0 detector;
// in Shadow mode the verdicts are written to the central Indicator and summarised as one status line
// and one event list. Nothing here changes the picture, the queue or any decision: the renderer
// never reads a verdict back. In Off mode OnEnqueue costs one relaxed atomic load.
//
// Threads: Configure runs on the render thread (settings apply). ArmQueueGeneration /
// ArmInPlaceSourceChange / NoteRefusal are called by the writers named in ResyncEvent.h. OnEnqueue
// runs under the renderer's queue mutex (the detector is only ever touched there). StatusLine and
// EventLines may run on any thread (GUI): they read atomics, a seqlock snapshot and one small mutex.
//
// Pure C++14, no Windows, no logging dependency: the caller supplies a log callback.
namespace VpResync {

class Shadow {
public:
    // On (R3 / L1 / R4a, expert until the R5 gate): Shadow, plus the render loop seals each frame and
    // the Indicator drives the readers' resets (ResyncDrive.h). Off and Shadow never change a decision.
    enum class Mode : uint8_t { Off, Shadow, On };

    Shadow();

    // Render thread. Turning Shadow on, or asking for more frames in flight than the current
    // Indicator holds, builds a fresh Indicator (new era) and restarts the detector (the next frame
    // is a FULL Start). The restart is consumed in OnEnqueue under the queue mutex.
    void Configure(Mode mode, size_t framesInFlight);

    // Bug hunt 35 #3 / 25a R5: the detector's windowed measured rate (capture frames with timestamps;
    // 0 until the window has filled since the last break, and in Off). Any thread. The interface for
    // the pulldown's signal rate in `on` (the renderer passes the cumulative rate today: listed).
    double WindowedRateHz() const { return IsShadow() ? m_windowedRateHz.load(std::memory_order_relaxed) : 0.0; }

    // Relaxed load: true in Shadow and On. The renderer gates its whole facts block on this.
    bool Active() const { return IsShadow(); }

    // Relaxed load: true in On only (the readers act).
    bool Driving() const { return m_mode.load(std::memory_order_relaxed) == static_cast<uint8_t>(Mode::On); }

    Mode GetMode() const { return static_cast<Mode>(m_mode.load(std::memory_order_relaxed)); }

    ArmBox& Arms() { return m_arms; }

    void ArmQueueGeneration(uint64_t generation, const char* reason);
    void ArmInPlaceSourceChange(uint64_t stateKey);
    void NoteRefusal(RefusalReason reason);

    // A late MINOR (a drift-correction drop, a kept-run hole from a backlog flush) found on the render
    // loop at slipSeq: every frame from slipSeq on gets the new continuity stamp (clamped above the
    // last sealed frame in On). Any thread; never throws.
    void OnLateSlip(Cause cause, uint64_t slipSeq, uint32_t gapFrames, double nowSeconds, double sourceSeconds = -1.0);

    // R4a (On only): the re-base decider changed the width (H) and/or height (V) factor or kernel.
    // Written for the first unsealed frame (the Indicator clamps fromSeq; never retroactive).
    void OnRebaseDecision(bool horizontal, bool vertical, uint64_t fromSeq);

    // The caller holds the queue mutex. nowSeconds is a steady clock used for display, the minor
    // window and the VPEV1 time stamp. The detector's verdicts depend only on the facts. The STORM
    // HOLD (a decision in `on`) runs on nowSeconds by default; in reproducible (frame-bound /
    // deterministic) runs call SetStormSourceTime(true) and pass `sourceSeconds` (the frame's source
    // time, never a constant): the storm window and release then use source time only. A negative
    // sourceSeconds in that mode is counted (StormClockMissing) and the last source time is kept.
    void OnEnqueue(const EnqueueFacts& facts, double nowSeconds, double sourceSeconds = -1.0);

    // Display text. False in Off (the line is unknown: no row anywhere).
    bool StatusLine(std::string& out, double nowSeconds) const;

    // The Indicator's last 64 events, one item each, joined with " | ". False in Off.
    bool EventLines(std::string& out) const;

    // ---- B2 cursor: the highest sequence enqueued so far (the pulldown reads it at the seal) -------
    // A compare-exchange loop: the value only ever grows until ResetCursor (restart / era change, the
    // render thread), and a NoteEnqueued racing a ResetCursor never writes back a value read before
    // the reset over it (it retries against the reset value).
    void NoteEnqueued(uint64_t seq);
    uint64_t PulldownCursorSeq() const { return m_cursorSeq.load(std::memory_order_acquire); }
    void ResetCursor() { m_cursorSeq.store(0, std::memory_order_release); }

    // ---- G8 / D4 storm hold ---------------------------------------------------------------------
    // Engages on more than StormWindow's threshold of FULL events (3) in 10 s (calibration / start
    // causes excluded, as StormWindow does) and stays held until 10 s pass with no FULL since the
    // last FULL. True ONLY in On: in Shadow nothing is held and the status text keeps "would hold".
    struct SafeSettings {
        bool laneT0 = false;
        bool nativeRebase = false;
        bool vectorsPaused = false;
    };
    void SetStormSourceTime(bool on) { m_stormSourceTime.store(on, std::memory_order_release); }
    bool StormSourceTime() const { return m_stormSourceTime.load(std::memory_order_acquire); }
    // Render thread, once per frame in source-time mode: lets the 10 s quiet release run without an
    // event (source seconds only move forward here).
    void AdvanceStormClock(double sourceSeconds);
    uint64_t StormClockMissing() const { return m_stormClockMissing.load(std::memory_order_relaxed); }

    // renderSeconds = the rendered (sealed) frame's time: its source seconds in source-time mode, the
    // steady clock otherwise. Deterministic in source-time mode: the result depends only on the FULL
    // events whose source time is <= renderSeconds, never on how far the enqueue thread has run ahead.
    bool StormHold(double renderSeconds) const;
    // All true iff StormHold, else all false.
    SafeSettings StormSafeSettings(double nowSeconds) const;
    // The visible notice for the "resync_storm" fallback entry; false unless held (On only).
    bool StormNotice(std::string& out, double nowSeconds) const;

    // ---- D: unthrottled VPEV1 resync lines ----------------------------------------------------------
    void SetEventSink(std::function<void(const std::string&)> sink);

    // Before frames flow (or from the render thread); safe against a concurrent OnEnqueue.
    void SetLogger(std::function<void(const std::string&)> logger);

    // The current Indicator (shadow only), for tests and later consumers.
    std::shared_ptr<VpIndicator::Indicator> GetIndicator() const { return std::atomic_load(&m_indicator); }

    // Exceptions swallowed so far (OnEnqueue, StatusLine, EventLines, logger).
    uint32_t Errors() const { return m_errors.load(std::memory_order_relaxed); }

private:
    bool BuildStatus(std::string& out, double nowSeconds) const;
    bool BuildEvents(std::string& out) const;

    static constexpr size_t kMinorRing = 256;
    static constexpr double kMinorWindowSeconds = 600.0;

    // Shadow or On: the detector runs and the Indicator is written.
    bool IsShadow() const { return m_mode.load(std::memory_order_relaxed) != static_cast<uint8_t>(Mode::Off); }

    static bool IsPowerOfTwo(uint32_t n) { return n != 0 && (n & (n - 1)) == 0; }

    static const char* CounterToken(VpIndicator::Counter c);
    static std::string DetailText(Cause cause, uint8_t detail);
    // "cause" or "cause; detail".
    static std::string Detail(Cause cause, uint8_t detail);

    void ResetSummary();
    uint32_t MinorInWindow(double nowSeconds) const;
    void Log(const std::string& text) const;
    void EmitEventLine(const Event& e, double nowSeconds);
    bool StormHeldAtLocked(double seconds) const;
    double StormNow(double nowSeconds) const;
    double StormTime(double nowSeconds, double sourceSeconds);
    void Record(VpIndicator::Indicator& indicator, const Event& e, double nowSeconds, double stormNow);

    std::atomic<uint8_t> m_mode{static_cast<uint8_t>(Mode::Off)};
    std::atomic<bool> m_restart{false};
    std::shared_ptr<VpIndicator::Indicator> m_indicator;                                 // atomic_load / atomic_store only
    std::shared_ptr<const std::function<void(const std::string&)>> m_logger;             // atomic_load / atomic_store only

    VpEvent::Limiter m_eventLimiter;
    ArmBox m_arms;
    Detector m_detector;   // queue mutex
    std::atomic<double> m_windowedRateHz{0.0};

    mutable std::mutex m_stormMutex;
    StormWindow m_storm;   // m_stormMutex
    std::atomic<bool> m_hasEventSink{false};
    std::atomic<bool> m_stormSourceTime{false};
    std::atomic<double> m_stormClock{0.0};            // source-time mode: the latest source second seen
    std::atomic<uint64_t> m_stormClockMissing{0};
    bool m_stormHeld = false;        // m_stormMutex
    double m_stormLastFull = 0.0;    // m_stormMutex; time of the last counted FULL
    static constexpr double kStormReleaseSeconds = 10.0;
    struct StormEntry {
        double seconds = 0.0;
        bool held = false;
        double lastFull = 0.0;
    };
    static constexpr size_t kStormHistory = 64;   // FULLs; far more than any render-behind-enqueue lag
    StormEntry m_stormHistory[kStormHistory];      // m_stormMutex
    size_t m_stormHistoryCount = 0;                // m_stormMutex
    size_t m_stormHistoryNext = 0;                 // m_stormMutex
    std::atomic<uint64_t> m_cursorSeq{0};
    std::shared_ptr<const std::function<void(const std::string&)>> m_eventSink;   // atomic_load / atomic_store only

    std::atomic<bool> m_lastFullValid{false};
    std::atomic<uint16_t> m_lastFullCause{0};
    std::atomic<uint8_t> m_lastFullDetail{0};
    std::atomic<double> m_lastFullTime{0.0};
    std::atomic<uint32_t> m_minorCount{0};
    std::atomic<uint32_t> m_timingCount{0};
    std::atomic<uint32_t> m_minorNext{0};
    mutable std::atomic<uint32_t> m_errors{0};
    std::atomic<double> m_minorTimes[kMinorRing];
};

} // namespace VpResync
