// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

// Test-only fault injection for the resync work (Q0-A). ARMED only when the environment variable
// VP_RESYNC_INJECT is exactly "1" (read ONCE in the constructor); unarmed it is inert: every command
// answers "not armed", Poll is false, LoadSchedule/Release do nothing and every accessor returns a
// neutral value.
//
// Command "resync.inject", args "kind [arg]":
//   seek | reset | inplace | rebuild | capture_restart   no argument (an argument is an error)
//   gap n      drop n capture frames (n = positive integer, <= kMaxGap = 1000)
//   rate ppm   scale capture timestamps by 1 + ppm * 1e-6 (integer ppm, -1,000,000..+1,000,000;
//              0 restores 1.0)
//   stall ms   stall the capture thread n ms (positive integer, <= kMaxStallMs = 60000)
//   dv_switch tunnel|lldv|hdr10|sdr   the Dolby Vision signalling mode changes to the target
//   rpu_loss n     the RPU disappears for n frames (1..kMaxRpuLossFrames = 100000)
//   rpu_return     the RPU is back (also cancels the rest of an rpu_loss)
//   tunnel_handoff  a DV tunnel handoff happens
//   signal_loss ms  the capture signal is lost for ms (1..kMaxSignalLossMs = 600000)
//   signal_return   the signal is back (also cancels the rest of a signal_loss)
//   minor [n]       a late MINOR slip, optionally with a gap of n frames (1..kMaxGap)
//   full            a plain FULL resync
//   overflow n      a queue overflow burst of n frames (1..kMaxOverflow = 1000)
// Every valid request is queued for the host (bounded, kQueueMax = 16; a full queue rejects with
// "error: queue full" and applies nothing). gap, rate, stall, dv_switch, rpu_loss, rpu_return,
// tunnel_handoff, signal_loss, signal_return and overflow ALSO set the adapter-side accessors at
// Invoke/Release time (TakeGapFramesToDrop, TimestampScale, TakeStallMs, TakeDvSwitch,
// RpuLossFramesToDrop, RpuReturnPending, TakeTunnelHandoff, TakeSignalLossMs, SignalReturnPending,
// TakeOverflowFrames); the queue entry tells the host the request happened (log / Ctrl+I). minor and
// full only reach the host through Poll.
//
// Schedule (LoadSchedule / Release), a text, one entry per line:
//   # comment                        blank lines and '#' comments are ignored
//   seed 12345                       optional, before the first entry (u64; informational)
//   at 12.5s seek                    <number>s = source seconds (decimal, <= 9 integer digits)
//   at #4000 gap 3                   #<n> or "seq <n>" = source sequence
//   at seq 4100 dv_switch lldv
// Entries use the same parser and caps as Invoke; the time must not decrease within each clock kind
// (seconds, sequence); at most kMaxScheduleEntries = 100000 entries. Release(sourceSeconds, seq)
// moves every due entry into the pending queue in file order (a full queue leaves the rest scheduled
// and counts them in ScheduleBlocked). Released requests carry injected = true and their line number.
// Pure C++14. Invoke may run on any thread; the schedule is guarded by its own mutex.
namespace VpResync {

class ResyncInject {
public:
    enum class Kind : uint8_t {
        Seek, Reset, InPlace, Rebuild, Gap, Rate, Stall, CaptureRestart,
        DvSwitch, RpuLoss, RpuReturn, TunnelHandoff, SignalLoss, SignalReturn, Minor, Full, Overflow
    };

    // Target of dv_switch (Request.value).
    enum class DvTarget : int8_t { None = -1, Tunnel = 0, Lldv = 1, Hdr10 = 2, Sdr = 3 };

    struct Request {
        Kind kind = Kind::Seek;
        int64_t value = 0;      // gap frames, rate ppm, stall/signal-loss ms, rpu-loss frames, overflow frames,
                                // minor gap, DvTarget for dv_switch; 0 for the others
        bool injected = false;  // true for a request released from a schedule
        uint32_t line = 0;      // 1-based schedule line number (0 = not from a schedule)
    };

    static constexpr size_t kQueueMax = 16;
    static constexpr int64_t kMaxGap = 1000;
    static constexpr int64_t kMaxRatePpm = 1000000;
    static constexpr int64_t kMaxStallMs = 60000;
    static constexpr int64_t kMaxRpuLossFrames = 100000;
    static constexpr int64_t kMaxSignalLossMs = 600000;
    static constexpr int64_t kMaxOverflow = 1000;
    static constexpr size_t kMaxScheduleEntries = 100000;

    using Getter = std::function<const char*(const char*)>;

    explicit ResyncInject(Getter getter = Getter());

    // Armed only: read `path` and LoadSchedule it. False with a plain reason on any failure.
    bool LoadScheduleFile(const std::string& path, std::string& error);
    // The failure of the VP_RESYNC_SCHEDULE load at construction ("" = none or not requested).
    const std::string& ScheduleError() const { return m_scheduleError; }
    const std::string& SchedulePath() const { return m_schedulePath; }

    bool Armed() const { return m_armed; }

