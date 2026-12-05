// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// COL-04 Red Team adversarial parity tests (pure CPU, no D3D device):
//   1. AreaPeakAccumulator::Reset() bit-exact parity across bright, dark, masked,
//      unmasked-after-masked, all-masked, and mid-frame-aborted sequences (both shift=6
//      in-place and shift=0 transient rows), plus in-test negative controls without Reset().
//   2. AreaPeakAccumulator::MatchesGeometry() exact 4-tuple (width, height, screenW, screenH)
//      boundary checks across aspect switches, crop shifts, screen resizes, and post-Reset reuse.
//   3. LookaheadObserver::ObserveFrame() accumulator reuse across matching and resized geometries,
//      P11 ReadP11Blocks short-circuiting on peakFullCoverage / active masks, Rule 4 fallback
//      counter/reason visibility and clean recovery when P11 resumes, plus negative controls.
//   4. DeferredCopies::Flush() exactness across 20 consecutive arm/defer/flush cycles including
//      empty flushes, nested empty flushes, slot=-1 trailing tasks, duplicate suppression,
//      late-epoch tracking, expired weak_ptr owners, and alive-owner negative controls.

#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/drive/led_measure/LedLookahead.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>
#include <VP-V/modules/drive/led_measure/NativeReadback.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace LedDrive;

namespace VideoProcessorTest
{
	namespace
	{
		// S05 N15 (SW-DRIVE): the masked pixels of row y as sorted, disjoint spans, by brute force: every pixel's
		// centre (x + 0.5, y + 0.5) tested with PixelRect::Contains (LedMeasurement.h: "a pixel is masked when its
		// centre lies inside"), masked runs collected left to right. It replaces a copy of FullCoveragePeak's own
		// ceil-and-walk span code (LedLookahead.cpp), so the oracle no longer shares that code's edge arithmetic.
		// The union of maskCount rectangles crosses a row in at most maskCount runs (each rectangle is one
		// interval of the row), so outSpans (MAX_MASK_RECTS entries) always has room.
		int CollectRowSpans(int y, int width, const PixelRect* masks, int maskCount,
			AreaPeakAccumulator::Span* outSpans)
		{
			int count = 0;
			int runStart = -1;
			for (int x = 0; x <= width; ++x)
			{
				bool masked = false;
				for (int m = 0; x < width && m < maskCount && !masked; ++m)
					masked = masks[m].Contains(static_cast<double>(x) + 0.5, static_cast<double>(y) + 0.5);
				if (masked && runStart < 0)
					runStart = x;
				if (!masked && runStart >= 0)
				{
					outSpans[count++] = AreaPeakAccumulator::Span{ runStart, x };
					runStart = -1;
				}
			}
			return count;
		}

		// S05 N15 negative control: a span-edge mutant of FullCoveragePeak's span code - the mask edges taken as
		// floor(x0) .. floor(x1) with no centre test, so a pixel whose centre lies left of a fractional left edge
		// (x0 = 10.7: pixel 10, centre 10.5) is wrongly masked, and one whose centre lies inside a fractional right
		// edge (x1 = 30.7: pixel 30, centre 30.5) is wrongly left in.
		int MutantRowSpans(int y, int width, const PixelRect* masks, int maskCount, AreaPeakAccumulator::Span* outSpans)
		{
			int count = 0;
			for (int m = 0; m < maskCount; ++m)
			{
				const PixelRect& r = masks[m];
				if (!(y + 0.5 >= r.y0 && y + 0.5 < r.y1))
					continue;
				const int x0 = (std::max)(0, (std::min)(width, static_cast<int>(std::floor(r.x0))));
				const int x1 = (std::max)(0, (std::min)(width, static_cast<int>(std::floor(r.x1))));
				if (x1 > x0)
					outSpans[count++] = AreaPeakAccumulator::Span{ x0, x1 };
			}
			return count;
		}

		// Feed `rowLimit` rows of a synthetic 10-bit (optionally shifted) frame into `acc`.
		// When `codesStayValid` is false, copies each row into a transient buffer that is
		// poisoned immediately after AddRow() to catch dangling row-pointer retention.
		void FeedRowsToAccumulator(AreaPeakAccumulator& acc,
			const std::vector<uint16_t>& lanes, int width, int rowLimit, int shift,
			const float* table, const PixelRect* masks, int maskCount, bool codesStayValid)
		{
			std::vector<uint16_t> transient(codesStayValid ? 0u : static_cast<size_t>(width));
			AreaPeakAccumulator::Span spans[MAX_MASK_RECTS];
			for (int y = 0; y < rowLimit; ++y)
			{
				const int spanCount = (masks != nullptr && maskCount > 0)
					? CollectRowSpans(y, width, masks, maskCount, spans)
					: 0;
				const uint16_t* srcRow = lanes.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
				const uint16_t* rowPtr = srcRow;
				if (!codesStayValid)
				{
					std::copy(srcRow, srcRow + width, transient.begin());
					rowPtr = transient.data();
				}
				acc.AddRow(rowPtr, shift, table, spanCount > 0 ? spans : nullptr, spanCount, codesStayValid);
				if (!codesStayValid)
					std::fill(transient.begin(), transient.end(), static_cast<uint16_t>(1023u << shift));
			}
		}

		double RunFreshAccumulator(const std::vector<uint16_t>& lanes, int width, int height,
			double screenW, double screenH, int shift, const float* table,
			const PixelRect* masks, int maskCount, bool codesStayValid)
		{
			AreaPeakAccumulator fresh(width, height, screenW, screenH);
			FeedRowsToAccumulator(fresh, lanes, width, height, shift, table, masks, maskCount, codesStayValid);
			return fresh.Result();
		}

		double RunReferencePeak(const std::vector<uint16_t>& lanes, int width, int height,
			double screenW, double screenH, int shift, const float* table,
			const PixelRect* masks, int maskCount)
		{
			auto value = [&](int x, int y, double& v) -> bool
			{
				const uint16_t code = static_cast<uint16_t>(
					lanes[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] >> shift);
				v = static_cast<double>(table[code]);
				return true;
			};
			return AreaAveragedMaximum(value, 0, 0, width, height, screenW, screenH, masks, maskCount);
		}

		void FillRectCode(std::vector<uint16_t>& lanes, int width, int height,
			int x0, int y0, int x1, int y1, uint16_t code10, int shift)
		{
			const int lx0 = (std::max)(0, x0);
			const int ly0 = (std::max)(0, y0);
			const int lx1 = (std::min)(width, x1);
			const int ly1 = (std::min)(height, y1);
			const uint16_t packed = static_cast<uint16_t>(code10 << shift);
			for (int y = ly0; y < ly1; ++y)
				for (int x = lx0; x < lx1; ++x)
					lanes[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] = packed;
		}

		// Limited-range 10-bit P010 synthetic frame (luma codes 64..940 MSB-aligned in 16-bit lanes).
		struct SyntheticP010Frame
		{
			std::vector<uint16_t> planes;
			VpvAnalysisLumaSource luma;

			template <typename CodeFn>
			SyntheticP010Frame(int width, int height, CodeFn code8)
			{
				planes.assign(static_cast<size_t>(width) * static_cast<size_t>(height) * 3u / 2u,
					static_cast<uint16_t>(512u << 6));
				for (int y = 0; y < height; ++y)
				{
					for (int x = 0; x < width; ++x)
					{
						const double y10 = 64.0 + (code8(x, y) - 16.0) * 876.0 / 219.0;
						const long rounded = std::lround(y10);
						const uint16_t clamped = static_cast<uint16_t>((std::max)(0L, (std::min)(rounded, 1023L)));
						planes[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] =
							static_cast<uint16_t>(clamped << 6);
					}
				}
				luma.data = reinterpret_cast<const uint8_t*>(planes.data());
				luma.dataBytes = planes.size() * sizeof(uint16_t);
				luma.width = width;
				luma.height = height;
				luma.rowBytes = static_cast<size_t>(width) * sizeof(uint16_t);
				luma.chromaRowBytes = static_cast<size_t>(width) * sizeof(uint16_t);
				luma.format = AnalysisLumaFormat::P010;
				luma.encoding = VideoFrameEncoding::V210;
				luma.colorspace = ColorSpace::REC_709;
			}
		};

