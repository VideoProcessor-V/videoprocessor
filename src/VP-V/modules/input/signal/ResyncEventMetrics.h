// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/Indicator.h>
#include <VP-V/core/ResyncCause.h>
#include <VP-V/modules/control/diagnostics/VpEventLine.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Per-event resync metrics (item 15). Tracks every FULL resync from the moment it is recorded until
// it SETTLES, then emits ONE vp-event/1 `resync_settle` line:
//
//   settle_ms      source milliseconds (caller-provided sourceMs, never a wall clock) from the carrying
//                  frame's seal to the settling frame's seal
//   settle_frames  frames sealed after the carrying frame, up to and including the settling frame
//   drops/repeats  attributed to the NEWEST pending event whose fromSeq <= the dropped/repeated seq
//   relock         yes | no | na (na: the event never touched the pulldown)
//   relock_frames  frames from the carrying frame to the relock completing (0 unless relock=yes)
//   vectors        valid | invalid
//
// SETTLED = every reader that was DUE (AddReader) has acted (OnReaderAct) AND the motion vectors are valid
// again (OnVectorsValid(true) reported AT OR AFTER the carrying frame's seal: a tracked FULL starts with
// vectors invalid while vectors are required, so it can never settle at its own frame on the strength of
// vectors made before the discontinuity) AND, if the event touched the pulldown (OnEvent flag, or OnRelock(false) after
// it), the relock finished (OnRelock(true)).
// ABANDONED = not settled after MaxSettleFrames() sealed frames (default: abandon seconds, 10, times the
// measured frame rate the caller gives with SetFrameRate; no rate means no abandon bound and that is
// said in StatusText). An abandoned event emits its line with vectors=invalid (the "did not settle"
// marker; relock=no when a relock was needed and not done) and counts in Unsettled().
//
// MINOR and TIMING events are only counted. At most kPendingMax events are tracked at once; a FULL
// that finds the ring full is NOT tracked and counts in Overflowed() (shown in StatusText).
//
// Threading: every method takes one mutex (OnEvent may come from the enqueue thread, the rest from the
// render thread); the sink is called AFTER the mutex is released. Pure C++14, deterministic
// (the only time is the caller's sourceMs; the line's t= comes from SetClock, default: the last sourceMs).
namespace VpResync {

class EventMetrics {
public:
    static constexpr size_t kPendingMax = 64;
    static constexpr size_t kReadersMax = 16;
    static constexpr double kDefaultAbandonSeconds = 10.0;

    using Sink = std::function<void(const std::string&)>;

    struct Settle {
        uint64_t seq = 0;
        double settleMs = 0.0;
        uint32_t settleFrames = 0;
        uint32_t drops = 0;
        uint32_t repeats = 0;
        const char* relock = "na";
        uint32_t relockFrames = 0;
        bool vectorsValid = true;
        bool abandoned = false;
        Cause cause = Cause::None;
    };

    void SetSink(Sink sink);
    // Source of the t= field of the emitted lines (host: VpEvent::NowMs). Default: the last sourceMs.
    void SetClock(std::function<double()> clock);
    // Measured source frames per second (0 or negative = not measured: no abandon bound).
    void SetFrameRate(double framesPerSecond);
    void SetAbandonSeconds(double seconds);
    // Explicit abandon bound in frames; 0 = derive it (abandon seconds * frame rate).
    void SetMaxSettleFrames(uint32_t frames);
    // false: no vector consumer reports validity, so events do not wait for it (line says vectors=valid).
    void SetVectorsRequired(bool required);

    // A reader that is due for every tracked FULL (setup). Returns its index, or -1 when the name is
    // empty/duplicate or kReadersMax is reached.
    int AddReader(const char* name);

    // The due readers, comma-joined: the `readers` field of the resync line.
    std::string DueReadersText() const;

    // The additive fields of the `resync` line: injected=0|1 and readers (omitted when empty).
    // readers contains ',' so the encoder quotes it: readers="render-ahead,timeline".
    static void AppendResyncExtras(std::vector<VpEvent::Field>& fields, bool injected, const std::string& readers);

    // The recorded event (Shadow's record path; any thread).
    void OnEvent(uint64_t seq, Level level, Cause cause, uint32_t gapFrames, bool injected, bool touchesPulldown = false);

    // Once per sealed frame, in sequence order (FrameSeal subscriber, render thread). Settles and
    // abandons are emitted after this returns from the critical section.
    void OnSealed(const std::shared_ptr<VpIndicator::Indicator>& ind, uint64_t seq, VpIndicator::CounterMask changed,
                  double sourceMs);

