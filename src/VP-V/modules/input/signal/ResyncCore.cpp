// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "ResyncEvent.h"
#include "ResyncDrive.h"
#include "ResyncShadow.h"
#include "ResyncInject.h"
#include "ResyncEventMetrics.h"
#include "DvResyncReader.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace VpResync {

// ---------------------------------------------------------------------------------------------
// ResyncEvent
// ---------------------------------------------------------------------------------------------

ArmBox::Snapshot ArmBox::Read(Slot slot) const
{
    const Seq& s = m_slots[slot];
    Snapshot out;
    for (int attempt = 0; attempt < 16; ++attempt) {
        const uint64_t v1 = s.version.load(std::memory_order_acquire);
        if (v1 & 1u)
            continue;
        const uint64_t key = s.key.load(std::memory_order_relaxed);
        const uint32_t cause = s.cause.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t v2 = s.version.load(std::memory_order_relaxed);
        if (v1 != v2)
            continue;
        out.ok = true;
        out.version = v1;
        out.key = key;
        out.cause = static_cast<Cause>(cause);
        return out;
    }
    return out;
}

void ArmBox::Write(Seq& s, uint64_t key, Cause cause)
{
    const uint64_t v = s.version.load(std::memory_order_relaxed);
    s.version.store(v + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    s.key.store(key, std::memory_order_relaxed);
    s.cause.store(static_cast<uint32_t>(cause), std::memory_order_relaxed);
    s.version.store(v + 2, std::memory_order_release);
}

void RefusalNote::Set(RefusalReason r)
{
    Cell().store(static_cast<uint8_t>(r), std::memory_order_relaxed);
}

RefusalReason RefusalNote::Take()
{
    return static_cast<RefusalReason>(Cell().exchange(static_cast<uint8_t>(RefusalReason::None),
                                                      std::memory_order_relaxed));
}

std::atomic<uint8_t>& RefusalNote::Cell()
{
    static std::atomic<uint8_t> cell{0};
    return cell;
}

Cause CauseFromGapText(const char* text)
{
    if (!text)
        return Cause::GapOther;
    struct Row {
        const char* text;
        Cause cause;
    };
    static const Row rows[] = {
        { "missed frames", Cause::MissedFrames },
        { "capture timestamp discontinuity", Cause::TimestampBreak },
        { "stale capture delivery", Cause::StaleDelivery },
        { "stale capture delivery ended", Cause::StaleDeliveryEnded },
        { "queue overflow drop", Cause::OverflowDrop },
        { "repeat-preserving queue drop", Cause::RepeatPreservingDrop },
        { "pulldown lock change", Cause::PulldownLockChange },
        { "pulldown lock change (on a skipped repeat)", Cause::PulldownLockChange },
        { "pulldown re-phase", Cause::PulldownRephase },
        { "pulldown film clock restarted (switch toggled)", Cause::PulldownClockRestart },
        { "pulldown off", Cause::PulldownOff },
    };
    for (const Row& r : rows)
        if (std::strcmp(r.text, text) == 0)
            return r.cause;
    return Cause::GapOther;
}

Cause CauseFromQueueReason(const char* reason)
{
    if (!reason)
        return Cause::QueueGenerationOther;
    struct Row {
        const char* text;
        Cause cause;
    };
    static const Row rows[] = {
        { "start", Cause::Start },
        { "renderer reset", Cause::RendererReset },
        { "live queue reset", Cause::LiveQueueReset },
        { "calibration patterns", Cause::CalibrationStart },
        { "calibration patterns ended", Cause::CalibrationEnd },
    };
    for (const Row& r : rows)
        if (std::strcmp(r.text, reason) == 0)
            return r.cause;
    return Cause::QueueGenerationOther;
}

void Detector::SetSettings(const DetectorSettings& s)
{
    m_settings = s;
    m_window = VpTiming::WindowedRate(s.rateWindowSeconds);
    m_refRateHz = 0.0;
}

void Detector::Restart()
{
    m_first = true;
    m_haveLastTs = false;
    m_lastNormalDeltaTicks = 0;
    m_prevRateHz = 0.0;
    m_window.Reset();
    m_refRateHz = 0.0;
}

Decision Detector::OnEnqueue(const EnqueueFacts& f, ArmBox& arms)
{
    Decision d;
    Event content;
    bool full = false;

    const ArmBox::Snapshot qa = arms.Read(ArmBox::Queue);
    const ArmBox::Snapshot sa = arms.Read(ArmBox::State);
    const bool qPending = qa.ok && qa.version != m_consumedQueue && qa.key <= f.queueGeneration;
    const bool sMatch = sa.ok && sa.version != m_consumedState && sa.key == f.stateKey;

    if (m_first) {
        const RefusalReason why = RefusalNote::Take();
        if (why != RefusalReason::None)
            content = MakeFull(Cause::StartAfterSourceChange, f.sequence, static_cast<uint8_t>(why));
        else
            content = MakeFull(Cause::Start, f.sequence, 0);
        full = true;
        if (qPending) m_consumedQueue = qa.version;
        if (sMatch) m_consumedState = sa.version;
    } else if (f.queueGeneration != m_lastGeneration) {
        content = MakeFull(qPending ? qa.cause : Cause::QueueGenerationOther, f.sequence, 0);
        full = true;
        if (qPending) m_consumedQueue = qa.version;
        if (sMatch) m_consumedState = sa.version;   // consumed silently: no second action
    } else if (sMatch) {
        content = MakeFull(sa.cause, f.sequence, 0);
        full = true;
        m_consumedState = sa.version;
    } else if (f.sourceDiscontinuity) {
        content = MakeFull(Cause::FileDiscontinuity, f.sequence, 0);
        full = true;
    } else if (f.frameCounter < m_lastCounter) {
        content = MakeFull(Cause::CounterBackwards, f.sequence, 0);
        full = true;
    } else if (f.formatKey != m_lastFormat) {
        content = MakeFull(Cause::SourceFormatChanged, f.sequence, 0);
        full = true;
    } else if (f.gapBefore) {
        Cause c = CauseFromGapText(f.gapCause);
        if (c == Cause::TimestampBreak && f.ticksPerSecond > 0 && f.timestampTicks != 0 && m_haveLastTs
            && GradeTimestampBreak(f))
            c = Cause::TimestampBreakLarge;
        if (LevelOf(c) == Level::Full)
            content = MakeFull(c, f.sequence, 0);
        else
            content = MakeMinor(c, f.sequence, f.gapFrames);
        full = LevelOf(c) == Level::Full;
    }

    if (content.level != Level::None)
        d.events[d.count++] = content;

    if (f.overflowSuccessorSeq != 0)
        d.events[d.count++] = MakeMinor(Cause::OverflowDrop, f.overflowSuccessorSeq, 0);

    const bool windowed = !f.fileFrame && f.ticksPerSecond > 0 && f.timestampTicks != 0;
    bool rateStep = false;
    if (windowed) {
        // Bug hunt 35 #3 / 25a R5: the windowed rate against the rate latched when the window last
        // filled. A break (any content event, a gap) restarts the window and the reference; a step
        // restarts them too, so one move is one event and the new rate is latched from its own frames.
        if (content.level != Level::None)
            RestartWindow();
        m_window.Observe(static_cast<double>(f.timestampTicks) / static_cast<double>(f.ticksPerSecond));
        if (m_window.Valid()) {
            const double rate = m_window.RateHz();
            if (m_refRateHz <= 0.0)
                m_refRateHz = rate;
            else if (std::fabs(rate - m_refRateHz) / m_refRateHz > m_settings.rateStepPpm * 1e-6) {
                rateStep = !full;
                RestartWindow();
                m_window.Observe(static_cast<double>(f.timestampTicks) / static_cast<double>(f.ticksPerSecond));
            }
        }
    } else {
        if (m_window.Samples() != 0)
            RestartWindow();   // timestamps went away: never judge across them
        rateStep = !full && f.measuredRateHz > 0.0 && m_prevRateHz > 0.0
            && std::fabs(f.measuredRateHz - m_prevRateHz) / m_prevRateHz > m_settings.rateStepPpm * 1e-6;
    }
    if (rateStep) {
        Event e;
        e.level = Level::Timing;
        e.cause = Cause::RateStep;
        e.fromSeq = f.sequence;
        d.events[d.count++] = e;
    }

    // Memory update (every frame).
    m_prevRateHz = f.measuredRateHz > 0.0 ? f.measuredRateHz : 0.0;
    if (f.timestampTicks != 0 && f.ticksPerSecond > 0) {
        if (m_haveLastTs && !(f.gapBefore && content.cause == Cause::TimestampBreak)
            && !(content.level == Level::Full)) {
            const int64_t delta = f.timestampTicks - m_lastTs;
            if (delta > 0)
                m_lastNormalDeltaTicks = delta;
        }
        m_lastTs = f.timestampTicks;
        m_haveLastTs = true;
    }
    m_lastGeneration = f.queueGeneration;
    m_lastCounter = f.frameCounter;
    m_lastFormat = f.formatKey;
    m_first = false;
    return d;
}

Event Detector::Late(Cause cause, uint64_t slipSeq, uint32_t gapFrames) const
{
    return MakeMinor(cause, slipSeq, gapFrames);
}

Event Detector::MakeFull(Cause c, uint64_t seq, uint8_t detail)
{
    Event e;
    e.level = Level::Full;
    e.cause = c;
    e.fromSeq = seq;
    e.detail = detail;
    return e;
}

Event Detector::MakeMinor(Cause c, uint64_t seq, uint32_t frames)
{
    Event e;
    e.level = Level::Minor;
    e.cause = c;
    e.fromSeq = seq;
    e.gapFrames = frames;
    return e;
}

void Detector::RestartWindow()
{
    m_window.Reset();
    m_refRateHz = 0.0;
}

bool Detector::GradeTimestampBreak(const EnqueueFacts& f) const
{
    const double tps = static_cast<double>(f.ticksPerSecond);
    const double delta = static_cast<double>(f.timestampTicks - m_lastTs);
    double periodTicks = 0.0;
    if (f.measuredRateHz > 0.0)
        periodTicks = tps / f.measuredRateHz;
    else if (m_lastNormalDeltaTicks > 0)
        periodTicks = static_cast<double>(m_lastNormalDeltaTicks);
    if (delta < -periodTicks)
        return true;
    return std::fabs(delta) / tps > m_settings.breakFullSeconds;
}

const int StormWindow::kCapacity;

void StormWindow::Note(Cause cause, double seconds)
{
    if (LevelOf(cause) != Level::Full || ExcludedFromStorm(cause))
        return;
    m_times[m_next] = seconds;
    m_next = (m_next + 1) % kCapacity;
    if (m_size < kCapacity)
        ++m_size;
}

int StormWindow::FullCount(double seconds) const
{
    int n = 0;
    for (int i = 0; i < m_size; ++i) {
        const double age = seconds - m_times[i];
        if (age >= 0.0 && age <= m_window)
            ++n;
    }
    return n;
}

// ---------------------------------------------------------------------------------------------
// ResyncDrive
// ---------------------------------------------------------------------------------------------

constexpr size_t Drive::kReaders;

const ReaderSpec& SpecOf(Reader r)
{
    using namespace VpIndicator;
    auto P = [](Policy full, Policy minor, Policy timing, Policy axis) {
        std::array<Policy, kCounterCount> p{};
        p[kFull] = full;
        p[kContinuity] = minor;
        p[kTiming] = timing;
        p[kRebaseH] = axis;
        p[kRebaseV] = axis;
        return p;
    };
    static const ReaderSpec specs[static_cast<size_t>(Reader::Count)] = {
        { "render-ahead", Bit(kFull) | Bit(kContinuity) | Bit(kTiming),
          P(Policy::Reset, Policy::Relatch, Policy::Relatch, Policy::Ignore) },
        { "timeline", Bit(kFull) | Bit(kContinuity) | Bit(kTiming),
          P(Policy::Reset, Policy::Relatch, Policy::Relatch, Policy::Ignore) },
        { "sigma-delta", Bit(kFull) | Bit(kContinuity) | Bit(kRebaseH) | Bit(kRebaseV),
          P(Policy::Reset, Policy::Reset, Policy::Ignore, Policy::Reset) },
        { "scene-detector", Bit(kFull),
          P(Policy::Reset, Policy::Ignore, Policy::Ignore, Policy::Ignore) },
        { "source-monitor", Bit(kFull) | Bit(kContinuity),
          P(Policy::Reset, Policy::Hold, Policy::Ignore, Policy::Ignore) },
        { "led-drive", Bit(kFull) | Bit(kContinuity) | Bit(kTiming),
          P(Policy::Reset, Policy::Hold, Policy::Relatch, Policy::Ignore) },
        { "libplacebo", Bit(kFull),
          P(Policy::Reset, Policy::Ignore, Policy::Ignore, Policy::Ignore) },
        { "rebase-p0", Bit(kFull) | Bit(kContinuity) | Bit(kRebaseH) | Bit(kRebaseV),
          P(Policy::Reset, Policy::Hold, Policy::Ignore, Policy::Crossfade) },
    };
    return specs[static_cast<size_t>(r) < static_cast<size_t>(Reader::Count) ? static_cast<size_t>(r) : 0];
}

CounterMask Drive::SealAndObserve(const std::shared_ptr<VpIndicator::Indicator>& indicator, uint64_t seq)
{
    if (!indicator || seq == 0)
        return 0;
    if (indicator != m_registered)
        RegisterOn(indicator);
    m_lastSealed = seq;
    const CounterMask changed = indicator->SealAndObserve(seq);
    ApplyLatch(*indicator, seq);
    return changed;
}

void Drive::RegisterOn(const std::shared_ptr<VpIndicator::Indicator>& indicator)
{
    if (!indicator || indicator == m_registered)
        return;
    m_registered = indicator;
    m_pending.fill(0);
    for (size_t i = 0; i < kReaders; ++i) {
        const ReaderSpec& spec = SpecOf(static_cast<Reader>(i));
        CounterMask* slot = &m_pending[i];
        m_ids[i] = indicator->Register(spec.name, spec.reads, spec.policies,
            [slot](const VpIndicator::Indicator::Change& c) { *slot |= c.relevant; });
    }
    m_latch = true;
    m_latchBaseline = indicator->LatchBaseline();   // a successor era: latch from the last sealed frame
}

CounterMask Drive::OnObserved(const std::shared_ptr<VpIndicator::Indicator>& indicator, uint64_t seq, CounterMask changed)
{
    if (!indicator || seq == 0 || indicator != m_registered)
        return changed;
    m_lastSealed = seq;
    ApplyLatch(*indicator, seq);
    return changed;
}

CounterMask Drive::Take(Reader r)
{
    const size_t i = static_cast<size_t>(r);
    if (i >= kReaders)
        return 0;
    const CounterMask m = m_pending[i];
    m_pending[i] = 0;
    return m;
}

CounterMask Drive::Peek(Reader r) const
{
    const size_t i = static_cast<size_t>(r);
    return i < kReaders ? m_pending[i] : 0;
}

void Drive::Detach()
{
    m_pending.fill(0);
    m_latch = true;   // the next `on` observe latches (see SealAndObserve)
    m_latchBaseline = 0;
}

int Drive::ReaderIndex(Reader r) const
{
    const size_t i = static_cast<size_t>(r);
    return i < kReaders ? m_ids[i] : -1;
}

uint64_t Drive::FullKey(const VpIndicator::Indicator& indicator, uint64_t seq)
{
    const VpIndicator::Stamp s = indicator.StampOf(seq);
    return (uint64_t(s.era) << 32) | (uint64_t(s.v[VpIndicator::kFull]) + 1u);
}

bool Drive::PairValid(const VpIndicator::Indicator& indicator, uint64_t a, uint64_t b, CounterMask mask)
{
    return VpIndicator::TemporalValid(indicator, a, b, mask);
}

CounterMask Drive::Cursor::Advance(const VpIndicator::Indicator& indicator, uint64_t seq)
{
    const VpIndicator::Stamp s = indicator.StampOf(seq);
    const CounterMask changed = m_have ? VpIndicator::Changed(m_stamp, s) : VpIndicator::kAllCounters;
    m_stamp = s;
    m_have = true;
    return changed;
}

void Drive::ApplyLatch(const VpIndicator::Indicator& indicator, uint64_t seq)
{
    if (!m_latch)
        return;
    m_latch = false;
    const CounterMask atFrame = VpIndicator::ChangedSinceLatch(indicator, m_latchBaseline, seq);
    m_latchBaseline = 0;
    for (CounterMask& pending : m_pending)
        pending &= atFrame;
}

// ---------------------------------------------------------------------------------------------
// ResyncShadow
// ---------------------------------------------------------------------------------------------

constexpr size_t Shadow::kMinorRing;
constexpr double Shadow::kMinorWindowSeconds;
constexpr double Shadow::kStormReleaseSeconds;
constexpr size_t Shadow::kStormHistory;

Shadow::Shadow()
{
    for (size_t i = 0; i < kMinorRing; ++i)
        m_minorTimes[i].store(-1.0e30, std::memory_order_relaxed);
}

void Shadow::Configure(Mode mode, size_t framesInFlight)
{
    const Mode previous = static_cast<Mode>(m_mode.load(std::memory_order_relaxed));
    if (mode != Mode::Off) {
        // Shadow <-> On keeps the Indicator (the same detector and era); Off -> either builds one.
        const size_t want = VpIndicator::Indicator::RequiredCapacity(framesInFlight);
        const std::shared_ptr<VpIndicator::Indicator> current = std::atomic_load(&m_indicator);
        if (previous == Mode::Off || !current || want > current->Capacity()) {
            const std::shared_ptr<VpIndicator::Indicator> next =
                std::make_shared<VpIndicator::Indicator>(VpIndicator::NextEra(), want);
            if (current && previous != Mode::Off)
                current->HandOverTo(next);
            std::atomic_store(&m_indicator, next);
            ResetCursor();   // the old era's enqueue cursor must not outlive its Indicator
            m_restart.store(true, std::memory_order_release);
        }
    }
    m_mode.store(static_cast<uint8_t>(mode), std::memory_order_release);
}

void Shadow::ArmQueueGeneration(uint64_t generation, const char* reason)
{
    if (!IsShadow())
        return;
    m_arms.ArmQueue(generation, CauseFromQueueReason(reason));
}

void Shadow::ArmInPlaceSourceChange(uint64_t stateKey)
{
    if (!IsShadow())
        return;
    m_arms.ArmState(stateKey, Cause::InPlaceSourceChange);
}

void Shadow::NoteRefusal(RefusalReason reason)
{
    if (!IsShadow())
        return;
    RefusalNote::Set(reason);
}

void Shadow::OnLateSlip(Cause cause, uint64_t slipSeq, uint32_t gapFrames, double nowSeconds, double sourceSeconds)
{
    if (!IsShadow() || slipSeq == 0)
        return;
    try {
        const std::shared_ptr<VpIndicator::Indicator> indicator = std::atomic_load(&m_indicator);
        if (!indicator)
            return;
        Record(*indicator, m_detector.Late(cause, slipSeq, gapFrames), nowSeconds, StormTime(nowSeconds, sourceSeconds));
    } catch (...) {
        m_errors.fetch_add(1, std::memory_order_relaxed);
    }
}

void Shadow::OnRebaseDecision(bool horizontal, bool vertical, uint64_t fromSeq)
{
    if (!Driving() || (!horizontal && !vertical))
        return;
    try {
        const std::shared_ptr<VpIndicator::Indicator> indicator = std::atomic_load(&m_indicator);
        if (!indicator)
            return;
        uint64_t effective = fromSeq;
        if (horizontal)
            effective = indicator->Advance(VpIndicator::kRebaseH, Cause::RebaseDecision, fromSeq);
        if (vertical)
            effective = indicator->Advance(VpIndicator::kRebaseV, Cause::RebaseDecision, fromSeq);
        // Re-base changes are rare (a decision, not a frame event): every one is logged.
        Log(std::string("Resync (on): re-base ") + (horizontal && vertical ? "H+V" : horizontal ? "H" : "V") +
            " stamp from seq " + std::to_string(effective));
    } catch (...) {
        m_errors.fetch_add(1, std::memory_order_relaxed);
    }
}

void Shadow::OnEnqueue(const EnqueueFacts& facts, double nowSeconds, double sourceSeconds)
{
    if (!IsShadow())
        return;
    try {
        if (m_restart.exchange(false, std::memory_order_acq_rel)) {
            m_detector.Restart();
            m_windowedRateHz.store(0.0, std::memory_order_relaxed);
            ResetCursor();
            ResetSummary();
        }
        const std::shared_ptr<VpIndicator::Indicator> indicator = std::atomic_load(&m_indicator);
        if (!indicator)
            return;
        const Decision decision = m_detector.OnEnqueue(facts, m_arms);
        m_windowedRateHz.store(m_detector.WindowedRateHz(), std::memory_order_relaxed);
        for (uint8_t i = 0; i < decision.count; ++i)
            Record(*indicator, decision.events[i], nowSeconds, StormTime(nowSeconds, sourceSeconds));
    } catch (...) {
        m_errors.fetch_add(1, std::memory_order_relaxed);   // never propagates into the renderer; shown in the status line
    }
}

bool Shadow::StatusLine(std::string& out, double nowSeconds) const
{
    if (!IsShadow())
        return false;
    try {
        return BuildStatus(out, nowSeconds);
    } catch (...) {
        const uint32_t n = m_errors.fetch_add(1, std::memory_order_relaxed) + 1u;
        try {
            out = "shadow: status unavailable; shadow error x" + std::to_string(n);
        } catch (...) {
        }
        return true;
    }
}

bool Shadow::EventLines(std::string& out) const
{
    if (!IsShadow())
        return false;
    try {
        return BuildEvents(out);
    } catch (...) {
        const uint32_t n = m_errors.fetch_add(1, std::memory_order_relaxed) + 1u;
        try {
            out = "shadow: events unavailable; shadow error x" + std::to_string(n);
        } catch (...) {
        }
        return true;
    }
}

void Shadow::NoteEnqueued(uint64_t seq)
{
    uint64_t cur = m_cursorSeq.load(std::memory_order_relaxed);
    while (seq > cur && !m_cursorSeq.compare_exchange_weak(cur, seq, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

void Shadow::AdvanceStormClock(double sourceSeconds)
{
    double cur = m_stormClock.load(std::memory_order_relaxed);
    if (sourceSeconds > cur)
        m_stormClock.store(sourceSeconds, std::memory_order_relaxed);
}

bool Shadow::StormHold(double renderSeconds) const
{
    if (!Driving())
        return false;
    std::lock_guard<std::mutex> lock(m_stormMutex);
    return StormHeldAtLocked(renderSeconds);
}

Shadow::SafeSettings Shadow::StormSafeSettings(double nowSeconds) const
{
    SafeSettings s;
    s.laneT0 = s.nativeRebase = s.vectorsPaused = StormHold(nowSeconds);
    return s;
}

bool Shadow::StormNotice(std::string& out, double nowSeconds) const
{
    if (!StormHold(nowSeconds))
        return false;
    try {
        int count = 0;
        {
            std::lock_guard<std::mutex> lock(m_stormMutex);
            count = m_storm.FullCount(nowSeconds);   // events at or before the rendered frame only
        }
        out = FallbackCatalog::ResyncStorm(true, count).reason;
        return true;
    } catch (...) {
        m_errors.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
}

void Shadow::SetEventSink(std::function<void(const std::string&)> sink)
{
    const bool has = static_cast<bool>(sink);
    std::atomic_store(&m_eventSink, std::make_shared<const std::function<void(const std::string&)>>(std::move(sink)));
    m_hasEventSink.store(has, std::memory_order_release);
}

void Shadow::SetLogger(std::function<void(const std::string&)> logger)
{
    std::atomic_store(&m_logger, std::make_shared<const std::function<void(const std::string&)>>(std::move(logger)));
}

bool Shadow::BuildStatus(std::string& out, double nowSeconds) const
{
    std::string text = Driving() ? "on: " : "shadow: ";
    if (m_lastFullValid.load(std::memory_order_acquire)) {
        const double age = nowSeconds - m_lastFullTime.load(std::memory_order_relaxed);
        const long long seconds = age > 0.0 ? static_cast<long long>(age) : 0;
        text += "FULL " + std::to_string(seconds) + " s ago (" +
            Detail(static_cast<Cause>(m_lastFullCause.load(std::memory_order_relaxed)),
                   m_lastFullDetail.load(std::memory_order_relaxed)) + ")";
    } else {
        text += "no FULL yet";
    }
    const uint32_t minors = MinorInWindow(nowSeconds);
    text += "; minor x" + std::to_string(minors) + (minors >= kMinorRing ? "+" : "") + " / 10 min";
    text += "; timing x" + std::to_string(m_timingCount.load(std::memory_order_relaxed));
    int storm = 0;
    bool engaged = false;
    {
        std::lock_guard<std::mutex> lock(m_stormMutex);
        const double sn = StormNow(nowSeconds);
        engaged = Driving() ? StormHeldAtLocked(sn) : m_storm.Engaged(sn);
        storm = m_storm.FullCount(sn);
    }
    if (engaged)
        text += "; storm: " + std::to_string(storm) + " FULL in 10 s (" + (Driving() ? "holding safe settings)" : "would hold safe settings)");
    if (const std::shared_ptr<VpIndicator::Indicator> indicator = std::atomic_load(&m_indicator)) {
        const uint32_t early = indicator->PrematureFolds();
        if (early > 0 && indicator->HasSealed())
            text += "; indicator ring too small (" + std::to_string(early) + " early folds)";
    }
    if (m_stormSourceTime.load(std::memory_order_acquire)) {
        const uint64_t missing = m_stormClockMissing.load(std::memory_order_relaxed);
        text += "; storm clock: source time";
        if (missing > 0)
            text += " (" + std::to_string(missing) + " events without source time)";
    }
    const uint32_t errors = m_errors.load(std::memory_order_relaxed);
    if (errors > 0)
        text += "; shadow error x" + std::to_string(errors);
    out = text;
    return true;
}

bool Shadow::BuildEvents(std::string& out) const
{
    const std::shared_ptr<VpIndicator::Indicator> indicator = std::atomic_load(&m_indicator);
    if (!indicator)
        return false;
    VpIndicator::Event events[VpIndicator::Indicator::kMinCapacity];
    const size_t n = indicator->Snapshot(events, VpIndicator::Indicator::kMinCapacity);
    std::string text = "era=" + std::to_string(indicator->Era()) +
        " capacity=" + std::to_string(indicator->Capacity()) +
        " ancient_below=" + std::to_string(indicator->AncientBelow()) +
        " premature_folds=" + std::to_string(indicator->PrematureFolds()) +
        " clamped=" + std::to_string(indicator->ClampedAdvances()) + "; ";
    for (size_t i = 0; i < n; ++i) {
        const VpIndicator::Event& e = events[i];
        if (i != 0)
            text += " | ";
        text += "#" + std::to_string(e.serial) + " seq=" + std::to_string(e.fromSeq) + " " +
            CounterToken(e.counter) + " " + Token(e.cause);
        if (e.detail != 0)
            text += " detail=" + DetailText(e.cause, e.detail);
        if (e.gapFrames != 0)
            text += " gap=" + std::to_string(e.gapFrames);
        text += " readers=";
        bool any = false;
        for (int r = 0; r < 64; ++r) {
            if (((e.actedReaders >> unsigned(r)) & 1u) == 0)
                continue;
            if (any)
                text += ",";
            text += indicator->ReaderName(r);
            any = true;
        }
        if (!any)
            text += "none";
    }
    out = text;
    return true;
}

const char* Shadow::CounterToken(VpIndicator::Counter c)
{
    switch (c) {
    case VpIndicator::kFull: return "full";
    case VpIndicator::kContinuity: return "continuity";
    case VpIndicator::kTiming: return "timing";
    case VpIndicator::kRebaseH: return "rebase_h";
    case VpIndicator::kRebaseV: return "rebase_v";
    default: return "other";
    }
}

std::string Shadow::DetailText(Cause cause, uint8_t detail)
{
    if (cause == Cause::StartAfterSourceChange)
        return Describe(static_cast<RefusalReason>(detail));
    return std::to_string(static_cast<unsigned>(detail));
}

std::string Shadow::Detail(Cause cause, uint8_t detail)
{
    std::string text = Describe(cause);
    if (detail != 0)
        text += "; " + DetailText(cause, detail);
    return text;
}

void Shadow::ResetSummary()
{
    m_lastFullValid.store(false, std::memory_order_relaxed);
    m_lastFullCause.store(0, std::memory_order_relaxed);
    m_lastFullDetail.store(0, std::memory_order_relaxed);
    m_lastFullTime.store(0.0, std::memory_order_relaxed);
    m_minorCount.store(0, std::memory_order_relaxed);
    m_timingCount.store(0, std::memory_order_relaxed);
    m_minorNext.store(0, std::memory_order_relaxed);
    for (size_t i = 0; i < kMinorRing; ++i)
        m_minorTimes[i].store(-1.0e30, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(m_stormMutex);
    m_storm = StormWindow();
    m_stormHeld = false;
    m_stormLastFull = 0.0;
    m_stormHistoryCount = 0;
    m_stormHistoryNext = 0;
}

uint32_t Shadow::MinorInWindow(double nowSeconds) const
{
    uint32_t n = 0;
    for (size_t i = 0; i < kMinorRing; ++i) {
        const double age = nowSeconds - m_minorTimes[i].load(std::memory_order_relaxed);
        if (age >= 0.0 && age <= kMinorWindowSeconds)
            ++n;
    }
    return n;
}

void Shadow::Log(const std::string& text) const
{
    const std::shared_ptr<const std::function<void(const std::string&)>> logger = std::atomic_load(&m_logger);
    if (!logger || !*logger)
        return;
    try {
        (*logger)(text);
    } catch (...) {
        m_errors.fetch_add(1, std::memory_order_relaxed);
    }
}

void Shadow::EmitEventLine(const Event& e, double nowSeconds)
{
    try {
        const char* level = e.level == Level::Full ? "full" : (e.level == Level::Minor ? "minor" : "timing");
        std::vector<VpEvent::Field> fields;
        fields.emplace_back("level", level);
        fields.emplace_back("cause", Token(e.cause));
        fields.emplace_back("seq", static_cast<uint64_t>(e.fromSeq));
        if (e.gapFrames != 0)
            fields.emplace_back("gap", static_cast<uint64_t>(e.gapFrames));
        if (e.detail != 0)
            fields.emplace_back("detail", static_cast<uint64_t>(e.detail));
        fields.emplace_back("mode", Driving() ? "on" : "shadow");
        const double tMs = nowSeconds * 1000.0;
        // The guard keeps the common no-sink case off the shared_ptr atomic (MSVC's global spinlock).
        const std::shared_ptr<const std::function<void(const std::string&)>> sink =
            m_hasEventSink.load(std::memory_order_acquire) ? std::atomic_load(&m_eventSink)
                                                            : std::shared_ptr<const std::function<void(const std::string&)>>();
        if (sink && *sink) {
            (*sink)(VpEvent::FormatRange(VpEvent::Kind::resync, tMs, fields.data(), fields.size()));
        }
        uint32_t suppressed = 0;
        if (!m_eventLimiter.Allow(VpEvent::Kind::resync, tMs, suppressed))
            return;
        if (suppressed != 0)
            fields.emplace_back("suppressed", static_cast<uint64_t>(suppressed));
        Log(VpEvent::FormatRange(VpEvent::Kind::resync, tMs, fields.data(), fields.size()));
    } catch (...) {
        m_errors.fetch_add(1, std::memory_order_relaxed);
    }
}

bool Shadow::StormHeldAtLocked(double seconds) const
{
    const StormEntry* best = nullptr;
    for (size_t k = 0; k < m_stormHistoryCount; ++k) {
        const StormEntry& h = m_stormHistory[(m_stormHistoryNext + kStormHistory - 1 - k) % kStormHistory];
        if (h.seconds <= seconds && (best == nullptr || h.seconds > best->seconds))
            best = &h;
    }
    return best != nullptr && best->held && (seconds - best->lastFull) < kStormReleaseSeconds;
}

double Shadow::StormNow(double nowSeconds) const
{
    return m_stormSourceTime.load(std::memory_order_acquire) ? m_stormClock.load(std::memory_order_relaxed) : nowSeconds;
}

double Shadow::StormTime(double nowSeconds, double sourceSeconds)
{
    if (!m_stormSourceTime.load(std::memory_order_acquire))
        return nowSeconds;
    if (sourceSeconds < 0.0 || !std::isfinite(sourceSeconds)) {
        m_stormClockMissing.fetch_add(1, std::memory_order_relaxed);
        return m_stormClock.load(std::memory_order_relaxed);
    }
    AdvanceStormClock(sourceSeconds);
    return sourceSeconds;
}

void Shadow::Record(VpIndicator::Indicator& indicator, const Event& e, double nowSeconds, double stormNow)
{
    VpIndicator::Counter counter = VpIndicator::kContinuity;
    const char* label = "MINOR";
    bool log = false;
    switch (e.level) {
    case Level::Full:
        counter = VpIndicator::kFull;
        label = "FULL";
        {
            std::lock_guard<std::mutex> lock(m_stormMutex);
            if (m_stormHeld && (stormNow - m_stormLastFull) >= kStormReleaseSeconds)
                m_stormHeld = false;   // 10 s with no FULL since the last: released before this one counts
            m_storm.Note(e.cause, stormNow);
            if (LevelOf(e.cause) == Level::Full && !ExcludedFromStorm(e.cause)) {
                m_stormLastFull = stormNow;
                if (m_storm.Engaged(stormNow))
                    m_stormHeld = true;
            }
            StormEntry& h = m_stormHistory[m_stormHistoryNext];
            h.seconds = stormNow;
            h.held = m_stormHeld;
            h.lastFull = m_stormLastFull;
            m_stormHistoryNext = (m_stormHistoryNext + 1) % kStormHistory;
            if (m_stormHistoryCount < kStormHistory)
                ++m_stormHistoryCount;
        }
        m_lastFullCause.store(static_cast<uint16_t>(e.cause), std::memory_order_relaxed);
        m_lastFullDetail.store(e.detail, std::memory_order_relaxed);
        m_lastFullTime.store(nowSeconds, std::memory_order_relaxed);
        m_lastFullValid.store(true, std::memory_order_release);
        log = true;
        break;
    case Level::Minor:
    {
        counter = VpIndicator::kContinuity;
        const uint32_t count = m_minorCount.fetch_add(1, std::memory_order_relaxed) + 1u;
        const uint32_t slot = m_minorNext.fetch_add(1, std::memory_order_relaxed);
        m_minorTimes[slot % kMinorRing].store(nowSeconds, std::memory_order_relaxed);
        log = count == 1 || IsPowerOfTwo(count);
        break;
    }
    case Level::Timing:
    {
        counter = VpIndicator::kTiming;
        label = "TIMING";
        const uint32_t count = m_timingCount.fetch_add(1, std::memory_order_relaxed) + 1u;
        log = count == 1 || IsPowerOfTwo(count);
        break;
    }
    default:
        return;
    }
    indicator.Advance(counter, e.cause, e.fromSeq, e.gapFrames, e.detail);
    EmitEventLine(e, nowSeconds);
    if (log) {
        std::string text = std::string(Driving() ? "Resync (on): " : "Resync (shadow): ") + label + " at seq " +
            std::to_string(e.fromSeq) + " (" + Detail(e.cause, e.detail);
        if (e.gapFrames != 0)
            text += "; gap " + std::to_string(e.gapFrames);
        text += ")";
        Log(text);
    }
}

// ---------------------------------------------------------------------------------------------
// ResyncInject
// ---------------------------------------------------------------------------------------------

constexpr size_t ResyncInject::kQueueMax;
constexpr int64_t ResyncInject::kMaxGap;
constexpr int64_t ResyncInject::kMaxRatePpm;
constexpr int64_t ResyncInject::kMaxStallMs;
constexpr int64_t ResyncInject::kMaxRpuLossFrames;
constexpr int64_t ResyncInject::kMaxSignalLossMs;
constexpr int64_t ResyncInject::kMaxOverflow;
constexpr size_t ResyncInject::kMaxScheduleEntries;
constexpr uint64_t ResyncInject::kMaxSeq;

ResyncInject::ResyncInject(Getter getter)
{
    const char* v = getter ? getter("VP_RESYNC_INJECT") : DefaultGetenv("VP_RESYNC_INJECT");
    m_armed = v != nullptr && std::strcmp(v, "1") == 0;
    if (!m_armed)
        return;   // unarmed: VP_RESYNC_SCHEDULE is not even read
    const char* path = getter ? getter("VP_RESYNC_SCHEDULE") : DefaultGetenv("VP_RESYNC_SCHEDULE");
    if (path != nullptr && *path != char(0)) {
        m_schedulePath = path;
        std::string err;
        if (!LoadScheduleFile(m_schedulePath, err))
            m_scheduleError = err;
    }
}

bool ResyncInject::LoadScheduleFile(const std::string& path, std::string& error)
{
    if (!m_armed) {
        error = "not armed";
        return false;
    }
    std::ifstream in(path.c_str(), std::ios::in | std::ios::binary);
    if (!in) {
        error = "cannot read the schedule file";
        return false;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return LoadSchedule(text, error);
}

std::string ResyncInject::StatusText() const
{
    if (!m_armed)
        return "";
    std::lock_guard<std::mutex> lock(m_schedMutex);
    if (!m_scheduleError.empty())
        return "resync injection armed; schedule " + m_schedulePath + " NOT loaded: " + m_scheduleError;
    if (!m_scheduleLoaded)
        return "resync injection armed";
    return "resync injection armed; schedule " + std::to_string(RemainingLocked()) + " of " +
        std::to_string(m_secEntries.size() + m_seqEntries.size()) + " pending, " +
        std::to_string(m_blocked) + " blocked by a full queue";
}

std::string ResyncInject::Invoke(const std::string& command, const std::string& args)
{
    if (!m_armed)
        return "not armed";
    if (command != "resync.inject")
        return "error: unknown command";
    Request req;
    const std::string err = ParseArgs(args, req);
    if (!err.empty())
        return err;
    if (!Enqueue(req))
        return "error: queue full";
    return "ok: queued " + std::string(KindName(req.kind));
}

bool ResyncInject::Poll(Request& out)
{
    if (!m_armed)
        return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_count == 0)
        return false;
    out = m_queue[m_head];
    m_head = (m_head + 1) % kQueueMax;
    --m_count;
    return true;
}

void ResyncInject::ApplyRate(int64_t ppm)
{
    if (!m_armed)
        return;
    if (ppm < -kMaxRatePpm) ppm = -kMaxRatePpm;
    if (ppm > kMaxRatePpm) ppm = kMaxRatePpm;
    m_ratePpm.store(ppm, std::memory_order_relaxed);
}

const char* ResyncInject::KindName(Kind k)
{
    switch (k) {
    case Kind::Seek: return "seek";
    case Kind::Reset: return "reset";
    case Kind::InPlace: return "inplace";
    case Kind::Rebuild: return "rebuild";
    case Kind::Gap: return "gap";
    case Kind::Rate: return "rate";
    case Kind::Stall: return "stall";
    case Kind::CaptureRestart: return "capture_restart";
    case Kind::DvSwitch: return "dv_switch";
    case Kind::RpuLoss: return "rpu_loss";
    case Kind::RpuReturn: return "rpu_return";
    case Kind::TunnelHandoff: return "tunnel_handoff";
    case Kind::SignalLoss: return "signal_loss";
    case Kind::SignalReturn: return "signal_return";
    case Kind::Minor: return "minor";
    case Kind::Full: return "full";
    case Kind::Overflow: return "overflow";
    }
    return "seek";
}

bool ResyncInject::LoadSchedule(const std::string& text, std::string& error)
{
    if (!m_armed) {
        error = "not armed";
        return false;
    }
    std::vector<Entry> sec, seq;
    uint64_t seed = 0;
    bool haveSeed = false;
    double lastSec = 0.0;
    uint64_t lastSeq = 0;
    size_t order = 0;
    uint32_t lineNo = 0;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos)
            eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        ++lineNo;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::vector<std::string> tok = Tokenize(line);
        if (tok.empty())
            continue;
        if (tok[0] == "seed") {
            if (haveSeed || order != 0 || tok.size() != 2 || !ParseU64(tok[1], seed)) {
                error = LineError(lineNo, haveSeed ? "duplicate seed" :
                    (order != 0 ? "seed must come before the first entry" : "bad seed"));
                return false;
            }
            haveSeed = true;
            continue;
        }
        if (tok[0] != "at" || tok.size() < 3) {
            error = LineError(lineNo, "expected 'at <time> <kind> [args]'");
            return false;
        }
        size_t k = 2;
        bool isSeq = false;
        double tSec = 0.0;
        uint64_t tSeq = 0;
        if (tok[1] == "seq") {
            isSeq = true;
            if (tok.size() < 4 || !ParseU64(tok[2], tSeq) || tSeq > kMaxSeq) {
                error = LineError(lineNo, "bad sequence number");
                return false;
            }
            k = 3;
        } else if (tok[1][0] == '#') {
            isSeq = true;
            if (!ParseU64(tok[1].substr(1), tSeq) || tSeq > kMaxSeq) {
                error = LineError(lineNo, "bad sequence number");
                return false;
            }
        } else if (!ParseSeconds(tok[1], tSec)) {
            error = LineError(lineNo, "bad time '" + tok[1] + "' (use <number>s, #<n> or seq <n>)");
            return false;
        }
        if (isSeq ? (!seq.empty() && tSeq < lastSeq) : (!sec.empty() && tSec < lastSec)) {
            error = LineError(lineNo, "time goes backwards within its clock");
            return false;
        }
        if (sec.size() + seq.size() >= kMaxScheduleEntries) {
            error = LineError(lineNo, "too many entries (max 100000)");
            return false;
        }
        std::string args;
        for (size_t i = k; i < tok.size(); ++i) {
            if (i > k)
                args += ' ';
            args += tok[i];
        }
        Entry e;
        e.order = order++;
        e.sec = tSec;
        e.seq = tSeq;
        const std::string err = ParseArgs(args, e.req);
        if (!err.empty()) {
            error = LineError(lineNo, err.compare(0, 7, "error: ") == 0 ? err.substr(7) : err);
            return false;
        }
        e.req.injected = true;
        e.req.line = lineNo;
        if (isSeq) {
            lastSeq = tSeq;
            seq.push_back(e);
        } else {
            lastSec = tSec;
            sec.push_back(e);
        }
    }
    std::lock_guard<std::mutex> lock(m_schedMutex);
    m_secEntries.swap(sec);
    m_seqEntries.swap(seq);
    m_secCursor = m_seqCursor = 0;
    m_seed = seed;
    m_blocked = 0;
    m_scheduleLoaded = true;
    error.clear();
    return true;
}

size_t ResyncInject::Release(double sourceSeconds, uint64_t seq)
{
    if (!m_armed)
        return 0;
    std::lock_guard<std::mutex> lock(m_schedMutex);
    size_t released = 0;
    for (;;) {
        const bool aDue = m_secCursor < m_secEntries.size() && m_secEntries[m_secCursor].sec <= sourceSeconds;
        const bool bDue = m_seqCursor < m_seqEntries.size() && m_seqEntries[m_seqCursor].seq <= seq;
        if (!aDue && !bDue)
            break;
        const bool useA = aDue && (!bDue || m_secEntries[m_secCursor].order < m_seqEntries[m_seqCursor].order);
        const Entry& e = useA ? m_secEntries[m_secCursor] : m_seqEntries[m_seqCursor];
        if (!Enqueue(e.req)) {
            size_t blocked = 0;
            for (size_t i = m_secCursor; i < m_secEntries.size() && m_secEntries[i].sec <= sourceSeconds; ++i)
                ++blocked;
            for (size_t i = m_seqCursor; i < m_seqEntries.size() && m_seqEntries[i].seq <= seq; ++i)
                ++blocked;
            m_blocked += blocked;
            break;
        }
        if (useA) ++m_secCursor;
        else ++m_seqCursor;
        ++released;
    }
    return released;
}

size_t ResyncInject::ScheduleRemaining() const
{
    std::lock_guard<std::mutex> lock(m_schedMutex);
    return RemainingLocked();
}

uint64_t ResyncInject::ScheduleBlocked() const
{
    std::lock_guard<std::mutex> lock(m_schedMutex);
    return m_blocked;
}

uint64_t ResyncInject::ScheduleSeed() const
{
    std::lock_guard<std::mutex> lock(m_schedMutex);
    return m_seed;
}

size_t ResyncInject::RemainingLocked() const
{
    return (m_secEntries.size() - m_secCursor) + (m_seqEntries.size() - m_seqCursor);
}

std::string ResyncInject::LineError(uint32_t line, const std::string& what)
{
    return "line " + std::to_string(line) + ": " + what;
}

std::vector<std::string> ResyncInject::Tokenize(const std::string& s)
{
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == ' ' || s[i] == '\t') {
            ++i;
            continue;
        }
        if (s[i] == '#') {
            const bool seqTime = out.size() == 1 && out[0] == "at" && i + 1 < s.size() &&
                s[i + 1] >= '0' && s[i + 1] <= '9';
            if (!seqTime)
                break;
        }
        const size_t start = i;
        while (i < s.size() && s[i] != ' ' && s[i] != '\t')
            ++i;
        out.push_back(s.substr(start, i - start));
    }
    return out;
}

bool ResyncInject::ParseU64(const std::string& s, uint64_t& out)
{
    if (s.empty() || s.size() > 20)
        return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9')
            return false;
        const uint64_t d = static_cast<uint64_t>(c - '0');
        if (v > (UINT64_MAX - d) / 10u)
            return false;
        v = v * 10u + d;
    }
    out = v;
    return true;
}

bool ResyncInject::ParseSeconds(const std::string& s, double& out)
{
    if (s.size() < 2 || s.back() != 's')
        return false;
    const std::string n = s.substr(0, s.size() - 1);
    const size_t dot = n.find('.');
    const std::string ip = dot == std::string::npos ? n : n.substr(0, dot);
    const std::string fp = dot == std::string::npos ? std::string() : n.substr(dot + 1);
    if (ip.empty() || ip.size() > 9 || (dot != std::string::npos && (fp.empty() || fp.size() > 6)))
        return false;
    uint64_t whole = 0, frac = 0, scale = 1;
    if (!ParseU64(ip, whole))
        return false;
    if (!fp.empty()) {
        if (!ParseU64(fp, frac))
            return false;
        for (size_t i = 0; i < fp.size(); ++i)
            scale *= 10u;
    }
    out = static_cast<double>(whole) + static_cast<double>(frac) / static_cast<double>(scale);
    return true;
}

std::string ResyncInject::ParseArgs(const std::string& args, Request& req)
{
    std::string kindText, numText, extra;
    if (!Split(args, kindText, numText, extra))
        return "error: missing kind";
    if (!extra.empty())
        return "error: too many arguments";
    enum class Arg { None, Number, OptNumber, Word } arg = Arg::None;
    if (kindText == "seek") req.kind = Kind::Seek;
    else if (kindText == "reset") req.kind = Kind::Reset;
    else if (kindText == "inplace") req.kind = Kind::InPlace;
    else if (kindText == "rebuild") req.kind = Kind::Rebuild;
    else if (kindText == "capture_restart") req.kind = Kind::CaptureRestart;
    else if (kindText == "rpu_return") req.kind = Kind::RpuReturn;
    else if (kindText == "tunnel_handoff") req.kind = Kind::TunnelHandoff;
    else if (kindText == "signal_return") req.kind = Kind::SignalReturn;
    else if (kindText == "full") req.kind = Kind::Full;
    else if (kindText == "gap") {
        req.kind = Kind::Gap;
        arg = Arg::Number;
    }
    else if (kindText == "rate") {
        req.kind = Kind::Rate;
        arg = Arg::Number;
    }
    else if (kindText == "stall") {
        req.kind = Kind::Stall;
        arg = Arg::Number;
    }
    else if (kindText == "rpu_loss") {
        req.kind = Kind::RpuLoss;
        arg = Arg::Number;
    }
    else if (kindText == "signal_loss") {
        req.kind = Kind::SignalLoss;
        arg = Arg::Number;
    }
    else if (kindText == "overflow") {
        req.kind = Kind::Overflow;
        arg = Arg::Number;
    }
    else if (kindText == "minor") {
        req.kind = Kind::Minor;
        arg = Arg::OptNumber;
    }
    else if (kindText == "dv_switch") {
        req.kind = Kind::DvSwitch;
        arg = Arg::Word;
    }
    else
        return "error: unknown kind '" + kindText + "'";
    req.value = 0;

    if (arg == Arg::Word) {
        if (numText.empty())
            return "error: dv_switch needs a target (tunnel|lldv|hdr10|sdr)";
        if (numText == "tunnel") req.value = static_cast<int64_t>(DvTarget::Tunnel);
        else if (numText == "lldv") req.value = static_cast<int64_t>(DvTarget::Lldv);
        else if (numText == "hdr10") req.value = static_cast<int64_t>(DvTarget::Hdr10);
        else if (numText == "sdr") req.value = static_cast<int64_t>(DvTarget::Sdr);
        else
            return "error: bad dv target '" + numText + "' (tunnel|lldv|hdr10|sdr)";
    } else if (arg != Arg::None && !(arg == Arg::OptNumber && numText.empty())) {
        if (numText.empty())
            return "error: " + kindText + " needs a number";
        int64_t n = 0;
        if (!ParseInt(numText, n))
            return "error: bad number '" + numText + "'";
        if (req.kind == Kind::Rate) {
            if (n < -kMaxRatePpm || n > kMaxRatePpm)
                return "error: rate ppm out of range (+-1000000)";
        } else if (n <= 0) {
            return "error: " + kindText + " must be a positive integer";
        } else if ((req.kind == Kind::Gap || req.kind == Kind::Minor) && n > kMaxGap) {
            return "error: " + kindText + " out of range (max 1000)";
        } else if (req.kind == Kind::Stall && n > kMaxStallMs) {
            return "error: stall out of range (max 60000 ms)";
        } else if (req.kind == Kind::RpuLoss && n > kMaxRpuLossFrames) {
            return "error: rpu_loss out of range (max 100000 frames)";
        } else if (req.kind == Kind::SignalLoss && n > kMaxSignalLossMs) {
            return "error: signal_loss out of range (max 600000 ms)";
        } else if (req.kind == Kind::Overflow && n > kMaxOverflow) {
            return "error: overflow out of range (max 1000)";
        }
        req.value = n;
    } else if (!numText.empty()) {
        return "error: " + kindText + " takes no number";
    }
    return std::string();
}

void ResyncInject::AddSaturating(std::atomic<uint32_t>& a, uint32_t n)
{
    uint32_t cur = a.load(std::memory_order_relaxed);
    for (;;) {
        const uint32_t next = (UINT32_MAX - cur < n) ? UINT32_MAX : cur + n;
        if (a.compare_exchange_weak(cur, next, std::memory_order_relaxed))
            return;
    }
}

bool ResyncInject::Enqueue(const Request& req)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_count >= kQueueMax)
            return false;
        m_queue[(m_head + m_count) % kQueueMax] = req;
        ++m_count;
    }
    switch (req.kind) {
    case Kind::Gap:
        AddSaturating(m_gap, static_cast<uint32_t>(req.value));
        break;
    case Kind::Rate:
        ApplyRate(req.value);
        break;
    case Kind::Stall:
        m_stallMs.store(static_cast<uint32_t>(req.value), std::memory_order_relaxed);
        break;
    case Kind::DvSwitch:
        m_dvSwitch.store(static_cast<int32_t>(req.value), std::memory_order_relaxed);
        break;
    case Kind::RpuLoss:
        AddSaturating(m_rpuLoss, static_cast<uint32_t>(req.value));
        break;
    case Kind::RpuReturn:
        m_rpuLoss.store(0, std::memory_order_relaxed);
        m_rpuReturn.store(true, std::memory_order_relaxed);
        break;
    case Kind::TunnelHandoff:
        m_handoff.store(true, std::memory_order_relaxed);
        break;
    case Kind::SignalLoss:
        m_signalLossMs.store(static_cast<uint32_t>(req.value), std::memory_order_relaxed);
        break;
    case Kind::SignalReturn:
        m_signalLossMs.store(0, std::memory_order_relaxed);
        m_signalReturn.store(true, std::memory_order_relaxed);
        break;
    case Kind::Overflow:
        AddSaturating(m_overflow, static_cast<uint32_t>(req.value));
        break;
    default:
        break;
    }
    return true;
}

