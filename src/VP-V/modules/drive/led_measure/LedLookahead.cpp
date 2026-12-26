// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "LedLookahead.h"
#include <DebugLog.h>
#include <VP-V/modules/input/source_analysis/AnalysisAxis10.h> // S-2a: the axis maximum (one constant, rule 20)


#include <algorithm>
#include <cmath>

namespace LedDrive
{
	RawTransfer IdentityRawTransfer()
	{
		RawTransfer identity(RAW_TRANSFER_SIZE);
		for (int i = 0; i < RAW_TRANSFER_SIZE; ++i)
			identity[i] = static_cast<float>(i) / (RAW_TRANSFER_SIZE - 1);
		return identity;
	}

	bool SampleRemapsFullRange(const VpvAnalysisLumaSource& luma)
	{
		// audit 2026-10-16: Sample() maps natively full-range sources (8-bit
		// and 12-bit RGB, the DV SDR-tunnel RGB, full-range YCbCr planes) to
		// the limited code domain: Y = 64 + 876/1023 * Y'.
		// Merge 2026-10-31: the source says whether it mapped (DIV-AN-01 is an either/or now).
		return luma.MapsToLimitedDomain();
	}

	bool LumaIsFullRange(const VpvAnalysisLumaSource& luma)
	{
		// audit 2026-10-16: with the limited-domain sampler, Sample() never
		// returns full-range codes (reading them as 0-1023 again was a double
		// conversion: full-range RGB black read ~6%).
		return luma.CodesFullRange();
	}

	LumaValueTable PeakValueTable(const VpvAnalysisLumaSource& luma, const std::vector<float>& transfer, int range)
	{
		LumaValueTable table{};
		if (transfer.size() != RAW_TRANSFER_SIZE) return table;
		// audit 2026-10-16: source_range describes the captured codes. Where
		// Sample() remapped full-range codes to the limited domain, the source
		// code is recovered first, so auto and full read the remapped code as
		// limited (no second conversion) and a forced limited still reads the
		// source's own codes as 64-940.
		const bool remapped = SampleRemapsFullRange(luma);
		const bool full = range >= 0 ? range == 1 : (remapped || LumaIsFullRange(luma));
		for (int code = 0; code < LUMA_CODES; ++code)
		{
			const double sourceCode = remapped ? (code - 64.0) * static_cast<double>(Vpv::AnalysisDomain::kAxisMax) / 876.0 : code;
			const double signal = full ? sourceCode / static_cast<double>(Vpv::AnalysisDomain::kAxisMax) : (sourceCode - 64.0) / 876.0;
			const int index = static_cast<int>(std::lround(
				std::max(0.0, std::min(signal, 1.0)) * (RAW_TRANSFER_SIZE - 1)));
			table[code] = transfer[index];
		}
		return table;
	}

	std::vector<float> WideValueTable(const LumaValueTable& table, uint32_t codeMaximum, int msbShift)
	{
		std::vector<float> wide(static_cast<size_t>(codeMaximum) + 1u);
		// The lane value is the code MSB-aligned on the 16-bit lane scale: a code of BitsOf(codeMaximum) bits shifts by at most
		// 16 - bits (the 10-bit axis: 6, the 12-bit DV tap: 4), derived from the declared range, not a literal.
		constexpr int kLaneBits = 16;
		const int shift = std::max(0, std::min(msbShift, kLaneBits - Vpv::AnalysisDomain::BitsOf(codeMaximum)));
		for (uint32_t code = 0; code <= codeMaximum; ++code)
			wide[code] = TableValueQ6(table, code << shift);
		return wide;
	}