    // "resync injection armed" when armed (plus the schedule state once one is loaded), else "".
    std::string StatusText() const;

    std::string Invoke(const std::string& command, const std::string& args);

    // Host / render thread: the oldest queued request (false when none, and always when unarmed).
    bool Poll(Request& out);

    // Adapter side (any thread). Neutral when unarmed or nothing requested.
    uint32_t TakeGapFramesToDrop() { return m_gap.exchange(0, std::memory_order_relaxed); }
    uint32_t TakeStallMs() { return m_stallMs.exchange(0, std::memory_order_relaxed); }
    double TimestampScale() const
    {
        return 1.0 + static_cast<double>(m_ratePpm.load(std::memory_order_relaxed)) * 1.0e-6;
    }
    // The pending dv_switch target (DvTarget::None when nothing is pending); taking clears it.
    DvTarget TakeDvSwitch() { return static_cast<DvTarget>(m_dvSwitch.exchange(-1, std::memory_order_relaxed)); }
    // Frames of RPU to suppress (atomic exchange: the caller keeps its own countdown); 0 = none.
    uint32_t RpuLossFramesToDrop() { return m_rpuLoss.exchange(0, std::memory_order_relaxed); }
    bool RpuReturnPending() { return m_rpuReturn.exchange(false, std::memory_order_relaxed); }
    bool TakeTunnelHandoff() { return m_handoff.exchange(false, std::memory_order_relaxed); }
    uint32_t TakeSignalLossMs() { return m_signalLossMs.exchange(0, std::memory_order_relaxed); }
    bool SignalReturnPending() { return m_signalReturn.exchange(false, std::memory_order_relaxed); }
    uint32_t TakeOverflowFrames() { return m_overflow.exchange(0, std::memory_order_relaxed); }

    // Sets the timestamp scale to 1 + ppm * 1e-6 (done by Invoke for "rate"); ignored unarmed.
    void ApplyRate(int64_t ppm);

    static const char* KindName(Kind k);

    // ---- schedule ----

    // Loads a schedule (replaces any previous one). false + error ("line N: ...") on the first bad
    // line, with nothing loaded. Unarmed: false, "not armed", nothing allocated.
    bool LoadSchedule(const std::string& text, std::string& error);

    // Moves every due entry (time <= sourceSeconds, or seq <= seq) into the pending queue, in file
    // order; returns how many moved. A full queue stops the release (no overtaking): the due entries
    // left behind stay scheduled and are added to ScheduleBlocked.
    size_t Release(double sourceSeconds, uint64_t seq);

    size_t ScheduleRemaining() const;
    uint64_t ScheduleBlocked() const;
    uint64_t ScheduleSeed() const;

private:
    static constexpr uint64_t kMaxSeq = 999999999999999999ULL;

    struct Entry {
        size_t order = 0;      // file order across both clocks
        double sec = 0.0;
        uint64_t seq = 0;
        Request req;
    };

    size_t RemainingLocked() const;
    static std::string LineError(uint32_t line, const std::string& what);
    static std::vector<std::string> Tokenize(const std::string& s);
    static bool ParseU64(const std::string& s, uint64_t& out);
    static bool ParseSeconds(const std::string& s, double& out);
    static std::string ParseArgs(const std::string& args, Request& req);
    static void AddSaturating(std::atomic<uint32_t>& a, uint32_t n);
    bool Enqueue(const Request& req);
    static const char* DefaultGetenv(const char* name);
    static bool Split(const std::string& s, std::string& a, std::string& b, std::string& rest);
    static bool ParseInt(const std::string& s, int64_t& out);

    bool m_armed = false;
    std::string m_schedulePath;        // VP_RESYNC_SCHEDULE, set in the constructor only
    std::string m_scheduleError;       // set in the constructor only
    std::mutex m_mutex;
    Request m_queue[kQueueMax];
    size_t m_head = 0;
    size_t m_count = 0;
    std::atomic<uint32_t> m_gap{ 0 };
    std::atomic<uint32_t> m_stallMs{ 0 };
    std::atomic<int64_t> m_ratePpm{ 0 };
    std::atomic<int32_t> m_dvSwitch{ -1 };
    std::atomic<uint32_t> m_rpuLoss{ 0 };
    std::atomic<bool> m_rpuReturn{ false };
    std::atomic<bool> m_handoff{ false };
    std::atomic<uint32_t> m_signalLossMs{ 0 };
    std::atomic<bool> m_signalReturn{ false };
    std::atomic<uint32_t> m_overflow{ 0 };

    mutable std::mutex m_schedMutex;
    std::vector<Entry> m_secEntries;   // m_schedMutex; ascending seconds
    std::vector<Entry> m_seqEntries;   // m_schedMutex; ascending sequence
    size_t m_secCursor = 0;            // m_schedMutex
    size_t m_seqCursor = 0;            // m_schedMutex
    uint64_t m_seed = 0;               // m_schedMutex
    uint64_t m_blocked = 0;            // m_schedMutex
    bool m_scheduleLoaded = false;     // m_schedMutex
};

} // namespace VpResync