		struct Col04MockPredictionSink : IPredictionSink
		{
			LedDriveConfig cfg;
			uint64_t configGen = 1;
			uint64_t epoch = 1;
			std::shared_ptr<const RawTransfer> transfer =
				std::make_shared<const RawTransfer>(IdentityRawTransfer());
			bool p11Available = true;
			std::vector<float> p11Mean;
			std::vector<float> p11Cov;
			int p11GridW = 0;
			int p11GridH = 0;
			int p11BlockSize = 10;
			int p11FrameW = 0;
			int p11FrameH = 0;
			mutable int readP11Calls = 0;
			std::map<uint64_t, FrameStats> predictions;

			bool WantsPredictions() const override { return true; }
			void SetLookaheadDepth(size_t) override {}
			uint64_t ConfigGeneration() const override { return configGen; }
			uint64_t LookaheadEpoch() const override { return epoch; }
			LedDriveConfig Config() const override { return cfg; }
			std::shared_ptr<const RawTransfer> CurrentRawTransfer() const override { return transfer; }
			double DisplayGamma() const override { return 2.2; }
			int SourceRange() const override { return 0; }
			double SourceFramePeriodMs() const override { return 1000.0 / 24.0; }

			SceneCutFn SceneReader() const override
			{
				return [](uint64_t, bool& cut, const char** why) -> bool
				{
					cut = false;
					if (why != nullptr)
						*why = "";
					return true;
				};
			}

			void SubmitPrediction(uint64_t sequence, const FrameStats& predicted) override
			{
				predictions[sequence] = predicted;
			}

			bool ReadP11Blocks(uint64_t, P11BlockStats& out,
				std::vector<float>& scratchMean, std::vector<float>&, std::vector<float>& scratchCov) const override
			{
				++readP11Calls;
				if (!p11Available)
					return false;
				scratchMean = p11Mean;
				scratchCov = p11Cov;
				out.blockMeanY = scratchMean.data();
				out.blockMaxY = nullptr;
				out.blockCoverage = scratchCov.data();
				out.gridW = p11GridW;
				out.gridH = p11GridH;
				out.blockSize = p11BlockSize;
				out.frameW = p11FrameW;
				out.frameH = p11FrameH;
				out.fullRange = false;
				return true;
			}
		};

		double CodeFromScaled(uint32_t scaled)
		{
			return static_cast<double>(scaled) / static_cast<double>(SUM_SCALE);
		}

		struct DeferredCycleLog
		{
			std::vector<std::pair<int, int>> calls;
			int expiredCalls = 0;
		};

		struct DeferredCycleOwner
		{
			int ownerId = 0;
			bool shouldBeExpired = false;
			DeferredCopies* queue = nullptr;
			bool invokeNestedFlush = false;
			size_t nestedFlushResult = 999u;
			bool observedArmed = true;
			bool observedFlushing = false;
			DeferredCycleLog* log = nullptr;
			std::shared_ptr<int> alive = std::make_shared<int>(0);

			static void Issue(void* self, int slot)
			{
				DeferredCycleOwner* o = static_cast<DeferredCycleOwner*>(self);
				if (o->shouldBeExpired)
				{
					if (o->log != nullptr)
						++o->log->expiredCalls;
					return;
				}
				if (o->queue != nullptr)
				{
					o->observedArmed = o->queue->Armed();
					o->observedFlushing = o->queue->Flushing();
					if (o->invokeNestedFlush)
						o->nestedFlushResult = o->queue->Flush();
				}
				if (o->log != nullptr)
					o->log->calls.push_back(std::make_pair(o->ownerId, slot));
			}
		};
	}

