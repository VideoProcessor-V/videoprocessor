// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include <VP-V/core/Indicator.h>
#include <VP-V/core/ResyncCause.h>
#include <VP-V/modules/input/signal/ResyncDrive.h>

// One vectors-valid state (docs/VP-interpolator-50-60-plan.md, build order step 1;
// owner 2026-10-14, [[vp-vector-validity]]): every consumer of motion vectors
// (the de-judder's extras, the sigma-delta's VPVEC/VPPIX, the occlusion mask, the
// grain map, VP deband's hold, the producer's stored pairs, later the
// interpolator and the Stage 12 / delta 15 refinements) falls back to its
// no-vector path on a resync, a queue reset or seek, a frame gap, a drift
// correction drop, a smooth-motion mix, a re-base change, a source format
// change, a motion source change or a motion settings change.
//
// Pure and header-only: no GPU, no capture types, no logging. The renderer owns
// one State and wires the causes and the consumers to it.
//
// The model
// - An epoch counter, starting at kInitialEpoch. Invalidate(cause) moves it; a
//   vector pair, or any temporal state built from one, belongs to the epoch it
//   was made in and is usable only while that epoch is current.
// - A pair (from, to) is valid when both frames belong to the current epoch and
//   are adjacent in source sequence. Cadence repeats carry the sequence of the
//   frame they repeat, so excluding them is automatic: a repeat is never a pair
//   (from == to) and never breaks adjacency. A caller that knows a break the
//   sequence cannot show (missed capture frames keep the sequence contiguous:
//   the queue's gapBefore; a pulldown lock change) passes contiguous = false.
// - NoteKept(sequence), on the render thread for every presented source frame,
//   tracks the kept run: a repeat is counted and excluded, the next sequence
//   continues the run, anything else (a hole: a drop; a step back) invalidates
//   with the given cause and starts a new run. This is the safety net for drops
//   that no other path reports.
// - The motion generation (the producer's VectorStore generation, today's
//   Impl::motionGeneration) is the epoch: Generation() == Epoch().
//
// Threads: Invalidate may be called from any thread (the capture callback, the
// UI thread's Reset / ResetLiveQueue, the render thread); Epoch / PairValid /
// Current / Count are lock-free and safe from any thread (the render thread, the
// producer's worker). NoteKept / KeptPairValid / LastKept take a small mutex
// (the kept run is two sequences and an epoch that must change together); they
// are meant for the render thread. Consume is meant for one consumer thread (the
// render thread's apply point).
namespace MotionValidity
{
	enum class Cause : int
	{
		Resync = 0,          // HDMI resync / DeckLink format change / renderer reset
		QueueReset,          // live queue reset (frames discarded)
		Gap,                 // missed capture frames, overflow / backlog drops, a sequence hole
		CadenceRepeat,       // a repeat that must break the pair (hard break; plain repeats go through NoteKept)
		DriftDrop,           // a frame dropped by drift (cadence) correction
		SmoothMotionMix,     // libplacebo's smooth motion engine / mixing switched on or off
		RebaseChange,        // the re-base factor (source plane size) changed
		SourceFormatChange,  // the frames' layout / format / range changed (SameDejudderVideoState false)
		Seek,                // a seek or skip in the source
		MotionSourceChange,  // optical-flow engine <-> matcher, the producer started / stopped
		SettingsChange,      // a motion setting that changes what the vectors mean
		None,                // no invalidation yet (the initial LastCause; not counted, no epoch move)
	};
	constexpr size_t kCauseCount = 11;

	inline size_t Index(Cause cause)
	{
		const int i = static_cast<int>(cause);
		return i >= 0 && static_cast<size_t>(i) < kCauseCount ? static_cast<size_t>(i) : kCauseCount;
	}

	// A short token, for counters and key=value logs.
	inline const char* Name(Cause cause)
	{
		switch (cause)
		{
		case Cause::Resync: return "resync";
		case Cause::QueueReset: return "queue_reset";
		case Cause::Gap: return "gap";
		case Cause::CadenceRepeat: return "cadence_repeat";
		case Cause::DriftDrop: return "drift_drop";
		case Cause::SmoothMotionMix: return "smooth_motion_mix";
		case Cause::RebaseChange: return "rebase_change";
		case Cause::SourceFormatChange: return "source_format_change";
		case Cause::Seek: return "seek";
		case Cause::MotionSourceChange: return "motion_source_change";
		case Cause::SettingsChange: return "settings_change";
		case Cause::None: return "none";
		}
		return "unknown";
	}

	// A phrase for the log line ("motion invalidated (%s; ...)").
	inline const char* Describe(Cause cause)
	{
		switch (cause)
		{
		case Cause::Resync: return "resync or source change";
		case Cause::QueueReset: return "live queue reset";
		case Cause::Gap: return "frame gap";
		case Cause::CadenceRepeat: return "cadence repeat";
		case Cause::DriftDrop: return "drift correction drop";
		case Cause::SmoothMotionMix: return "smooth motion mixing changed";
		case Cause::RebaseChange: return "re-base factor changed";
		case Cause::SourceFormatChange: return "source format changed";
		case Cause::Seek: return "seek or skip";
		case Cause::MotionSourceChange: return "motion source changed";
		case Cause::SettingsChange: return "motion settings changed";
		case Cause::None: return "no discontinuity yet";
		}
		return "unknown cause";
	}