const char* ResyncInject::DefaultGetenv(const char* name)
{
    static thread_local std::string buffer;
    buffer.clear();
#ifdef _MSC_VER
    char* v = nullptr;
    size_t len = 0;
    if (_dupenv_s(&v, &len, name) != 0 || v == nullptr)
        return nullptr;
    buffer = v;
    std::free(v);
    return buffer.c_str();
#else
    const char* v = std::getenv(name);
    if (v == nullptr)
        return nullptr;
    buffer = v;
    return buffer.c_str();
#endif
}

bool ResyncInject::Split(const std::string& s, std::string& a, std::string& b, std::string& rest)
{
    size_t i = 0;
    auto token = [&](std::string& out) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
            ++i;
        const size_t start = i;
        while (i < s.size() && s[i] != ' ' && s[i] != '\t')
            ++i;
        out = s.substr(start, i - start);
    };
    token(a);
    token(b);
    token(rest);
    return !a.empty();
}

bool ResyncInject::ParseInt(const std::string& s, int64_t& out)
{
    size_t i = 0;
    bool negative = false;
    if (i < s.size() && s[i] == '-') {
        negative = true;
        ++i;
    }
    if (i >= s.size() || s.size() - i > 9)
        return false;
    int64_t v = 0;
    for (; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        v = v * 10 + (s[i] - '0');
    }
    out = negative ? -v : v;
    return true;
}