	double FullCoveragePeakWithScratch(const VpvAnalysisLumaSource& luma, int left, int top, int right, int bottom,
		const LumaValueTable& table, double screenW, double screenH, const PixelRect* masks, int maskCount,
		PeakMeasureScratch& scratch)
	{
		left = std::max(0, left);
		top = std::max(0, top);
		right = std::min(luma.width, right);
		bottom = std::min(luma.height, bottom);
		const int width = right - left, height = bottom - top;
		if (width <= 0 || height <= 0 || !luma.IsValid()) return -1.0;
		maskCount = std::max(0, std::min(maskCount, MAX_MASK_RECTS));
		if (scratch.accumulator && scratch.accumulator->MatchesGeometry(width, height, screenW, screenH))
			scratch.accumulator->Reset();
		else
			scratch.accumulator = std::make_unique<AreaPeakAccumulator>(width, height, screenW, screenH);
		AreaPeakAccumulator& accumulator = *scratch.accumulator;
		// The accumulator's values are the template's, clamped to 0..1.
		LumaValueTable clamped;
		for (int code = 0; code < LUMA_CODES; ++code)
			clamped[code] = std::max(0.0f, std::min(table[code], 1.0f));
		// The 16-bit plane formats are read in place, the table indexed by the
		// lane's upper ten bits; other formats read the frame's shared luma
		// decode (WP-23, Sample().luma per pixel) or are decoded a row at a time.
		const bool plane = luma.LumaPlaneRow(top) != nullptr;
		const bool shared = !plane && luma.SharedLumaRow(top) != nullptr;
		LumaValueTable planeTable{};
		if (plane)
			for (int code = 0; code < LUMA_CODES; ++code)
				planeTable[code] = clamped[luma.PlaneLuma(static_cast<uint16_t>(code))];
		if (!plane && !shared && scratch.rowCodes.size() < static_cast<size_t>(width))
			scratch.rowCodes.resize(static_cast<size_t>(width));
		AreaPeakAccumulator::Span spans[MAX_MASK_RECTS];
		for (int y = top; y < bottom; ++y)
		{
			const uint16_t* planeRow = plane ? luma.LumaPlaneRow(y) : nullptr;
			const uint16_t* sharedRow = shared ? luma.SharedLumaRow(y) : nullptr;
			if (plane ? !planeRow : shared ? !sharedRow : !luma.SampleLumaRow(left, y, width, scratch.rowCodes.data()))
			{
				// A format the row reader cannot decode: the per-pixel reference.
				auto value = [&](int x, int yy, double& v)
				{
					AnalysisLumaSample sample;
					if (!luma.Sample(x, yy, sample)) return false;
					v = table[std::min<int>(sample.luma, LUMA_CODES - 1)];
					return true;
				};
				return AreaAveragedMaximum(value, left, top, right, bottom, screenW, screenH, masks, maskCount);
			}
			// The masks crossing this row as pixel spans: a pixel is masked
			// when its centre lies inside (PixelRect::Contains).
			int count = 0;
			for (int m = 0; m < maskCount; ++m)
			{
				const PixelRect& r = masks[m];
				if (!(y + 0.5 >= r.y0 && y + 0.5 < r.y1)) continue;
				int x0 = static_cast<int>(std::max<double>(left, std::min<double>(right, std::ceil(r.x0 - 0.5))));
				int x1 = static_cast<int>(std::max<double>(left, std::min<double>(right, std::ceil(r.x1 - 0.5))));
				while (x0 > left && r.Contains(x0 - 1 + 0.5, y + 0.5)) --x0;
				while (x0 < x1 && !r.Contains(x0 + 0.5, y + 0.5)) ++x0;
				while (x1 < right && r.Contains(x1 + 0.5, y + 0.5)) ++x1;
				while (x1 > x0 && !r.Contains(x1 - 1 + 0.5, y + 0.5)) --x1;
				if (x1 > x0) spans[count++] = { x0 - left, x1 - left };
			}
			// Sorted and merged.
			std::sort(spans, spans + count, [](const auto& a, const auto& b) { return a.x0 < b.x0; });
			int merged = 0;
			for (int i = 0; i < count; ++i)
				if (merged > 0 && spans[i].x0 <= spans[merged - 1].x1)
					spans[merged - 1].x1 = std::max(spans[merged - 1].x1, spans[i].x1);
				else
					spans[merged++] = spans[i];
			if (plane)
				accumulator.AddRow(planeRow + left, 6, planeTable.data(), spans, merged, true);
			else if (shared)
				accumulator.AddRow(sharedRow + left, 0, clamped.data(), spans, merged);
			else
				accumulator.AddRow(scratch.rowCodes.data(), 0, clamped.data(), spans, merged);
		}
		return accumulator.Result();
	}