	// Causes after which the renderer releases the de-judder's GPU resources
	// (today's RequestMotionInvalidate(true)); the others only forget history.
	inline bool ReleasesResources(Cause cause)
	{
		return cause == Cause::Resync || cause == Cause::SourceFormatChange;
	}

	// Two source frames are a pair only when `to` directly follows `from`.
	inline bool Adjacent(uint64_t from, uint64_t to)
	{
		return from != 0 && to == from + 1;
	}

	enum class Continuity
	{
		First,       // the first kept frame of a run (start, or after an invalidation): no pair ends here
		Contiguous,  // follows the last kept frame: (last, this) is a pair
		Repeat,      // the same source frame again (cadence repeat, redraw): excluded, the run continues
		Break,       // a hole or a step back: invalidated, a new run starts here
	};

	inline const char* Describe(Continuity c)
	{
		switch (c)
		{
		case Continuity::First: return "first";
		case Continuity::Contiguous: return "contiguous";
		case Continuity::Repeat: return "repeat";
		case Continuity::Break: return "break";
		}
		return "unknown";
	}

	// What changed since the consumer's last look (the render thread's apply point).
	struct Pending
	{
		bool changed = false;          // the epoch moved: forget the vector-derived history
		bool release = false;          // a cause that releases resources was among them
		Cause cause = Cause::Gap;      // the most recent cause (for the log)
		uint64_t epoch = 0;            // the epoch now
		uint64_t invalidations = 0;    // how many since the last look
	};

	// Resync-driven mode (resync_event = on): the central Indicator drives the epoch at the SEAL of
	// the frame that carries a change. Mapping of the Indicator's cause to this vocabulary (the
	// table the `motion-history` reader uses, see MotionResyncReaders.h):
	//   FULL  Start, StartAfterSourceChange, RendererReset, CounterBackwards,
	//         TimestampBreakLarge, other/unknown            -> Resync (releases resources)
	//   FULL  InPlaceSourceChange, SourceFormatChanged      -> SourceFormatChange (releases)
	//   FULL  LiveQueueReset, QueueGenerationOther,
	//         CalibrationStart, CalibrationEnd              -> QueueReset
	//   FULL  FileDiscontinuity                             -> Seek
	//   continuity  DriftDrop                               -> DriftDrop
	//   continuity  every other cause                       -> Gap
	//   settings[motion]                                    -> SettingsChange
	inline Cause CauseOfFull(VpResync::Cause c)
	{
		switch (c)
		{
		case VpResync::Cause::InPlaceSourceChange:
		case VpResync::Cause::SourceFormatChanged:
			return Cause::SourceFormatChange;
		case VpResync::Cause::LiveQueueReset:
		case VpResync::Cause::QueueGenerationOther:
		case VpResync::Cause::CalibrationStart:
		case VpResync::Cause::CalibrationEnd:
			return Cause::QueueReset;
		case VpResync::Cause::FileDiscontinuity:
			return Cause::Seek;
		default:
			return Cause::Resync;
		}
	}

	inline Cause CauseOfContinuity(VpResync::Cause c)
	{
		return c == VpResync::Cause::DriftDrop ? Cause::DriftDrop : Cause::Gap;
	}

	// What OnSealedChange did (for the reader's pending flags).
	struct SealedResult
	{
		bool moved = false;        // the epoch moved at least once
		bool release = false;      // one of the moves released resources
		Cause cause = Cause::Gap;  // the last cause applied
		unsigned moves = 0;        // how many epoch moves
	};

	class State
	{
	public:
		static constexpr uint64_t kInitialEpoch = 1;

		State() = default;
		State(const State&) = delete;
		State& operator=(const State&) = delete;

