// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP frame analysis producer (WP-23 + addendum "one luma decode for everyone"). VP-ONLY.
//
// Two jobs, both done ONCE per source frame on one worker thread (laptop thread budget):
//
// 1. The single luma decode. AnalysisLumaSource::sharedLuma (Bill's analysis view, WP-23 hook,
//    offered upstream: docs/design/wp23-bill-analysers.md) is filled with Sample(x, y).luma of
//    every pixel. Every analyser then reads luma from it - Bill's (SceneDetector, active picture,
//    subtitles: SampleLuma) and ours (LED look-ahead, content intent, intent interpreter, HDR veto
//    grid, NVOF producer, source-resolution look-ahead). We feed his code its INPUT once; his
//    decisions stay his. Readers never wait: before the plane is published they decode as before,
//    so every value and decision is identical with or without it (tests: SharedLumaEquivalence).
//    Formats whose luma is already a plane (P010 / P210 / decoded DV, limited range) need no
//    decode: their readers read the plane in place and no copy is made.
//
// 2. The FrameAnalysis::Store record (core/FrameAnalysisStore.h): histogram, APL, percentiles,
//    BTB/WTW/near-black/clipped occupancy and the grain estimate over the active picture (full
//    coverage), from the same row pass, in the studio code domain (StudioLumaMap: the one range
//    conversion for VP).
//
// The producer never blocks the caller: Submit() opens the record (late until published) and
// queues the job; a full queue drops its OLDEST job (that record stays late: consumers keep their
// own computation and show "Fallbacks engaged: frame analysis (...)"). GPU reductions on the
// early-upload planes are the planned faster path (plan WP-23 "Producer placement"); this is the
// CPU path, used where no GPU path exists and by the tests as the reference.