	double FullCoveragePeak(const VpvAnalysisLumaSource& luma, int left, int top, int right, int bottom,
		const LumaValueTable& table, double screenW, double screenH, const PixelRect* masks, int maskCount)
	{
		PeakMeasureScratch scratch;
		return FullCoveragePeakWithScratch(luma, left, top, right, bottom, table, screenW, screenH, masks, maskCount, scratch);
	}

	bool MeasureRawFrameWithScratch(const VpvAnalysisLumaSource& luma, const QueuedFrameStatistics::PictureRect& rect,
		const std::vector<float>& transfer, RawMeasurement& out, int range, const RawMeasureOptions* optionsIn,
		PeakMeasureScratch& scratch)
	{
		static const RawMeasureOptions defaults{};
		const RawMeasureOptions& options = optionsIn ? *optionsIn : defaults;
		out = RawMeasurement{};
		if (!luma.IsValid() || transfer.size() != RAW_TRANSFER_SIZE) return false;
		const int left = std::max(0, rect.left), top = std::max(0, rect.top);
		const int right = std::min(luma.width, rect.right), bottom = std::min(luma.height, rect.bottom);
		const int width = right - left, height = bottom - top;
		if (width < 3 || height < 3) return false;
		const int blocksX = std::min(96, width / 3), blocksY = std::min(54, height / 3);
		const double stepX = static_cast<double>(width) / blocksX;
		const double stepY = static_cast<double>(height) / blocksY;
		// One pixel's mapped (boosted) signal, 0..1, through the code table.
		const LumaValueTable table = PeakValueTable(luma, transfer, range);
		auto mapped = [&](int x, int y, double& value)
		{
			uint16_t code = 0;
			if (!luma.SampleLuma(x, y, code)) return false;   // WP-23: the shared decode when ready
			value = table[std::min<int>(code, LUMA_CODES - 1)];
			return true;
		};
		const int maskCount = std::max(0, std::min(options.maskCount, MAX_MASK_RECTS));
		for (int by = 0; by < blocksY; ++by)
			for (int bx = 0; bx < blocksX; ++bx)
			{
				const int ox = left + static_cast<int>(bx * stepX);
				const int oy = top + static_cast<int>(by * stepY);
				// Hunt 2 (led_picture_only): a block centred in a mask is left out.
				bool masked = false;
				for (int m = 0; m < maskCount && !masked; ++m)
					masked = options.masks[m].Contains(ox + 1.5, oy + 1.5);
				if (masked) continue;
				double acc = 0.0;
				int samples = 0;
				for (int dy = 0; dy < 3; ++dy)
					for (int dx = 0; dx < 3; ++dx)
					{
						double value = 0.0;
						if (!mapped(std::min(ox + dx, right - 1), std::min(oy + dy, bottom - 1), value))
							continue;
						acc += value;
						++samples;
					}
				if (samples == 0) continue;
				const double code = 16.0 + 219.0 * std::max(0.0, std::min(acc / samples, 1.0));
				const uint32_t scaled = static_cast<uint32_t>(code * SUM_SCALE + 0.5);
				out.histogram[std::min(static_cast<int>(code), HISTOGRAM_BINS - 1)] += 1;
				out.sum += scaled;
				out.blocks += 1;
				out.maximum = std::max(out.maximum, scaled);
			}
		if (out.blocks > 0 && options.peakFullCoverage)
		{
			// Hunt 2 (led_peak_full_coverage): the peak over the whole picture,
			// every pixel counted.
			const double peak = FullCoveragePeakWithScratch(luma, left, top, right, bottom, table,
				options.screenWidth > 0.0 ? options.screenWidth : luma.width,
				options.screenHeight > 0.0 ? options.screenHeight : luma.height,
				options.masks, maskCount, scratch);
			out.maximum = peak >= 0.0 ? static_cast<uint32_t>(peak * SUM_SCALE + 0.5) : 0u;
		}
		return out.blocks > 0;
	}