		// Any thread. Moves the epoch; returns the new one. Everything made before
		// (pairs, masks, grain, hold history, stored vectors) is stale from here.
		//
		// Bound to an Indicator (Driven()): a request for Resync / QueueReset / Seek /
		// SourceFormatChange does NOT move the epoch (the resync arms already wrote FULL to
		// the Indicator; the epoch moves at the seal of the carrying frame, OnSealedChange),
		// it is counted in DeferredToSeal() and the current epoch is returned.
		// SettingsChange / MotionSourceChange / SmoothMotionMix write settings[motion] for the
		// first unsealed frame instead (the reader moves the epoch at that frame's seal).
		// Gap, CadenceRepeat, DriftDrop and RebaseChange stay immediate (the hole safety net).
		// Unbound: exactly InvalidateNow (today's code path).
		uint64_t Invalidate(Cause cause) noexcept
		{
			if (Index(cause) >= kCauseCount)
				return epoch.load(std::memory_order_acquire);
			// Unbound (the common case): no shared_ptr atomic (MSVC's global spinlock) on this hot path.
			if (!bound.load(std::memory_order_acquire))
				return InvalidateNow(cause);
			const std::shared_ptr<VpIndicator::Indicator> indicator = VpIndicator::Indicator::Latest(std::atomic_load(&ind));
			if (!indicator)
				return InvalidateNow(cause);
			switch (cause)
			{
			case Cause::Resync:
			case Cause::QueueReset:
			case Cause::Seek:
			case Cause::SourceFormatChange:
				deferred.fetch_add(1, std::memory_order_relaxed);
				NoteRequest(cause);   // W1-C2a: Unbind applies it if no seal does
				// S1: an Unbind that ran between the bound check and NoteRequest has already looked; move now (at worst one
				// extra conservative move, never a lost one). C2a-F S3: a store-then-load handshake with Unbind (Dekker: this
				// thread writes requests then reads bound, Unbind writes bound then reads requests); acquire/release does not
				// order a store before a later load, so all four operations are seq_cst: at least one side sees the other.
				if (!bound.load(std::memory_order_seq_cst))
					return InvalidateNow(cause);
				return epoch.load(std::memory_order_acquire);
			case Cause::SettingsChange:
			case Cause::MotionSourceChange:
			case Cause::SmoothMotionMix:
				try
				{
					indicator->Advance(VpIndicator::kSettingsMotion, VpResync::Cause::SettingsApply,
						indicator->HasSealed() ? indicator->LastSealed() + 1 : 0);
					settingsAdvances.fetch_add(1, std::memory_order_relaxed);
					NoteRequest(cause);
					if (!bound.load(std::memory_order_seq_cst))   // C2a-F S3: the Dekker load (see the Resync case)
						return InvalidateNow(cause);   // S1: raced an Unbind
					return epoch.load(std::memory_order_acquire);
				}
				catch (...)
				{
					return InvalidateNow(cause);   // never lose an invalidation
				}
			default:
				return InvalidateNow(cause);
			}
		}

		// Render thread, from the `motion-history` reader at the seal of the frame that
		// carries a change (c.relevant = the counters that changed for this reader).
		// FULL -> CauseOfFull(fullCause) (the Indicator cause of the FULL event);
		// else continuity -> CauseOfContinuity(continuityCause); settings[motion] ->
		// SettingsChange. Rebase axes alone move nothing here (RebaseChange stays immediate;
		// the reader raises its own forget-re-based-holders flag). Each applies the
		// unconditional epoch move; a FULL from a source/format change releases resources.
		SealedResult OnSealedChange(const VpIndicator::Indicator::Change& c, VpResync::Cause fullCause,
			VpResync::Cause continuityCause = VpResync::Cause::None) noexcept
		{
			SealedResult r;
			// S1: the requests counted before this seal are covered by it only when the Indicator carries no masked change
			// beyond c.seq (a later request's frame is still queued): otherwise they stay pending for a later seal or Unbind.
			const uint64_t seen = requests.load(std::memory_order_acquire);
			auto apply = [&](Cause cause) {
				if (!ChangeBeyond(c.seq))
					covered.store(seen, std::memory_order_release);
				InvalidateNow(cause);
				r.moved = true;
				r.cause = cause;
				++r.moves;
				if (ReleasesResources(cause))
					r.release = true;
			};
			if ((c.relevant & VpIndicator::Bit(VpIndicator::kFull)) != 0)
				apply(CauseOfFull(fullCause));
			else if ((c.relevant & VpIndicator::Bit(VpIndicator::kContinuity)) != 0)
				apply(CauseOfContinuity(continuityCause));
			if ((c.relevant & VpIndicator::Bit(VpIndicator::kSettingsMotion)) != 0)
				apply(Cause::SettingsChange);
			return r;
		}

		// Render thread (setup / teardown). Bound = resync `on`. Every read and write follows the bound
		// Indicator's handovers (Indicator::Latest), so between an era swap and the provider's rebind at
		// the next seal the State already uses the new era (never the dead one).
		void Bind(std::shared_ptr<VpIndicator::Indicator> indicator)
		{
			const bool on = indicator != nullptr;
			std::atomic_store(&ind, std::move(indicator));
			bound.store(on, std::memory_order_release);
		}
		// W1-C2a: a request deferred to a seal that will not come (resync_event off, or the renderer unbinds, before the carrying
		// frame is sealed) is applied here as the immediate move it would have been unbound: never lost. Counted in UnbindMoves().
		// S1: one move when a request is not covered by a seal (any number of them), or when the Indicator holds a
		// masked change beyond its last sealed frame (a FULL / continuity / settings[motion] whose frame was never sealed).
		void Unbind()
		{
			const std::shared_ptr<VpIndicator::Indicator> indicator = VpIndicator::Indicator::Latest(std::atomic_load(&ind));
			bound.store(false, std::memory_order_seq_cst);   // C2a-F S3: Dekker with Invalidate (store bound, then load requests)
			std::atomic_store(&ind, std::shared_ptr<VpIndicator::Indicator>());
			const uint64_t made = requests.load(std::memory_order_seq_cst);
			const uint64_t was = covered.exchange(made, std::memory_order_acq_rel);
			Cause cause = static_cast<Cause>(lastRequest.load(std::memory_order_acquire));
			bool pending = made != was;
			if (!pending && indicator)
			{
				const VpIndicator::CounterMask m = UnsealedChange(*indicator);
				pending = m != 0;
				if ((m & VpIndicator::Bit(VpIndicator::kFull)) != 0)
					cause = Cause::Resync;
				else if ((m & VpIndicator::Bit(VpIndicator::kContinuity)) != 0)
					cause = Cause::Gap;
				else
					cause = Cause::SettingsChange;
			}
			if (pending)
			{
				unbindMoves.fetch_add(1, std::memory_order_relaxed);
				InvalidateNow(cause);
			}
		}
		uint64_t UnbindMoves() const noexcept { return unbindMoves.load(std::memory_order_relaxed); }
		bool Driven() const { return bound.load(std::memory_order_acquire); }

