// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/lib/QueuedFrameStatistics.h>
#include "LedMeasurement.h"
#include <VP-V/modules/input/source_analysis/AnalysisAxis10.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Lookahead statistics for mode: compensate (docs/VP-led-drive-answers-2.md
// B6). Queued frames are raw captures, not yet rendered, so they cannot be
// measured at PRE_OUTPUT. Instead each luma sample goes through a 1D transfer
// that predicts the rendered value (input transfer, tone map at the target
// nits, output_gamma; built by LedRawTransfer from the renderer's own
// colour-mapping settings), and the blocks are measured exactly like the GPU
// pass. The module corrects the predictions against the exact measurement of
// each frame once it is rendered.
namespace LedDrive
{
	// Entries over the normalised input signal (0 = black, 1 = white after
	// the range expansion); values are the normalised PRE_OUTPUT signal in the
	// target transfer, before the gamma boost.
	constexpr int RAW_TRANSFER_SIZE = 1024;
	using RawTransfer = std::vector<float>;

	// The identity transfer (output = input), used until the renderer has
	// built a real one.
	RawTransfer IdentityRawTransfer();

	// W4-6.9 (T2#6): lightweight P11 block-mean view for fast CPU lookahead without raw pixel walks.
	struct P11BlockStats
	{
		const float* blockMeanY = nullptr;     // required: gridW * gridH mean luma in 10-bit codes (RegionEvidence S0.x)
		const float* blockMaxY = nullptr;      // optional: gridW * gridH max luma in 10-bit codes (S0.z)
		const float* blockCoverage = nullptr;  // optional: gridW * gridH picture coverage [0, 1] (S4.x; null = 1.0)
		int gridW = 0, gridH = 0;
		int blockSize = 16;
		int frameW = 0, frameH = 0;
		bool fullRange = false;
	};

	// What the look-ahead needs from the drive (LED module re-cut, migration-m2-plan.md "LED module
	// boundaries"): LedDriveModule (drive.led_compensation) implements it, so drive.led_measure no
	// longer includes the module. Every call is thread-safe on the implementation's side.
	class IPredictionSink
	{
	public:
		virtual ~IPredictionSink() = default;
		virtual bool WantsPredictions() const = 0;
		virtual void SetLookaheadDepth(size_t futureFrames) = 0;
		virtual uint64_t ConfigGeneration() const = 0;
		virtual uint64_t LookaheadEpoch() const = 0;
		virtual LedDriveConfig Config() const = 0;
		virtual std::shared_ptr<const RawTransfer> CurrentRawTransfer() const = 0;
		virtual double DisplayGamma() const = 0;
		// FIX1 MUST 6: colour.appearance replaces the gamma boost this frame (the measurement then sees no boost either).
		virtual bool BoostReplaced() const { return false; }
		virtual int SourceRange() const = 0;
		virtual double SourceFramePeriodMs() const = 0;
		virtual void SubmitPrediction(uint64_t sequence, const FrameStats& predicted) = 0;
		// FIX-LED-CUT-U7: the scene-cut reader the walk's StatsBuilder uses (empty = the builder's default get-or-compute reader). Tests
		// inject one per module; the walk applies it before every Build.
		virtual SceneCutFn SceneReader() const { return SceneCutFn(); }
		virtual SceneVerdictFn SceneVerdictReader() const { return SceneVerdictFn(); }
		// W4-6.9 (T2#6): optional P11 block-stats and P7 pan-speed readers (default false in LedLookahead.cpp).
		virtual bool ReadP11Blocks(uint64_t sourceSequence, P11BlockStats& out, std::vector<float>& scratchMean, std::vector<float>& scratchMax, std::vector<float>& scratchCov) const;
		virtual bool ReadPanSpeed(uint64_t sourceSequence, float& panSpeedPxPerFrame, int& frameWidth) const;
	};

	// Whether the luma reader returns full-range codes for this source (8-bit
	// and 12-bit RGB) rather than limited-range ones (YUV, 10-bit RGB). Its
	// RGB luma uses BT.709 (or BT.2020) weights where the exact pass uses
	// apl_weights; the correction ratio absorbs the difference.
	// audit 2026-10-16: false whenever kAnalysisLumaSampleLimitedDomain (the
	// sampler emits limited codes for every format).
	bool LumaIsFullRange(const VpvAnalysisLumaSource& luma);
	// audit 2026-10-16: the source's own codes are full range and Sample()
	// mapped them to the limited domain (8-bit/12-bit RGB, DV SDR-tunnel RGB,
	// full-range YCbCr planes). MeasureRawFrame recovers the source code
	// before applying source_range, so the auto range reads these as full.
	bool SampleRemapsFullRange(const VpvAnalysisLumaSource& luma);