	bool MeasureRawFrame(const VpvAnalysisLumaSource& luma, const QueuedFrameStatistics::PictureRect& rect,
		const std::vector<float>& transfer, RawMeasurement& out, int range, const RawMeasureOptions* optionsIn)
	{
		PeakMeasureScratch scratch;
		return MeasureRawFrameWithScratch(luma, rect, transfer, out, range, optionsIn, scratch);
	}

	bool MeasureFromP11Blocks(const P11BlockStats& p11, const QueuedFrameStatistics::PictureRect& rect,
		const std::vector<float>& transfer, RawMeasurement& out, int range,
		const RawMeasureOptions* optionsIn, std::string* fallbackReason)
	{
		static const RawMeasureOptions defaults{};
		const RawMeasureOptions& options = optionsIn ? *optionsIn : defaults;
		out = RawMeasurement{};
		auto fail = [&](const char* why) {
			if (fallbackReason) *fallbackReason = why;
			return false;
		};
		if (!p11.blockMeanY || p11.gridW <= 0 || p11.gridH <= 0 || p11.blockSize <= 0 || p11.frameW <= 0 || p11.frameH <= 0)
			return fail("P11 block stats absent or invalid");
		if (transfer.size() != RAW_TRANSFER_SIZE)
			return fail("invalid transfer LUT size");
		if (options.maskCount > 0)
			return fail("subtitle/overlay masks active (MeasureRawFrame required)");
		if (options.peakFullCoverage)
			return fail("full-coverage pixel peak required (MeasureRawFrame required)");
		const int left = std::max(0, rect.left), top = std::max(0, rect.top);
		const int right = std::min(p11.frameW, rect.right), bottom = std::min(p11.frameH, rect.bottom);
		if (right - left < 3 || bottom - top < 3)
			return fail("active picture too small");

		// W4-SEAL-FIX (M-2): P11 blockMeanY carries its own luma-domain contract (RegionEvidence::kMeanY
		// is always 10-bit studio codes [64..940], so p11.fullRange == false even on full-range captures).
		// Never let raw source `range == 1` override p11.fullRange and lift studio blacks.
		(void)range;
		const bool full = p11.fullRange;
		LumaValueTable table{};
		for (int code = 0; code < LUMA_CODES; ++code)
		{
			const double signal = full
				? static_cast<double>(code) / static_cast<double>(Vpv::AnalysisDomain::kAxisMax)
				: (static_cast<double>(code) - 64.0) / 876.0;
			const int index = static_cast<int>(std::lround(
				std::max(0.0, std::min(signal, 1.0)) * (RAW_TRANSFER_SIZE - 1)));
			table[code] = transfer[index];
		}
		auto lookupTable = [&](double code10) -> double {
			const double clamped = std::max(0.0, std::min(code10, static_cast<double>(LUMA_CODES - 1)));
			const int i0 = static_cast<int>(std::floor(clamped));
			const int i1 = std::min(i0 + 1, LUMA_CODES - 1);
			const double frac = clamped - static_cast<double>(i0);
			return static_cast<double>(table[i0]) + (static_cast<double>(table[i1]) - static_cast<double>(table[i0])) * frac;
		};

		const double blockPx = static_cast<double>(p11.blockSize);
		for (int by = 0; by < p11.gridH; ++by)
		{
			const double cy = (static_cast<double>(by) + 0.5) * blockPx;
			if (cy < static_cast<double>(top) || cy >= static_cast<double>(bottom))
				continue;
			const size_t rowBase = static_cast<size_t>(by) * static_cast<size_t>(p11.gridW);
			for (int bx = 0; bx < p11.gridW; ++bx)
			{
				const double cx = (static_cast<double>(bx) + 0.5) * blockPx;
				if (cx < static_cast<double>(left) || cx >= static_cast<double>(right))
					continue;
				const size_t idx = rowBase + static_cast<size_t>(bx);
				if (p11.blockCoverage != nullptr && (!std::isfinite(p11.blockCoverage[idx]) || p11.blockCoverage[idx] < 0.5f))
					continue;
				const float meanY = p11.blockMeanY[idx];
				if (!std::isfinite(meanY))
					continue;
				const double sig = lookupTable(static_cast<double>(meanY));
				const double code = 16.0 + 219.0 * std::max(0.0, std::min(sig, 1.0));
				const uint32_t scaled = static_cast<uint32_t>(code * SUM_SCALE + 0.5);
				out.histogram[std::min(static_cast<int>(code), HISTOGRAM_BINS - 1)] += 1;
				out.sum += scaled;
				out.blocks += 1;
				uint32_t peakScaled = scaled;
				if (p11.blockMaxY != nullptr && std::isfinite(p11.blockMaxY[idx]))
				{
					const double maxSig = lookupTable(static_cast<double>(p11.blockMaxY[idx]));
					const double maxCode = 16.0 + 219.0 * std::max(0.0, std::min(maxSig, 1.0));
					peakScaled = std::max(peakScaled, static_cast<uint32_t>(maxCode * SUM_SCALE + 0.5));
				}
				out.maximum = std::max(out.maximum, peakScaled);
			}
		}
		if (out.blocks == 0)
			return fail("P11 had no in-picture blocks");
		if (fallbackReason)
			fallbackReason->clear();
		return true;
	}

