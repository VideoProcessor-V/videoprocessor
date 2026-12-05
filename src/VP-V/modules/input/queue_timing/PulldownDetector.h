// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Pulldown detection (owner 2026-10-14; off by default): film carried inside a
// faster signal by repeating whole frames, in ANY combination of rates - no
// rate, cadence or resolution is fixed (owner: everything general). Examples:
// 24p in 60 Hz (2:3), 24p in 30 Hz (one repeat in five, as Crave and the Apple
// TV at 30 Hz sometimes send), 30p in 60, 25p in 50, 24p in 50 (2:2...2:3),
// 25p in 60, 24p or 30p in 120. The capture marks each frame that repeats the
// previous one (a sampled-row signature: near-exact, see Signature); this finds the shortest cycle the repeats follow,
// locks onto it, says which frames are only repeats (not queued) and gives the
// unique frames an even film clock: film rate = signal rate x new / cycle.
//
// Guarding against a wrong lock (owner: "very much guard against incorrect
// activation"), none of it tied to a rate. A lock needs ALL of:
//  - the cycle repeating exactly, with no exception, for at least two seconds
//    and at least three whole cycles;
//  - the repeats spread evenly, as real pulldown does: every picture held for
//    the same number of frames, or one more;
//  - at least one new and one repeated frame in the cycle;
//  - a film rate of at least 15 fps (so animation drawn on twos or threes and
//    held stills are never taken for film).
// While locked, a new picture where the cycle has a repeat (a subtitle or
// menu drawn by the source device, which changes on any signal frame) is
// shown at once as an update of the same film frame: it does not advance the
// film clock and is not paired for motion (owner 2026-10-14, option b). Only
// sustained contradictions - three within one second, as video after film
// gives - a gap or the signal rate moving more than 0.5% drop the lock; the
// next lock needs a fresh two seconds. Even a wrong lock never drops a new
// picture: only near-exact repeats (equal sampled-row signature) are ever skipped.
// Limit (CP-1): the signature reads a fixed number of evenly spaced rows, so a thin change that falls between the sampled
// rows (a small overlay on an expected-repeat slot) is not seen and that frame can be dropped as a repeat while locked.
//
// Audit 2026-10-16 (docs/audit/pulldown-review-2026-10-16.md), each behind a
// Settings switch, on by default, the old behaviour available:
//  - D4: a counted capture miss of at most one cycle advances the phase and
//    keeps the lock, verified over the next cycle (a contradiction in it
//    drops the lock); an uncounted or longer gap still resets.
//  - D3: a phase shift (an edited telecine, pause and restart, a 23.976-in-60
//    slip) re-phases in place: from a contradiction on, the rotations of the
//    locked pattern that match every frame since are followed; while the
//    locked phase is contradicted the frames are decided by those rotations
//    (only near-exact repeats dropped), and after one full cycle with exactly one
//    rotation left it is adopted - the lock and film clock continue, no 2 s
//    relock. A contradiction in the next cycle drops the lock.
//  - D1: every lock change (gained, lost, restarted, re-phased) and every
//    counted miss leaves a pending discontinuity until ConsumeDiscontinuity()
//    - the renderer consumes it on the next KEPT frame, so a change on a
//    dropped repeat still breaks the motion pair.
//  - D2: FilmToSignalRatio() for resolving a time-based queue target at the
//    film rate while locked.
// Pure logic: no GPU, no capture types.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace Pulldown
{
	// A cheap content signature of a frame: a hash of evenly spaced rows (sampleRows of them, default 64). HDMI
	// delivers a repeated frame bit for bit, so equal signatures are a near-exact repeat; a new picture (grain, noise,
	// motion) changes the sampled rows. Not a full-frame compare: a thin change between the sampled rows (a small
	// overlay) leaves the signature equal, and on an expected-repeat slot of a lock that frame can be dropped.
	uint64_t Signature(const void* data, size_t rowBytes, size_t height, size_t sampleRows = 64);

	// The lowest film rate a lock may imply: below it, repeats are artistic
	// (animation on twos, held frames), not a carrier's pulldown.
	constexpr double kMinFilmHz = 15.0;
	// Hunt 2 (cadence_class_fixes, 06-interp H1): the floor is exclusive, with a
	// relative margin wider than the 1000/1001 family (0.1%) and the measured
	// signal rate's noise, so 30p drawn on twos (15.000 at 60 Hz, 14.985 at
	// 59.94, and either side of 15 on a wobbling measured 60) never locks,
	// whatever the signal rate. Film rates from 16 fps up are untouched.
	constexpr double kFilmFloorMargin = 0.01;
	inline bool AboveFilmFloor(double filmHz, bool exclusive)
	{
		return exclusive ? filmHz > kMinFilmHz * (1.0 + kFilmFloorMargin) : filmHz >= kMinFilmHz;
	}

	// Real pulldown holds every picture for floor(cycle / new) or
	// ceil(cycle / new) frames. `pattern` is one cycle, 'N' new, 'R' repeat.
	bool IsEvenPattern(const std::string& pattern);

	// Real-footage suite 2026-10-18 (cadence_class_fixes): a carrier's pulldown - any rate
	// conversion by timestamps - spreads the new pictures as evenly as the cycle allows.
	bool IsMaximallyEvenPattern(const std::string& pattern);

	struct Decision
	{
		bool drop = false;        // an expected repeat that is a repeat: not queued
		bool locked = false;
		bool relocked = false;    // the lock (and its clock) started at this frame
		bool update = false;      // a new picture on a repeat slot: the same film frame, updated
		double filmHz = 0.0;      // the content rate when locked
		int cycle = 0;            // frames in the cycle
		int unique = 0;           // new pictures in the cycle
		uint64_t filmIndex = 0;   // counts kept frames while locked (the even clock)
		// Audit 2026-10-16 (D1/D3).
		bool lockChanged = false;   // the lock was gained, lost, restarted or re-phased at this frame
		bool rephased = false;      // the phase moved at this frame; lock and film clock continue (D3)
		bool discontinuity = false; // a lock change or counted miss is pending (ConsumeDiscontinuity)
		// Audit 2026-10-16: how late this kept frame's slot shows its film
		// frame against the earliest new slot of the cycle, and the most of
		// any new slot, in seconds (0 with cadenceAwareClock off): FilmClock.
		double cadenceLateness = 0.0;
		double cadenceLatenessMax = 0.0;
		// Hunt 2 (cadence_class_fixes, 06-interp M1): the locked phase failed while a
		// re-phase is being tracked, so this frame's slot (and lateness) is unknown;
		// with trackingLatenessMax its lateness is reported as the most (it cannot
		// raise the FilmClock's anchor).
		bool phaseUncertain = false;
	};

	// Behaviour fixes of the audit 2026-10-16, switchable (owner rule); off
	// gives the 2026-10-14 behaviour.
	struct Settings
	{
		bool keepLockAcrossMisses = true;   // D4: a counted miss <= one cycle keeps the lock
		bool rephaseInPlace = true;         // D3: a phase shift re-phases instead of unlocking
		bool cadenceAwareClock = true;      // Decision::cadenceLateness for an even FilmClock at long cycles
		// Hunt 2 (cadence_class_fixes, 06-interp), on by default; off = the behaviour before.
		bool exclusiveFilmFloor = true;     // H1: the 15 fps floor is exclusive with a relative margin
		bool trackingLatenessMax = true;    // M1: while the locked phase is contradicted, lateness = the most
		bool retryNeedsFailure = true;      // L3: a retry unlocks only when the locked phase failed again
		// Real-footage suite 2026-10-18 (cadence_class_fixes): a lock needs a maximally even pattern.
		bool maximallyEvenPattern = true;
	};

	// "23.976p film in 59.940 Hz (2 new of 5)".
	std::string Describe(double filmHz, double signalHz, int unique, int cycle);

	class Detector
	{
	public:
		static constexpr int kCyclesToLock = 3;
		static constexpr double kSecondsToLock = 2.0;
		// Sustained contradictions: this many within kContradictionSeconds.
		static constexpr int kContradictionsToUnlock = 3;
		static constexpr double kContradictionSeconds = 1.0;
		static constexpr int kHistory = 2048;

		// The longest cycle looked for: one second of the signal (any real
		// pulldown repeats well within that), within the history.
		static int MaxCycle(double signalHz);
		static int FramesToLock(int cycle, double signalHz);

		void Reset();
		void SetSettings(const Settings& settings);
		const Settings& GetSettings() const { return m_settings; }

		Decision Next(bool repeat, bool gap, double signalHz, int missedFrames = -1);

		bool ConsumeDiscontinuity();
		void MarkDiscontinuity() { m_pendingDiscontinuity = true; }
		bool PendingDiscontinuity() const { return m_pendingDiscontinuity; }

		double FilmToSignalRatio() const;

	private:
		Decision Decide(bool repeat, bool gap, double signalHz, int missedFrames);

	public:
		bool Locked() const { return m_locked; }
		bool Acquiring(double signalHz = 0.0) const;

		void SetTimingRelatch(bool on) { m_timingRelatch = on; }
		bool TimingRelatch() const { return m_timingRelatch; }
		double SignalHz() const { return m_signalHz; }
		bool RelatchSignalHz(double signalHz);
		int Cycle() const { return m_locked ? static_cast<int>(m_pattern.size()) : 0; }
		int Unique() const { return m_locked ? m_unique : 0; }

	private:
		Decision Locked(Decision& decision, double signalHz, bool drop, bool relocked, bool update);
		Decision Locked(Decision& decision, double signalHz, bool drop, bool relocked, bool update, bool advance);
		void Unlock();
		void BuildLateness();
		void ResetState();
		bool SkipMissed(int missed);
		void EndTracking();
		void AbandonTracking();
		char Track(char observed, char expected, bool& contradiction, bool& rephased);

		Settings m_settings;
		bool m_pendingDiscontinuity = false;   // D1: until ConsumeDiscontinuity()
		bool m_missCarry = false;              // D4: the missed slots held a new picture
		uint64_t m_probationUntil = 0;         // D3/D4: verify up to this frame (0 none)
		int m_trackFrames = 0;                 // D3: frames since the contradiction (0 not tracking)
		std::vector<int> m_candidates;         // D3: phases of the latest frame that match since
		bool m_currentFailed = false;          // D3: the locked phase failed after the contradiction
		std::vector<uint64_t> m_absorbed;      // D3: contradictions held back while tracking
		bool m_retrying = false;               // D3/D4: a verification was contradicted once
		bool m_abandonedFailed = false;        // Hunt 2 (L3): the last abandoned tracking saw the locked phase fail
		int m_restartsLeft = 0;                // D3: restarts that keep the held-back contradictions
		std::deque<uint64_t> m_rephases;       // D3: frames of the recent re-phases in this lock
		std::vector<double> m_lateness;        // per slot, in signal frames (BuildLateness)
		double m_latenessMax = 0.0;
		std::deque<char> m_history;
		std::deque<uint64_t> m_contradictions;   // frame numbers of recent contradictions
		uint64_t m_frames = 0;
		std::string m_pattern;
		bool m_locked = false;
		int m_phase = 0;
		int m_unique = 0;
		uint64_t m_filmIndex = 0;
		double m_signalHz = 0.0;   // the rate the history was built at
		bool m_timingRelatch = false;   // R3: the rate re-latch is driven by the Indicator's timing counter
	};

	// The even film clock for kept frames: time(n) = anchor + n / filmHz, the
	// anchor the latest (arrival - n / filmHz) over the recent frames, so no
	// frame is timed before it arrived and the clock follows slow drift.
	class FilmClock
	{
	public:
		static constexpr double kWindowSeconds = 2.0;

		void Reset();
		bool SetRebaseOnRateChange(bool on);
		bool InUse() const { return m_haveLast || m_haveTime || !m_offsets.empty(); }

		static constexpr double kLateArrivalSeconds = 0.25;
		static constexpr double kLatePersistSeconds = kWindowSeconds / 2.0;
		static constexpr double kMinStepSeconds = 1e-6;
		void SetLateGuard(bool on) { m_lateGuard = on; }
		bool LateGuard() const { return m_lateGuard; }
		unsigned long long LateArrivals() const { return m_lateArrivals; }
		unsigned long long FloorHolds() const { return m_floorHolds; }

		void Reanchor() {
			m_offsets.clear();
			m_late.clear();
		}
		bool SetRobustAnchor(bool on);
		bool RobustAnchor() const { return m_robust; }
		// Relative change of the film rate that re-bases.
		static constexpr double kRebaseTolerance = 1e-6;
		unsigned long long Rebases() const { return m_rebases; }

		double Time(uint64_t filmIndex, double arrival, double filmHz, double lateness = 0.0, double latenessMax = 0.0);

	private:
		double Anchor() const;
		double Floor(double time, double arrival);

	private:
		std::deque<std::pair<double, double>> m_offsets;   // (ideal time, arrival - ideal)
		// Bug hunt 2026-10-17: the re-based ideal time (rebasing on only).
		bool m_rebase = false;
		bool m_robust = false;   // Hunt 2 (L6): second-largest anchor
		// Q1: the late-arrival guard (on by default; pulldown_fixes off turns it off).
		bool m_lateGuard = true;
		std::deque<std::pair<double, double>> m_late;   // late arrivals not (yet) in the window
		bool m_haveTime = false;
		double m_lastTime = 0.0;
		unsigned long long m_lateArrivals = 0, m_floorHolds = 0;
		uint64_t m_baseIndex = 0;
		double m_baseTime = 0.0;
		double m_filmHz = 0.0;
		uint64_t m_lastIndex = 0;
		double m_lastIdeal = 0.0;
		bool m_haveLast = false;
		unsigned long long m_rebases = 0;
	};

	constexpr size_t kLockedQueuePairFrames = 3;
	inline double FilmToSignalRatio(int cycle, int unique)
	{
		return cycle > 0 && unique > 0 && unique < cycle ? static_cast<double>(unique) / static_cast<double>(cycle) : 1.0;
	}
	size_t LockedQueueTarget(size_t targetFrames, double filmToSignalRatio, size_t minimumFrames);
}