	TEST_CLASS(P3CpuCol04ParityTests)
	{
	public:
		// 1. Reusing ONE AreaPeakAccumulator via Reset() across bright -> dark -> masked ->
		//    unmasked-after-masked -> all-masked -> mid-frame-abort (masked & batched pending)
		//    must be bit-exact vs a fresh accumulator (<= 1e-12) and match AreaAveragedMaximum (< 1e-3).
		//    Negative control: without Reset(), dark Frame 2 retains Frame 1's stale bright peak.
		TEST_METHOD(AreaPeakAccumulatorResetBitExactAcrossBrightDarkAndMaskedFrames)
		{
			// Non-multiple-of-8 boxesX (42 = 5*8 + 2) and fractional boxW/boxH (~4.55 x 4.48 px)
			// exercise the AVX 8-box pass, scalar tail, pending whole-row batching, and split slots.
			const int width = 191;
			const int height = 103;
			const double screenW = 3840.0;
			const double screenH = 2160.0;
			const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);

			std::array<float, LUMA_CODES> table{};
			for (int i = 0; i < LUMA_CODES; ++i)
				table[static_cast<size_t>(i)] = static_cast<float>(std::pow(static_cast<double>(i) / 1023.0, 2.2));

			// Code 999 -> v ~= 0.949 (~223.9); code 359 -> v ~= 0.100 (~37.9);
			// code 636 -> v ~= 0.352 (~93.0); code 392 -> v ~= 0.121 (~42.6); code 260 -> v ~= 0.049 (~26.8).
			const uint16_t kCodeBg = 260u;
			const uint16_t kCodeDark = 359u;
			const uint16_t kCodeDim = 392u;
			const uint16_t kCodeMid = 636u;
			const uint16_t kCodeBright = 999u;

			// Frame 1: bright (~0.95), shift = 6, codesStayValid = true.
			std::vector<uint16_t> frame1(pixelCount, static_cast<uint16_t>(kCodeBg << 6));
			FillRectCode(frame1, width, height, 30, 20, 48, 38, kCodeBright, 6);
			FillRectCode(frame1, width, height, 130, 68, 148, 86, kCodeBright, 6);

			// Frame 2: dark (~0.10), shift = 6, codesStayValid = true.
			std::vector<uint16_t> frame2(pixelCount, static_cast<uint16_t>(kCodeBg << 6));
			FillRectCode(frame2, width, height, 80, 40, 98, 58, kCodeDark, 6);

			// Frame 3: two bright (~0.95) masked regions + one unmasked moderate (~0.35) patch, shift = 0, copied.
			std::vector<uint16_t> frame3(pixelCount, kCodeBg);
			FillRectCode(frame3, width, height, 56, 32, 80, 56, kCodeBright, 0);
			FillRectCode(frame3, width, height, 146, 36, 162, 52, kCodeBright, 0);
			FillRectCode(frame3, width, height, 10, 10, 28, 28, kCodeMid, 0);
			const PixelRect frame3Masks[2] = {
				PixelRect{ 50.0, 26.0, 86.0, 62.0 },
				PixelRect{ 140.0, 30.0, 168.0, 58.0 }
			};

			// Frame 4: unmasked dark frame placing its ONLY elevated patch directly inside Frame 3's masked box.
			std::vector<uint16_t> frame4(pixelCount, static_cast<uint16_t>(kCodeBg << 6));
			FillRectCode(frame4, width, height, 56, 32, 74, 50, kCodeDark, 6);

			// Mid-frame abort #1 payload: bright early rows (raises `best` before abort) + masked middle rows
			// (leaves active slot with masked=true, non-empty area, non-zero values/weight).
			std::vector<uint16_t> abortMasked = frame3;
			FillRectCode(abortMasked, width, height, 12, 2, 30, 18, kCodeBright, 0);

			// Frame 5: dim unmasked frame (~0.12) after mid-frame masked abort + Reset().
			std::vector<uint16_t> frame5(pixelCount, kCodeBg);
			FillRectCode(frame5, width, height, 56, 32, 74, 50, kCodeDim, 0);

			// Mid-frame abort #2 payload: unmasked bright rows with codesStayValid = true, stopped inside a
			// whole-row batch so pendingCount > 0 retains raw pointers into `abortBatched`.
			std::vector<uint16_t> abortBatched(pixelCount, static_cast<uint16_t>(kCodeBright << 6));

			// Frame 6: dark unmasked frame (~0.10) after mid-frame batched abort + buffer poison + Reset().
			std::vector<uint16_t> frame6(pixelCount, static_cast<uint16_t>(kCodeBg << 6));
			FillRectCode(frame6, width, height, 100, 60, 118, 78, kCodeDark, 6);

			AreaPeakAccumulator reused(width, height, screenW, screenH);
			Assert::IsTrue(reused.Grid().boxesX > 8 && (reused.Grid().boxesX % 8) != 0,
				L"test geometry must exercise both 8-wide vector loop and scalar remainder");

			// --- Frame 1 (bright ~0.95) ---
			FeedRowsToAccumulator(reused, frame1, width, height, 6, table.data(), nullptr, 0, true);
			const double got1 = reused.Result();
			const double fresh1 = RunFreshAccumulator(frame1, width, height, screenW, screenH, 6, table.data(), nullptr, 0, true);
			const double ref1 = RunReferencePeak(frame1, width, height, screenW, screenH, 6, table.data(), nullptr, 0);
			Assert::AreEqual(fresh1, got1, 1e-12, L"Frame 1 must match fresh accumulator bit-for-bit");
			Assert::AreEqual(ref1, got1, 1e-3, L"Frame 1 must match AreaAveragedMaximum reference");
			Assert::IsTrue(got1 > 220.0, L"Frame 1 must actually be bright (~0.95 -> ~224 code)");

			// --- Frame 2 (dark ~0.10 after bright Frame 1) ---
			reused.Reset();
			FeedRowsToAccumulator(reused, frame2, width, height, 6, table.data(), nullptr, 0, true);
			const double got2 = reused.Result();
			const double fresh2 = RunFreshAccumulator(frame2, width, height, screenW, screenH, 6, table.data(), nullptr, 0, true);
			const double ref2 = RunReferencePeak(frame2, width, height, screenW, screenH, 6, table.data(), nullptr, 0);
			Assert::AreEqual(fresh2, got2, 1e-12, L"Frame 2 after Reset() must match fresh accumulator bit-for-bit");
			Assert::AreEqual(ref2, got2, 1e-3, L"Frame 2 after Reset() must match AreaAveragedMaximum reference");
			Assert::IsTrue(got2 < 45.0 && (got1 - got2) > 170.0,
				L"Frame 2 must drop cleanly to dark peak with zero stale best/slot bleed from Frame 1");

			// --- Frame 3 (masked bright patches with two disjoint Span exclusions) ---
			reused.Reset();
			FeedRowsToAccumulator(reused, frame3, width, height, 0, table.data(), frame3Masks, 2, false);
			const double got3 = reused.Result();
			const double fresh3 = RunFreshAccumulator(frame3, width, height, screenW, screenH, 0, table.data(), frame3Masks, 2, false);
			const double ref3 = RunReferencePeak(frame3, width, height, screenW, screenH, 0, table.data(), frame3Masks, 2);
			const double ref3Unmasked = RunReferencePeak(frame3, width, height, screenW, screenH, 0, table.data(), nullptr, 0);
			Assert::IsTrue(ref3Unmasked > 220.0 && (ref3Unmasked - ref3) > 120.0,
				L"negative control: Frame 3 unmasked peak must exceed masked peak by >120 codes");
			Assert::AreEqual(fresh3, got3, 1e-12, L"Frame 3 masked peak after Reset() must match fresh accumulator");
			Assert::AreEqual(ref3, got3, 1e-3, L"Frame 3 masked peak must match AreaAveragedMaximum reference");

			// --- Frame 4 (unmasked dark frame right after masked Frame 3) ---
			reused.Reset();
			FeedRowsToAccumulator(reused, frame4, width, height, 6, table.data(), nullptr, 0, false);
			const double got4 = reused.Result();
			const double fresh4 = RunFreshAccumulator(frame4, width, height, screenW, screenH, 6, table.data(), nullptr, 0, false);
			const double ref4 = RunReferencePeak(frame4, width, height, screenW, screenH, 6, table.data(), nullptr, 0);
			Assert::AreEqual(fresh4, got4, 1e-12, L"Frame 4 unmasked after masked Frame 3 must match fresh accumulator");
			Assert::AreEqual(ref4, got4, 1e-3, L"Frame 4 must match AreaAveragedMaximum reference");
			Assert::IsTrue(got4 < 45.0 && got4 > 34.0,
				L"Frame 4 must measure the patch inside Frame 3's previously masked coordinates without stale mask bleed");

			// --- All-masked frame after Reset() (catches Reset() setting best = 0.0 instead of -1.0) ---
			reused.Reset();
			const PixelRect allMasked{ 0.0, 0.0, static_cast<double>(width), static_cast<double>(height) };
			FeedRowsToAccumulator(reused, frame1, width, height, 6, table.data(), &allMasked, 1, true);
			const double gotAllMasked = reused.Result();
			const double freshAllMasked = RunFreshAccumulator(frame1, width, height, screenW, screenH, 6, table.data(), &allMasked, 1, true);
			Assert::AreEqual(-1.0, freshAllMasked, 1e-12, L"fresh all-masked accumulator must return -1.0");
			Assert::AreEqual(-1.0, gotAllMasked, 1e-12, L"reused all-masked accumulator after Reset() must return -1.0 (best=-1.0)");

			// --- Mid-frame abort #1 (masked half-frame before Result()) -> Reset() -> Frame 5 ---
			reused.Reset();
			FeedRowsToAccumulator(reused, abortMasked, width, height / 2, 0, table.data(), frame3Masks, 2, false);
			reused.Reset();
			FeedRowsToAccumulator(reused, frame5, width, height, 0, table.data(), nullptr, 0, false);
			const double got5 = reused.Result();
			const double fresh5 = RunFreshAccumulator(frame5, width, height, screenW, screenH, 0, table.data(), nullptr, 0, false);
			const double ref5 = RunReferencePeak(frame5, width, height, screenW, screenH, 0, table.data(), nullptr, 0);
			Assert::AreEqual(fresh5, got5, 1e-12, L"Frame 5 after mid-frame masked abort + Reset() must match fresh accumulator");
			Assert::AreEqual(ref5, got5, 1e-3, L"Frame 5 must match AreaAveragedMaximum reference");
			Assert::IsTrue(got5 < 50.0, L"Frame 5 must not inherit bright best/slots from mid-frame aborted frame");

			// --- Mid-frame abort #2 (batched whole rows with codesStayValid=true) -> poison buffer -> Reset() -> Frame 6 ---
			reused.Reset();
			FeedRowsToAccumulator(reused, abortBatched, width, 52, 6, table.data(), nullptr, 0, true);
			std::fill(abortBatched.begin(), abortBatched.end(), static_cast<uint16_t>(1023u << 6));
			reused.Reset();
			FeedRowsToAccumulator(reused, frame6, width, height, 6, table.data(), nullptr, 0, true);
			const double got6 = reused.Result();
			const double fresh6 = RunFreshAccumulator(frame6, width, height, screenW, screenH, 6, table.data(), nullptr, 0, true);
			const double ref6 = RunReferencePeak(frame6, width, height, screenW, screenH, 6, table.data(), nullptr, 0);
			Assert::AreEqual(fresh6, got6, 1e-12, L"Frame 6 after mid-frame batched abort + Reset() must match fresh accumulator");
			Assert::AreEqual(ref6, got6, 1e-3, L"Frame 6 must match AreaAveragedMaximum reference");
			Assert::IsTrue(got6 < 45.0, L"Frame 6 must not flush stale pending row pointers from aborted frame");

			// --- Mandatory Negative Controls (Rule 3: prove stale-state hazard is real without Reset()) ---
			{
				// Negative control A: full Frame 1 -> Frame 2 on the exact same inputs WITHOUT Reset().
				AreaPeakAccumulator noReset(width, height, screenW, screenH);
				FeedRowsToAccumulator(noReset, frame1, width, height, 6, table.data(), nullptr, 0, true);
				const double staleFirst = noReset.Result();
				Assert::AreEqual(fresh1, staleFirst, 1e-12);
				FeedRowsToAccumulator(noReset, frame2, width, height, 6, table.data(), nullptr, 0, true);
				const double staleSecond = noReset.Result();
				Assert::AreEqual(fresh1, staleSecond, 1e-12,
					L"negative control: without Reset(), feeding dark Frame 2 must still return Frame 1's stale bright peak");
				Assert::IsTrue((staleSecond - fresh2) > 170.0,
					L"negative control: stale peak without Reset() must grossly violate dark Frame 2 ground truth");

				// Negative control B: mid-frame bright abort -> Frame 2 WITHOUT Reset().
				AreaPeakAccumulator midNoReset(width, height, screenW, screenH);
				FeedRowsToAccumulator(midNoReset, frame1, width, height / 2, 6, table.data(), nullptr, 0, true);
				FeedRowsToAccumulator(midNoReset, frame2, width, height, 6, table.data(), nullptr, 0, true);
				const double midStale = midNoReset.Result();
				Assert::IsTrue(midStale > 200.0 && (midStale - fresh2) > 150.0,
					L"negative control: mid-frame feed without Reset() must corrupt Frame 2 with Frame 1's bright peak");
			}
		}

