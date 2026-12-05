// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/Indicator.h>
#include <VP-V/core/ResyncCause.h>

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>

// The Dolby Vision metadata family as a reader of the central Indicator (item 16). ONE reader,
// "dv-metadata", registered by a FrameSeal provider (RegisterOn) and called on the render thread at the
// seal of the frame that carries the change:
//
//   F  (FULL)            Relatch  drop the held RPU / L8 metadata and the tunnel detection; both are
//                                 re-learned from the next valid picture. The HDR inference epoch is KEPT:
//                                 a resync is not a signal epoch (HdrInference decides that itself).
//   M  (continuity)      Hold     MINOR: keep the last valid metadata; nothing is dropped
//   settings[output]     Relatch  an output-affecting settings change re-derives what the metadata feeds
//   timing / others                not read: ignored
//
// Like Drive's and the motion readers, it LATCHES on its first observe after a registration (a new
// Indicator era, or a re-registration): the Indicator reports every counter then, and the reader acts
// only on what changed AT that frame, never on the era's history, so a new era does not apply a spurious
// FULL. It acts exactly once per carrying frame (a repeated callback for the same or an older frame is
// counted in Duplicates() and ignored).
//
// The reader is generic: the host binds hooks (OnRelatch, OnHold) to its DV holders and/or takes the
// pending flags with Take(). In production the formatter's held DM is dropped on the conversion thread by
// VpvDvTunnelSession::EnsureFormatterLocked at the queue-generation boundary (not by this reader); the
// render-thread relatch (DvHostStage::OnDvResyncRelatch) resets only the renderer's DV state.
//
// C++14. Render thread only (callbacks, Take, counters). The Reader must outlive the
// Indicator's callbacks (they hold its address).
namespace VpDvResync {

using VpIndicator::Bit;
using VpIndicator::CounterMask;
using VpIndicator::Policy;

struct ReaderSpec {
    const char* name;
    CounterMask reads;
    std::array<Policy, VpIndicator::kCounterCount> policies;
};

const ReaderSpec& Spec();

class Reader {
public:
    static constexpr const char* kName = "dv-metadata";

    enum class Action : uint8_t { None, Relatch, Hold };

    struct Act {
        uint64_t seq = 0;            // the carrying frame
        CounterMask counters = 0;    // the relevant counters that changed AT that frame
        Action action = Action::None;
    };
    using Hook = std::function<void(const Act&)>;

    // What the host takes at its apply point (cleared by Take).
    struct Pending {
        bool relatch = false;
        bool hold = false;
        uint64_t seq = 0;            // the newest carrying frame
        CounterMask counters = 0;
        uint32_t relatches = 0;      // acts since the last Take
        uint32_t holds = 0;
    };

    Reader() = default;
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    // Host setup: called inside the callback, on the render thread, at the seal of the carrying frame.
    void SetHooks(Hook onRelatch, Hook onHold);
    // Told about every act (name, carrying seq): feeds ResyncEventMetrics::OnReaderAct.
    void SetActObserver(std::function<void(const char*, uint64_t)> observer) { m_observer = std::move(observer); }

    // FrameSeal provider entry (before the Indicator's first Observe). A no-op for the Indicator already
    // registered; a different Indicator is a NEW ERA: the latch re-arms. Pending flags the host has not
    // taken yet are KEPT (a relatch owed from the old era is still owed).
    // An Indicator that refused the registration (already observed) leaves ReaderId() == -1, never acts,
    // and says so in StatusText.
    void RegisterOn(const std::shared_ptr<VpIndicator::Indicator>& indicator);
    void RegisterOn(VpIndicator::Indicator& indicator);

    // The flags the reader set since the last Take (then cleared).
    Pending Take();
    const Pending& Peek() const { return m_pending; }

    int ReaderId() const { return m_id; }
    uint64_t Calls() const { return m_calls; }            // all callbacks, including the latching one
    uint64_t Relatches() const { return m_relatches; }
    uint64_t Holds() const { return m_holds; }
    uint64_t Duplicates() const { return m_duplicates; }
    uint32_t Eras() const { return m_eras; }

    std::string StatusText() const;

private:
    void OnChange(const VpIndicator::Indicator& ind, const VpIndicator::Indicator::Change& c);

    Hook m_onRelatch;
    Hook m_onHold;
    std::function<void(const char*, uint64_t)> m_observer;
    std::shared_ptr<VpIndicator::Indicator> m_keepAlive;
    bool m_haveKey = false;
    const VpIndicator::Indicator* m_keyAddress = nullptr;
    uint32_t m_keyEra = 0;
    uint64_t m_latchBaseline = 0;
    int m_id = -1;
    bool m_latched = false;
    bool m_haveAct = false;
    uint64_t m_lastActSeq = 0;
    Pending m_pending;
    uint64_t m_calls = 0;
    uint64_t m_relatches = 0;
    uint64_t m_holds = 0;
    uint64_t m_duplicates = 0;
    uint32_t m_eras = 0;
};

} // namespace VpDvResync