// ---------------------------------------------------------------------------------------------
// ResyncEventMetrics
// ---------------------------------------------------------------------------------------------

constexpr size_t EventMetrics::kPendingMax;
constexpr size_t EventMetrics::kReadersMax;
constexpr double EventMetrics::kDefaultAbandonSeconds;

void EventMetrics::SetSink(Sink sink)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_sink = std::move(sink);
}

void EventMetrics::SetClock(std::function<double()> clock)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_clock = std::move(clock);
}

void EventMetrics::SetFrameRate(double framesPerSecond)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_fps = framesPerSecond > 0.0 ? framesPerSecond : 0.0;
}

void EventMetrics::SetAbandonSeconds(double seconds)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_abandonSeconds = seconds > 0.0 ? seconds : kDefaultAbandonSeconds;
}

void EventMetrics::SetMaxSettleFrames(uint32_t frames)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_maxFramesOverride = frames;
}

void EventMetrics::SetVectorsRequired(bool required)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_vectorsRequired = required;
}

int EventMetrics::AddReader(const char* name)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (name == nullptr || *name == '\0' || m_readerCount >= kReadersMax)
        return -1;
    for (size_t i = 0; i < m_readerCount; ++i)
        if (m_readers[i] == name)
            return -1;
    m_readers[m_readerCount] = name;
    return static_cast<int>(m_readerCount++);
}

