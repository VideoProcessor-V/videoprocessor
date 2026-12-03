// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

// W1-SU (VP-V reset 1, wave 1): the shared units U6 SourceStats, U7 CutFadeJudge, U8 PictureRect and U12 SourceQuality.
// Every migration is proven here against a FROZEN copy of the private implementation it replaced (identity: bit-exact), the
// unit laws themselves against hand-computed cases. CPU only.

#include <VP-V/modules/input/signal/HdrInference.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>
#include <VP-V/modules/input/source_analysis/identity/shared/SourceQuality.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/input/source_analysis/picture/shared/PictureRect.h>
#include <VP-V/core/ProductCatalog.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SharedUnitsW1TestsNs
{
	// ---- frozen private implementations (copied from base bcde6fc2 before the migration) ------------------------------------
	HdrVetoFrameStats FrozenMeasureHdrVetoGrid(const uint16_t* grid, int columns, int rows,
		const HdrVetoThresholds& thresholds)
	{
		HdrVetoFrameStats stats;
		if (!grid || columns <= 0 || rows <= 0)
			return stats;
		stats.measured = true;
		stats.samples = static_cast<uint32_t>(columns) * static_cast<uint32_t>(rows);

		std::array<double, HdrVetoFrameStats::GRID_COLUMNS * HdrVetoFrameStats::GRID_ROWS> sums{};
		std::array<uint32_t, HdrVetoFrameStats::GRID_COLUMNS * HdrVetoFrameStats::GRID_ROWS> counts{};
		std::array<uint32_t, HdrVetoFrameStats::HISTOGRAM_BINS> bins{};
		const uint32_t activeThreshold = std::max<uint32_t>(1, static_cast<uint32_t>(
			std::ceil(thresholds.activeRowFraction * columns)));
		int firstActive = -1;
		int lastActive = -1;
		for (int y = 0; y < rows; ++y)
		{
			const uint16_t* row = grid + static_cast<size_t>(y) * columns;
			const int cy = y * HdrVetoFrameStats::GRID_ROWS / rows;
			uint32_t aboveBlack = 0;
			for (int x = 0; x < columns; ++x)
			{
				const uint16_t code = std::min<uint16_t>(row[x], 1023);
				const int cx = x * HdrVetoFrameStats::GRID_COLUMNS / columns;
				const size_t cell = static_cast<size_t>(cy) * HdrVetoFrameStats::GRID_COLUMNS + cx;
				sums[cell] += code;
				++counts[cell];
				++bins[std::min<int>(code / 64, HdrVetoFrameStats::HISTOGRAM_BINS - 1)];
				if (code > thresholds.blackCode)
					++aboveBlack;
			}
			if (aboveBlack >= activeThreshold)
			{
				if (firstActive < 0)
					firstActive = y;
				lastActive = y;
			}
		}
		for (size_t i = 0; i < sums.size(); ++i)
			stats.grid[i] = counts[i] ? static_cast<float>(sums[i] / counts[i]) : 0.0f;
		for (size_t i = 0; i < bins.size(); ++i)
			stats.histogram[i] = static_cast<float>(bins[i]) / stats.samples;

		if (firstActive < 0 ||
			lastActive - firstActive + 1 < thresholds.minimumActiveRows * rows)
			return stats;

		std::array<uint32_t, 1024> histogram{};
		for (int y = firstActive; y <= lastActive; ++y)
		{
			const uint16_t* row = grid + static_cast<size_t>(y) * columns;
			for (int x = 0; x < columns; ++x)
				++histogram[std::min<uint16_t>(row[x], 1023)];
		}
		stats.activePicture = true;
		stats.activeSamples = static_cast<uint32_t>(lastActive - firstActive + 1) *
			static_cast<uint32_t>(columns);
		for (int code = thresholds.highCode; code < 1024; ++code)
			stats.atOrAboveHigh += histogram[code];
		stats.fractionAtHigh = static_cast<double>(stats.atOrAboveHigh) / stats.activeSamples;
		const double target = 0.999 * stats.activeSamples;
		double cumulative = 0.0;
		for (int code = 0; code < 1024; ++code)
		{
			cumulative += histogram[code];
			if (cumulative >= target)
			{
				stats.p999 = static_cast<uint16_t>(code);
				break;
			}
		}
		stats.sdrEvidence = stats.fractionAtHigh >= thresholds.highFraction ||
			stats.p999 >= thresholds.p999Code;
		return stats;
	}

	// HdrVetoCutDetector::Observe's rule, frozen.
	inline void FrozenCutRule(const HdrVetoFrameStats& stats, const HdrVetoFrameStats& previous, float& gridOut, float& histOut, bool& cut)
	{
		float grid = 0.0f;
		for (size_t i = 0; i < stats.grid.size(); ++i)
			grid += std::fabs(stats.grid[i] - previous.grid[i]);
		grid /= static_cast<float>(stats.grid.size());
		float histogram = 0.0f;
		for (size_t i = 0; i < stats.histogram.size(); ++i)
			histogram += std::fabs(stats.histogram[i] - previous.histogram[i]);
		histogram *= 0.5f;
		gridOut = grid;
		histOut = histogram;
		cut = (grid >= HdrVetoCutDetector::GRID_DIFFERENCE && histogram >= HdrVetoCutDetector::HISTOGRAM_DISTANCE) ||
			histogram >= HdrVetoCutDetector::HISTOGRAM_DISTANCE_ALONE;
	}

	// VpFrameAnalysis Percentile, frozen (histogram of uint32 over `bins` codes).
	inline uint16_t FrozenFramePercentile(const std::vector<uint32_t>& histogram, uint64_t samples, double q)
	{
		const double target = (std::max)(1.0, q * static_cast<double>(samples));
		uint64_t cumulative = 0;
		for (size_t code = 0; code < histogram.size(); ++code)
		{
			cumulative += histogram[code];
			if (static_cast<double>(cumulative) >= target)
				return static_cast<uint16_t>(code);
		}
		return static_cast<uint16_t>(histogram.size() - 1);
	}

	// The lane's HistDistance, frozen.
	inline uint32_t FrozenHistDistance(const VpUnit::SourceStats::Record& a, const VpUnit::SourceStats::Record& b)
	{
		const double na = a.pixelCount > 0 ? double(a.pixelCount) : 1.0;
		const double nb = b.pixelCount > 0 ? double(b.pixelCount) : 1.0;
		double l1 = 0.0;
		for (uint32_t i = 0; i < VpUnit::SourceStats::kHistBins; ++i)
			l1 += std::fabs(double(a.hist[i]) / na - double(b.hist[i]) / nb);
		const double frac = l1 * 0.5;
		const double v = frac * 65535.0 + 0.5;
		return v >= 65535.0 ? 65535u : uint32_t(v);
	}

	// The tier loop of SourceQualityView::TierOf / BitrateQualityVote, frozen.
	inline int FrozenTier(double quality, const std::vector<double>& edges)
	{
		int tier = 0;
		for (size_t i = 0; i < edges.size(); ++i)
			if (quality >= edges[i])
				++tier;
		return tier;
	}

	inline uint64_t Fnv1a(const std::string& text)
	{
		uint64_t h = 0xcbf29ce484222325ull;
		for (char c : text)
		{
			if (c == '\r')
				continue;   // the checkout's line ending must not matter
			h ^= static_cast<uint8_t>(c);
			h *= 0x100000001b3ull;
		}
		return h;
	}

	// The fade fit as it stood before its numbers got names (base 3086bfae): the identity reference of the refactored FadeFit.
	inline VpUnit::CutFadeJudge::FadeOut FrozenFadeFit(const VpUnit::CutFadeJudge::FadeIn& in, const VpUnit::CutFadeJudge::FadeParams& p)
	{
		VpUnit::CutFadeJudge::FadeOut o;
		if (!p.enabled)
			return o;
		const float d = in.meanB - in.meanA;
		const float g = in.spreadB / (std::max)(in.spreadA, 1e-3f);
		const float black = std::fabs(1.0f - g) > 0.01f ? (in.meanB - g * in.meanA) / (1.0f - g) : 1e9f;
		const bool scaled = std::fabs(1.0f - g) > 0.01f && black > p.minBlack && black < p.maxBlack;
		const float ad = std::fabs(d), ap = std::fabs(in.previousStep);
		const bool sameSign = (d > 0.0f) == (in.previousStep > 0.0f) && (d < 0.0f) == (in.previousStep < 0.0f);
		o.fading = scaled && ad > p.minStepCodes && ad < p.maxStepCodes && ap > p.minStepCodes && sameSign &&
			in.spreadA > 1.0f && in.spreadB > 1.0f;
		o.gain = (std::min)((std::max)(in.spreadA / (std::max)(in.spreadB, 1e-3f), 0.5f), 2.0f);
		o.offset = in.meanA - o.gain * in.meanB;
		o.step = d;
		return o;
	}

	inline std::vector<uint16_t> RandomGrid(std::mt19937& rng, int columns, int rows, int barRows)
	{
		std::vector<uint16_t> g(static_cast<size_t>(columns) * rows);
		std::uniform_int_distribution<int> code(0, 1100);
		for (int y = 0; y < rows; ++y)
			for (int x = 0; x < columns; ++x)
				g[static_cast<size_t>(y) * columns + x] = (y < barRows || y >= rows - barRows) ? uint16_t(64 + (code(rng) & 7)) : uint16_t(code(rng));
		return g;
	}

	inline VpUnit::SourceStats::Record RandomRecord(std::mt19937& rng, bool concentrated)
	{
		VpUnit::SourceStats::Record r;
		std::uniform_int_distribution<int> bin(0, 1023), cnt(0, 40);
		uint64_t n = 0;
		for (int i = 0; i < 300; ++i)
		{
			const uint32_t b = concentrated ? uint32_t(300 + (bin(rng) & 63)) : uint32_t(bin(rng));
			const uint32_t c = uint32_t(cnt(rng));
			r.hist[b] += c;
			n += c;
		}
		r.pixelCount = static_cast<uint32_t>(n);
		return r;
	}
}