		// Status text (Ctrl+Alt+D / Config status): empty when unbound; bound shows the deferred
		// requests (moved at the seal) and the settings[motion] advances so the Indicator-driven mode is
		// never invisible.
		std::string StatusText() const
		{
			if (!Driven())
				return std::string();
			return "motion validity: driven by the Indicator; " + std::to_string(DeferredToSeal()) +
				" request(s) deferred to the seal, " + std::to_string(SettingsAdvances()) + " settings advance(s), epoch " +
				std::to_string(Epoch());
		}

		// Requests deferred to the seal, and settings[motion] advances written (bound only).
		uint64_t DeferredToSeal() const noexcept { return deferred.load(std::memory_order_relaxed); }
		uint64_t SettingsAdvances() const noexcept { return settingsAdvances.load(std::memory_order_relaxed); }

		// W1-C2a-F 1: what the Indicator says about the span (a, b) (a <= b, any length: 1, 2, a whole GOP I-to-I). Unknown when
		// unbound or with no Indicator (nothing to stamp the frames: the caller keeps the epoch form and must never read Unknown as
		// valid). Invalid when a FULL (resync / seek / queue reset / format change), a continuity change (drop, missed frames,
		// overflow) or a settings[motion] advance lies in (a, b] (a change at seq k stamps frames >= k). Valid otherwise. acrossLoss
		// (the gap-fill pair): continuity is left out, because the loss the pair bridges is itself a continuity event; FULL and
		// settings[motion] still make it Invalid.
		enum class SpanState { Unknown, Invalid, Valid };
		SpanState SpanStatus(uint64_t a, uint64_t b, bool acrossLoss = false) const
		{
			if (!bound.load(std::memory_order_acquire))
				return SpanState::Unknown;
			const std::shared_ptr<VpIndicator::Indicator> indicator = VpIndicator::Indicator::Latest(std::atomic_load(&ind));
			if (!indicator)
				return SpanState::Unknown;
			return VpIndicator::TemporalValid(*indicator, a, b,
				acrossLoss ? MotionMask() & ~VpIndicator::Bit(VpIndicator::kContinuity) : MotionMask()) ? SpanState::Valid :
				SpanState::Invalid;
		}

		// W1-C2a MUST 1 / C2a-F 1: true only when the Indicator positively agrees (SpanStatus == Valid). Unbound (Unknown) it is
		// FALSE: the stamps never vouch for a span they did not see. The gates that only REFUSE on the stamps (PairValidAt, the
		// gap-fill pair) use SpanStatus(...) != SpanState::Invalid instead.
		bool StampsAgree(uint64_t a, uint64_t b, bool acrossLoss = false) const
		{
			return SpanStatus(a, b, acrossLoss) == SpanState::Valid;
		}

		// W1-C2a S2: the one pair test of the vector consumers: PairValid (epoch form) && PairValidAt (stamp form).
		bool PairServes(uint64_t from, uint64_t to, uint64_t epochAtFrom, uint64_t epochAtTo, bool contiguous = true) const
		{
			return PairValid(from, to, epochAtFrom, epochAtTo, contiguous) && PairValidAt(from, to);
		}