    // A reader acted at the seal of `seq`: it handled every pending event with fromSeq <= seq.
    void OnReaderAct(const char* name, uint64_t seq);

    void OnDrop(uint64_t seq) { Attribute(seq, true); }
    void OnRepeat(uint64_t seq) { Attribute(seq, false); }

    // The motion vectors became valid (true) / were invalidated (false). Render thread, after the seal
    // of the frame it reports on. true clears only the events whose carrying frame is already sealed
    // (OnSealed ran for it); an event still queued keeps waiting for a report after its own seal.
    void OnVectorsValid(bool valid);

    // Pulldown relock: false = a relock started and is pending (every pending event now waits for it),
    // true = it finished.
    void OnRelock(bool done);

    // Counters (any thread).
    uint64_t Tracked() const { return Read(m_tracked); }
    uint64_t Settled() const { return Read(m_settled); }
    uint64_t Unsettled() const { return Read(m_unsettled); }
    uint64_t Overflowed() const { return Read(m_overflowed); }
    uint64_t MinorCount() const { return Read(m_minor); }
    uint64_t TimingCount() const { return Read(m_timing); }
    uint64_t UnattributedDrops() const { return Read(m_unattributedDrops); }
    uint64_t UnattributedRepeats() const { return Read(m_unattributedRepeats); }
    uint64_t UnknownReaderActs() const { return Read(m_unknownReaderActs); }
    size_t PendingCount() const;
    // The abandon bound in frames in force now (0 = none: no frame rate measured and no override).
    uint32_t MaxSettleFrames() const;
    Settle LastSettle() const;

    // Ctrl+Alt+D / Config status.
    std::string StatusText() const;

private:
    struct Pending {
        uint64_t seq = 0;
        Cause cause = Cause::None;
        bool injected = false;
        uint32_t due = 0;
        uint32_t acted = 0;
        bool vectorsOk = true;
        bool relockNeeded = false;
        bool relockDone = true;
        uint32_t relockFrames = 0;
        bool started = false;
        double startMs = 0.0;
        uint32_t frames = 0;
        uint32_t drops = 0;
        uint32_t repeats = 0;
    };

    uint64_t Read(const uint64_t& v) const;
    uint32_t DueMaskLocked() const;
    int ReaderIndexLocked(const char* name) const;
    uint32_t MaxSettleFramesLocked() const;
    bool IsSettledLocked(const Pending& p) const;
    void Attribute(uint64_t seq, bool drop);
    double NowLocked() const { return m_clock ? m_clock() : m_lastSourceMs; }
    void Finish(const Pending& p, double sourceMs, bool abandoned, std::vector<std::string>& lines);

    mutable std::mutex m_mutex;
    Sink m_sink;                                    // m_mutex
    std::function<double()> m_clock;                // m_mutex
    double m_fps = 0.0;                             // m_mutex
    double m_abandonSeconds = kDefaultAbandonSeconds;   // m_mutex
    uint32_t m_maxFramesOverride = 0;               // m_mutex
    bool m_vectorsRequired = true;                  // m_mutex
    bool m_vectorsValid = true;                     // m_mutex; the last report (status only)
    bool m_haveSealed = false;                      // m_mutex
    uint64_t m_lastSealedSeq = 0;                   // m_mutex; highest sealed seq seen by OnSealed
    bool m_relockPending = false;                   // m_mutex
    std::array<std::string, kReadersMax> m_readers; // m_mutex
    size_t m_readerCount = 0;                       // m_mutex
    std::array<Pending, kPendingMax> m_pending;     // m_mutex; oldest first
    size_t m_pendingCount = 0;                      // m_mutex
    double m_lastSourceMs = 0.0;                    // m_mutex
    Settle m_last;                                  // m_mutex
    bool m_haveLast = false;                        // m_mutex
    uint64_t m_fullSeen = 0;                        // m_mutex
    uint64_t m_tracked = 0;                         // m_mutex
    uint64_t m_settled = 0;                         // m_mutex
    uint64_t m_unsettled = 0;                       // m_mutex
    uint64_t m_overflowed = 0;                      // m_mutex
    uint64_t m_minor = 0;                           // m_mutex
    uint64_t m_timing = 0;                          // m_mutex
    uint64_t m_unattributedDrops = 0;               // m_mutex
    uint64_t m_unattributedRepeats = 0;             // m_mutex
    uint64_t m_unknownReaderActs = 0;               // m_mutex
    uint64_t m_noIndicator = 0;                     // m_mutex
    uint64_t m_sealedFrames = 0;                    // m_mutex
};

} // namespace VpResync