	// Measures a raw frame the way the GPU pass measures a rendered one: 3x3
	// block means of the mapped luma, in code units, on a block grid of at
	// most 96 x 54 within the active picture (APL, histogram, cells; the
	// peak below). transfer: RAW_TRANSFER_SIZE
	// entries, already raised to the gamma boost. range: the captured
	// signal's range as the picture uses it (source_range: 1 full, 0
	// limited); -1 = from the format (LumaIsFullRange).
	// Hunt 2 (owner 2026-10-17): the look-ahead's measurement made the same
	// as the exact one. peakFullCoverage (led_peak_full_coverage): the peak
	// is AreaAveragedMaximum over the active picture, boxes the script's
	// share of the screen; screenWidth/Height: the output screen in this
	// frame's raster pixels (0 = the frame fills it). masks (led_picture_only,
	// raster pixels): left out of the peak and of every block. The peak
	// counts every pixel (FullCoveragePeak: a row reader, a code table and a
	// separable box sum, about 2-3 ms for a 4K P010 frame on one core).
	struct RawMeasureOptions
	{
		bool peakFullCoverage = true;
		double screenWidth = 0.0, screenHeight = 0.0;
		PixelRect masks[MAX_MASK_RECTS];
		int maskCount = 0;
	};

	// Every 10-bit code Sample() can return.
	constexpr int LUMA_CODES = 1024;
	using LumaValueTable = std::array<float, LUMA_CODES>;
	// W21-2: the value table read at a Q6 axis value (axis code x 64, the 16-bit lane scale): linear between the two whole-code
	// entries, so an integer code (fraction 0) returns its entry exactly and a 12-bit tap code lands between them. The last entry is
	// held past it. Monotonic whenever the table is.
	inline float TableValueQ6(const LumaValueTable& table, uint32_t q6)
	{
		const uint32_t whole = q6 >> Vpv::AnalysisDomain::kAxisFractionBits; // PRECISION-OK HIST-BIN: 10-bit histogram bin index from Q6 analysis axis
		if (whole >= static_cast<uint32_t>(LUMA_CODES - 1)) return table[LUMA_CODES - 1];
		const uint32_t part = q6 & ((1u << Vpv::AnalysisDomain::kAxisFractionBits) - 1u);
		if (part == 0) return table[whole];
		return table[whole] + (table[whole + 1] - table[whole]) *
			(static_cast<float>(part) / static_cast<float>(1u << Vpv::AnalysisDomain::kAxisFractionBits));
	}
	// The table for the codes 0..codeMaximum of a wide tap whose Q6 value is code << msbShift (the 12-bit DV tap: 4095, shift 4):
	// entry c = TableValueQ6(table, c << msbShift). Shift 6 reproduces `table` exactly (the 10-bit lane). Held for the DV wiring
	// (W21-5, with the waiver of the Sample()-oracle test); no production reader uses it yet.
	std::vector<float> WideValueTable(const LumaValueTable& table, uint32_t codeMaximum, int msbShift);
	// The raw measurement's per-pixel mapping as a table: a Sample() luma
	// code to its boosted signal (normally 0..1) through `transfer` (RAW_TRANSFER_SIZE
	// entries) under `range` (as MeasureRawFrame).
	LumaValueTable PeakValueTable(const VpvAnalysisLumaSource& luma, const std::vector<float>& transfer, int range);
	// COL-04: reusable scratch state for FullCoveragePeakWithScratch / MeasureRawFrameWithScratch.
	// Caches geometry/tap tables in AreaPeakAccumulator (reset every frame) and the row decode buffer.
	struct PeakMeasureScratch
	{
		std::unique_ptr<AreaPeakAccumulator> accumulator;
		std::vector<uint16_t> rowCodes;
	};

	// Hunt 2 (look-ahead cost, owner 2026-10-17): AreaAveragedMaximum of the
	// table's values over [left,right) x [top,bottom) at every pixel, read a
	// row at a time (VpvAnalysisLumaSource::SampleLumaRow) into an
	// AreaPeakAccumulator. Same boxes, masks and result (within float
	// rounding); -1 when no box was measured.
	double FullCoveragePeak(const VpvAnalysisLumaSource& luma, int left, int top, int right, int bottom,
		const LumaValueTable& table, double screenW, double screenH, const PixelRect* masks, int maskCount);
	double FullCoveragePeakWithScratch(const VpvAnalysisLumaSource& luma, int left, int top, int right, int bottom,
		const LumaValueTable& table, double screenW, double screenH, const PixelRect* masks, int maskCount,
		PeakMeasureScratch& scratch);