		// Adjacent(a, b) and, when bound, the Indicator stamps of a and b agree on FULL,
		// continuity and settings[motion]: a look-ahead copy queued before a FULL whose pair
		// spans it is refused whatever the epoch says. Unbound: Adjacent only (the caller keeps
		// the epoch form of PairValid).
		// U7-accuracy (owner ruling Q5), bound or not: a pair whose `b` the scene product CONFIRMED as a cut (ConfirmedCutReader) is
		// refused too, and counted (ConfirmedCutRefusals). No reader set, or no confirmed verdict yet: nothing is refused on the scene.
		// GF-P4 S-2: the count is per ASK from every reader of this state (PairValidAt / PairServes / PairSpansSlip: the estimate,
		// FlowOf, the de-judder policy, the sigma-delta gate and the dither vector source, SharedMotionSource, EstimateState, the camera
		// link, and the P2 CPU form, whose gap read counts through NoteConfirmedCutRefusal), not per estimate.
		//
		// The scene seam: true when frame `seq` is a CONFIRMED cut (the first frame of the new shot). Set by the scene producer's module
		// (the skeleton, SkeletonModule: FrameAnalysis::Scene confirmed && cutHere); null = no scene veto (tests, no skeleton).
		using ConfirmedCutFn = bool (*)(uint64_t seq);
		static std::atomic<ConfirmedCutFn>& ConfirmedCutReader()
		{
			static std::atomic<ConfirmedCutFn> reader{ nullptr };
			return reader;
		}
		// K#9: per-host scene seam (works with 2+ renderers). Checked when host_ and ConfirmedCutHostReader() are both non-null;
		// falls back to ConfirmedCutReader() otherwise.
		using ConfirmedCutForHostFn = bool (*)(const void* host, uint64_t seq);
		static std::atomic<ConfirmedCutForHostFn>& ConfirmedCutHostReader()
		{
			static std::atomic<ConfirmedCutForHostFn> reader{ nullptr };
			return reader;
		}
		void SetHost(const void* h) noexcept { host_.store(h, std::memory_order_release); }
		const void* Host() const noexcept { return host_.load(std::memory_order_acquire); }
		bool IsConfirmedCut(uint64_t seq) const
		{
			const void* const h = host_.load(std::memory_order_acquire);
			if (h != nullptr)
			{
				const ConfirmedCutForHostFn hostReader = ConfirmedCutHostReader().load(std::memory_order_acquire);
				if (hostReader != nullptr)
					return hostReader(h, seq);
			}
			const ConfirmedCutFn reader = ConfirmedCutReader().load(std::memory_order_acquire);
			return reader != nullptr && reader(seq);
		}
		// Every state's confirmed-cut refusals, process-wide and from all readers (GF-P4 S-2): the scene producer shows it on its status
		// lines (the states live in the engines, which the producer cannot see; audit U7ACC MUST 4, never log-only).
		static std::atomic<uint64_t>& ConfirmedCutRefusalsAll()
		{
			static std::atomic<uint64_t> all{ 0 };
			return all;
		}
		bool PairValidAt(uint64_t a, uint64_t b) const
		{
			if (!(Adjacent(a, b) && SpanStatus(a, b) != SpanState::Invalid))   // C2a-F 1: Unknown (unbound) refuses nothing
				return false;
			if (IsConfirmedCut(b))
			{
				NoteConfirmedCutRefusal();
				return false;
			}
			return true;
		}
		// One pair refused at a confirmed cut, counted in this state and process-wide: PairValidAt's own count, and the P2 CPU form's
		// gap read (VectorEngine::P2RecordEndingAt), which asks the reader for each frame of its span itself (GF-P4 S-2).
		void NoteConfirmedCutRefusal() const noexcept
		{
			confirmedCutRefusals.fetch_add(1, std::memory_order_relaxed);
			ConfirmedCutRefusalsAll().fetch_add(1, std::memory_order_relaxed);
		}
		uint64_t ConfirmedCutRefusals() const noexcept { return confirmedCutRefusals.load(std::memory_order_relaxed); }

		// Bound: the Indicator's stamp of seq (true). Unbound: false and `out` untouched (M2 P5a-5, IVectorEngine::FieldOf).
		bool StampAt(uint64_t seq, VpIndicator::Stamp& out) const
		{
			if (!bound.load(std::memory_order_acquire))
				return false;
			const std::shared_ptr<VpIndicator::Indicator> indicator = VpIndicator::Indicator::Latest(std::atomic_load(&ind));
			if (!indicator)
				return false;
			out = indicator->StampOf(seq);
			return true;
		}

		// Bound: the producer's engage generation at seq = Drive::FullKey (era + FULL count).
		// Unbound: StreamGeneration().
		uint64_t StreamGenerationAt(uint64_t seq) const
		{
			if (!bound.load(std::memory_order_acquire))
				return StreamGeneration();
			const std::shared_ptr<VpIndicator::Indicator> indicator = VpIndicator::Indicator::Latest(std::atomic_load(&ind));
			return indicator ? VpResync::Drive::FullKey(*indicator, seq) : StreamGeneration();
		}