std::string EventMetrics::DueReadersText() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::string s;
    for (size_t i = 0; i < m_readerCount; ++i) {
        if (i)
            s += ',';
        s += m_readers[i];
    }
    return s;
}

void EventMetrics::AppendResyncExtras(std::vector<VpEvent::Field>& fields, bool injected, const std::string& readers)
{
    fields.emplace_back("injected", injected ? 1 : 0);
    if (!readers.empty())
        fields.emplace_back("readers", readers);
}

void EventMetrics::OnEvent(uint64_t seq, Level level, Cause cause, uint32_t gapFrames, bool injected, bool touchesPulldown)
{
    (void)gapFrames;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (level == Level::Minor) {
        ++m_minor;
        return;
    }
    if (level == Level::Timing) {
        ++m_timing;
        return;
    }
    if (level != Level::Full)
        return;
    ++m_fullSeen;
    if (m_pendingCount >= kPendingMax) {
        ++m_overflowed;
        return;
    }
    Pending& p = m_pending[m_pendingCount++];
    p = Pending();
    p.seq = seq;
    p.cause = cause;
    p.injected = injected;
    p.due = DueMaskLocked();
    p.vectorsOk = !m_vectorsRequired;
    p.relockNeeded = touchesPulldown || m_relockPending;
    p.relockDone = !p.relockNeeded;
    ++m_tracked;
}