	bool IPredictionSink::ReadP11Blocks(uint64_t, P11BlockStats&,
		std::vector<float>&, std::vector<float>&, std::vector<float>&) const
	{
		return false;
	}

	bool IPredictionSink::ReadPanSpeed(uint64_t, float&, int&) const
	{
		return false;
	}

	LookaheadObserver::LookaheadObserver(IPredictionSink& moduleIn)
		: module(moduleIn), builder(LedDriveConfig()), p11LookaheadHits(0), p11LookaheadFallbacks(0)
	{
	}

	void LookaheadObserver::SetPictureGeometry(double screenWidth, double screenHeight,
		const PixelRect* masks, int count)
	{
		std::lock_guard<std::mutex> lock(geometryMutex);
		geometry.screenWidth = screenWidth;
		geometry.screenHeight = screenHeight;
		geometry.maskCount = 0;
		for (int i = 0; masks && i < count && geometry.maskCount < MAX_MASK_RECTS; ++i)
			if (masks[i].x1 > masks[i].x0 && masks[i].y1 > masks[i].y0)
				geometry.masks[geometry.maskCount++] = masks[i];
	}

	unsigned long long LookaheadObserver::P11LookaheadHits() const
	{
		return p11LookaheadHits.load(std::memory_order_relaxed);
	}

	unsigned long long LookaheadObserver::P11LookaheadFallbacks() const
	{
		return p11LookaheadFallbacks.load(std::memory_order_relaxed);
	}

	std::string LookaheadObserver::LastP11LookaheadFallback() const
	{
		std::lock_guard<std::mutex> lock(geometryMutex);
		return lastP11LookaheadFallback;
	}

	void LookaheadObserver::BeginWalk(size_t futureFrames)
	{
		module.SetLookaheadDepth(futureFrames);
	}