		// Any thread.
		uint64_t Epoch() const noexcept { return epoch.load(std::memory_order_acquire); }
		// The motion generation (VectorStore / MotionAhead::Producer) is the epoch.
		uint64_t Generation() const noexcept { return Epoch(); }
		// The coarse generation that moves only when the stream itself restarts
		// (resync, queue reset, seek, source format change): exactly today's
		// Impl::motionGeneration when Reset() invalidates with Resync and
		// ResetLiveQueue() with QueueReset. For the producer's store and the
		// look-ahead engagement while step 1 must not change behaviour (a gap moves
		// the epoch, and keying the store on the epoch would discard the ahead pairs
		// computed for the frames after the gap). Monotonic; any thread. Bound to an Indicator
		// this STILL returns this unbound formula; its counts move at the SEAL of the carrying frame
		// (OnSealedChange applies the unconditional move), not at request time, for the deferred causes;
		// use StreamGenerationAt(seq) for the Indicator-keyed generation.
		uint64_t StreamGeneration() const noexcept
		{
			return kInitialEpoch + Count(Cause::Resync) + Count(Cause::QueueReset) + Count(Cause::Seek) +
				Count(Cause::SourceFormatChange);
		}
		// C2a-F 2: whether a stored pair keyed with `pairGeneration` (P2Slot::Find) belongs to the current stream generation. The
		// producer keys its pairs with StreamGeneration() in both modes (MotionAheadWalk); a slot never keyed by a producer
		// (generation 0) belongs to the initial stream generation. Every P2 reader refuses a pair for which this is false.
		bool PairGenerationCurrent(uint64_t pairGeneration) const noexcept
		{
			return (pairGeneration != 0 ? pairGeneration : kInitialEpoch) == StreamGeneration();
		}
		// MOA-4 / RA1-M3 / A7: a stored pair computed in `computeEpoch` (the epoch at compute start; 0 = unstamped -> fail-closed,
		// counted visibly in EpochUnstamped()) is still servable when no cause other than a presentation hole (Gap or DriftDrop) moved
		// the epoch since: ahead pairs for frames after the hole stay valid (the pair across the hole itself is refused by its frame
		// numbers via Adjacent(from, to)). SettingsChange / MotionSourceChange / SmoothMotionMix / RebaseChange / CadenceRepeat / Resync
		// refuse it. OnlyGapMovedSince keeps strict Gap-only tracking via lastNonGapEpoch.
		bool PairEpochCurrent(uint64_t computeEpoch) const noexcept
		{
			if (computeEpoch == 0)
			{
				epochUnstamped_.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			return lastNonHoleEpoch.load(std::memory_order_acquire) <= computeEpoch;
		}
		// RA1-M3: pairs refused because computeEpoch == 0 (unstamped; fail-closed, never silently served).
		uint64_t EpochUnstamped() const noexcept { return epochUnstamped_.load(std::memory_order_relaxed); }
		bool Current(uint64_t madeInEpoch) const noexcept { return madeInEpoch != 0 && madeInEpoch == Epoch(); }

		uint64_t Count(Cause cause) const noexcept
		{
			const size_t i = Index(cause);
			return i < kCauseCount ? counts[i].load(std::memory_order_relaxed) : 0;
		}
		uint64_t Total() const noexcept
		{
			uint64_t total = 0;
			for (const auto& c : counts)
				total += c.load(std::memory_order_relaxed);
			return total;
		}
		Cause LastCause() const noexcept { return static_cast<Cause>(lastCause.load(std::memory_order_acquire)); }
		// MOA-3: true when the last cause is a Gap and no other cause has moved the epoch since `epochAtFrom` (a Gap is the one
		// cause a gap-fill pair bridges). False on a fresh state (last cause None), for epochAtFrom == 0 (no frame's epoch known),
		// and after any other cause moved the epoch.
		bool OnlyGapMovedSince(uint64_t epochAtFrom) const noexcept
		{
			return epochAtFrom != 0 && LastCause() == Cause::Gap && lastNonGapEpoch.load(std::memory_order_acquire) <= epochAtFrom;
		}
		// Repeats seen by NoteKept (excluded from pairs; not invalidations).
		uint64_t Repeats() const noexcept { return repeats.load(std::memory_order_relaxed); }

		// Any thread. Valid only when both frames were taken in the current epoch and
		// `to` directly follows `from` in source sequence (repeats share their
		// frame's sequence, so they are excluded by construction).
		bool PairValid(uint64_t from, uint64_t to, uint64_t epochAtFrom, uint64_t epochAtTo) const noexcept
		{
			return PairValid(from, to, epochAtFrom, epochAtTo, true);
		}
		// The same, with the caller's own contiguity knowledge: false for a break the
		// sequence does not show (the next frame's gapBefore, a pulldown lock change,
		// a film update).
		bool PairValid(uint64_t from, uint64_t to, uint64_t epochAtFrom, uint64_t epochAtTo, bool contiguous) const noexcept
		{
			if (!contiguous || !Adjacent(from, to) || epochAtFrom != epochAtTo)
				return false;
			return Current(epochAtFrom);
		}

		// Render thread: every presented source frame, in presentation order (cadence
		// repeats included: they are recognised and excluded). A hole or a step back
		// invalidates with `holeCause` and starts a new run. Sequence 0 means "no
		// source sequence" and is ignored (First, nothing changes).
		Continuity NoteKept(uint64_t sequence, Cause holeCause = Cause::Gap)
		{
			if (sequence == 0)
				return Continuity::First;
			std::lock_guard<std::mutex> lock(keptMutex);
			const uint64_t now = Epoch();
			if (lastKept == 0 || keptEpoch != now)
			{
				// After an invalidation (or at the start) the run starts over; the same
				// frame shown again right after still counts as its repeat.
				if (lastKept == sequence && keptEpoch != now)
				{
					previousKept = 0;
					keptEpoch = now;
					repeats.fetch_add(1, std::memory_order_relaxed);
					return Continuity::Repeat;
				}
				StartRunLocked(sequence, now);
				return Continuity::First;
			}
			if (sequence == lastKept)
			{
				repeats.fetch_add(1, std::memory_order_relaxed);
				return Continuity::Repeat;
			}
			if (sequence == lastKept + 1)
			{
				previousKept = lastKept;
				lastKept = sequence;
				return Continuity::Contiguous;
			}
			StartRunLocked(sequence, Invalidate(holeCause));
			return Continuity::Break;
		}

		// Render thread: (from, to) are the last two kept frames of the current run in
		// the current epoch (a causal consumer: the pair that ends at the frame now shown).
		bool KeptPairValid(uint64_t from, uint64_t to) const
		{
			std::lock_guard<std::mutex> lock(keptMutex);
			return previousKept != 0 && from == previousKept && to == lastKept && Current(keptEpoch);
		}
		uint64_t LastKept() const
		{
			std::lock_guard<std::mutex> lock(keptMutex);
			return lastKept;
		}
		// The epoch the last kept frame was taken in (its "epochAtFrom" for the pair
		// starting there; 0 = none).
		// MOA-3: the epoch of the frame before the most recent Break (0 = none): the gap pair's epochAtFrom.
		uint64_t EpochBeforeLastBreak() const
		{
			std::lock_guard<std::mutex> lock(keptMutex);
			return breakFromEpoch;
		}
		uint64_t EpochOfLastKept() const
		{
			std::lock_guard<std::mutex> lock(keptMutex);
			return lastKept != 0 ? keptEpoch : 0;
		}

		// One consumer thread (the render thread's apply point, today's
		// ApplyMotionInvalidate): what changed since `seenEpoch`, which it updates.
		Pending Consume(uint64_t& seenEpoch) noexcept
		{
			Pending p;
			p.epoch = Epoch();
			if (p.epoch == seenEpoch)
				return p;
			p.changed = true;
			p.invalidations = p.epoch > seenEpoch ? p.epoch - seenEpoch : 1;
			p.release = releasePending.exchange(false, std::memory_order_acq_rel);
			p.cause = LastCause();
			seenEpoch = p.epoch;
			return p;
		}

	private:
		// The unconditional epoch move (today's Invalidate).
		uint64_t InvalidateNow(Cause cause) noexcept
		{
			const size_t i = Index(cause);
			if (i >= kCauseCount)
				return epoch.load(std::memory_order_acquire);
			// The cause and the release request are published before the epoch, so a
			// reader that sees the new epoch (acquire) sees them too.
			lastCause.store(static_cast<int>(cause), std::memory_order_relaxed);
			if (ReleasesResources(cause))
				releasePending.store(true, std::memory_order_relaxed);
			counts[i].fetch_add(1, std::memory_order_relaxed);
			const uint64_t moved = epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
			if (cause != Cause::Gap)
				lastNonGapEpoch.store(moved, std::memory_order_release);
			if (cause != Cause::Gap && cause != Cause::DriftDrop)
				lastNonHoleEpoch.store(moved, std::memory_order_release);
			return moved;
		}

		void StartRunLocked(uint64_t sequence, uint64_t inEpoch)
		{
			if (lastKept != 0)
				breakFromEpoch = keptEpoch;   // MOA-3: the epoch the frame before the break was kept in (a gap pair's `from`)
			previousKept = 0;
			lastKept = sequence;
			keptEpoch = inEpoch;
		}

		static VpIndicator::CounterMask MotionMask() noexcept
		{
			return VpIndicator::Bit(VpIndicator::kFull) | VpIndicator::Bit(VpIndicator::kContinuity) |
				VpIndicator::Bit(VpIndicator::kSettingsMotion);
		}
		void NoteRequest(Cause cause) noexcept
		{
			lastRequest.store(static_cast<int>(cause), std::memory_order_release);
			requests.fetch_add(1, std::memory_order_seq_cst);   // C2a-F S3: Dekker with Unbind (store requests, then load bound)
		}
		// The masked counters that differ between the stamp of `seq` and every event written (all frames after it).
		static VpIndicator::CounterMask ChangeAfter(const VpIndicator::Indicator& indicator, uint64_t seq)
		{
			return VpIndicator::Changed(indicator.StampOf(seq), indicator.StampOf(~uint64_t(0) - 1)) & MotionMask();
		}
		bool ChangeBeyond(uint64_t seq) const
		{
			const std::shared_ptr<VpIndicator::Indicator> indicator = VpIndicator::Indicator::Latest(std::atomic_load(&ind));
			return indicator && ChangeAfter(*indicator, seq) != 0;
		}
		// Masked changes on frames never sealed; NONE (0) when nothing is sealed yet (no frame's history exists to be reused across
		// the change, so Unbind has nothing to move for it).
		static VpIndicator::CounterMask UnsealedChange(const VpIndicator::Indicator& indicator)
		{
			if (!indicator.HasSealed())
				return 0;   // nothing sealed: no frame's history exists to be reused across the change
			return ChangeAfter(indicator, indicator.LastSealed());
		}
		std::atomic<uint64_t> epoch{ kInitialEpoch };
		std::atomic<int> lastCause{ static_cast<int>(Cause::None) };   // MOA-3: a fresh state's last cause is not Gap
		std::atomic<uint64_t> lastNonGapEpoch{ 0 };   // MOA-3: the epoch after the most recent non-Gap move (0 = none)
		std::atomic<uint64_t> lastNonHoleEpoch{ 0 };  // A7: the epoch after the most recent non-(Gap|DriftDrop) move (0 = none)
		std::atomic<bool> releasePending{ false };
		std::array<std::atomic<uint64_t>, kCauseCount> counts{};
		std::atomic<uint64_t> repeats{ 0 };
		std::shared_ptr<VpIndicator::Indicator> ind;   // accessed with std::atomic_load / atomic_store only
		std::atomic<bool> bound{ false };   // mirrors ind != nullptr: the hot-path guard
		std::atomic<uint64_t> deferred{ 0 };
		std::atomic<uint64_t> settingsAdvances{ 0 };
		std::atomic<uint64_t> requests{ 0 };   // deferred + settings[motion] requests made while bound (S1)
		std::atomic<uint64_t> covered{ 0 };    // requests covered by a seal or by Unbind; requests != covered = pending
		std::atomic<int> lastRequest{ static_cast<int>(Cause::Resync) };   // the most recent request's cause
		std::atomic<uint64_t> unbindMoves{ 0 };
		mutable std::atomic<uint64_t> confirmedCutRefusals{ 0 };   // U7-accuracy: pairs refused at a confirmed cut
		mutable std::atomic<uint64_t> epochUnstamped_{ 0 };        // RA1-M3: pairs refused fail-closed because computeEpoch == 0
		std::atomic<const void*> host_{ nullptr };                 // K#9: renderer key for ConfirmedCutHostReader()

		mutable std::mutex keptMutex;
		uint64_t lastKept = 0, previousKept = 0, keptEpoch = 0, breakFromEpoch = 0;
	};