	bool MeasureRawFrame(const VpvAnalysisLumaSource& luma, const QueuedFrameStatistics::PictureRect& rect,
		const std::vector<float>& transfer, RawMeasurement& out, int range = -1,
		const RawMeasureOptions* options = nullptr);
	bool MeasureRawFrameWithScratch(const VpvAnalysisLumaSource& luma, const QueuedFrameStatistics::PictureRect& rect,
		const std::vector<float>& transfer, RawMeasurement& out, int range,
		const RawMeasureOptions* options, PeakMeasureScratch& scratch);

	// W4-6.9 (T2#6): fast P11/P12 lookahead measurement directly from P11 block means + boosted transfer LUT.
	// Returns false (setting optional fallbackReason visibly) when P11 is absent/invalid, masks are active, or full-coverage peak is required.
	bool MeasureFromP11Blocks(const P11BlockStats& p11, const QueuedFrameStatistics::PictureRect& rect, const std::vector<float>& transfer, RawMeasurement& out, int range = -1, const RawMeasureOptions* options = nullptr, std::string* fallbackReason = nullptr);

	// Subscribes the module to the renderer's queued-frame walk. Each frame is
	// measured once, the first time the walk sees it, in source order, so the
	// raw cut and fade detection see every frame exactly once.
	class LookaheadObserver : public QueuedFrameStatistics::IObserver
	{
	public:
		explicit LookaheadObserver(IPredictionSink& module);
		void BeginWalk(size_t futureFrames) override;
		void ObserveFrame(uint64_t sourceSequence, size_t framesAhead,
			const VpvAnalysisLumaSource& luma, const QueuedFrameStatistics::PictureRect& activePicture) override;
		// Efficiency round 2026-10-18: ObserveFrame's own early returns (predictions off, a frame
		// already measured), checked without measuring.
		bool WantsFrame(uint64_t sourceSequence) const override;
		// Hunt 2 (owner 2026-10-17), from the render thread every frame: the
		// output screen in source raster pixels (the script's box size; 0 =
		// the frame fills the screen) and the current frame's detected
		// subtitle rectangles in source raster pixels (led_picture_only; none
		// = unmasked). Queued frames have not been through the subtitle
		// detection yet, so the current frame's box stands for them: a cue
		// usually stays in place, and the exact measurement of each frame
		// corrects the prediction once it is rendered.
		void SetPictureGeometry(double screenWidth, double screenHeight, const PixelRect* masks, int count);
		unsigned long long P11LookaheadHits() const;
		unsigned long long P11LookaheadFallbacks() const;
		std::string LastP11LookaheadFallback() const;

	private:
		IPredictionSink& module;
		StatsBuilder builder;
		LedDriveConfig cachedConfig;    // POD1-M7: cached on ConfigGeneration() (zero per-frame Config() copy)
		uint64_t builderGeneration = 0;
		uint64_t lastSequence = 0;
		// Hunt 3 (LED1): the builder's clock. sourceSequence x the current
		// source period jumped backwards whenever the rate changed (pulldown
		// lock lost: film frames counted at the capture period) or a stream
		// restarted its sequence, so the persistence windows never expired.
		// Instead each newly measured frame advances it by the frames since
		// the last one at the current period: monotonic by construction.
		double streamTimeMs = 0.0;
		bool haveStreamTime = false;
		// Hunt 3 (LED2): LedDriveModule::ResetLookahead()'s count when this
		// observer last started a stream (its state is dropped on a change).
		uint64_t streamEpoch = 0;
		std::shared_ptr<const RawTransfer> transfer;
		std::vector<float> boosted;
		double boostedExponent = 0.0;   // the boost the table was built with
		double boostedKnee = -1.0;
		double boostedKneeWidth = -1.0;
		mutable std::mutex geometryMutex;
		RawMeasureOptions geometry;     // under geometryMutex
		std::string lastP11LookaheadFallback;        // under geometryMutex
		std::string publishedP11LookaheadFallback;   // look-ahead thread only: mirrors lastP11LookaheadFallback
		std::string loggedP11LookaheadFallback;      // look-ahead thread only
		std::string p11FallbackScratch;              // look-ahead thread only
		std::atomic<unsigned long long> p11LookaheadHits;
		std::atomic<unsigned long long> p11LookaheadFallbacks;
		std::vector<float> p11MeanScratch, p11MaxScratch, p11CovScratch;
		PeakMeasureScratch peakScratch;              // look-ahead thread only (COL-04)
	};
}