	// The same tests, in the same order, as ObserveFrame's returns before it measures. The
	// builder's reset on a settings change is deferred to the next frame measured, which is
	// the first one to use it.
	bool LookaheadObserver::WantsFrame(uint64_t sourceSequence) const
	{
		if (!module.WantsPredictions()) return false;
		if (module.LookaheadEpoch() != streamEpoch) return true;
		return !(sourceSequence != 0 && sourceSequence <= lastSequence &&
			lastSequence - sourceSequence < 1000);
	}

	void LookaheadObserver::ObserveFrame(uint64_t sourceSequence, size_t framesAhead,
		const VpvAnalysisLumaSource& luma, const QueuedFrameStatistics::PictureRect& activePicture)
	{
		(void)framesAhead;
		if (!module.WantsPredictions()) return;
		// Settings changed (or first use): this thread owns the builder.
		const uint64_t generation = module.ConfigGeneration() + 1;
		if (generation != builderGeneration)
		{
			cachedConfig = module.Config();
			builder = StatsBuilder(cachedConfig);
			builderGeneration = generation;
			transfer.reset();
		}
		// Hunt 3 (LED2): a new stream (a hold-over drive adopted by the next
		// file, a sequence restart): the last stream's sequence, windows and
		// clock are dropped, so the new one is measured from its first frame.
		const uint64_t epoch = module.LookaheadEpoch();
		if (epoch != streamEpoch)
		{
			streamEpoch = epoch;
			builder = StatsBuilder(cachedConfig);
			lastSequence = 0;
			haveStreamTime = false;
		}
		// Each frame once, in source order; a jump backwards is a new stream.
		if (sourceSequence != 0 && sourceSequence <= lastSequence &&
			lastSequence - sourceSequence < 1000)
			return;
		const std::shared_ptr<const RawTransfer> current = module.CurrentRawTransfer();
		if (!current)
			return;
		const double boost = BoostExponentUnderAppearance(cachedConfig.gammaBoost, module.DisplayGamma(), module.BoostReplaced());
		const double knee = (std::max)(0.0, cachedConfig.gammaBoostKnee);
		const double kneeWidth = (std::max)(1e-4, cachedConfig.gammaBoostKneeWidth);
		if (current != transfer || boost != boostedExponent || knee != boostedKnee || kneeWidth != boostedKneeWidth)
		{
			transfer = current;
			boostedExponent = boost;
			boostedKnee = knee;
			boostedKneeWidth = kneeWidth;
			boosted.resize(transfer->size());
			for (size_t i = 0; i < transfer->size(); ++i)
			{
				const double s = std::max(0.0, static_cast<double>((*transfer)[i]));
				double v = boost != 1.0 ? std::pow(s, boost) : s;
				if (boost != 1.0 && knee > 0.0)
				{
					const double toe = (boost > 1.0) ? (s * std::pow(knee, boost - 1.0)) : s;
					const double t = std::max(0.0, std::min(1.0, (s - knee) / kneeWidth));
					const double w = t * t * (3.0 - 2.0 * t);
					v = toe + (v - toe) * w;
				}
				boosted[i] = static_cast<float>(v);
			}
		}
		RawMeasureOptions options;
		{
			std::lock_guard<std::mutex> lock(geometryMutex);
			options = geometry;
		}
		options.peakFullCoverage = cachedConfig.peakFullCoverage;
		if (!cachedConfig.pictureOnly) options.maskCount = 0;
		RawMeasurement raw;
		bool measuredFromP11 = false;
		const char* p11FallbackText = nullptr;
		// COL-04: short-circuit ReadP11Blocks when MeasureFromP11Blocks would unconditionally decline,
		// avoiding three P11 vector copies per queued frame while preserving counters and fallback text.
		if (options.maskCount > 0)
		{
			p11FallbackText = "subtitle/overlay masks active (MeasureRawFrame required)";
		}
		else if (options.peakFullCoverage)
		{
			p11FallbackText = "full-coverage pixel peak required (MeasureRawFrame required)";
		}
		else
		{
			P11BlockStats p11;
			p11.frameW = luma.width;
			p11.frameH = luma.height;
			if (module.ReadP11Blocks(sourceSequence, p11, p11MeanScratch, p11MaxScratch, p11CovScratch))
			{
				p11FallbackScratch.clear();
				measuredFromP11 = MeasureFromP11Blocks(p11, activePicture, boosted, raw, module.SourceRange(), &options, &p11FallbackScratch);
				p11FallbackText = p11FallbackScratch.c_str();
			}
			else
			{
				p11FallbackText = "P11 block stats absent for source sequence";
			}
		}
		if (measuredFromP11)
		{
			p11LookaheadHits.fetch_add(1, std::memory_order_relaxed);
			if (!publishedP11LookaheadFallback.empty())
			{
				publishedP11LookaheadFallback.clear();
				std::lock_guard<std::mutex> lock(geometryMutex);
				lastP11LookaheadFallback.clear();
			}
			if (!loggedP11LookaheadFallback.empty())
			{
				loggedP11LookaheadFallback.clear();
				DebugLog::Log("Dynamic Drive look-ahead: P11 fast path active again"); // VPV-FALLBACK Dynamic Drive P11 lookahead: surfaced in DynamicDriveHost::StatusText
			}
		}
		else
		{
			const char* reason = p11FallbackText ? p11FallbackText : "";
			if (publishedP11LookaheadFallback != reason)
			{
				publishedP11LookaheadFallback = reason;
				std::lock_guard<std::mutex> lock(geometryMutex);
				lastP11LookaheadFallback = publishedP11LookaheadFallback;
			}
			p11LookaheadFallbacks.fetch_add(1, std::memory_order_relaxed);
			if (loggedP11LookaheadFallback != reason)
			{
				loggedP11LookaheadFallback = reason;
				DebugLog::Log("Dynamic Drive look-ahead: P11 fast path fallback (%s); using raw CPU walk", reason); // VPV-FALLBACK Dynamic Drive P11 lookahead: surfaced in DynamicDriveHost::StatusText
			}
			if (!MeasureRawFrameWithScratch(luma, activePicture, boosted, raw, module.SourceRange(), &options, peakScratch)) return;
		}
		// The builder's windows are in real time: one source frame apart.
		// Hunt 3 (LED1): a monotonic clock - the frames since the last measured
		// one at the current period (bounded, so a gap cannot run away); a jump
		// backwards (a new stream the epoch did not announce) restarts the
		// windows and advances one frame.
		const double periodMs = module.SourceFramePeriodMs();
		if (!haveStreamTime)
		{
			streamTimeMs = 0.0;
			haveStreamTime = true;
		}
		else if (sourceSequence > lastSequence && lastSequence != 0)
			streamTimeMs += static_cast<double>(std::min<uint64_t>(sourceSequence - lastSequence, 1000)) * periodMs;
		else
		{
			if (sourceSequence != 0 && sourceSequence < lastSequence)
				builder = StatsBuilder(cachedConfig);
			streamTimeMs += periodMs;
		}
		lastSequence = sourceSequence;
		// Fade keys in frames: N frames span N periods on this stream clock (the same period).
		builder.SetSceneReader(module.SceneReader());   // after every builder re-creation above: the same reader as the measured frame's
		builder.SetSceneVerdictReader(module.SceneVerdictReader());
		FrameStats stats = builder.Build(raw, streamTimeMs, periodMs, sourceSequence);
		float panSpeed = 0.0f;
		int panWidth = 0;
		if (module.ReadPanSpeed(sourceSequence, panSpeed, panWidth) && std::isfinite(panSpeed) && panSpeed >= 0.0f)
		{
			stats.panSpeedPxPerFrame = panSpeed;
			stats.panFrameWidth = panWidth > 0 ? panWidth : luma.width;
			stats.panValid = true;
		}
		module.SubmitPrediction(sourceSequence, stats);
	}
}