void EventMetrics::OnSealed(const std::shared_ptr<VpIndicator::Indicator>& ind, uint64_t seq, VpIndicator::CounterMask changed,
                            double sourceMs)
{
    (void)changed;
    std::vector<std::string> lines;
    Sink sink;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!ind) {
            ++m_noIndicator;
            return;
        }
        m_lastSourceMs = sourceMs;
        ++m_sealedFrames;
        if (!m_haveSealed || seq > m_lastSealedSeq)
            m_lastSealedSeq = seq;
        m_haveSealed = true;
        const uint32_t maxFrames = MaxSettleFramesLocked();
        size_t out = 0;
        for (size_t i = 0; i < m_pendingCount; ++i) {
            Pending& p = m_pending[i];
            bool done = false;
            if (seq >= p.seq) {
                if (!p.started) {
                    p.started = true;
                    p.startMs = sourceMs;
                    p.frames = 0;
                } else {
                    ++p.frames;
                }
                if (IsSettledLocked(p)) {
                    done = true;
                    Finish(p, sourceMs, false, lines);
                } else if (maxFrames != 0 && p.frames >= maxFrames) {
                    done = true;
                    Finish(p, sourceMs, true, lines);
                }
            }
            if (!done)
                m_pending[out++] = p;
        }
        m_pendingCount = out;
        sink = m_sink;
    }
    if (sink)
        for (const std::string& l : lines)
            sink(l);
}