		// 2. AreaPeakAccumulator::MatchesGeometry must return true ONLY when all 4 parameters
		//    (width, height, screenW, screenH) match, and false if any single dimension differs.
		TEST_METHOD(AreaPeakAccumulatorMatchesGeometryBoundaryChecks)
		{
			// Full-frame 4K geometry: aspect switches, crop shifts, screen resizes, single-pixel deltas.
			{
				const AreaPeakAccumulator acc4k(3840, 2160, 3840.0, 2160.0);
				Assert::IsTrue(acc4k.MatchesGeometry(3840, 2160, 3840.0, 2160.0),
					L"exact 4-tuple match must return true");

				// Aspect switch (3840x2160 -> 3840x1600 letterbox) and single-pixel height change.
				Assert::IsFalse(acc4k.MatchesGeometry(3840, 1600, 3840.0, 2160.0),
					L"height aspect switch 2160 -> 1600 must return false");
				Assert::IsFalse(acc4k.MatchesGeometry(3840, 2159, 3840.0, 2160.0),
					L"single-pixel height mismatch must return false");

				// Crop shift / width change and single-pixel width change.
				Assert::IsFalse(acc4k.MatchesGeometry(2880, 2160, 3840.0, 2160.0),
					L"pillarbox width change must return false");
				Assert::IsFalse(acc4k.MatchesGeometry(3839, 2160, 3840.0, 2160.0),
					L"single-pixel width mismatch must return false");

				// Screen resize (screenW or screenH differs while picture W/H stay identical).
				Assert::IsFalse(acc4k.MatchesGeometry(3840, 2160, 1920.0, 2160.0),
					L"screenW resize must return false");
				Assert::IsFalse(acc4k.MatchesGeometry(3840, 2160, 3840.0, 1080.0),
					L"screenH resize must return false");
				Assert::IsFalse(acc4k.MatchesGeometry(3840, 2160, 3841.0, 2160.0),
					L"1-pixel screenW shift must return false");
				Assert::IsFalse(acc4k.MatchesGeometry(3840, 2160, 3840.0, 2161.0),
					L"1-pixel screenH shift must return false");

				// Swapped dimensions and invalid/zero dimensions.
				Assert::IsFalse(acc4k.MatchesGeometry(2160, 3840, 3840.0, 2160.0),
					L"swapped width/height must return false");
				Assert::IsFalse(acc4k.MatchesGeometry(0, 2160, 3840.0, 2160.0),
					L"zero width must return false");
				Assert::IsFalse(acc4k.MatchesGeometry(3840, 0, 3840.0, 2160.0),
					L"zero height must return false");
				Assert::IsFalse(acc4k.MatchesGeometry(-3840, 2160, 3840.0, 2160.0),
					L"negative width must return false");
			}

			// Cropped active picture inside a larger screen (distinct picture vs screen dims)
			// plus verification that Reset() preserves geometry identity.
			{
				AreaPeakAccumulator cropped(160, 68, 1920.0, 1080.0);
				Assert::IsTrue(cropped.MatchesGeometry(160, 68, 1920.0, 1080.0));
				Assert::IsFalse(cropped.MatchesGeometry(161, 68, 1920.0, 1080.0));
				Assert::IsFalse(cropped.MatchesGeometry(160, 69, 1920.0, 1080.0));
				Assert::IsFalse(cropped.MatchesGeometry(160, 68, 1921.0, 1080.0));
				Assert::IsFalse(cropped.MatchesGeometry(160, 68, 1920.0, 1081.0));
				Assert::IsFalse(cropped.MatchesGeometry(160, 68, 160.0, 68.0),
					L"screen matching picture dimensions must not match 1920x1080 screen");
				Assert::IsFalse(cropped.MatchesGeometry(1920, 1080, 1920.0, 1080.0),
					L"picture matching screen dimensions must not match 160x68 crop");

				// Feed a frame, take Result(), Reset(), and verify MatchesGeometry stays intact.
				std::array<float, LUMA_CODES> linear{};
				for (int i = 0; i < LUMA_CODES; ++i)
					linear[static_cast<size_t>(i)] = static_cast<float>(i) / 1023.0f;
				const std::vector<uint16_t> flat(static_cast<size_t>(160) * 68u, static_cast<uint16_t>(512u << 6));
				FeedRowsToAccumulator(cropped, flat, 160, 68, 6, linear.data(), nullptr, 0, true);
				Assert::IsTrue(cropped.Result() > 16.0);
				cropped.Reset();
				Assert::IsTrue(cropped.MatchesGeometry(160, 68, 1920.0, 1080.0),
					L"Reset() must preserve cached geometry");
				Assert::IsFalse(cropped.MatchesGeometry(160, 68, 1280.0, 720.0),
					L"Reset() must still reject mismatched screen dimensions");
			}
		}