	// The consumer gate: a consumer that keeps vector-derived state (a mask for
	// frame B, a field for (A, B), VP deband's hold weights, the next-frame VPVEC)
	// binds it to the pair and epoch it was made in and checks before each use.
	// Owned by one thread (the consumer's); the State it checks is shared.
	class ConsumerGate
	{
	public:
		// At production: the pair and the epoch the inputs were taken in (by default now).
		void Bind(uint64_t from, uint64_t to, uint64_t madeInEpoch)
		{
			boundFrom = from;
			boundTo = to;
			boundEpoch = madeInEpoch;
		}
		void Bind(const State& state, uint64_t from, uint64_t to) { Bind(from, to, state.Epoch()); }
		void Clear() { boundFrom = boundTo = boundEpoch = 0; }

		bool Bound() const { return boundEpoch != 0; }
		uint64_t From() const { return boundFrom; }
		uint64_t To() const { return boundTo; }
		uint64_t EpochBound() const { return boundEpoch; }

		// Usable for exactly this pair in the current epoch.
		bool Usable(const State& state, uint64_t from, uint64_t to) const
		{
			return Bound() && from == boundFrom && to == boundTo && state.Current(boundEpoch);
		}
		// Usable while presenting `sequence` as the pair's first frame (the extras,
		// the next-frame vectors made from A's field) or as its last (B's mask).
		bool UsableFrom(const State& state, uint64_t sequence) const
		{
			return Bound() && sequence != 0 && sequence == boundFrom && state.Current(boundEpoch);
		}
		bool UsableAt(const State& state, uint64_t sequence) const
		{
			return Bound() && sequence != 0 && sequence == boundTo && state.Current(boundEpoch);
		}