void EventMetrics::OnReaderAct(const char* name, uint64_t seq)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const int idx = ReaderIndexLocked(name);
    if (idx < 0) {
        ++m_unknownReaderActs;
        return;
    }
    for (size_t i = 0; i < m_pendingCount; ++i)
        if (m_pending[i].seq <= seq)
            m_pending[i].acted |= 1u << static_cast<unsigned>(idx);
}

void EventMetrics::OnVectorsValid(bool valid)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_vectorsValid = valid;
    for (size_t i = 0; i < m_pendingCount; ++i) {
        Pending& p = m_pending[i];
        if (!valid)
            p.vectorsOk = false;
        else if (m_haveSealed && p.seq <= m_lastSealedSeq)
            p.vectorsOk = true;
    }
}

void EventMetrics::OnRelock(bool done)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_relockPending = !done;
    for (size_t i = 0; i < m_pendingCount; ++i) {
        Pending& p = m_pending[i];
        if (!done) {
            p.relockNeeded = true;
            p.relockDone = false;
        } else if (p.relockNeeded && !p.relockDone) {
            p.relockDone = true;
            p.relockFrames = p.started ? p.frames : 0;
        }
    }
}

size_t EventMetrics::PendingCount() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_pendingCount;
}

uint32_t EventMetrics::MaxSettleFrames() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return MaxSettleFramesLocked();
}