		// 3. LookaheadObserver end-to-end reuse, geometry invalidation, P11 short-circuiting,
		//    and Rule 4 fallback counter / reason visibility & recovery.
		TEST_METHOD(LookaheadObserverReusesAccumulatorAcrossResizesAndPreservesP11FallbackVisibility)
		{
			const int w160 = 160;
			const int h90 = 90;
			const QueuedFrameStatistics::PictureRect rect160{ 0, 0, w160, h90 };
			const int w96 = 96;
			const int h54 = 54;
			const QueuedFrameStatistics::PictureRect rect96{ 0, 0, w96, h54 };

			// Frame 1 (160x90): bright highlight patch (~228 code) on dark background (~32 code).
			const SyntheticP010Frame bright160(w160, h90, [](int x, int y) -> double
			{
				if (x >= 40 && x < 64 && y >= 20 && y < 44)
					return 228.0;
				return 32.0;
			});

			// Frame 2 (160x90): dark frame (~42 code peak) on dim background (~24 code).
			const SyntheticP010Frame dark160(w160, h90, [](int x, int y) -> double
			{
				if (x >= 90 && x < 114 && y >= 50 && y < 74)
					return 42.0;
				return 24.0;
			});

			// Frame 3 (160x90): bright subtitle patch [60..100, 50..76) at code 232 plus moderate
			// unmasked picture patch [12..34, 12..34) at code 108 on background 30.
			const SyntheticP010Frame masked160(w160, h90, [](int x, int y) -> double
			{
				if (x >= 60 && x < 100 && y >= 50 && y < 76)
					return 232.0;
				if (x >= 12 && x < 34 && y >= 12 && y < 34)
					return 108.0;
				return 30.0;
			});
			const PixelRect subMask{ 56.0, 46.0, 104.0, 80.0 };

			// Frame 4 (96x54): small 2x2 bright specular (code 230) on dark background (code 28).
			// Peak depends strongly on box size: ~230 at 96x54 screen vs ~67 at 3840x2160 screen.
			const SyntheticP010Frame resized96(w96, h54, [](int x, int y) -> double
			{
				if (x >= 40 && x < 42 && y >= 24 && y < 26)
					return 230.0;
				return 28.0;
			});

			const RawTransfer identity = IdentityRawTransfer();

			// Valid P11 block stats for 160x90 (16x9 grid of 10x10 blocks, studio 10-bit codes).
			const int p11GridW = 16;
			const int p11GridH = 9;
			const int p11BlockSize = 10;
			std::vector<float> p11Mean(static_cast<size_t>(p11GridW * p11GridH), 160.0f);
			std::vector<float> p11Cov(static_cast<size_t>(p11GridW * p11GridH), 1.0f);
			p11Mean[static_cast<size_t>(2 * p11GridW + 3)] = 800.0f; // studio 10-bit -> code 200.0

			Col04MockPredictionSink sink;
			sink.cfg.enabled = true;
			sink.cfg.mode = Mode::Compensate;
			sink.cfg.lookahead = true;
			sink.cfg.gammaBoost = 0.0;
			sink.cfg.peakFullCoverage = true;
			sink.cfg.pictureOnly = true;
			sink.p11Mean = p11Mean;
			sink.p11Cov = p11Cov;
			sink.p11GridW = p11GridW;
			sink.p11GridH = p11GridH;
			sink.p11BlockSize = p11BlockSize;
			sink.p11FrameW = w160;
			sink.p11FrameH = h90;

			LookaheadObserver observer(sink);
			observer.BeginWalk(4);
			observer.SetPictureGeometry(1280.0, 720.0, nullptr, 0);

			// --- Frame 1: 160x90 bright, peakFullCoverage=true -> short-circuit ReadP11Blocks ---
			observer.ObserveFrame(101, 1, bright160.luma, rect160);
			Assert::AreEqual(1ull, observer.P11LookaheadFallbacks(),
				L"Frame 1 must record visible P11 fallback");
			Assert::AreEqual(0ull, observer.P11LookaheadHits());
			Assert::IsTrue(observer.LastP11LookaheadFallback().find("full-coverage") != std::string::npos,
				L"Frame 1 LastP11LookaheadFallback must visibly name 'full-coverage'");
			Assert::AreEqual(0, sink.readP11Calls,
				L"Frame 1 with peakFullCoverage=true must short-circuit ReadP11Blocks (0 copies)");
			Assert::AreEqual(size_t{ 1 }, sink.predictions.count(101));
			{
				RawMeasureOptions opts{};
				opts.peakFullCoverage = true;
				opts.screenWidth = 1280.0;
				opts.screenHeight = 720.0;
				RawMeasurement ref{};
				Assert::IsTrue(MeasureRawFrame(bright160.luma, rect160, identity, ref, 0, &opts));
				Assert::AreEqual(CodeFromScaled(ref.maximum), sink.predictions[101].maximum, 1e-12,
					L"Frame 1 predicted maximum must match MeasureRawFrame bit-for-bit");
				Assert::IsTrue(sink.predictions[101].maximum > 215.0,
					L"Frame 1 bright peak must exceed 215 code");
			}

			// --- Frame 2: 160x90 dark, same geometry (cached accumulator reused!) ---
			observer.ObserveFrame(102, 1, dark160.luma, rect160);
			Assert::AreEqual(2ull, observer.P11LookaheadFallbacks(),
				L"Frame 2 must increment P11LookaheadFallbacks to 2");
			Assert::IsFalse(observer.LastP11LookaheadFallback().empty(),
				L"Frame 2 LastP11LookaheadFallback must stay visibly populated");
			Assert::AreEqual(0, sink.readP11Calls,
				L"Frame 2 with peakFullCoverage=true must still short-circuit ReadP11Blocks");
			Assert::AreEqual(size_t{ 1 }, sink.predictions.count(102));
			{
				RawMeasureOptions opts{};
				opts.peakFullCoverage = true;
				opts.screenWidth = 1280.0;
				opts.screenHeight = 720.0;
				RawMeasurement ref{};
				Assert::IsTrue(MeasureRawFrame(dark160.luma, rect160, identity, ref, 0, &opts));
				Assert::AreEqual(CodeFromScaled(ref.maximum), sink.predictions[102].maximum, 1e-12,
					L"Frame 2 predicted maximum must match fresh MeasureRawFrame bit-for-bit");
				Assert::IsTrue(sink.predictions[102].maximum < 50.0 &&
					(sink.predictions[101].maximum - sink.predictions[102].maximum) > 165.0,
					L"Frame 2 dark peak must drop cleanly without stale peak bleed from Frame 1");
			}

			// --- Frame 3: 160x90 with active subtitle mask covering bright patch (same geometry!) ---
			observer.SetPictureGeometry(1280.0, 720.0, &subMask, 1);
			observer.ObserveFrame(103, 1, masked160.luma, rect160);
			Assert::AreEqual(3ull, observer.P11LookaheadFallbacks(),
				L"Frame 3 must increment P11LookaheadFallbacks to 3");
			Assert::IsFalse(observer.LastP11LookaheadFallback().empty());
			Assert::AreEqual(0, sink.readP11Calls,
				L"Frame 3 must short-circuit ReadP11Blocks");
			Assert::AreEqual(size_t{ 1 }, sink.predictions.count(103));
			{
				RawMeasureOptions maskedOpts{};
				maskedOpts.peakFullCoverage = true;
				maskedOpts.screenWidth = 1280.0;
				maskedOpts.screenHeight = 720.0;
				maskedOpts.masks[0] = subMask;
				maskedOpts.maskCount = 1;
				RawMeasurement refMasked{};
				Assert::IsTrue(MeasureRawFrame(masked160.luma, rect160, identity, refMasked, 0, &maskedOpts));

				RawMeasureOptions unmaskedOpts = maskedOpts;
				unmaskedOpts.maskCount = 0;
				RawMeasurement refUnmasked{};
				Assert::IsTrue(MeasureRawFrame(masked160.luma, rect160, identity, refUnmasked, 0, &unmaskedOpts));
				Assert::IsTrue(CodeFromScaled(refUnmasked.maximum) > 220.0 &&
					(CodeFromScaled(refUnmasked.maximum) - CodeFromScaled(refMasked.maximum)) > 100.0,
					L"negative control: unmasked Frame 3 peak must exceed masked peak by >100 codes");

				Assert::AreEqual(CodeFromScaled(refMasked.maximum), sink.predictions[103].maximum, 1e-12,
					L"Frame 3 predicted maximum must match masked MeasureRawFrame bit-for-bit");
				Assert::IsTrue(sink.predictions[103].maximum < 120.0,
					L"Frame 3 masked peak must exclude the masked code-232 subtitle patch");
			}

			// --- Frame 4: geometry resize to 96x54 (letterbox / resolution change!) ---
			observer.SetPictureGeometry(96.0, 54.0, nullptr, 0);
			observer.ObserveFrame(104, 1, resized96.luma, rect96);
			Assert::AreEqual(4ull, observer.P11LookaheadFallbacks());
			Assert::AreEqual(0, sink.readP11Calls);
			Assert::AreEqual(size_t{ 1 }, sink.predictions.count(104));
			{
				RawMeasureOptions opts{};
				opts.peakFullCoverage = true;
				opts.screenWidth = 96.0;
				opts.screenHeight = 54.0;
				RawMeasurement ref{};
				Assert::IsTrue(MeasureRawFrame(resized96.luma, rect96, identity, ref, 0, &opts));
				Assert::AreEqual(CodeFromScaled(ref.maximum), sink.predictions[104].maximum, 1e-12,
					L"Frame 4 resized 96x54 maximum must match fresh MeasureRawFrame bit-for-bit");
				Assert::IsTrue(sink.predictions[104].maximum > 220.0,
					L"Frame 4 2x2 specular on 96x54 screen (1x1 box) must read >220 code");
			}

			// --- Frame 4b: SAME 96x54 frame, screen size changes to 3840x2160 (screen-only invalidation!) ---
			observer.SetPictureGeometry(3840.0, 2160.0, nullptr, 0);
			observer.ObserveFrame(105, 1, resized96.luma, rect96);
			Assert::AreEqual(5ull, observer.P11LookaheadFallbacks());
			Assert::AreEqual(0, sink.readP11Calls);
			Assert::AreEqual(size_t{ 1 }, sink.predictions.count(105));
			{
				RawMeasureOptions opts{};
				opts.peakFullCoverage = true;
				opts.screenWidth = 3840.0;
				opts.screenHeight = 2160.0;
				RawMeasurement ref{};
				Assert::IsTrue(MeasureRawFrame(resized96.luma, rect96, identity, ref, 0, &opts));
				Assert::AreEqual(CodeFromScaled(ref.maximum), sink.predictions[105].maximum, 1e-12,
					L"Frame 4b screen-resized 96x54 maximum must match fresh MeasureRawFrame bit-for-bit");
				Assert::IsTrue((sink.predictions[104].maximum - sink.predictions[105].maximum) > 100.0,
					L"negative control: changing only screenW/screenH must invalidate cached accumulator and drop 2x2 peak by >100 codes");
			}

			// --- Frame 5: peakFullCoverage=false, maskCount=0, valid P11 -> P11 hit & clean fallback clear ---
			sink.cfg.peakFullCoverage = false;
			++sink.configGen;
			observer.SetPictureGeometry(1280.0, 720.0, nullptr, 0);
			observer.ObserveFrame(106, 1, masked160.luma, rect160);
			Assert::AreEqual(1ull, observer.P11LookaheadHits(),
				L"Frame 5 with peakFullCoverage=false and no masks must hit P11 fast path");
			Assert::AreEqual(5ull, observer.P11LookaheadFallbacks(),
				L"Frame 5 P11 hit must not increment P11LookaheadFallbacks");
			Assert::IsTrue(observer.LastP11LookaheadFallback().empty(),
				L"Rule 4: LastP11LookaheadFallback must clear cleanly when P11 path recovers");
			Assert::AreEqual(1, sink.readP11Calls,
				L"Frame 5 must call ReadP11Blocks exactly once");
			Assert::AreEqual(size_t{ 1 }, sink.predictions.count(106));
			{
				P11BlockStats p11Ref{};
				p11Ref.blockMeanY = p11Mean.data();
				p11Ref.blockCoverage = p11Cov.data();
				p11Ref.gridW = p11GridW;
				p11Ref.gridH = p11GridH;
				p11Ref.blockSize = p11BlockSize;
				p11Ref.frameW = w160;
				p11Ref.frameH = h90;
				p11Ref.fullRange = false;
				RawMeasureOptions p11Opts{};
				p11Opts.peakFullCoverage = false;
				RawMeasurement refP11{};
				std::string why;
				Assert::IsTrue(MeasureFromP11Blocks(p11Ref, rect160, identity, refP11, 0, &p11Opts, &why));
				Assert::IsTrue(why.empty());
				Assert::AreEqual<uint32_t>(refP11.blocks, sink.predictions[106].blocks,
					L"Frame 5 block count must prove the P11 fast path produced the prediction");
				Assert::AreEqual(CodeFromScaled(refP11.maximum), sink.predictions[106].maximum, 1e-12,
					L"Frame 5 P11 predicted maximum must match MeasureFromP11Blocks bit-for-bit");
			}

			// --- Frame 6: peakFullCoverage=false, maskCount=1 -> visible 'masks' fallback & NO ReadP11Blocks call ---
			observer.SetPictureGeometry(1280.0, 720.0, &subMask, 1);
			observer.ObserveFrame(107, 1, masked160.luma, rect160);
			Assert::AreEqual(1ull, observer.P11LookaheadHits(),
				L"Frame 6 masked frame must not increment P11LookaheadHits");
			Assert::AreEqual(6ull, observer.P11LookaheadFallbacks(),
				L"Frame 6 masked frame must increment P11LookaheadFallbacks");
			Assert::IsTrue(observer.LastP11LookaheadFallback().find("masks") != std::string::npos,
				L"Rule 4: Frame 6 LastP11LookaheadFallback must visibly contain 'masks'");
			Assert::AreEqual(1, sink.readP11Calls,
				L"Frame 6 with active masks must short-circuit ReadP11Blocks (readP11Calls stays 1)");
			Assert::AreEqual(size_t{ 1 }, sink.predictions.count(107));
			{
				RawMeasureOptions opts{};
				opts.peakFullCoverage = false;
				opts.screenWidth = 1280.0;
				opts.screenHeight = 720.0;
				opts.masks[0] = subMask;
				opts.maskCount = 1;
				RawMeasurement ref{};
				Assert::IsTrue(MeasureRawFrame(masked160.luma, rect160, identity, ref, 0, &opts));
				Assert::AreEqual(CodeFromScaled(ref.maximum), sink.predictions[107].maximum, 1e-12,
					L"Frame 6 masked fallback maximum must match MeasureRawFrame bit-for-bit");
				Assert::IsTrue(sink.predictions[107].maximum < 120.0,
					L"Frame 6 masked fallback must exclude the code-232 subtitle patch");
			}

			// --- Frame 7: peakFullCoverage=false, maskCount=0, P11 absent -> ReadP11Blocks IS called & falls back visibly ---
			sink.p11Available = false;
			observer.SetPictureGeometry(1280.0, 720.0, nullptr, 0);
			observer.ObserveFrame(108, 1, dark160.luma, rect160);
			Assert::AreEqual(2, sink.readP11Calls,
				L"Frame 7 eligible for P11 must invoke ReadP11Blocks");
			Assert::AreEqual(1ull, observer.P11LookaheadHits());
			Assert::AreEqual(7ull, observer.P11LookaheadFallbacks());
			Assert::IsFalse(observer.LastP11LookaheadFallback().empty(),
				L"Rule 4: absent P11 fallback reason must remain visible");
			Assert::AreEqual(size_t{ 1 }, sink.predictions.count(108));
			{
				RawMeasureOptions opts{};
				opts.peakFullCoverage = false;
				opts.screenWidth = 1280.0;
				opts.screenHeight = 720.0;
				RawMeasurement ref{};
				Assert::IsTrue(MeasureRawFrame(dark160.luma, rect160, identity, ref, 0, &opts));
				Assert::AreEqual(CodeFromScaled(ref.maximum), sink.predictions[108].maximum, 1e-12,
					L"Frame 7 absent-P11 fallback must match MeasureRawFrame bit-for-bit");
			}
		}