		// Usable(...), counted: the uses and the fallbacks, for the consumer's log line.
		bool Check(const State& state, uint64_t from, uint64_t to)
		{
			const bool ok = Usable(state, from, to);
			++(ok ? uses : fallbacks);
			return ok;
		}
		bool CheckAt(const State& state, uint64_t sequence)
		{
			const bool ok = UsableAt(state, sequence);
			++(ok ? uses : fallbacks);
			return ok;
		}
		uint64_t Uses() const { return uses; }
		uint64_t Fallbacks() const { return fallbacks; }

	private:
		uint64_t boundFrom = 0, boundTo = 0, boundEpoch = 0;
		uint64_t uses = 0, fallbacks = 0;
	};

	// GF-P4 MUST-11: single-ask pair-validity + on-demand gate used by RunDejudderEstimate so PairServes
	// is evaluated ONCE per estimate (counting confirmed-cut refusals once) and reused by onDemandAllowed.
	struct EstimatePairGate
	{
		bool pairServes = false;
		bool onDemandAllowed = false;
	};

	// MOA-3 (+N-15): a gap-fill pair may be asked on demand only when the Indicator does not refuse the span across the loss, no
	// frame in (from, to] is a confirmed cut, and only a Gap moved the epoch since `from` (the same three tests as
	// VectorEngine::P2RecordEndingAt). A fresh state (no epoch known, last cause None) is refused.
	inline bool GapPairAllowed(const State& validity, uint64_t from, uint64_t to, uint64_t epochAtFrom)
	{
		if (to <= from + 1 || validity.SpanStatus(from, to, true) == State::SpanState::Invalid || !validity.OnlyGapMovedSince(epochAtFrom))
			return false;
		for (uint64_t seq = from + 1u; seq <= to; ++seq)
			if (validity.IsConfirmedCut(seq))
			{
				validity.NoteConfirmedCutRefusal();
				return false;
			}
		return true;
	}

	inline EstimatePairGate EvaluateEstimatePairGate(const State& validity,
		uint64_t from, uint64_t to, uint64_t epochAtFrom, uint64_t epochAtTo)
	{
		EstimatePairGate gate;
		gate.pairServes = validity.PairServes(from, to, epochAtFrom, epochAtTo);
		gate.onDemandAllowed = to > from + 1 ? GapPairAllowed(validity, from, to, epochAtFrom) : gate.pairServes;
		return gate;
	}
}