EventMetrics::Settle EventMetrics::LastSettle() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_last;
}

std::string EventMetrics::StatusText() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::string s = "resync settle: " + std::to_string(m_tracked) + " FULL tracked, " + std::to_string(m_settled) +
        " settled, " + std::to_string(m_unsettled) + " unsettled, " + std::to_string(m_pendingCount) + " pending";
    s += "; " + std::to_string(m_minor) + " minor and " + std::to_string(m_timing) + " timing counted";
    if (m_overflowed != 0)
        s += "; " + std::to_string(m_overflowed) + " FULL not tracked (pending ring of " +
            std::to_string(kPendingMax) + " full)";
    if (m_unattributedDrops != 0 || m_unattributedRepeats != 0)
        s += "; " + std::to_string(m_unattributedDrops) + " drops and " + std::to_string(m_unattributedRepeats) +
            " repeats outside any tracked event";
    if (m_unknownReaderActs != 0)
        s += "; " + std::to_string(m_unknownReaderActs) + " acts from unregistered readers";
    const uint32_t maxFrames = MaxSettleFramesLocked();
    if (maxFrames == 0)
        s += "; no abandon bound (source frame rate not measured)";
    else
        s += "; abandon after " + std::to_string(maxFrames) + " frames";
    if (m_haveLast)
        s += "; last seq " + std::to_string(m_last.seq) + (m_last.abandoned ? " UNSETTLED after " : " settled in ") +
            std::to_string(m_last.settleFrames) + " frames";
    return s;
}