#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/core/LaneInterfaces.h>
#include <VP-V/modules/input/source_analysis/CodedLumaSampler.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace VpFrameAnalysis
{
	// ---- Range model (WP-23 decision; docs/design/wp23-frame-analysis-store.md) ----
	// VP's analysis domain is 10-bit studio codes. With AnalysisLumaSource::limitedDomain (VP-V
	// pathway, source_coding_fixes) the sampler already emits them; Bill's v1.4.02 sampler
	// (Original pathway) emits the delivered codes with an AnalysisLumaRange tag. The ONE range
	// function is the decode owner's AnalysisLumaSource::CodesFullRange (merge 2026-10-31; 15c C6
	// deleted this producer's wrapper of it). Sampler luma code (0..1023) -> studio code, the single
	// conversion for every VP consumer: the decode owner's StudioLumaMap (AnalysisLumaDomain.h).
	using Vpv::AnalysisDomain::StudioLumaMap;

	// ---- The single luma decode (the decode owner's, 15c C6; owner answer 3, 2026-11-15) ----
	// Gives the source an empty pooled shared plane when the owner says it needs one
	// (Vpv::AnalysisDomain::NeedsLumaPlane), before the source is copied out to readers, so every copy
	// shares it. No-op otherwise or when it has one.
	void AttachSharedLuma(VpvAnalysisLumaSource& source);
	// Fills and publishes the shared plane once (the first caller that claims it): the decode owner's
	// Vpv::AnalysisDomain::DecodeSharedLuma. False when there is nothing to do (no plane, already
	// claimed, a format that cannot be read).
	using Vpv::AnalysisDomain::DecodeSharedLuma;
	// Planes are recycled from a small pool once nothing holds them; the store's switch-off empties it.
	void ReleasePlanePool(const void* host = nullptr);   // host given: only that host's kept 12-bit views are dropped; nullptr: all
	size_t PlanePoolSize();

	// ---- C9 commit A: the frame's luma view and the P1 engine reader (doc 93 C9P s2b) ----
	// The frame's decoded luma as the lane reads it (10-bit sampler codes, msbShift 6, stride = width; keepAlive holds the
	// plane): the shared plane, or - for a format read in place (P010 / P210 / decoded DV) - a pooled plane decoded here,
	// never a private decoder. view.seq is left 0 (the caller's key). False when there is no ready plane (the shared plane
	// not decoded yet or claimed by another thread, an unreadable frame). The source frame tap delivers exactly this view.
	bool SourceViewOf(const VpvAnalysisLumaSource& source, VpSkeleton::SourceFrameView& view);
	// P10 N fix (refs/116b, owner 2026-11-12: 12-bit end to end): the SAME frame's luma at TWELVE bits (msbShift 4: the
	// DvTunnelTapLaw 12-bit tap code, limited domain), for a packed DV tunnel source only (false for every other format: those
	// carry no more than their own ten-bit codes). A VP-V side product of Bill's untouched AnalysisLumaSource (Sample().luma stays
	// the ten-bit code); the lane's other readers keep SourceViewOf (msbShift 6). The tap is the Q6 analysis axis (AnalysisAxis10.h): a
	// 12-bit sample is code12 << 4 = Q6 (msbShift 4), so a consumer keeps the axis law (GrainSplit sourceBits 10, codeUnit 64 / 65535,
	// the same for every tap; W21-3 proves it equal to the native 12-bit law sourceBits 12, codeUnit 16 / 65535).
	// THE 12-bit decode (rule 1): every call that decodes is counted here, as ComputeOnce unit "analysis.tap12" (variant 12) on the
	// calling thread's frame scope (Process sets it to the job's seq; a call outside any scope is a counted coverage gap).
	// False, with nothing counted, for a non-DV or an invalid source (nothing to tap). For a VALID packed DV source IsValid() implies the
	// 12-bit law (DvTunnelTapLaw::Supports invariant, asserted), so the one reachable refusal is a 12-bit plane that cannot be allocated
	// (the pool is full and an unpooled plane cannot be had either): false, counted in DvTapRefusals.
	bool SourceViewOf12(const VpvAnalysisLumaSource& source, VpSkeleton::SourceFrameView& view);

	// W21-1: the view the source frame tap delivers (12-bit end to end), the same law Process applies to its shared decode. A valid
	// packed DV tunnel source delivers SourceViewOf12 (the Q6 axis at 12 bits, msbShift 4, pooled plane); every other source, and an
	// invalid DV source (not a refusal: nothing to tap), delivers exactly SourceViewOf. When SourceViewOf12 refuses a valid DV frame
	// (its 12-bit plane could not be allocated; counted there and shown on Ctrl+I, skeleton_lane line "analysis tap: 10-bit (DV 12-bit
	// tap refused: N frame(s), no memory for the 12-bit plane)") the 10-bit SourceViewOf is delivered instead: never silent.
	// `refused` (optional) is set when this call fell back. False when no view could be made at all.
	bool TapViewOf(const VpvAnalysisLumaSource& source, VpSkeleton::SourceFrameView& view, bool* refused = nullptr);
	// Valid DV frames whose 12-bit tap was refused (see SourceViewOf12) and whose readers fell back to the 10-bit view (process total;
	// one count per refused decode, i.e. per frame: Process decodes each frame at most once; shown, never log-only).
	uint64_t DvTapRefusals();
	void NoteDvTapRefusal();   // counts one refused frame; called by SourceViewOf12 only (tests may call it to drive the Ctrl+I line)
	void ResetDvTapRefusals();

	// The P1 engine half of a frame through its shared decode (the live fill): DecodeSharedLuma when nobody has (a no-op when
	// published or claimed), SourceViewOf, the P1 half law (HalfLumaRows), then Engine8Half - the lane's law, one recipe.
	// out = HalfDim(w) x HalfDim(h) bytes. False when there is no view.
	bool LiveEngine8(const VpvAnalysisLumaSource& source, std::vector<uint8_t>& out, int& hw, int& hh);

	// RETIRED named exception (doc 105 phase 4b, doc 91 D C9; MAP-RGB-LUMA-PROXY, OD 11-15 11:11 (3)): it named the formats
	// whose producer half (MotionAhead::HalfLuma8) decoded its own codes (RGB structure luma, raw full-range words). That
	// private decode is gone, so this is always false; the declaration stays until the old tests are rewritten.
	bool P1EngineViewDiffersFromProducer(const VpvAnalysisLumaSource& source);

	// IP1Source: the lane's published P1 under the slot seqlock when `published` has it, else the live fill above (counted:
	// p1FilledByMotion, target 0 in steady state once the lane covers the full queue depth). A null hook = lane off: live fill
	// only. Any thread (one reader object per calling worker: the scratch row buffer is the reader's).
	class P1Reader : public VpSkeleton::IP1Source
	{
	public:
		explicit P1Reader(VpSkeleton::PublishedEngine8Fn published = VpSkeleton::PublishedEngine8Fn()) : m_published(std::move(published)) {}
		P1Reader(const P1Reader&) = delete;
		P1Reader& operator=(const P1Reader&) = delete;

		bool ReadEngine8(uint64_t seq, const VpvAnalysisLumaSource& source, std::vector<uint8_t>& out, int& hw, int& hh,
			VpSkeleton::P1ReadKind& how) override;

		uint64_t LanePublished() const { return m_lanePublished.load(std::memory_order_relaxed); }
		uint64_t FilledByMotion() const { return m_filledByMotion.load(std::memory_order_relaxed); }   // p1FilledByMotion
		uint64_t SeqlockRetries() const { return m_seqlockRetries.load(std::memory_order_relaxed); }   // Recycled copies (then live)
		uint64_t Unread() const { return m_unread.load(std::memory_order_relaxed); }

	private:
		VpSkeleton::PublishedEngine8Fn m_published;
		std::atomic<uint64_t> m_lanePublished{ 0 };
		std::atomic<uint64_t> m_filledByMotion{ 0 };
		std::atomic<uint64_t> m_seqlockRetries{ 0 };
		std::atomic<uint64_t> m_unread{ 0 };
	};

	// Sample().luma for [x0, x0 + count) of row y, in the sampler's domain, as Q6 (the 10-bit analysis axis x 64,
	// AnalysisAxis10.h; 2026-11-21 precision fix: nothing is floored to ten bits here). In this order:
	//   the 16-bit plane formats (P010 / P210 / decoded DV): the lanes ARE Q6. A limited decoded-DV lane is read in place
	//     (a 12-bit lane keeps its two fraction bits); P010 / P210 lanes are ten-bit containers, so their six padding bits
	//     are masked off (0xFFC0) and never read as a fraction; a full-range plane maps through PlaneLuma, interpolated between the whole codes (exact at
	//     every whole code, so a ten-bit-origin lane gives PlaneLuma(code) x 64, the value Sample() gives);
	//   the shared plane, the row decoder, or the per-pixel sampler: 10-bit Sample() codes, carried exactly as code x 64.
	class LumaRowReader
	{
	public:
		explicit LumaRowReader(const VpvAnalysisLumaSource& source) : m_source(source) {}
		const uint16_t* RowQ6(int y, int x0, int count);

	private:
		VpvAnalysisLumaSource m_source;
		std::vector<uint16_t> m_buffer;
		std::vector<uint16_t> m_planeQ6;   // full-range plane: lane Q6 -> Sample()'s domain in Q6 (built on first use)
	};

	// ---- Reductions (CPU path and the tests' reference) ----
	struct Measured
	{
		FrameAnalysis::LumaStats luma;
		FrameAnalysis::RangeOccupancy range;
	};

	class Reducer
	{
	public:
		// `studio` maps the sampler's codes to studio codes (StudioLumaMap); the reducer applies it on the Q6 axis,
		// interpolated between whole codes (exact at every whole code).
		Reducer(const FrameAnalysis::Rect& picture, const std::array<uint16_t, 1024>& studio, bool smoothFullToLimited16 = false);
		// Row y's sampler values as Q6 (LumaRowReader::RowQ6) for [picture.left, picture.right). Rows outside are ignored.
		// Mean / APL, BTB / WTW / near-black / clipped shares use the exact Q6 value; the record's
		// histogram and its integer minimum / percentiles / maximum are whole studio codes (the Store contract).
		void AddRowQ6(int y, const uint16_t* q6);
		// W21-2: row y of a wide tap for [picture.left, picture.right): `codes` are raw tap codes of `lane`'s law, and the Q6 axis value
		// of each is lane.MsbAlign(code) (the ONE MSB-align law, LaneInterfaces.h; 12-bit DV: msbShift 4). Already studio-range (Reduce
		// maps a full-range-tagged frame first); accumulated directly on the exact Q6 histogram (4d + 4h). Do not mix with
		// AddRowQ6 on one Reducer.
		void AddRowWide(int y, const uint16_t* codes, const VpSkeleton::SourceFrameView& lane);
		Measured Finish();

	private:
		FrameAnalysis::Rect m_picture;
		std::vector<uint16_t> m_studioQ6;     // sampler Q6 -> studio Q6 (65536 entries)
		std::vector<uint32_t> m_q6Histogram;  // studio Q6 counts (65536 entries)
		uint64_t m_samples = 0;
		bool m_wide = false;
		uint64_t m_sumQ6 = 0;
		uint32_t m_minQ6 = 0xffffffffu, m_maxQ6 = 0;
	};

	// The whole picture in one call (tests, CPU fallback). False when the source cannot be read.
	// A valid packed DV source is read through its 12-bit tap. `tap12`: the frame's already-decoded 12-bit view (Process passes its one
	// shared decode); null (or a view of another frame size / law) decodes it here through SourceViewOf12 (counted there). Only when that
	// decode is refused (counted, Ctrl+I) does the DV frame fall back to the 10-bit read.
	bool Reduce(const VpvAnalysisLumaSource& source, const FrameAnalysis::Rect& picture, Measured& out,
		const VpSkeleton::SourceFrameView* tap12 = nullptr);

	// W21 FIN (rule 1): the frame's 12-bit decode SHARED with its other readers. ShareViewOf12 decodes through SourceViewOf12 (counted
	// there) and keeps the view for FindSharedViewOf12, keyed by the source sequence and the frame's bytes / layout (seq 0: not kept).
	// Bounded (half the plane pool); a sequence that does not advance starts the set again; ReleasePlanePool empties it.
	// FindSharedViewOf12 (the source-resolution look-ahead walk, SourceAheadWalk.h) only reads: false when the frame's view is no longer
	// held (the walk then reads its own samples and counts them as a private site).
	// `host` = the renderer key of Host::Owner (Job::host; the look-ahead walk passes its Impl): each host keeps its OWN bounded set, so
	// two hosts never read or clear each other's views. nullptr = the unowned set (tests, ownerless callers).
	bool ShareViewOf12(uint64_t seq, const VpvAnalysisLumaSource& source, VpSkeleton::SourceFrameView& view, const void* host = nullptr);
	bool FindSharedViewOf12(uint64_t seq, const VpvAnalysisLumaSource& source, VpSkeleton::SourceFrameView& view, const void* host = nullptr);

	// W21-2: build the source-resolution look-ahead sampler for a prepared frame (12-bit shared/fallback tap for packed DV, 10-bit
	// otherwise). Compiled in VpFrameAnalysis.cpp so SourceAheadWalk.h stays thin in LibplaceboVideoRenderer's TU.
	struct LookAheadTap12State
	{
		VpvAnalysisLumaSource source;
		VpSkeleton::SourceFrameView shared;
		int how = 0;   // 0 = no sample read yet, 1 = the shared 12-bit decode, 2 = own samples (counted)
		// The monitor whose look-ahead era the private read is counted in (null: era 0). A re-read after the monitor's era moved
		// (a discontinuity, a frame-bound change) is a recompute after invalidation, a fresh compute-once cell.
		// Held as a callable so this Lib-compiled header and VpFrameAnalysis.cpp never include SourceResolutionMonitor.h (it pulls in
		// libplacebo, which the Lib project has no include path for); the renderer-side SourceAheadWalk.h binds Monitor::LookAheadEra.
		std::function<uint64_t()> lookAheadEra;
	};
	SourceResolutionMonitor::CodedLumaSampler MakeLookAheadSampler(uint64_t sequence, const VpvAnalysisLumaSource& luma,
		const void* host, LookAheadTap12State& state);

	// ---- The producer ----
	struct Job
	{
		FrameAnalysis::Identity identity;   // identity.seq is the ring key; picture = Bill's crop or full raster
		VpvAnalysisLumaSource source;       // keeps the frame's buffer (and shared plane) alive
		bool decodePlane = true;            // fill the shared luma plane (some reader wants full luma)
		bool measure = true;                // compute the measured groups
		bool recordAlreadyBegun = false;    // OnArrival already called Begin + PublishCadence + MarkRepeat
		const void* owner = nullptr;        // set when a SourceFrameTap sink of this renderer wants the decoded plane
		const void* host = nullptr;         // the renderer key of Host::Owner (always set when owned): keys the kept 12-bit views
		uint64_t epoch = 0;                 // LN-5: the store's discontinuity epoch at Submit (set by Producer::Submit)
	};

	// Decode + reduce + publish, on the calling thread (the worker; tests call it directly).
	void Process(FrameAnalysis::Store& store, const Job& job);

	class Producer
	{
	public:
		explicit Producer(FrameAnalysis::Store& store) : m_store(store) {}
		~Producer() { Stop(); }
		Producer(const Producer&) = delete;
		Producer& operator=(const Producer&) = delete;

		void Start();
		void Stop();
		bool Running() const { return m_running.load(std::memory_order_acquire); }

		// Opens the record and queues the job; never waits for the worker. Capacity = the store's
		// ring depth (a job older than that would be evicted anyway).
		void Submit(Job job);
		// Processes everything queued on the calling thread (tests; Stop()).
		void Drain();

		uint64_t Processed() const { return m_processed.load(std::memory_order_relaxed); }
		uint64_t Dropped() const { return m_dropped.load(std::memory_order_relaxed); }
		// LN-5: queued jobs discarded unprocessed because a discontinuity (Invalidate) came after they were queued.
		uint64_t StaleDropped() const { return m_staleDropped.load(std::memory_order_relaxed); }
		double LastMs() const { return m_lastMs.load(std::memory_order_relaxed); }
		// A visible fallback reason while jobs are being dropped (the worker is behind), else false.
		bool Behind(std::string& reason) const;

	private:
		void Run();
		bool DropIfStale(const Job& job);   // LN-5: true (and counted) when the job predates the last Invalidate
		FrameAnalysis::Store& m_store;
		mutable std::mutex m_mutex;
		std::condition_variable m_wake;
		std::deque<Job> m_jobs;
		std::thread m_thread;
		bool m_stop = false;
		std::atomic<bool> m_running{ false };
		std::atomic<uint64_t> m_processed{ 0 };
		std::atomic<uint64_t> m_dropped{ 0 };
		std::atomic<uint64_t> m_staleDropped{ 0 };
		uint64_t m_cleanSinceDrop = 0;   // submissions without a drop since the last one
		std::atomic<double> m_lastMs{ 0.0 };
	};
}