		// 4. DeferredCopies::Flush() across 20 consecutive arm/defer/flush cycles with reused
		//    scratch capacity: empty flushes, nested empty flushes, slot=-1 tasks, duplicate
		//    (owner, slot) deduplication, expired weak_ptr skipping, late-epoch accounting,
		//    and negative controls for alive owners and disarmed Defer().
		TEST_METHOD(DeferredCopiesFlushRepeatedCyclesStayExact)
		{
			DeferredCopies queue;
			DeferredCycleLog log;

			DeferredCycleOwner ownerA;
			ownerA.ownerId = 1;
			ownerA.queue = &queue;
			ownerA.log = &log;

			DeferredCycleOwner ownerB;
			ownerB.ownerId = 2;
			ownerB.queue = &queue;
			ownerB.log = &log;

			DeferredCycleOwner ownerTrail;
			ownerTrail.ownerId = 3;
			ownerTrail.queue = &queue;
			ownerTrail.log = &log;

			DeferredCycleOwner ownerNested;
			ownerNested.ownerId = 5;
			ownerNested.queue = &queue;
			ownerNested.invokeNestedFlush = true;
			ownerNested.log = &log;

			// Negative control: Defer() while disarmed must return false and enqueue nothing.
			Assert::IsFalse(queue.Armed());
			Assert::IsFalse(queue.Defer(ownerA.alive, &ownerA, 0, &DeferredCycleOwner::Issue),
				L"negative control: Defer() while disarmed must return false");
			Assert::AreEqual<size_t>(0u, queue.Pending());
			Assert::AreEqual<size_t>(0u, queue.Flush());
			Assert::IsTrue(log.calls.empty());

			unsigned long long expectedLate = 0ull;

			for (int cycle = 0; cycle < 20; ++cycle)
			{
				log.calls.clear();
				ownerA.observedArmed = true;
				ownerA.observedFlushing = false;
				ownerTrail.observedArmed = true;
				ownerTrail.observedFlushing = false;
				ownerNested.observedArmed = true;
				ownerNested.observedFlushing = false;
				ownerNested.nestedFlushResult = 999u;

				// Cycle % 5 == 0: empty armed flush + redundant second flush.
				if (cycle % 5 == 0)
				{
					queue.Arm();
					Assert::IsTrue(queue.Armed());
					Assert::AreEqual<size_t>(0u, queue.Pending());
					Assert::AreEqual<size_t>(0u, queue.Flush(), L"empty armed Flush() must return 0");
					Assert::IsFalse(queue.Armed(), L"empty Flush() must disarm");
					Assert::IsFalse(queue.Flushing());
					Assert::AreEqual<size_t>(0u, queue.Pending());
					Assert::AreEqual<size_t>(0u, queue.Flush(), L"back-to-back empty Flush() must return 0");
					Assert::IsTrue(log.calls.empty(), L"empty cycle must not replay stale entries from prior cycles");
					continue;
				}

				// Cycle == 13: late-epoch check (Arm -> defer A -> re-Arm without flush -> defer B -> Flush).
				if (cycle == 13)
				{
					queue.Arm();
					Assert::IsTrue(queue.Defer(ownerA.alive, &ownerA, 7, &DeferredCycleOwner::Issue));
					queue.Arm();
					Assert::IsTrue(queue.Defer(ownerB.alive, &ownerB, 8, &DeferredCycleOwner::Issue));
					Assert::AreEqual<size_t>(2u, queue.Pending());
					const size_t issued = queue.Flush();
					++expectedLate;
					Assert::AreEqual<size_t>(2u, issued, L"late-epoch cycle must issue both entries");
					Assert::AreEqual(expectedLate, queue.LateIssued(),
						L"only the prior-epoch entry must increment LateIssued()");
					Assert::AreEqual<size_t>(0u, queue.Pending());
					Assert::IsFalse(queue.Armed());
					Assert::IsFalse(queue.Flushing());
					Assert::AreEqual<size_t>(2u, log.calls.size());
					Assert::AreEqual(1, log.calls[0].first);
					Assert::AreEqual(7, log.calls[0].second);
					Assert::AreEqual(2, log.calls[1].first);
					Assert::AreEqual(8, log.calls[1].second);
					continue;
				}

				// Standard + nested-flush + expired-owner + trailing-task cycle.
				queue.Arm();
				Assert::IsTrue(queue.Armed());

				const bool doNestedFlush = (cycle % 4 == 2);
				const int slotA0 = cycle % 3;
				const int slotB0 = (cycle + 1) % 3;
				const int slotA1 = slotA0 + 3;

				// Temporary owner destroyed BEFORE Flush() to verify expired weak_ptr skipping.
				std::unique_ptr<DeferredCycleOwner> doomed(new DeferredCycleOwner());
				doomed->ownerId = 99;
				doomed->shouldBeExpired = true;
				doomed->log = &log;

				// Temporary owner kept ALIVE through Flush() (negative control proving the same
				// Defer path fires when the shared_ptr token has not expired).
				std::unique_ptr<DeferredCycleOwner> aliveTemp(new DeferredCycleOwner());
				aliveTemp->ownerId = 4;
				aliveTemp->queue = &queue;
				aliveTemp->log = &log;

				if (doNestedFlush)
					Assert::IsTrue(queue.Defer(ownerNested.alive, &ownerNested, 0, &DeferredCycleOwner::Issue));

				Assert::IsTrue(queue.Defer(ownerA.alive, &ownerA, slotA0, &DeferredCycleOwner::Issue));
				// Duplicate (ownerA, slotA0) in the same cycle must be deduplicated.
				Assert::IsTrue(queue.Defer(ownerA.alive, &ownerA, slotA0, &DeferredCycleOwner::Issue));
				Assert::IsTrue(queue.Defer(doomed->alive, doomed.get(), 5, &DeferredCycleOwner::Issue));
				Assert::IsTrue(queue.Defer(ownerB.alive, &ownerB, slotB0, &DeferredCycleOwner::Issue));
				Assert::IsTrue(queue.Defer(aliveTemp->alive, aliveTemp.get(), 6, &DeferredCycleOwner::Issue));
				Assert::IsTrue(queue.Defer(ownerA.alive, &ownerA, slotA1, &DeferredCycleOwner::Issue));
				// Trailing after-submit task (slot = -1): executes during Flush() but does not count as a copy.
				Assert::IsTrue(queue.Defer(ownerTrail.alive, &ownerTrail, -1, &DeferredCycleOwner::Issue));

				const size_t expectedPending = doNestedFlush ? 7u : 6u;
				Assert::AreEqual<size_t>(expectedPending, queue.Pending(),
					L"unique entries expected (duplicate suppressed, expired not yet skipped)");
				Assert::IsTrue(log.calls.empty(), L"nothing may execute before Flush()");

				// Destroy doomed owner BEFORE Flush(); keep aliveTemp intact.
				doomed.reset();

				const size_t issued = queue.Flush();
				const size_t expectedIssued = doNestedFlush ? 5u : 4u;
				Assert::AreEqual<size_t>(expectedIssued, issued,
					L"Flush() must count exact alive slot>=0 copies (excluding expired and slot=-1)");
				Assert::AreEqual<size_t>(0u, queue.Pending(), L"zero leftover entries after Flush()");
				Assert::IsFalse(queue.Armed(), L"Flush() must disarm every cycle");
				Assert::IsFalse(queue.Flushing(), L"Flushing() must be false after Flush() returns");
				Assert::AreEqual(expectedLate, queue.LateIssued(), L"on-time cycle must not increment LateIssued()");
				Assert::AreEqual(0, log.expiredCalls, L"expired weak_ptr owner callback must never execute");

				// Verify callback state observations.
				if (doNestedFlush)
				{
					Assert::IsFalse(ownerNested.observedArmed, L"Flush() must disarm before invoking callbacks");
					Assert::IsTrue(ownerNested.observedFlushing, L"Flushing() must be true inside callback");
					Assert::AreEqual<size_t>(0u, ownerNested.nestedFlushResult,
						L"nested empty Flush() inside callback must return 0");
				}
				else
				{
					Assert::IsFalse(ownerA.observedArmed, L"Flush() must disarm before invoking callbacks");
					Assert::IsTrue(ownerA.observedFlushing, L"Flushing() must be true inside callback");
					Assert::IsTrue(ownerTrail.observedFlushing,
						L"trailing slot=-1 callback must observe Flushing()==true");
				}

				// Exact FIFO order of all live callbacks (proves nested Flush() never clobbered remaining outer entries).
				const size_t expectedCallbacks = doNestedFlush ? 6u : 5u;
				Assert::AreEqual<size_t>(expectedCallbacks, log.calls.size(),
					L"exact live callbacks (including trailing slot=-1, excluding expired & duplicate) must fire");
				size_t idx = 0u;
				if (doNestedFlush)
				{
					Assert::AreEqual(5, log.calls[idx].first);
					Assert::AreEqual(0, log.calls[idx].second);
					++idx;
				}
				Assert::AreEqual(1, log.calls[idx].first);
				Assert::AreEqual(slotA0, log.calls[idx].second);
				++idx;
				Assert::AreEqual(2, log.calls[idx].first);
				Assert::AreEqual(slotB0, log.calls[idx].second);
				++idx;
				Assert::AreEqual(4, log.calls[idx].first);
				Assert::AreEqual(6, log.calls[idx].second);
				++idx;
				Assert::AreEqual(1, log.calls[idx].first);
				Assert::AreEqual(slotA1, log.calls[idx].second);
				++idx;
				Assert::AreEqual(3, log.calls[idx].first);
				Assert::AreEqual(-1, log.calls[idx].second);

				// Verify disarmed state immediately after Flush() and zero leftover entries on extra Flush().
				Assert::IsFalse(queue.Defer(ownerA.alive, &ownerA, 0, &DeferredCycleOwner::Issue),
					L"post-Flush Defer() while disarmed must return false");
				Assert::AreEqual<size_t>(0u, queue.Pending());
				Assert::AreEqual<size_t>(0u, queue.Flush(), L"extra Flush() after clean drain must return 0");
			}
		}