namespace SharedUnitsW1TestsNs2
{
	using namespace SharedUnitsW1TestsNs;
	using PRect = VpUnit::PictureRect::Rect;

	TEST_CLASS(SharedUnitsW1Tests)
	{
	public:
		TEST_METHOD(UnitVersionsAreStampedAndMatchTheCatalog)
		{
			Assert::AreEqual(VpSkeleton::Catalog::kExpectedStatsUnit, VpUnit::SourceStats::kUnitVersion);
			Assert::AreEqual(6u, VpUnit::CutFadeJudge::kUnitVersion);   // 2 = T2 sequence law (WAIVER-U7ACC-STATS-V2); 3 = multi-frame fade + partial reset (WAIVER-U7FADE-V3); 4 = 576-cell spatial affine fade law; 5 = D4/D5/D6/D8 derived fade & veto rules (WAIVER-W23-U7-V5); 6 = U7_FADE_CONFIRMED confirmed-fade lag-gate parity with FadeFit (3ad95bc94)
			Assert::AreEqual(1u, VpUnit::PictureRect::kUnitVersion);
			Assert::AreEqual(1u, VpUnit::SourceQuality::kUnitVersion);
			Assert::AreEqual(VpUnit::SourceStats::kUnitVersion, VpUnit::SourceStats::kRecordVersion);
		}

		// ---- U6 / U7: the veto grid ------------------------------------------------------------------------------------------
		TEST_METHOD(VetoGridMeasureIsIdenticalToTheFrozenCopy)
		{
			std::mt19937 rng(20261107);
			const int sizes[][3] = { { 16, 9, 0 }, { 64, 36, 4 }, { 100, 57, 8 }, { 33, 21, 0 }, { 320, 180, 20 } };
			for (const auto& s : sizes)
				for (int rep = 0; rep < 6; ++rep)
				{
					const std::vector<uint16_t> g = RandomGrid(rng, s[0], s[1], rep % 2 ? s[2] : 0);
					const HdrVetoFrameStats a = MeasureHdrVetoGrid(g.data(), s[0], s[1]);
					const HdrVetoFrameStats b = FrozenMeasureHdrVetoGrid(g.data(), s[0], s[1], HdrVetoThresholds());
					Assert::AreEqual(b.measured, a.measured);
					Assert::AreEqual(b.activePicture, a.activePicture);
					Assert::AreEqual(b.sdrEvidence, a.sdrEvidence);
					Assert::AreEqual(b.samples, a.samples);
					Assert::AreEqual(b.activeSamples, a.activeSamples);
					Assert::AreEqual(b.atOrAboveHigh, a.atOrAboveHigh);
					Assert::AreEqual(b.fractionAtHigh, a.fractionAtHigh);
					Assert::AreEqual(b.p999, a.p999);
					for (size_t i = 0; i < a.grid.size(); ++i)
						Assert::AreEqual(b.grid[i], a.grid[i]);
					for (size_t i = 0; i < a.histogram.size(); ++i)
						Assert::AreEqual(b.histogram[i], a.histogram[i]);
				}
		}

		TEST_METHOD(VetoCutDetectorRuleIsIdenticalToTheFrozenCopy)
		{
			std::mt19937 rng(7);
			int cuts = 0, steady = 0;
			for (int rep = 0; rep < 200; ++rep)
			{
				// a pair: an unrelated frame, or the same frame with a little noise
				const std::vector<uint16_t> g1 = RandomGrid(rng, 64, 36, 4);
				std::vector<uint16_t> g2 = g1;
				if (rep % 3 == 0)   // an unrelated, much darker picture: a cut
					for (auto& c : g2)
						c = static_cast<uint16_t>(c / 4);
				if (rep % 3 != 0)
					for (size_t i = 0; i < g2.size(); i += 7)
						g2[i] = static_cast<uint16_t>((std::min)(1023, g2[i] + (rep % 5)));
				const HdrVetoFrameStats s1 = MeasureHdrVetoGrid(g1.data(), 64, 36);
				const HdrVetoFrameStats s2 = MeasureHdrVetoGrid(g2.data(), 64, 36);
				HdrVetoCutDetector det;
				det.Observe(s1);
				const bool cut = det.Observe(s2);
				if (s1.activePicture != s2.activePicture)
				{
					Assert::IsTrue(cut, L"entering or leaving black is a cut");
					continue;
				}
				if (!s2.activePicture)
					continue;
				float grid = 0, hist = 0;
				bool frozenCut = false;
				FrozenCutRule(s2, s1, grid, hist, frozenCut);
				Assert::AreEqual(frozenCut, cut);
				Assert::AreEqual(grid, det.LastGridDifference());
				Assert::AreEqual(hist, det.LastHistogramDistance());
				(frozenCut ? cuts : steady)++;
			}
			Assert::IsTrue(cuts > 10 && steady > 10, (L"both outcomes must occur: cuts " + std::to_wstring(cuts) + L" steady " + std::to_wstring(steady)).c_str());
		}

		// ---- U6: percentile scan and the lane histogram distance --------------------------------------------------------------
		TEST_METHOD(PercentileScanIsIdenticalToTheFrozenCopy)
		{
			std::mt19937 rng(11);
			std::uniform_int_distribution<int> cnt(0, 9);
			for (int rep = 0; rep < 40; ++rep)
			{
				std::vector<uint32_t> h(1024, 0);
				uint64_t n = 0;
				for (size_t i = 0; i < h.size(); ++i)
					if (rng() % 4 == 0)
					{
						h[i] = static_cast<uint32_t>(cnt(rng));
						n += h[i];
					}
				if (n == 0)
					continue;
				for (double q : { 0.0, 0.01, 0.5, 0.99, 0.999, 1.0 })
				{
					const double target = (std::max)(1.0, q * static_cast<double>(n));
					const int c = VpUnit::SourceStats::FirstBinReaching<double>(h.data(), 1024, target);
					const uint16_t unit = static_cast<uint16_t>(c >= 0 ? c : 1023);
					Assert::AreEqual(FrozenFramePercentile(h, n, q), unit);
				}
			}
		}

		TEST_METHOD(LaneStatsRecordPercentilesAreExactSamples)
		{
			// 1000 samples, a flat ramp over 16-bit codes. Unit v2 (2026-11-21 precision fix): p50 IS sample 500, the ramp's
			// half[499] (v1: the centre of the bin holding it, (half[499] >> 6) << 6 | 32); p01 / p99 are samples 10 / 990.
			std::vector<uint16_t> half(1000);
			for (size_t i = 0; i < half.size(); ++i)
				half[i] = static_cast<uint16_t>(i * 65);
			std::vector<uint8_t> out(VpUnit::SourceStats::kRecordBytes, 0);
			Assert::IsTrue(VpUnit::SourceStats::ComputeRecord(half.data(), 40, 25, out.data(), out.size()));
			VpUnit::SourceStats::Record r;
			Assert::IsTrue(VpUnit::SourceStats::ReadRecord(out.data(), out.size(), &r));
			Assert::AreEqual(1000u, r.pixelCount);
			Assert::AreEqual(uint32_t(half[499]), r.p50);      // 32435
			Assert::AreEqual(uint32_t(half[9]), r.p01);        // 585: target (1000 + 99) / 100 = 10
			Assert::AreEqual(uint32_t(half[989]), r.p99);      // 64285: target (99000 + 99) / 100 = 990
			Assert::IsTrue(r.p01 < r.p50 && r.p50 < r.p99);
			Assert::IsFalse(VpUnit::SourceStats::ComputeRecord(half.data(), 40, 25, out.data(), 16), L"too small a buffer");
		}

		// 2026-11-21 precision fix (unit v2): two 12-bit codes inside ONE ten-bit bin keep their own values.
		TEST_METHOD(LaneStatsTwelveBitPercentilesAreExact)
		{
			Assert::AreEqual(2u, VpUnit::SourceStats::kUnitVersion, L"the percentile law changed: unit v2");
			// 12-bit codes 1001 and 1003 as lane words (code12 << 4): 16016 and 16048, both in ten-bit bin 250 (16000..16063).
			const std::vector<uint16_t> half = { 16016, 16016, 16048, 16048 };
			std::vector<uint8_t> out(VpUnit::SourceStats::kRecordBytes, 0);
			Assert::IsTrue(VpUnit::SourceStats::ComputeRecord(half.data(), 4, 1, out.data(), out.size()));
			VpUnit::SourceStats::Record r;
			Assert::IsTrue(VpUnit::SourceStats::ReadRecord(out.data(), out.size(), &r));
			Assert::AreEqual(4u, r.hist[250], L"the record bin law is unchanged: both codes in bin 250");
			Assert::AreEqual(4u, r.pixelCount);
			Assert::AreEqual(16032u, r.mean);
			Assert::AreEqual(16016u, r.minCode);
			Assert::AreEqual(16048u, r.maxCode);
			// Targets: p01 (4 + 99) / 100 = 1, p50 (4 + 1) / 2 = 2, p99 (396 + 99) / 100 = 4. v1 gave 16032 (the bin centre) for all three.
			Assert::AreEqual(16016u, r.p01);
			Assert::AreEqual(16016u, r.p50);
			Assert::AreEqual(16048u, r.p99);
		}

		// Gate cb-chk r1 MUST 1: the evidence rect keeps its v1 (ten-bit) rule. An 8 x 10 half plane of ten-bit-origin 2x2
		// means (multiples of 16): rows 0-1 bar 4096 (code 64), rows 2-7 picture 32000 (code 500), rows 8-9 a lighter bar 5856
		// (91.5). v1 rect threshold: bin centres 4128 and 32032, 4128 + 27904 / 16 = 5872, so the 5856 rows are NOT evidence.
		// With exact p1 / p99 the threshold would be 4096 + 1744 = 5840 and those rows would count (y1 10).
		TEST_METHOD(LaneStatsRectKeepsTheTenBitRule)
		{
			const uint32_t hw = 8, hh = 10;
			std::vector<uint16_t> half(static_cast<size_t>(hw) * hh);
			for (uint32_t y = 0; y < hh; ++y)
				for (uint32_t x = 0; x < hw; ++x)
					half[static_cast<size_t>(y) * hw + x] = static_cast<uint16_t>(y < 2u ? 4096u : (y < 8u ? 32000u : 5856u));
			std::vector<uint8_t> out(VpUnit::SourceStats::kRecordBytes, 0);
			Assert::IsTrue(VpUnit::SourceStats::ComputeRecord(half.data(), hw, hh, out.data(), out.size()));
			VpUnit::SourceStats::Record r;
			Assert::IsTrue(VpUnit::SourceStats::ReadRecord(out.data(), out.size(), &r));
			Assert::AreEqual(1u, r.rectFound);
			Assert::AreEqual(0u, r.rectX0);
			Assert::AreEqual(8u, r.rectX1);
			Assert::AreEqual(2u, r.rectY0);
			Assert::AreEqual(8u, r.rectY1, L"the 5856 bar rows stay below the v1 threshold 5872");
			// The published percentiles are exact (unit v2): targets 1, 40, 80.
			Assert::AreEqual(4096u, r.p01);
			Assert::AreEqual(32000u, r.p50);
			Assert::AreEqual(32000u, r.p99);
		}

		// Exact percentiles always lie inside the samples' own range (v1's bin centre could exceed maxCode or undercut minCode).
		TEST_METHOD(LaneStatsPercentilesLieWithinMinAndMax)
		{
			std::mt19937 rng(20261121);
			for (int rep = 0; rep < 20; ++rep)
			{
				const uint32_t hw = 16 + static_cast<uint32_t>(rng() % 48), hh = 9 + static_cast<uint32_t>(rng() % 27);
				const uint32_t base = static_cast<uint32_t>(rng() % 3000);
				std::vector<uint16_t> half(static_cast<size_t>(hw) * hh);
				for (uint16_t& s : half)
					s = static_cast<uint16_t>((base + rng() % (1u + static_cast<uint32_t>(rep) * 50u)) << 4);   // 12-bit codes, lane words
				std::vector<uint8_t> out(VpUnit::SourceStats::kRecordBytes, 0);
				Assert::IsTrue(VpUnit::SourceStats::ComputeRecord(half.data(), hw, hh, out.data(), out.size()));
				VpUnit::SourceStats::Record r;
				Assert::IsTrue(VpUnit::SourceStats::ReadRecord(out.data(), out.size(), &r));
				Assert::IsTrue(r.minCode <= r.p01 && r.p01 <= r.p50 && r.p50 <= r.p99 && r.p99 <= r.maxCode);
				uint64_t total = 0;
				for (uint32_t b = 0; b < VpUnit::SourceStats::kHistBins; ++b)
					total += r.hist[b];
				Assert::AreEqual(static_cast<uint64_t>(hw) * hh, total, L"the record bins total every sample");
			}
		}

		TEST_METHOD(HistBin10MatchesTheVetoBinLawAndTheLaneShift)
		{
			for (uint32_t code = 0; code < 1200; ++code)
			{
				Assert::AreEqual((uint32_t)(std::min)(int(code) / 64, 15), VpUnit::SourceStats::HistBin10(code, 16));
				Assert::AreEqual((uint32_t)(std::min)(code, 1023u), VpUnit::SourceStats::HistBin10(code, 1024));
			}
		}

		// ---- U7 ---------------------------------------------------------------------------------------------------------------
		TEST_METHOD(RecordPairHistDistanceIsIdenticalToTheFrozenCopy)
		{
			std::mt19937 rng(23);
			for (int rep = 0; rep < 60; ++rep)
			{
				const VpUnit::SourceStats::Record a = RandomRecord(rng, rep % 2 == 0);
				const VpUnit::SourceStats::Record b = RandomRecord(rng, rep % 3 == 0);
				Assert::AreEqual(FrozenHistDistance(a, b), VpUnit::CutFadeJudge::HistDistance(a, b));
			}
			const VpUnit::SourceStats::Record empty;
			Assert::AreEqual(FrozenHistDistance(empty, empty), VpUnit::CutFadeJudge::HistDistance(empty, empty));
		}

		TEST_METHOD(CutFadeJudgeClassifiesCutFadeAndFlash)
		{
			using namespace VpUnit::CutFadeJudge;
			VpUnit::SourceStats::Record dark, bright;
			dark.pixelCount = bright.pixelCount = 1000;
			dark.hist[100] = 1000;
			bright.hist[800] = 1000;
			dark.p01 = 6000; dark.p99 = 8000; dark.mean = 7000;
			bright.p01 = 50000; bright.p99 = 60000; bright.mean = 55000;
			EventSignals e = ClassifyEvents(dark, bright, false, false);
			Assert::IsTrue(e.cut && e.cutPossible && !e.flash);
			Assert::IsTrue(StrengthOf(e) == Strength::Full);
			e = ClassifyEvents(dark, dark, true, false);
			Assert::IsTrue(e.cut, L"a FULL indicator between the frames is a cut");
			e = ClassifyEvents(dark, dark, false, true);
			Assert::IsTrue(!e.cut && e.cutPossible && StrengthOf(e) == Strength::Minor);
			e = ClassifyEvents(dark, dark, false, false);
			Assert::IsTrue(!e.cut && !e.cutPossible && !e.fade && StrengthOf(e) == Strength::None);
			// a shifted histogram of unchanged spread: a flash
			VpUnit::SourceStats::Record shifted = dark;
			std::fill(std::begin(shifted.hist), std::end(shifted.hist), 0u);
			shifted.hist[700] = 1000;
			shifted.mean = 7000 + 10000;
			shifted.p01 = dark.p01 + 10000; shifted.p99 = dark.p99 + 10000;
			e = ClassifyEvents(dark, shifted, false, false);
			Assert::IsTrue(e.flash && !e.cut && e.cutPossible);
		}

		// WAIVER-U7ACC-STRUCTURE (U7-accuracy, opus test-diff review SHOULD 2, a new test): the structure correlation centres each
		// gradient component on its own mean. Pooled under one mean, a left-to-right ramp and a top-to-bottom ramp correlated (0.74)
		// and a real cut between them was read as a lighting change.
		TEST_METHOD(StructureCorrelationSeparatesOrthogonalRampsAndKeepsAGainChange)
		{
			using namespace VpUnit::CutFadeJudge;
			Grid across, down, textured, dimmed;
			uint32_t x = 12345u;
			for (int gy = 0; gy < kGridH; ++gy)
				for (int gx = 0; gx < kGridW; ++gx)
				{
					across.g[gy][gx] = 40.0 + 5.0 * gx;
					down.g[gy][gx] = 200.0 - 8.0 * gy;
					x = x * 1664525u + 1013904223u;
					textured.g[gy][gx] = 20.0 + double((x >> 16) % 200u);
					dimmed.g[gy][gx] = 0.6 * textured.g[gy][gx];
				}
			across.valid = down.valid = textured.valid = dimmed.valid = true;
			Assert::IsTrue(StructureCorrelation(across, down) < kSameStructure, L"orthogonal ramps: a new structure");
			Assert::IsTrue(StructureCorrelation(textured, dimmed) >= kSameStructure, L"a gain change keeps the structure");
			Assert::IsTrue(StructureCorrelation(textured, textured) > 0.999, L"the same grid");
		}

		TEST_METHOD(GridHistRuleAndMeanAbsDifference)
		{
			using namespace VpUnit::CutFadeJudge;
			const float a[4] = { 1, 2, 3, 4 }, b[4] = { 2, 2, 5, 0 };
			Assert::AreEqual(7.0f / 4.0f, MeanAbsDifference(a, b, 4));
			GridHistThresholds t;
			Assert::IsTrue(GridHistCut(30.0f, 0.2f, t));
			Assert::IsFalse(GridHistCut(30.0f, 0.1f, t));
			Assert::IsFalse(GridHistCut(10.0f, 0.2f, t));
			Assert::IsTrue(GridHistCut(0.0f, 0.4f, t), L"histogram alone");
		}

		TEST_METHOD(FadeFitFollowsAFadeAndNotAPan)
		{
			using namespace VpUnit::CutFadeJudge;
			FadeIn fade;   // B = 0.9 x A about black 16: a fade down by 10 percent
			fade.meanA = 100; fade.spreadA = 30;
			fade.meanB = 16 + 0.9f * (100 - 16); fade.spreadB = 27;
			fade.previousStep = fade.meanB - fade.meanA;
			FadeOut o = FadeFit(fade);
			Assert::IsTrue(o.fading);
			Assert::IsTrue(std::fabs(o.gain - 30.0f / 27.0f) < 1e-5f);
			Assert::IsTrue(std::fabs((o.gain * fade.meanB + o.offset) - fade.meanA) < 1e-3f, L"gain and offset map B back to A");
			FadeParams off;
			off.enabled = false;
			Assert::IsFalse(FadeFit(fade, off).fading, L"the switch");
			FadeIn pan = fade;   // the mean moves, the spread stays: the implied black is implausible
			pan.spreadB = 30;
			Assert::IsFalse(FadeFit(pan).fading);
			FadeIn reversed = fade;   // the step reverses against the previous one
			reversed.previousStep = -reversed.previousStep;
			Assert::IsFalse(FadeFit(reversed).fading);
		}

		// ---- U8 ---------------------------------------------------------------------------------------------------------------
		TEST_METHOD(PictureRectFindsLetterboxAndHonoursTheGivenRect)
		{
			using namespace VpUnit::PictureRect;
			const int w = 40, h = 24;   // a 1/8 plane of a 320 x 192 frame
			std::vector<float> plane(static_cast<size_t>(w) * h, 16.0f);
			for (int y = 3; y < 21; ++y)
				for (int x = 0; x < w; ++x)
					plane[static_cast<size_t>(y) * w + x] = 90.0f;
			In in;
			in.plane = plane.data(); in.planeW = w; in.planeH = h; in.frameW = 320; in.frameH = 192;
			PRect r = Compute(in, ForRange(false));
			Assert::AreEqual(0.0f, r.x0); Assert::AreEqual(24.0f, r.y0); Assert::AreEqual(320.0f, r.x1); Assert::AreEqual(168.0f, r.y1);
			// bars at full-range black 0: the same plane is all picture (16 > 0 + 4)
			r = Compute(in, ForRange(true));
			Assert::AreEqual(0.0f, r.y0); Assert::AreEqual(192.0f, r.y1);
			// a given rect wins and is clamped to the frame
			in.given.x0 = -5; in.given.y0 = 10; in.given.x1 = 400; in.given.y1 = 180;
			r = Compute(in, ForRange(false));
			Assert::AreEqual(0.0f, r.x0); Assert::AreEqual(10.0f, r.y0); Assert::AreEqual(320.0f, r.x1); Assert::AreEqual(180.0f, r.y1);
			// no bar, a fade to black: all picture
			std::vector<float> black(static_cast<size_t>(w) * h, 16.0f);
			In dark;
			dark.plane = black.data(); dark.planeW = w; dark.planeH = h; dark.frameW = 320; dark.frameH = 192;
			r = Compute(dark, ForRange(false));
			Assert::AreEqual(0.0f, r.x0); Assert::AreEqual(0.0f, r.y0); Assert::AreEqual(320.0f, r.x1); Assert::AreEqual(192.0f, r.y1);
		}

		TEST_METHOD(PictureRectReaders)
		{
			using namespace VpUnit::PictureRect;
			PRect r;
			r.x0 = 0; r.y0 = 24; r.x1 = 320; r.y1 = 168;
			Assert::IsTrue(InPicture(r, 10, 24));
			Assert::IsFalse(InPicture(r, 10, 168));
			Assert::AreEqual(1.0f, Coverage(r, 0, 32, 32, 64));
			Assert::AreEqual(0.0f, Coverage(r, 0, 0, 32, 16));
			Assert::AreEqual(0.75f, Coverage(r, 0, 16, 32, 48));   // rows 24..48 of 16..48: 24 of 32 inside
			const PRect whole = Effective(PRect(), 320, 192);
			Assert::AreEqual(320.0f, whole.x1); Assert::AreEqual(192.0f, whole.y1);
			const int in[4] = { 5, 7, 11, 13 };
			int half[4];
			Halved(in, half);
			Assert::AreEqual(2, half[0]); Assert::AreEqual(3, half[1]); Assert::AreEqual(6, half[2]); Assert::AreEqual(7, half[3]);
			Assert::IsTrue(Glsl().find("vpu_in_picture") != std::string::npos);
		}

		TEST_METHOD(PictureKernelTextIsTheTextTheMatcherCarried)
		{
			// FNV-1a (carriage returns ignored) of PICTURE_HEADER / PICTURE_BODY as they stood in DejudderWarp.cpp at bcde6fc2.
			Assert::AreEqual(0xefcbe9a17545f64cull, Fnv1a(VpUnit::PictureRect::KernelHeader()));
			Assert::AreEqual(0x6b50f3e422483fbeull, Fnv1a(VpUnit::PictureRect::KernelBody()));
		}

		// ---- W1-SU residuals (S2-UG): the matcher's M3 / M4 and AdaptiveDownscale's cut GLSL live in the units ----------------
		TEST_METHOD(ResidualKernelTextIsTheTextTheConsumersCarried)
		{
			// FNV-1a (carriage returns ignored) of the pieces as they stood in DejudderWarp.cpp / AdaptiveDownscale.cpp at 3086bfae.
			// The consumers splice them between their own literals; the assembled kernels were proven byte-identical to the
			// base kernels (FRAME_TRUST_HEADER 0xedb5867b62f3e7ef, FRAME_TRUST_BODY 0x9176fb9f871b0785, FINAL_BODY 0x277cc1c561dab52c).
			Assert::AreEqual(0x7367db684e7dc866ull, Fnv1a(VpUnit::CutFadeJudge::FadeKernelHeader()));
			Assert::AreEqual(0xfed8dd8049f7aceeull, Fnv1a(VpUnit::CutFadeJudge::FadeKernelBody()));
			Assert::AreEqual(0xdf5b6d4b82520110ull, Fnv1a(VpUnit::SourceStats::CoarseHistHeader()));
			Assert::AreEqual(0x1ae6594f0419f53bull, Fnv1a(VpUnit::SourceStats::CoarseHistBody()));
			Assert::AreEqual(0x28b8a668c74cf3dbull, Fnv1a(VpUnit::CutFadeJudge::TrustCutRegionalLine()));
			Assert::AreEqual(0x10da1f9152c0e32cull, Fnv1a(VpUnit::CutFadeJudge::TrustCutPlainLine()));
			// WAIVER-W23-M1-7-MEANSTEP-RETIRE: MeanStepCutLine() retired (0 prod callers since AdaptiveDownscale moved to U7).
			// WAIVER-U7ACC-STATS-V2: the kernel pieces above are unchanged; version 2 is the T2 sequence law, not these texts.
			// WAIVER-U7FADE-V3: version 3 is the CPU fade law and its keep; version 4 is the 576-cell spatial affine fade law; version 5 (WAIVER-W23-U7-V5) is the D4/D5/D6/D8 CPU fade & veto upgrades; version 6 adds #ifdef U7_FADE_CONFIRMED confirmed-fade lag-gate parity with FadeFit (3ad95bc94).
			Assert::AreEqual(6u, VpUnit::CutFadeJudge::kUnitVersion, L"2 = T2 sequence law, 3 = CPU fade law + partial reset, 4 = 576-cell spatial affine fade law, 5 = D4/D5/D6/D8 CPU fade & veto rules, 6 = U7_FADE_CONFIRMED confirmed-fade lag-gate parity with FadeFit (3ad95bc94)");
		}

		TEST_METHOD(FadeFitIsIdenticalToTheFrozenCopy)
		{
			using namespace VpUnit::CutFadeJudge;
			std::mt19937 rng(0x5eed);
			std::uniform_real_distribution<float> mean(0.0f, 255.0f), spread(0.0f, 80.0f), step(-40.0f, 40.0f), black(-30.0f, 70.0f), g(0.3f, 2.5f);
			int fading = 0;
			for (int i = 0; i < 40000; ++i)
			{
				FadeIn in;
				in.meanA = mean(rng); in.spreadA = spread(rng);
				if (i % 2)   // a fade about a plausible black: B = black + g (A - black)
				{
					const float b = black(rng), gg = g(rng);
					in.meanB = b + gg * (in.meanA - b);
					in.spreadB = gg * in.spreadA;
					in.previousStep = (in.meanB - in.meanA) * (i % 7 ? 1.0f : -1.0f) * (0.5f + float(i % 5));
				}
				else
				{
					in.meanB = mean(rng); in.spreadB = spread(rng); in.previousStep = step(rng);
				}
				FadeParams p;
				p.enabled = (i % 997) != 0;
				if (i % 3 == 0) { p.minStepCodes = 0.4f; p.maxStepCodes = 60.0f; p.minBlack = -20.0f; p.maxBlack = 80.0f; }
				const FadeOut a = FadeFit(in, p), f = FrozenFadeFit(in, p);
				Assert::IsTrue(a.fading == f.fading && a.gain == f.gain && a.offset == f.offset && a.step == f.step);
				fading += a.fading ? 1 : 0;
			}
			Assert::IsTrue(fading > 500, L"the generator reaches the fading branch");
		}

		TEST_METHOD(FadeKernelCarriesTheLawsNumbers)
		{
			using namespace VpUnit::CutFadeJudge;
			const std::string body = FadeKernelBody();
			Assert::AreEqual(0.75f, kFadeMinStepCodes); Assert::AreEqual(24.0f, kFadeMaxStepCodes);
			Assert::AreEqual(-12.0f, kFadeMinBlack); Assert::AreEqual(48.0f, kFadeMaxBlack);
			Assert::AreEqual(0.01f, kFadeScaleEps);
			Assert::AreEqual(0.5f, kFadeGainMin); Assert::AreEqual(2.0f, kFadeGainMax);
			Assert::AreEqual(1.0f, kFadeMinSpread);
			Assert::AreEqual(1e-3f, kFadeDivGuard); Assert::AreEqual(1e9f, kFadeNoBlack);
			Assert::IsTrue(body.find("black > -12.0 && black < 48.0") != std::string::npos);
			Assert::IsTrue(body.find("abs(1.0 - g) > 0.01 ?") != std::string::npos && body.find("abs(1.0 - g) > 0.01 &&") != std::string::npos);
			Assert::IsTrue(body.find("clamp(sa / max(sb, 1e-3), 0.5, 2.0)") != std::string::npos);
			Assert::IsTrue(body.find("sa > 1.0 && sb > 1.0") != std::string::npos);
			Assert::IsTrue(body.find(": 1e9;") != std::string::npos && body.find("max(sa, 1e-3)") != std::string::npos);
			Assert::IsTrue(body.find("abs(d) > fade_lo && abs(d) < fade_hi") != std::string::npos, L"the window arrives as the fade_lo / fade_hi uniforms");
			Assert::IsTrue(body.find("#ifdef U7_FADE_CONFIRMED") != std::string::npos, L"FadeKernelBody carries U7_FADE_CONFIRMED guard");
			Assert::IsTrue(body.find("bool fade_on = scaled && abs(d) > fade_lo && abs(d) < fade_hi && sa > 1.0 && sb > 1.0;") != std::string::npos,
				L"U7_FADE_CONFIRMED branch skips prev-step lag gate while keeping scaled/step/spread laws");
			Assert::IsTrue(body.find("bool fade_on = scaled && abs(d) > fade_lo && abs(d) < fade_hi && abs(prev.w) > fade_lo && sign(d) == sign(prev.w) && sa > 1.0 && sb > 1.0;") != std::string::npos,
				L"unconfirmed branch retains 2-pair prev-step lag gate");
			const FadeParams defaults;
			Assert::AreEqual(kFadeMinStepCodes, defaults.minStepCodes); Assert::AreEqual(kFadeMaxStepCodes, defaults.maxStepCodes);
			Assert::AreEqual(kFadeMinBlack, defaults.minBlack); Assert::AreEqual(kFadeMaxBlack, defaults.maxBlack);
			Assert::IsFalse(defaults.u7FadeConfirmed);
		}

		TEST_METHOD(FadeFitConfirmedModeMatchesU7FadeConfirmedKernelContract)
		{
			using namespace VpUnit::CutFadeJudge;
			// Genuine darkening fade about studio black 16 (g = 0.9), on pair 1 (previousStep = 0) and reversed (+5).
			FadeIn pair1;
			pair1.meanA = 100.0f;
			pair1.spreadA = 30.0f;
			pair1.meanB = 16.0f + 0.9f * (100.0f - 16.0f);
			pair1.spreadB = 27.0f;
			pair1.previousStep = 0.0f;

			FadeIn reversed = pair1;
			reversed.previousStep = +5.0f;

			// Confirmed leg (u7FadeConfirmed == true): skips 2-pair lag gate on both pair1 and reversed.
			FadeParams confirmed;
			confirmed.u7FadeConfirmed = true;
			const FadeOut c1 = FadeFit(pair1, confirmed);
			Assert::IsTrue(c1.fading, L"u7FadeConfirmed engages immediately on pair 1");
			Assert::AreEqual(30.0f / 27.0f, c1.gain, 1e-5f);
			Assert::AreEqual(pair1.meanA, c1.gain * pair1.meanB + c1.offset, 1e-3f);
			const FadeOut cRev = FadeFit(reversed, confirmed);
			Assert::IsTrue(cRev.fading, L"u7FadeConfirmed ignores reversed previousStep");

			// Same-input negative control 1 (Rule 3): unconfirmed mode (default u7FadeConfirmed == false) MUST
			// reject both pair1 (previousStep == 0) and reversed (previousStep == +5) on the exact same FadeIn.
			FadeParams unconfirmed;
			Assert::IsFalse(unconfirmed.u7FadeConfirmed);
			Assert::IsFalse(FadeFit(pair1, unconfirmed).fading, L"negative control: unconfirmed rejects pair 1 (previousStep == 0)");
			Assert::IsFalse(FadeFit(reversed, unconfirmed).fading, L"negative control: unconfirmed rejects opposite-sign previousStep");

			// Second negative control: pure pan (spreadB == spreadA -> g == 1.0, unscaled) MUST stay false even when u7FadeConfirmed == true.
			FadeIn pan = pair1;
			pan.spreadB = pan.spreadA;
			Assert::IsFalse(FadeFit(pan, confirmed).fading, L"negative control: pure pan must not trigger fading even under u7FadeConfirmed");
		}

		TEST_METHOD(CoarseHistogramLawAndItsKernel)
		{
			using namespace VpUnit::SourceStats;
			Assert::AreEqual(0, CoarseBin(0.0f)); Assert::AreEqual(0, CoarseBin(15.99f)); Assert::AreEqual(1, CoarseBin(16.0f));
			Assert::AreEqual(15, CoarseBin(255.0f)); Assert::AreEqual(15, CoarseBin(300.0f), L"clamped to the last bin");
			Assert::AreEqual(0, CoarseBin(-5.0f), L"clamped to the first bin");
			uint32_t a[kCoarseBins] = {}, b[kCoarseBins] = {};
			a[2] = 30; b[9] = 30;   // disjoint, 30 texels each
			Assert::AreEqual(2.0f, CoarseL1(a, b, 30.0f));
			Assert::AreEqual(0.0f, CoarseL1(a, a, 30.0f));
			b[2] = 30; b[9] = 0;
			Assert::AreEqual(0.0f, CoarseL1(a, b, 0.0f), L"identical counts over a zero texel count (floor 1)");
			a[2] = 10; a[3] = 20; b[2] = 20; b[3] = 10;
			Assert::AreEqual(20.0f / 30.0f, CoarseL1(a, b, 30.0f));
			const std::string body = CoarseHistBody();
			Assert::AreEqual(16, kCoarseBins); Assert::AreEqual(16.0f, kCoarseBinCodes);
			Assert::IsTrue(body.find("clamp(int(texelFetch(hist_a, p, 0).r / 16.0), 0, 15)") != std::string::npos);
			Assert::IsTrue(body.find("hist_bins_[16 + clamp(int(texelFetch(hist_b, p, 0).r / 16.0), 0, 15)]") != std::string::npos);
			Assert::IsTrue(body.find("for (int j = 0; j < 16; j++)") != std::string::npos && body.find("hist_d /= max(hist_n, 1.0);") != std::string::npos);
			Assert::IsTrue(std::string(CoarseHistHeader()).find("hist_bins_[32]") != std::string::npos);
		}

		TEST_METHOD(TrustCutAndMeanStepCutLaws)
		{
			using namespace VpUnit::CutFadeJudge;
			// regional: share below min needs the histogram's word (distance above the threshold) or a share below 0.05
			Assert::IsTrue(TrustCut(0.2f, 0.3f, 0.5f, 0.3f, true));
			Assert::IsFalse(TrustCut(0.2f, 0.3f, 0.3f, 0.3f, true), L"distance must exceed the threshold");
			Assert::IsFalse(TrustCut(0.2f, 0.3f, 0.1f, 0.3f, true), L"a hard pan: low share, same histogram");
			Assert::IsTrue(TrustCut(0.04f, 0.3f, 0.0f, 0.3f, true), L"share below 0.05 alone");
			Assert::IsFalse(TrustCut(0.35f, 0.3f, 2.0f, 0.3f, true), L"share above the minimum is never a cut");
			// plain: the share alone
			Assert::IsTrue(TrustCut(0.2f, 0.3f, 0.0f, 0.3f, false));
			Assert::IsFalse(TrustCut(0.3f, 0.3f, 2.0f, 0.3f, false));
			Assert::AreEqual(0.05f, kTrustCutShareAlone);
			Assert::IsTrue(std::string(TrustCutRegionalLine()).find("share < 0.05") != std::string::npos);
			Assert::IsTrue(std::string(TrustCutRegionalLine()).find("hist_d > cut_hist") != std::string::npos);
			// WAIVER-W23-M1-7-MEANSTEP-RETIRE: kMeanStepCutCodes / MeanStepCut / MeanStepCutLine retired (0 prod callers).
		}

		// ---- U12 --------------------------------------------------------------------------------------------------------------
		TEST_METHOD(QualityTierIsIdenticalToTheFrozenLoop)
		{
			const std::vector<double> edges = { 0.25, 0.5, 0.75 };
			SourceIdentity::VoteSettings vs;
			for (int i = -5; i <= 105; ++i)
			{
				const double q = i / 100.0;
				Assert::AreEqual(FrozenTier(q, edges), VpUnit::SourceQuality::TierOf(q, edges));
				Assert::AreEqual(FrozenTier(q, vs.qualityTierEdges), SourceIdentity::TierOf(q, vs));
			}
		}

		TEST_METHOD(QualityComputeClassicalAndConsensus)
		{
			using namespace VpUnit::SourceQuality;
			Params p;
			In in;
			in.reading = true; in.bitrateQuality = 0.6;
			Out o;
			Compute(in, p, o);
			Assert::IsFalse(o.consensus);
			Assert::AreEqual(0.6, o.quality);
			Assert::AreEqual(2, o.tier);
			Assert::AreEqual(0.6, o.confidence);
			in.reading = false;
			Compute(in, p, o);
			Assert::AreEqual(-1, o.tier);
			Assert::AreEqual(0.0, o.confidence);
			in.reading = true; in.consensus = true; in.recordLevel = 0.4; in.recordTier = 1; in.recordConfidence = 0.8; in.abrDropSeen = true;
			Compute(in, p, o);
			Assert::IsTrue(o.consensus && o.abrDropSeen);
			Assert::AreEqual(0.4, o.quality, L"min(classical, level)");
			Assert::AreEqual(1, o.tier);
			Assert::AreEqual(0.8, o.confidence);
			Assert::AreEqual(0.0, DitherNeed(1.2));
			Assert::AreEqual(1.0, DitherNeed(-0.1));
			Assert::IsFalse(ContrastRecoveryActive(3, 0.95, p), L"a clean top-tier source: get out of the way");
			Assert::IsTrue(ContrastRecoveryActive(3, 0.8, p));
			Assert::IsTrue(ContrastRecoveryActive(2, 0.95, p));
		}

		TEST_METHOD(QualityViewWithoutConsensusEqualsTheUnitClassicalOutput)
		{
			SourceIdentity::VoteSettings vs;
			for (int i = 0; i <= 100; i += 5)
			{
				SourceIdentity::ClassicalQuality snap;
				snap.reading = true;
				snap.bitrateQuality = i / 100.0;
				const SourceIdentity::QualityView v = SourceIdentity::View(nullptr, snap, false, 0, vs);
				VpUnit::SourceQuality::In in;
				in.reading = true; in.bitrateQuality = snap.bitrateQuality;
				VpUnit::SourceQuality::Out o;
				VpUnit::SourceQuality::Compute(in, VpUnit::SourceQuality::Params(), o);
				Assert::AreEqual(o.quality, v.quality);
				Assert::AreEqual(o.tier, v.tier);
				Assert::AreEqual(VpUnit::SourceQuality::DitherNeed(v.quality), SourceIdentity::DitherNeed(v));
			}
		}

		TEST_METHOD(QualitySnapshotAccessors)
		{
			struct Snap { double bitrateQuality = 1.0; double effectiveBits = 0.0; } s;
			VpUnit::SourceQuality::Store(s, 0.7, 5.5);
			Assert::AreEqual(0.7, s.bitrateQuality);
			Assert::AreEqual(5.5, s.effectiveBits);
			Assert::AreEqual(0.7, VpUnit::SourceQuality::Of(s));
			SourceIdentity::ClassicalReading r;
			VpUnit::SourceQuality::CopyClassical(r, s);
			Assert::AreEqual(0.7, r.bitrateQuality);
		}

		// ---- U12 one producer per frame: the in-pipeline consumers read the ONE shared view (never the snapshot field) -------
		TEST_METHOD(QualityConsumersReadTheSharedViewOneReadPerConsumerPerFrame)
		{
			using SourceResolutionMonitor::Monitor;
			using SourceIdentity::QualityConsumer;
			Monitor m;
			SourceResolutionMonitor::Snapshot snap;
			snap.reading = true;
			for (int i = 0; i <= 10; ++i)
			{
				snap.bitrateQuality = i / 10.0;
				// consensus off (default): exactly the classical value, not a fallback, nothing counted
				Assert::AreEqual(snap.bitrateQuality, m.SharedQuality(snap, QualityConsumer::Deband));
			}
			Assert::AreEqual(0ull, m.QualityFallbackReads(QualityConsumer::Deband));
			// consensus on, nothing published: the classical value, visibly (engaged decision) and COUNTED, per consumer
			m.SetSourceIdMode(Monitor::SourceIdMode::On);
			snap.bitrateQuality = 0.55;
			Assert::AreEqual(0.55, m.SharedQuality(snap, QualityConsumer::AdaptiveScaling));
			Assert::AreEqual(1ull, m.QualityFallbackReads(QualityConsumer::AdaptiveScaling));
			Assert::AreEqual(0ull, m.QualityFallbackReads(QualityConsumer::Deband));
			Assert::AreEqual(0ull, m.QualityFallbackReads(QualityConsumer::DetailPulse));
			Assert::IsTrue(m.QualityViewOf(snap).fallback.engaged);
		}

		TEST_METHOD(NoPipelineSegmentReadsTheSnapshotQualityFieldDirectly)
		{
			std::string root = __FILE__;
			std::replace(root.begin(), root.end(), '/', '\\');
			root.resize(root.rfind("\\src\\VP-V\\tests\\"));
			size_t sharedReads = 0;
			const char* files[] = { "\\src\\VP-V\\segments\\CoreSegments.inl", "\\src\\VP-V\\segments\\EntrancePlanner.inl" };
			for (const char* f : files)
			{
				std::ifstream in(root + f, std::ios::binary);
				Assert::IsTrue(in.good());
				const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				// Reads only: every ".bitrateQuality" must be a plain assignment (WRITE) to a consumer Params/Inputs struct
				// ("p.bitrateQuality = quality;" or "dmIn.bitrateQuality = ... SharedQuality(...);"); any other use is a read of the snapshot field.
				for (size_t at = text.find(".bitrateQuality"); at != std::string::npos; at = text.find(".bitrateQuality", at + 1))
				{
					const bool pReceiver = at >= 1 && text[at - 1] == 'p' && (at < 2 || !(std::isalnum(static_cast<unsigned char>(text[at - 2])) || text[at - 2] == '_'));
					const bool dmInReceiver = at >= 4 && text.compare(at - 4, 4, "dmIn") == 0
						&& (at < 5 || !(std::isalnum(static_cast<unsigned char>(text[at - 5])) || text[at - 5] == '_'));
					const bool paramsReceiver = pReceiver || dmInReceiver;
					size_t after = at + std::strlen(".bitrateQuality");
					while (after < text.size() && (text[after] == ' ' || text[after] == '\t'))
						++after;
					const bool plainAssignment = after + 1 < text.size() && text[after] == '=' && text[after + 1] != '=';
					Assert::IsTrue(paramsReceiver && plainAssignment, L"a direct READ of the snapshot quality field (only writes to a Params struct are allowed)");
				}
				for (size_t at = text.find("sourceMonitor.SharedQuality("); at != std::string::npos; at = text.find("sourceMonitor.SharedQuality(", at + 1))
					++sharedReads;
			}
			Assert::AreEqual(static_cast<size_t>(5), sharedReads);   // adaptive scaling, DM pre-deband, VP deband, detail pulse, Route4k: one read each
		}
	};
}