uint64_t EventMetrics::Read(const uint64_t& v) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return v;
}

uint32_t EventMetrics::DueMaskLocked() const
{
    return m_readerCount >= 32 ? 0xFFFFFFFFu : ((1u << static_cast<unsigned>(m_readerCount)) - 1u);
}

int EventMetrics::ReaderIndexLocked(const char* name) const
{
    if (name == nullptr)
        return -1;
    for (size_t i = 0; i < m_readerCount; ++i)
        if (m_readers[i] == name)
            return static_cast<int>(i);
    return -1;
}

uint32_t EventMetrics::MaxSettleFramesLocked() const
{
    if (m_maxFramesOverride != 0)
        return m_maxFramesOverride;
    if (m_fps <= 0.0)
        return 0;
    const double f = m_abandonSeconds * m_fps;
    if (f >= 4294967295.0)
        return 4294967295u;
    uint32_t whole = static_cast<uint32_t>(f);
    if (static_cast<double>(whole) < f)
        ++whole;   // round up
    return whole == 0 ? 1u : whole;
}

bool EventMetrics::IsSettledLocked(const Pending& p) const
{
    return (p.acted & p.due) == p.due && (p.vectorsOk || !m_vectorsRequired) && p.relockDone;
}

void EventMetrics::Attribute(uint64_t seq, bool drop)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (size_t i = m_pendingCount; i-- > 0;) {
        if (m_pending[i].seq <= seq) {
            if (drop) ++m_pending[i].drops;
            else ++m_pending[i].repeats;
            return;
        }
    }
    if (drop) ++m_unattributedDrops;
    else ++m_unattributedRepeats;
}

void EventMetrics::Finish(const Pending& p, double sourceMs, bool abandoned, std::vector<std::string>& lines)
{
    Settle s;
    s.seq = p.seq;
    s.settleMs = sourceMs > p.startMs ? sourceMs - p.startMs : 0.0;
    s.settleFrames = p.frames;
    s.drops = p.drops;
    s.repeats = p.repeats;
    s.cause = p.cause;
    s.abandoned = abandoned;
    if (!p.relockNeeded)
        s.relock = "na";
    else
        s.relock = p.relockDone ? "yes" : "no";
    s.relockFrames = (p.relockNeeded && p.relockDone) ? p.relockFrames : 0;
    s.vectorsValid = !abandoned && (p.vectorsOk || !m_vectorsRequired);
    if (abandoned)
        ++m_unsettled;
    else
        ++m_settled;
    m_last = s;
    m_haveLast = true;
    const VpEvent::Field fields[] = {
        { "seq", s.seq },
        { "settle_ms", s.settleMs },
        { "settle_frames", static_cast<uint64_t>(s.settleFrames) },
        { "drops", static_cast<uint64_t>(s.drops) },
        { "repeats", static_cast<uint64_t>(s.repeats) },
        { "relock", s.relock },
        { "relock_frames", static_cast<uint64_t>(s.relockFrames) },
        { "vectors", s.vectorsValid ? "valid" : "invalid" },
        { "cause", Token(s.cause) },
    };
    lines.push_back(VpEvent::FormatRange(VpEvent::Kind::resync_settle, NowLocked(), fields,
                                         sizeof(fields) / sizeof(fields[0]), sizeof(fields) / sizeof(fields[0]) - 1));
}

} // namespace VpResync

namespace VpDvResync {

// ---------------------------------------------------------------------------------------------
// DvResyncReader
// ---------------------------------------------------------------------------------------------

constexpr const char* Reader::kName;

const ReaderSpec& Spec()
{
    using namespace VpIndicator;
    static const ReaderSpec spec = {
        "dv-metadata",
        Bit(kFull) | Bit(kContinuity) | Bit(kSettingsOutput),
        [] {
            std::array<Policy, kCounterCount> p{};
            p[kFull] = Policy::Relatch;
            p[kContinuity] = Policy::Hold;
            p[kSettingsOutput] = Policy::Relatch;
            return p;
        }() };
    return spec;
}

void Reader::SetHooks(Hook onRelatch, Hook onHold)
{
    m_onRelatch = std::move(onRelatch);
    m_onHold = std::move(onHold);
}

void Reader::RegisterOn(const std::shared_ptr<VpIndicator::Indicator>& indicator)
{
    if (!indicator)
        return;
    if (indicator == m_keepAlive)
        return;
    m_keepAlive = indicator;
    RegisterOn(*indicator);
}

void Reader::RegisterOn(VpIndicator::Indicator& indicator)
{
    if (m_haveKey && m_keyAddress == &indicator && m_keyEra == indicator.Era())
        return;
    m_haveKey = true;
    m_keyAddress = &indicator;
    m_keyEra = indicator.Era();
    m_latched = false;
    m_haveAct = false;
    m_lastActSeq = 0;
    m_latchBaseline = indicator.LatchBaseline();
    ++m_eras;
    const ReaderSpec& spec = Spec();
    VpIndicator::Indicator* ind = &indicator;
    m_id = indicator.Register(spec.name, spec.reads, spec.policies,
        [this, ind](const VpIndicator::Indicator::Change& c) { OnChange(*ind, c); });
}

Reader::Pending Reader::Take()
{
    const Pending p = m_pending;
    m_pending = Pending();
    return p;
}

std::string Reader::StatusText() const
{
    std::string s = "dv-metadata reader: ";
    if (m_id < 0 && m_haveKey)
        return s + "NOT registered (the Indicator refused it: already observed); metadata is never relatched on resync";
    if (!m_haveKey)
        return s + "not registered";
    return s + std::to_string(m_relatches) + " relatches, " + std::to_string(m_holds) + " holds, " +
        std::to_string(m_eras) + " era(s)";
}

void Reader::OnChange(const VpIndicator::Indicator& ind, const VpIndicator::Indicator::Change& c)
{
    ++m_calls;
    CounterMask rel = c.relevant;
    if (!m_latched) {
        m_latched = true;
        rel &= VpIndicator::ChangedSinceLatch(ind, m_latchBaseline, c.seq);
    }
    if (rel == 0)
        return;
    if (m_haveAct && c.seq <= m_lastActSeq) {
        ++m_duplicates;
        return;
    }
    m_haveAct = true;
    m_lastActSeq = c.seq;
    Act act;
    act.seq = c.seq;
    act.counters = rel;
    // A FULL (or an output settings change) relatches; a continuity-only change holds.
    if ((rel & (Bit(VpIndicator::kFull) | Bit(VpIndicator::kSettingsOutput))) != 0) {
        act.action = Action::Relatch;
        ++m_relatches;
        m_pending.relatch = true;
        ++m_pending.relatches;
    } else {
        act.action = Action::Hold;
        ++m_holds;
        m_pending.hold = true;
        ++m_pending.holds;
    }
    m_pending.seq = c.seq;
    m_pending.counters |= rel;
    const Hook& hook = act.action == Action::Relatch ? m_onRelatch : m_onHold;
    if (hook)
        hook(act);
    if (m_observer)
        m_observer(kName, c.seq);
}

const char* ModeName(Mode m)
{
    switch (m) {
    case Mode::Tunnel: return "tunnel";
    case Mode::Lldv: return "lldv";
    case Mode::Hdr10: return "hdr10";
    case Mode::Sdr: return "sdr";
    }
    return "tunnel";
}

} // namespace VpDvResync