		// S05 N15 (SW-DRIVE): production's FullCoveragePeak builds each row's masked spans with its own ceil-and-walk
		// code (LedLookahead.cpp); this checks those spans pixel by pixel against the definition. Frame 48 x 16 filling
		// its screen: AreaPeakGrid's boxes are one pixel (max(1, 48 / 854) = 1), so the peak is the brightest unmasked
		// pixel, 16 + 219 v, and a box whose pixel is masked has no area and is skipped. Every case is a dark frame
		// (8-bit code 40) with ONE bright pixel (code 235) beside or on an edge of one mask with fractional edges, so
		// the peak is bright exactly when that pixel's centre is outside the mask (PixelRect::Contains).
		// Reference: brute force over every pixel, the value through Sample() and the table (FullCoveragePeak's own
		// per-pixel definition). Bar 1e-3 codes: production sums float32 values (relative error 2^-24), x 219 is
		// under 2e-5 codes; a wrong edge pixel moves the peak by 195 codes (235 vs 40).
		// GREEN at the base (a gap test: no span defect is known). Negative control (rule 14): an accumulator fed the
		// span-edge mutant's spans (MutantRowSpans) misses at least one case, so an edge error in production's spans
		// is visible to this comparison.
		TEST_METHOD(FullCoveragePeakMasksExactlyThePixelsWhoseCentreLiesInside)
		{
			const int width = 48, height = 16;
			LumaValueTable table{};
			for (int code = 0; code < LUMA_CODES; ++code)
				table[code] = static_cast<float>((std::max)(0.0, (std::min)((code - 64) / 876.0, 1.0)));
			const double fractions[] = { 0.0, 0.3, 0.5, 0.7 };
			struct Probe { int x, y; };
			int cases = 0, brightOutside = 0, brightMasked = 0, mutantMisses = 0;
			for (const double f0 : fractions)
				for (const double f1 : fractions)
				{
					PixelRect mask;
					mask.x0 = 10.0 + f0;
					mask.x1 = 30.0 + f1;
					mask.y0 = 4.0 + f0;
					mask.y1 = 11.0 + f1;
					// Both sides of each of the four edges.
					const Probe probes[] = { { 9, 8 }, { 10, 8 }, { 11, 8 }, { 29, 8 }, { 30, 8 }, { 31, 8 },
						{ 20, 3 }, { 20, 4 }, { 20, 5 }, { 20, 10 }, { 20, 11 }, { 20, 12 } };
					for (const Probe& probe : probes)
					{
						const SyntheticP010Frame frame(width, height, [&](int x, int y) -> double
							{
								return x == probe.x && y == probe.y ? 235.0 : 40.0;
							});
						double best = -1.0;
						for (int y = 0; y < height; ++y)
							for (int x = 0; x < width; ++x)
							{
								if (mask.Contains(x + 0.5, y + 0.5))
									continue;
								AnalysisLumaSample sample;
								Assert::IsTrue(frame.luma.Sample(x, y, sample));
								best = (std::max)(best, static_cast<double>(table[(std::min)(static_cast<int>(sample.luma), LUMA_CODES - 1)]));
							}
						const double expected = 16.0 + 219.0 * best;
						const double got = FullCoveragePeak(frame.luma, 0, 0, width, height, table, width, height, &mask, 1);
						const bool outside = !mask.Contains(probe.x + 0.5, probe.y + 0.5);
						brightOutside += outside ? 1 : 0;
						brightMasked += outside ? 0 : 1;
						++cases;
						const std::wstring at = L"mask x " + std::to_wstring(mask.x0) + L".." + std::to_wstring(mask.x1) + L" y " +
							std::to_wstring(mask.y0) + L".." + std::to_wstring(mask.y1) + L", bright pixel (" +
							std::to_wstring(probe.x) + L"," + std::to_wstring(probe.y) + L"): production " + std::to_wstring(got) +
							L", per-pixel reference " + std::to_wstring(expected);
						Assert::AreEqual(expected, got, 1e-3, at.c_str());

						// The control: the same accumulator fed per-row spans from the mutant (lanes shift 6 index the
						// 10-bit table directly), against the same accumulator fed the brute-force spans.
						AreaPeakAccumulator::Span spans[MAX_MASK_RECTS];
						AreaPeakAccumulator exact(width, height, width, height), mutant(width, height, width, height);
						for (int y = 0; y < height; ++y)
						{
							const uint16_t* row = frame.planes.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
							const int exactCount = CollectRowSpans(y, width, &mask, 1, spans);
							exact.AddRow(row, 6, table.data(), exactCount > 0 ? spans : nullptr, exactCount, true);
							const int mutantCount = MutantRowSpans(y, width, &mask, 1, spans);
							mutant.AddRow(row, 6, table.data(), mutantCount > 0 ? spans : nullptr, mutantCount, true);
						}
						mutantMisses += std::abs(exact.Result() - mutant.Result()) > 1e-3 ? 1 : 0;
					}
				}
			Assert::AreEqual(16 * 12, cases);
			Assert::IsTrue(brightOutside > 0 && brightMasked > 0, L"the cases put the bright pixel on both sides of the edges");
			Assert::IsTrue(mutantMisses > 0, L"negative control: the span-edge mutant must miss at least one case");
		}
	};
}
