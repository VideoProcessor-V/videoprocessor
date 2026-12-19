// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Standalone pure-CPU unit tests for VirtualHdmiSoakInvariants.h (MUST-6):
//   - Zero graphics/device headers, zero Footage/Bench categories (runs in < 1 s in CPU CI).
//   - Proves every pixel evaluator, transfer-curve helper, synthetic pattern generator, OLS leak
//     regressor, and Phase 13 deterministic chaos planner passes on valid signals and deterministically
//     fails on same-input negative controls (Rule 3).

#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <RendererProfileConfig.h>
#include <UnifiedProfileRuntime.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/drive/projector_control/SerialPort.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/tests/harness/VirtualHdmiSoakDetectors.h>
#include <VP-V/tests/harness/VirtualHdmiSoakInvariants.h>

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace SoakInvariants;

namespace
{
	// Helper: renders a P010 buffer analytically onto CapturedImage10 using exact bilinear chroma
	// resampling with explicit vertical siting assumption (LEFT = +0.5 luma row, TOP_LEFT = 0.0).
	CapturedImage10 RenderP010Analytically(const std::vector<uint8_t>& p010, int width, int height,
		ChromaSitingKind assumedSiting, bool bt2020)
	{
		CapturedImage10 img;
		img.width = width;
		img.height = height;
		img.rgb.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 3u, 0);
		const uint16_t* yPlane = reinterpret_cast<const uint16_t*>(p010.data());
		const uint16_t* uvPlane = reinterpret_cast<const uint16_t*>(
			p010.data() + static_cast<size_t>(width) * static_cast<size_t>(height) * 2u);
		const int cw = width / 2;
		const int ch = height / 2;
		const double offsetY = (assumedSiting == ChromaSitingKind::Left) ? 0.5 : 0.0;

		auto sampleUv = [&](double lx, double ly, double& outCb, double& outCr) {
			const double cx = ClampDouble(lx * 0.5, 0.0, static_cast<double>(cw - 1));
			const double cy = ClampDouble((ly - offsetY) * 0.5, 0.0, static_cast<double>(ch - 1));
			const int x0 = static_cast<int>(std::floor(cx));
			const int y0 = static_cast<int>(std::floor(cy));
			const int x1 = (std::min)(cw - 1, x0 + 1);
			const int y1 = (std::min)(ch - 1, y0 + 1);
			const double fx = cx - static_cast<double>(x0);
			const double fy = cy - static_cast<double>(y0);
			auto fetch = [&](int x, int y, int comp) -> double {
				const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(cw) + static_cast<size_t>(x)) * 2u + static_cast<size_t>(comp);
				return static_cast<double>(uvPlane[idx] >> 6);
			};
			const double cb0 = fetch(x0, y0, 0) * (1.0 - fx) + fetch(x1, y0, 0) * fx;
			const double cb1 = fetch(x0, y1, 0) * (1.0 - fx) + fetch(x1, y1, 0) * fx;
			const double cr0 = fetch(x0, y0, 1) * (1.0 - fx) + fetch(x1, y0, 1) * fx;
			const double cr1 = fetch(x0, y1, 1) * (1.0 - fx) + fetch(x1, y1, 1) * fx;
			outCb = cb0 * (1.0 - fy) + cb1 * fy;
			outCr = cr0 * (1.0 - fy) + cr1 * fy;
		};

		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				const double y10 = static_cast<double>(yPlane[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] >> 6);
				double cb10 = 512.0, cr10 = 512.0;
				sampleUv(static_cast<double>(x), static_cast<double>(y), cb10, cr10);
				double r = 0.0, g = 0.0, b = 0.0;
				YCbCr10ToRgb10(y10, cb10, cr10, bt2020, true, r, g, b);
				img.Set(x, y, ClampCode10(r), ClampCode10(g), ClampCode10(b));
			}
		}
		return img;
	}

	// P-LATENCY L1 helper: one harness-style latency read (renderer counter + gauge value at that sample).
	struct LatencyRead
	{
		int frameIndex;
		double elapsedMs;
		bool counterAvailable;
		uint64_t counter;
		double gaugeMs;
		size_t queueDepth;
	};

	// Classifies reads exactly like SoakCommon::TakeLatencySample: each read against the previous one, the first
	// against the baseline taken at the leg's main-loop start.
	std::vector<LatencyGaugeSample> ClassifyLatencyReads(uint64_t baselineCounter, double baselineGaugeMs,
		const std::vector<LatencyRead>& reads)
	{
		std::vector<LatencyGaugeSample> out;
		uint64_t prevCounter = baselineCounter;
		double prevGauge = baselineGaugeMs;
		for (const LatencyRead& r : reads)
		{
			LatencyGaugeSample s;
			s.frameIndex = r.frameIndex;
			s.elapsedMs = r.elapsedMs;
			s.counterAvailable = r.counterAvailable;
			s.submissionCounter = r.counterAvailable ? r.counter : 0u;
			s.exitLatencyMs = r.gaugeMs;
			s.queueDepth = r.queueDepth;
			ClassifyLatencyGaugeSample(s, prevCounter, prevGauge);
			prevCounter = s.submissionCounter;
			prevGauge = s.exitLatencyMs;
			out.push_back(s);
		}
		return out;
	}

	// P-LATENCY rework (R1-B1): n fresh reads at a 20-frame / 333 ms stride (60p), the counter advancing by 10 per read
	// from baseline 2 and every gauge value differing from the previous one (baseline gauge 95 ms).
	std::vector<LatencyRead> FreshWindowReads(size_t n, double baseMs)
	{
		std::vector<LatencyRead> reads;
		for (size_t i = 0; i < n; ++i)
		{
			const double gauge = baseMs + static_cast<double>(i % 3u) * 1.5 + static_cast<double>(i) * 0.01;
			const uint64_t counter = 12u + 10u * static_cast<uint64_t>(i);
			reads.push_back({ static_cast<int>(i) * 20, 167.0 + 333.0 * static_cast<double>(i), true, counter, gauge, 4u });
		}
		return reads;
	}

	constexpr uint64_t kWindowBaselineCounter = 2u;
	constexpr double kWindowBaselineGaugeMs = 95.0;

	// Makes read k stale in one of the two ways the classifier recognises: the renderer counter did not advance
	// (gauge given an outlying value that must never reach the median) or the gauge was not rewritten.
	void MakeReadStale(std::vector<LatencyRead>& reads, size_t k, bool counterStuck)
	{
		const uint64_t prevCounter = k == 0u ? kWindowBaselineCounter : reads[k - 1u].counter;
		const double prevGauge = k == 0u ? kWindowBaselineGaugeMs : reads[k - 1u].gaugeMs;
		if (counterStuck)
		{
			reads[k].counter = prevCounter;
			reads[k].gaugeMs = 9999.0;
		}
		else
		{
			reads[k].gaugeMs = prevGauge;
		}
		// Keep the following read fresh relative to the modified one.
		if (k + 1u < reads.size() && reads[k + 1u].gaugeMs == reads[k].gaugeMs)
			reads[k + 1u].gaugeMs += 0.5;
	}

	std::vector<LatencyGaugeSample> ClassifyWindow(const std::vector<LatencyRead>& reads)
	{
		return ClassifyLatencyReads(kWindowBaselineCounter, kWindowBaselineGaugeMs, reads);
	}

	bool LatencyMessageStartsWith(const std::string& haystack, const std::string& prefix)
	{
		return haystack.compare(0, prefix.size(), prefix) == 0;
	}

	// Whole-file read of a sibling harness source (the directory of this file, as FallbackPlainTextTests does).
	std::string ReadHarnessSource(const char* fileName)
	{
		std::string path = __FILE__;
		std::replace(path.begin(), path.end(), '/', '\\');
		const size_t slash = path.rfind('\\');
		const std::string dir = slash == std::string::npos ? std::string() : path.substr(0, slash + 1u);
		std::ifstream file(dir + fileName, std::ios::binary);
		return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	}

	// R5-M1: source text of RequireStallFreeLatencyWindow (VirtualHdmiSoakCommon.h), split into the signature (from the
	// function name to the opening brace) and the body (between the braces). Empty strings when not found.
	struct StallFreeWindowSource
	{
		std::string signature;
		std::string body;
	};

	StallFreeWindowSource ExtractStallFreeWindowSource(const std::string& text)
	{
		StallFreeWindowSource out;
		const size_t name = text.find("& RequireStallFreeLatencyWindow(");
		if (name == std::string::npos)
			return out;
		const size_t lineStart = text.rfind('\n', name);
		const size_t open = text.find('{', name);
		if (open == std::string::npos)
			return out;
		size_t depth = 0;
		for (size_t i = open; i < text.size(); ++i)
		{
			if (text[i] == '{')
				++depth;
			else if (text[i] == '}' && --depth == 0u)
			{
				out.signature = text.substr(lineStart == std::string::npos ? 0u : lineStart + 1u, open - lineStart);
				out.body = text.substr(open + 1u, i - open - 1u);
				break;
			}
		}
		return out;
	}

	size_t CountOccurrences(const std::string& text, const std::string& token)
	{
		size_t n = 0;
		for (size_t at = text.find(token); at != std::string::npos; at = text.find(token, at + token.size()))
			++n;
		return n;
	}

	// Returns why the helper could filter, return a subset, or let a non-pass verdict through ("" = sound). The rule:
	// - signature takes the window by const reference and returns a const reference (so it can only hand back the
	//   caller's own vector, never a filtered copy);
	// - the verdict comes from EvaluateLatencyWindow over exactly `samples`;
	// - an unconditional Assert::IsTrue(v.Passed(), ...) statement, before the single return;
	// - the only return is `return samples;`;
	// - no nested block, loop or filtering/copying construct in the body.
	std::string StallFreeWindowDefect(const StallFreeWindowSource& src)
	{
		if (src.signature.empty() || src.body.empty())
			return "RequireStallFreeLatencyWindow not found";
		if (src.signature.find("inline const std::vector<LatencySample>& RequireStallFreeLatencyWindow(") == std::string::npos)
			return "must return the caller's window by const reference";
		if (src.signature.find("(const std::vector<LatencySample>& samples,") == std::string::npos)
			return "must take the window by const reference as `samples`";
		const std::string& b = src.body;
		if (b.find("const SoakInvariants::LatencyGaugeVerdict v =") == std::string::npos ||
			b.find("SoakInvariants::EvaluateLatencyWindow(samples, spec, legName,") == std::string::npos)
			return "verdict v must come from EvaluateLatencyWindow over samples";
		const std::string assertCall = "Assert::IsTrue(v.Passed(),";
		if (CountOccurrences(b, assertCall) != 1u)
			return "exactly one Assert::IsTrue(v.Passed(), ...) required";
		if (CountOccurrences(b, "return") != 1u || CountOccurrences(b, "return samples;") != 1u)
			return "the only return must be `return samples;`";
		const size_t assertAt = b.find(assertCall);
		if (assertAt > b.find("return samples;"))
			return "the Assert must precede the return";
		// The Assert must be its own statement: the previous non-blank text must end a statement (';').
		const size_t prev = b.find_last_not_of(" \t\r\n", assertAt == 0u ? 0u : assertAt - 1u);
		if (assertAt == 0u || prev == std::string::npos || b[prev] != ';')
			return "the Assert must be unconditional (its own statement)";
		for (const char* banned : { "{", "for (", "while (", "push_back", "erase", "remove_if", "copy_if", "Fresh", "std::vector<",
			"else", "?", "try", "catch", "goto" })
		{
			if (b.find(banned) != std::string::npos)
				return std::string("forbidden construct in the body: ") + banned;
		}
		return std::string();
	}

	std::string ReplaceOnce(std::string text, const std::string& from, const std::string& to)
	{
		const size_t at = text.find(from);
		if (at != std::string::npos)
			text.replace(at, from.size(), to);
		return text;
	}

	bool LatencyMessageContains(const std::string& haystack, const char* needle)
	{
		return haystack.find(needle) != std::string::npos;
	}

	std::wstring LatencyWide(const std::string& s)
	{
		return std::wstring(s.begin(), s.end());
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(VirtualHdmiSoakInvariantMathTests)
	{
	public:
		TEST_METHOD(SecantC0ContinuityAndCliffNegativeControl)
		{
			// Smooth C1 ramp with realistic 10-bit quantization rounding passes secant law |y(c+1)-y(c)| <= s_loc + 2.
			std::array<double, 1024> smooth{};
			for (int c = 0; c < 1024; ++c)
			{
				const double x = static_cast<double>(c) / 1023.0;
				// Smooth shoulder curve with varying derivative up to ~1.5 codes/code
				const double y = std::pow(x, 0.85) * 1023.0;
				smooth[static_cast<size_t>(c)] = std::floor(y + 0.5);
			}
			const C0ContinuityResult ok = CheckC0TileGridSecantContinuity(smooth);
			Assert::IsTrue(ok.passed, L"Smooth C1 quantized ramp must pass secant continuity");
			Assert::IsTrue(ok.worstJump <= ok.worstSecantLimit);

			// Negative control (Rule 3): inject a +4-code cliff at c = 940 (limited-white 1.0 boundary).
			// With local slope ~1, s_loc + 2 == 3, so a +4-code cliff MUST fail deterministically!
			std::array<double, 1024> cliff = smooth;
			for (int c = 941; c < 1024; ++c)
				cliff[static_cast<size_t>(c)] += 4.0;
			const C0ContinuityResult bad = CheckC0TileGridSecantContinuity(cliff);
			Assert::IsFalse(bad.passed, L"Negative control: +4-code cliff at white boundary must fail secant continuity");
			Assert::AreEqual(940, bad.worstCode, L"Worst discontinuity must pinpoint c = 940");
			Assert::IsTrue(bad.worstJump > bad.worstSecantLimit);

			// L6 Negative control: 2-code split cliff (3+3 across adjacent codes 940->941->942 on a unit-slope ramp).
			// Each single-code step is exactly 3.0 == s_loc + 2.0 (passes 1-code check alone!),
			// while the 2-code jump is 6.0 > 2*1.0 + 3.0 = 5.0 and MUST be caught by the split-cliff check!
			std::array<double, 1024> unitRamp{};
			for (int c = 0; c < 1024; ++c)
				unitRamp[static_cast<size_t>(c)] = static_cast<double>(c);
			Assert::IsTrue(CheckC0TileGridSecantContinuity(unitRamp).passed, L"Linear unit ramp must pass C0 + split-cliff check");
			std::array<double, 1024> splitCliff = unitRamp;
			splitCliff[941] += 2.0; // step 940->941 = 3.0 (passes single-step bound 3.0)
			for (int c = 942; c < 1024; ++c)
				splitCliff[static_cast<size_t>(c)] += 4.0; // step 941->942 = 3.0; 2-code jump 940->942 = 6.0 > 5.0!
			const C0ContinuityResult badSplit = CheckC0TileGridSecantContinuity(splitCliff);
			Assert::IsFalse(badSplit.passed, L"L6 negative control: 3+3 split cliff must fail 2-code secant continuity");
			Assert::IsTrue(badSplit.splitCliffFailed, L"L6 negative control: splitCliffFailed flag must be set");
			Assert::AreEqual(940, badSplit.worstCode, L"L6 negative control: split cliff must pinpoint c = 940");

			// Verify 2D tile grid generator & center-4x4 sampler round-trip all 1,024 codes accurately.
			const int w = 512, h = 384;
			const std::vector<uint8_t> tileP010 = BuildExtendedRangeTileGrid256x256(w, h, 0, false, 64, 64);
			const CapturedImage10 tileImg = RenderP010Analytically(tileP010, w, h, ChromaSitingKind::Left, false);
			const TileGridSamples sampled = SampleTileGrid256x256(tileImg, 64, 64, false);
			// In-range limited [64..940] expands linearly to full [0..1023] with zero discontinuities.
			const C0ContinuityResult tileC0 = CheckC0TileGridSecantContinuity(sampled.meanY, 66, 938);
			Assert::IsTrue(tileC0.passed, L"2D 8x8 tile grid center-4x4 samples must satisfy C0 secant continuity");
		}

		TEST_METHOD(ChromaEdgeCentroidSitingAndMatrixNegativeControls)
		{
			const int w = 320, h = 240;

			// 1. LEFT siting probe rendered with LEFT assumption -> center vertical centroid offset <= 0.15 px.
			const std::vector<uint8_t> leftP010 = BuildChromaEdgeProbeP010(w, h, ChromaSitingKind::Left, false);
			const CapturedImage10 leftMatched = RenderP010Analytically(leftP010, w, h, ChromaSitingKind::Left, false);
			const RectInt centerStrip{ w / 2 - 16, h / 2 - 16, w / 2 + 16, h / 2 + 16 };
			const CentroidResult cLeft = MeasureEdgeCentroidOffsetPx(leftMatched, centerStrip, true, false);
			Assert::IsTrue(cLeft.valid, L"LEFT center edge centroid must be valid");
			Assert::IsTrue(cLeft.cbOffsetPx <= 0.15 && cLeft.crOffsetPx <= 0.15,
				L"Matched LEFT siting must align chroma within <= 0.15 px");

			// 2. TOP_LEFT siting probe rendered with TOP_LEFT assumption -> <= 0.15 px.
			const std::vector<uint8_t> topLeftP010 = BuildChromaEdgeProbeP010(w, h, ChromaSitingKind::TopLeft, true);
			const CapturedImage10 topLeftMatched = RenderP010Analytically(topLeftP010, w, h, ChromaSitingKind::TopLeft, true);
			const CentroidResult cTopLeft = MeasureEdgeCentroidOffsetPx(topLeftMatched, centerStrip, true, true);
			Assert::IsTrue(cTopLeft.valid, L"TOP_LEFT center edge centroid must be valid");
			Assert::IsTrue(cTopLeft.cbOffsetPx <= 0.15 && cTopLeft.crOffsetPx <= 0.15,
				L"Matched TOP_LEFT siting must align chroma within <= 0.15 px");

			// 3. Negative control (BLIND-SPOT-2): TOP_LEFT probe decoded as LEFT shifts vertical centroid by ~0.50 px!
			const CapturedImage10 mismatched = RenderP010Analytically(topLeftP010, w, h, ChromaSitingKind::Left, true);
			const CentroidResult cBad = MeasureEdgeCentroidOffsetPx(mismatched, centerStrip, true, true);
			Assert::IsTrue(cBad.valid);
			Assert::IsTrue(cBad.cbOffsetPx >= 0.35 && cBad.crOffsetPx >= 0.35,
				L"Negative control: mismatched TOP_LEFT vs LEFT siting must shift centroid by ~0.50 px > 0.35 px");

			// 4. BT.709 vs BT.2020 matrix check on saturated red patch (y in [0.70 H .. 0.82 H], x < W/3).
			const int patchX = w / 6;
			const int patchY = static_cast<int>(h * 0.76);
			const double expectedR = 0.85 * 1023.0;
			const double expectedG = 0.05 * 1023.0;
			const double matchedErr709 = std::fabs(static_cast<double>(leftMatched.At(patchX, patchY, 0)) - expectedR) +
				std::fabs(static_cast<double>(leftMatched.At(patchX, patchY, 1)) - expectedG);
			Assert::IsTrue(matchedErr709 <= 6.0, L"Matched BT.709 matrix must recover red patch accurately");

			// Negative control: decoding BT.2020 red patch with BT.709 matrix causes > 35-code error!
			const CapturedImage10 wrongMatrix = RenderP010Analytically(topLeftP010, w, h, ChromaSitingKind::TopLeft, false);
			const double wrongGreenErr = std::fabs(static_cast<double>(wrongMatrix.At(patchX, patchY, 1)) - expectedG);
			Assert::IsTrue(wrongGreenErr > 35.0,
				L"Negative control: BT.2020 decoded with BT.709 matrix must shift green by > 35 codes");

			// 5. Analytical naive-rounding drift negative control for Phase 9 odd target (1920 -> 2561):
			const double drift = NaiveRoundedChromaEdgeDriftPx(1920, 2561, 0.90);
			Assert::IsTrue(drift >= 0.80,
				L"Negative control: naive lround(960 * 2561/1920) must predict >= 0.80 px drift at 0.90 W");
		}

		TEST_METHOD(OlsSlopeRisingStepsAndLeakNegativeControl)
		{
			// 1. Flat 3,000-frame series with +-64 KiB (0.0625 MiB) WDDM page jitter passes OLS <= 0.005 MiB/100f.
			std::vector<double> frames;
			std::vector<double> flatVram;
			for (int f = 0; f <= 3000; f += 20)
			{
				frames.push_back(static_cast<double>(f));
				const double jitter = ((f / 20) % 2 == 0) ? 0.0625 : -0.0625;
				flatVram.push_back(420.0 + jitter);
			}
			const double flatSlope = ComputeOlsSlopePer100Frames(frames, flatVram);
			Assert::IsTrue(std::fabs(flatSlope) <= 0.005, L"Flat VRAM with 64 KiB jitter must pass <= 0.005 MiB/100f");
			Assert::AreEqual(0, CountRisingSteps(flatVram, 0.5), L"64 KiB jitter must produce 0 rising steps > 0.5 MiB");

			// 2. Negative control (Rule 3): +0.02 MiB/100f slow leak fails the 0.005 MiB/100f bound by 4x!
			std::vector<double> leakyVram;
			for (size_t i = 0; i < frames.size(); ++i)
				leakyVram.push_back(420.0 + (frames[i] / 100.0) * 0.02);
			const double leakSlope = ComputeOlsSlopePer100Frames(frames, leakyVram);
			Assert::IsTrue(leakSlope > 0.019 && leakSlope < 0.021, L"OLS must recover exact +0.02 MiB/100f leak slope");
			Assert::IsTrue(leakSlope > 0.005, L"Negative control: +0.02 MiB/100f leak must violate 0.005 MiB/100f ceiling");

			// 3. Monotonic rising-steps negative control (+1.0 MiB per checkpoint).
			std::vector<double> monotonicSteps = { 400.0, 401.0, 402.0, 403.0, 404.0, 405.0 };
			Assert::AreEqual(5, CountRisingSteps(monotonicSteps, 0.5));

			// 4. Timing percentile statistics check.
			const TimingStats ts = ComputeTimingStats({ 10.0, 2.0, 8.0, 4.0, 6.0 });
			Assert::AreEqual(size_t{ 5 }, ts.count);
			Assert::AreEqual(6.0, ts.p50, 1e-6);
			Assert::AreEqual(10.0, ts.maxMs, 1e-6);

			// 5. B1 Negative control: concatenating heterogeneous 1080p (420 MiB) then 4K (680 MiB) legs with
			//    ZERO actual leak produces a huge false-positive OLS slope (> 0.5 MiB/100f >> 0.005), proving
			//    why Phase 13 must regress only homogeneous canonical active & post-close quiescent checkpoints!
			std::vector<double> heteroFrames, heteroVram;
			for (int f = 0; f <= 3000; f += 20)
			{
				heteroFrames.push_back(static_cast<double>(f));
				heteroVram.push_back(f < 1500 ? 420.0 : 680.0);
			}
			const double heteroSlope = ComputeOlsSlopePer100Frames(heteroFrames, heteroVram);
			Assert::IsTrue(heteroSlope > 5.0, L"B1 negative control: heterogeneous 1080p->4K mix must false-fail OLS");

			// 6. B1 Rate-aware median latency ceiling: 23.976p allows ~310 ms (6 queued frames + 60 ms) vs 60p ~160 ms!
			const double max23976 = RateAwareMaxMedianLatencyMs(24000, 1001);
			const double max60 = RateAwareMaxMedianLatencyMs(60000, 1001);
			Assert::IsTrue(max23976 > 300.0 && max23976 < 320.0, L"23.976p rate-aware ceiling should be ~310 ms");
			Assert::IsTrue(max60 > 155.0 && max60 < 165.0, L"59.94p rate-aware ceiling should be ~160 ms");
		}

		TEST_METHOD(HighPassGrainStdBorderBleedBarOvershootAndDebandReduction)
		{
			// 1. High-pass grain std-dev recovery on calibrated synthetic grain (sigmaY=4.0 -> ~4.67 full-range codes).
			const int w = 256, h = 256;
			const std::vector<uint8_t> grainP010 = BuildGrainAndEdgeFrameP010(w, h, 12345ULL, 4.0, 3.0, 400, 0);
			const CapturedImage10 grainImg = RenderP010Analytically(grainP010, w, h, ChromaSitingKind::Left, false);
			const RectInt roi{ 32, 32, 224, 224 };
			const GrainMetrics gm = MeasureHighPassGrainStd(grainImg, roi, false);
			Assert::IsTrue(gm.sigmaY > 2.5 && gm.sigmaY < 7.0, L"High-pass grain estimator must recover synthetic luma grain");
			// Derivation (Rule 1): P010 4:2:0 bilinear chroma upsampling (Left siting) attenuates the full-res
			// 4-neighbor discrete Laplacian (L / sqrt(20)) by exact analytical factor sqrt(17 / 320) = 0.23049,
			// so sigmaC = 3.0 limited codes (= 3.425 full) yields expected sigmaCb = sigmaCr = 0.7895 codes.
			const double expectedChroma = std::sqrt(17.0 / 320.0) * (3.0 * kFullScale10 / (2.0 * kLimitedChromaHalfSpan10));
			Assert::IsTrue(gm.sigmaCb > expectedChroma * 0.7 && gm.sigmaCb < expectedChroma * 1.6 &&
				gm.sigmaCr > expectedChroma * 0.7 && gm.sigmaCr < expectedChroma * 1.6,
				L"High-pass grain estimator must recover bilinear-upsampled 4:2:0 synthetic chroma grain");
			// Negative control: zero chroma grain (sigmaC = 0.0) yields near-zero chroma high-pass std-dev (< 0.35 codes).
			const std::vector<uint8_t> noChromaP010 = BuildGrainAndEdgeFrameP010(w, h, 12345ULL, 4.0, 0.0, 400, 0);
			const GrainMetrics gmNoChroma = MeasureHighPassGrainStd(
				RenderP010Analytically(noChromaP010, w, h, ChromaSitingKind::Left, false), roi, false);
			Assert::IsTrue(gmNoChroma.sigmaCb < 0.35 && gmNoChroma.sigmaCr < 0.35,
				L"Negative control: zero chroma grain must produce near-zero chroma high-pass std-dev");

			// Negative control: 3x3 box-blurred image collapses high-pass grain std-dev by > 50%.
			CapturedImage10 blurred = grainImg;
			for (int y = 1; y < h - 1; ++y)
			{
				for (int x = 1; x < w - 1; ++x)
				{
					uint16_t avg[3] = {};
					for (int c = 0; c < 3; ++c)
					{
						int sum = 0;
						for (int dy = -1; dy <= 1; ++dy)
							for (int dx = -1; dx <= 1; ++dx)
								sum += grainImg.At(x + dx, y + dy, c);
						avg[c] = static_cast<uint16_t>(sum / 9);
					}
					blurred.Set(x, y, avg[0], avg[1], avg[2]);
				}
			}
			const GrainMetrics gmBlur = MeasureHighPassGrainStd(blurred, roi, false);
			Assert::IsTrue(gmBlur.sigmaY < 0.45 * gm.sigmaY,
				L"Negative control: spatial smoothing must collapse high-pass grain std-dev by > 55%");

			// 2. Border bleed & bar overshoot negative controls.
			CapturedImage10 scopeImg;
			scopeImg.width = 128;
			scopeImg.height = 128;
			scopeImg.rgb.assign(128u * 128u * 3u, 0u);
			for (int y = 32; y < 96; ++y)
				for (int x = 0; x < 128; ++x)
					scopeImg.Set(x, y, 800, 800, 800);
			double barOv = 0.0, actUn = 0.0;
			MeasureBarOvershoot(scopeImg, { 0, 26, 128, 32 }, { 0, 32, 128, 38 }, { 0, 48, 128, 80 }, false, barOv, actUn);
			Assert::IsTrue(barOv <= 0.1 && actUn <= 0.1, L"Clean sharp scope border must have 0 overshoot/undershoot");
			// Negative control: inject +18-code Lanczos ringing inside bar strip.
			scopeImg.Set(64, 31, 18, 18, 18);
			MeasureBarOvershoot(scopeImg, { 0, 26, 128, 32 }, { 0, 32, 128, 38 }, { 0, 48, 128, 80 }, false, barOv, actUn);
			Assert::IsTrue(barOv >= 15.0, L"Negative control: +18-code bar overshoot must violate <= 2-code ceiling");

			// 3. Deband staircase step reduction check + raw negative control.
			const std::vector<uint8_t> stairP010 = BuildStaircaseDebandProbeP010(256, 192, 16);
			const CapturedImage10 stairRaw = RenderP010Analytically(stairP010, 256, 192, ChromaSitingKind::Left, false);
			const DebandStepResult rawMetrics = MeasureDebandStepMetrics(stairRaw, { 16, 16, 240, 112 }, 16, { 96, 140, 160, 180 }, false);
			Assert::IsTrue(rawMetrics.stepY >= 1.8 && rawMetrics.sharpEdgeSlope >= 35.0,
				L"Raw staircase probe must expose >= 1.8-code steps and >= 35-code sharp edge");
			Assert::AreEqual(0.0, MeasureDebandStepReduction(rawMetrics.stepY, rawMetrics.stepY), 1e-6);
			Assert::IsTrue(MeasureDebandStepReduction(rawMetrics.stepY, rawMetrics.stepY * 0.35) >= 0.60);
		}

		TEST_METHOD(AnamorphicBoxFwhmAspectAndPqTransferAccuracy)
		{
			// 1. Anamorphic 1.3333x stretched box passes <= 2% FWHM aspect check; 1.0x unstretched fails!
			auto makeBoxImg = [](int boxW, int boxH) {
				CapturedImage10 img;
				img.width = 400;
				img.height = 400;
				img.rgb.assign(400u * 400u * 3u, 120u);
				const int x0 = 200 - boxW / 2;
				const int y0 = 200 - boxH / 2;
				for (int y = y0; y < y0 + boxH; ++y)
					for (int x = x0; x < x0 + boxW; ++x)
						img.Set(x, y, 900, 900, 900);
				return img;
			};
			const RectInt roi{ 40, 40, 360, 360 };
			const BoxFwhmResult stretched = MeasureBoxFwhmAspect(makeBoxImg(120, 160), roi, false);
			Assert::IsTrue(stretched.valid);
			const double relErr = std::fabs((stretched.heightOverWidth / 1.3333333) - 1.0);
			Assert::IsTrue(relErr <= 0.02, L"1.3333x stretched box must match target FWHM aspect within <= 2%");

			// Negative control: unstretched 120x120 box violates 1.3333x aspect target by 25%!
			const BoxFwhmResult unstretched = MeasureBoxFwhmAspect(makeBoxImg(120, 120), roi, false);
			Assert::IsTrue(unstretched.valid);
			Assert::IsTrue(std::fabs((unstretched.heightOverWidth / 1.3333333) - 1.0) > 0.20,
				L"Negative control: unstretched 1.0x box must fail 1.3333x aspect target");

			// 2. ST.2084 PQ round-trip across [10, 50, 100, 203, 400, 700, 1000] nits within <= 1%.
			const double nitsSamples[] = { 10.0, 50.0, 100.0, 203.0, 400.0, 700.0, 1000.0 };
			for (double nits : nitsSamples)
			{
				const double code = NitsToPq10Bit(nits);
				const double back = Pq10BitToNits(code);
				Assert::IsTrue(std::fabs(back - nits) <= nits * 0.01 + 1e-4,
					L"ST.2084 PQ EOTF/OETF round-trip must hold within 1%");
			}
			Assert::AreEqual(1.0, Gamma10BitToLinear(1023.0, 2.4), 1e-6);
			Assert::AreEqual(0.0, Gamma10BitToLinear(0.0, 2.4), 1e-6);

			// 3. Cross-cut pixel diff evaluator check.
			const CapturedImage10 a = makeBoxImg(64, 64);
			CapturedImage10 b = a;
			const DiffMetrics zeroDiff = MeasureMaxAbsAndMeanDiff(a, b, roi);
			Assert::AreEqual(0.0, zeroDiff.maxAbsCode, 1e-6);
			b.Set(200, 200, 905, 900, 900);
			const DiffMetrics oneDiff = MeasureMaxAbsAndMeanDiff(a, b, roi);
			Assert::AreEqual(5.0, oneDiff.maxAbsCode, 1e-6);
		}

		TEST_METHOD(Phase13ChaosRunPlanDeterminismAndCoverage)
		{
			// 1. Strict bit-exact determinism: identical (seed, runIndex) yields identical manifest JSON & config.
			const uint64_t seed = 0x20261127CAFEBABEULL;
			const ChaosRunPlan a = GenerateChaosRunPlan(seed, 63);
			const ChaosRunPlan b = GenerateChaosRunPlan(seed, 63);
			Assert::AreEqual(a.ToManifestJson(), b.ToManifestJson(),
				L"Phase 13 GenerateChaosRunPlan must be 100% deterministic for identical (seed, runIndex)");
			Assert::AreEqual(a.BuildConfigText(), b.BuildConfigText(),
				L"Phase 13 generated config text must be 100% deterministic");

			// Negative control: different runIndex produces a distinct plan.
			const ChaosRunPlan c = GenerateChaosRunPlan(seed, 64);
			Assert::AreNotEqual(a.ToManifestJson(), c.ToManifestJson(),
				L"Adjacent Phase 13 run indices must generate distinct randomized plans");

			// 2. Coverage across 64 runs: every format, transfer, aspect, event kind, and feature flag is exercised,
			//    and every generated plan respects hard validity invariants (DV strictly R210/BGRA, SDR tone shape only on SDR).
			std::set<int> formats, transfers, aspects, events;
			int sawDeband = 0, sawDejudder = 0, sawAppearance = 0, sawLed = 0, sawRenderAhead = 0, sawOrigToggle = 0;
			for (uint64_t run = 0; run < 64; ++run)
			{
				const ChaosRunPlan p = GenerateChaosRunPlan(seed, run);
				formats.insert(static_cast<int>(p.format));
				transfers.insert(static_cast<int>(p.transfer));
				aspects.insert(static_cast<int>(p.aspect));
				if (p.features.debandVp) ++sawDeband;
				if (p.features.dejudderOn) ++sawDejudder;
				if (p.features.appearanceOn) ++sawAppearance;
				if (p.features.ledDrive) ++sawLed;
				if (p.features.renderAhead) ++sawRenderAhead;
				if (p.features.liveOriginalToggle) ++sawOrigToggle;

				// Validity invariants
				if (p.format == ChaosFormat::R210DvTunnel || p.format == ChaosFormat::BgraDvTunnel)
					Assert::IsTrue(p.transfer == ChaosTransfer::DvTunnel, L"DV tunnel format must pair with DvTunnel transfer");
				else
					Assert::IsTrue(p.transfer != ChaosTransfer::DvTunnel, L"Non-DV format must not pair with DvTunnel transfer");
				if (p.features.sdrToneShape)
					Assert::IsTrue(p.transfer == ChaosTransfer::Sdr709, L"sdr_tone_shape must only activate on SDR");
				if (p.features.dvTrims)
					Assert::IsTrue(p.transfer == ChaosTransfer::DvTunnel, L"dv_trims must only activate on DV tunnel");
				Assert::IsTrue(p.events.size() >= 3u, L"Every Phase 13 run must inject >= 3 chaos events");
				for (size_t i = 0; i < p.events.size(); ++i)
				{
					events.insert(static_cast<int>(p.events[i].kind));
					if (i > 0)
						Assert::IsTrue(p.events[i].atFrame >= p.events[i - 1].atFrame,
							L"Chaos event timeline must be sorted chronologically");
				}
			}
			Assert::AreEqual(size_t{ 5 }, formats.size(), L"64 Phase 13 runs must cover all 5 formats");
			Assert::AreEqual(size_t{ 4 }, transfers.size(), L"64 Phase 13 runs must cover all 4 transfer types");
			Assert::AreEqual(size_t{ 4 }, aspects.size(), L"64 Phase 13 runs must cover all 4 aspect/resolution modes");
			Assert::AreEqual(size_t{ 9 }, events.size(), L"64 Phase 13 runs must cover all 9 chaos event kinds");
			Assert::IsTrue(sawDeband > 0 && sawDejudder > 0 && sawAppearance > 0 && sawLed > 0 && sawRenderAhead > 0 && sawOrigToggle > 0,
				L"64 Phase 13 runs must exercise all randomized VP-V feature toggles");
		}

		TEST_METHOD(ModuleProbeRegistryCompletenessAndSlotIntegrity)
		{
			const auto& probes = DefaultModuleProbes();
			Assert::IsTrue(probes.size() >= 23u, L"DefaultModuleProbes must cover all >= 23 Wave 2-3 modules");
			std::set<int> seenIds;
			for (const SoakModuleProbe& p : probes)
			{
				Assert::IsTrue(p.slotId != PipelineSlots::Id::Count, L"Every probe must reference a valid PipelineSlots::Id");
				const PipelineSlots::Info& info = PipelineSlots::Get(p.slotId);
				Assert::AreEqual(std::string(info.name), std::string(p.slotName),
					L"Probe slotName must match PipelineSlots::Get(slotId).name exactly");
				Assert::IsTrue(seenIds.insert(static_cast<int>(p.slotId)).second,
					L"Duplicate PipelineSlots::Id in DefaultModuleProbes");
			}
		}

		TEST_METHOD(LumaOnlyEdgeCentroidAndPerPixelMinNegativeControls)
		{
			// 1. BLOCKER-1: MeasureLumaEdgeCentroidPx recovers exact parabolic pan edge on flat-chroma P010
			//    even where MeasureEdgeCentroidOffsetPx returns valid == false due to flat Cb=Cr=512!
			const int w = 640, h = 360;
			const int frameIdx = 7;
			const std::vector<uint8_t> panP010 = Build4kAcceleratingPanP010(w, h, frameIdx, 10.0, 1.2);
			const CapturedImage10 panImg = RenderP010Analytically(panP010, w, h, ChromaSitingKind::Left, false);
			const double expectedX = ParabolicPanEdgeX(w, static_cast<double>(frameIdx), 10.0, 1.2);
			const int sx = static_cast<int>(std::llround(expectedX));
			const RectInt strip{ (std::max)(0, sx - 24), (h * 900) / 2160, (std::min)(w, sx + 24), (h * 1260) / 2160 };

			// Negative control: chroma-dependent centroid fails on flat neutral chroma
			const CentroidResult chromaDep = MeasureEdgeCentroidOffsetPx(panImg, strip, false, false);
			Assert::IsFalse(chromaDep.valid, L"Neutral flat chroma must return valid==false in chroma-offset evaluator");

			// Luma-only evaluator succeeds with subpixel accuracy <= 0.15 px (well inside <= 0.35 px budget)
			const LumaCentroidResult lumaC = MeasureLumaEdgeCentroidPx(panImg, strip, false, false);
			Assert::IsTrue(lumaC.valid, L"MeasureLumaEdgeCentroidPx must succeed on flat-chroma pan bar");
			Assert::IsTrue(std::fabs(lumaC.centroidPx - expectedX) <= 0.15,
				L"MeasureLumaEdgeCentroidPx must track clean-band ParabolicPanEdgeX within <= 0.15 px");

			// 2. HIGH-5: Per-pixel min detects single-column WTW-edge BTB inversion missed by ROI mean!
			CapturedImage10 edgeImg;
			edgeImg.width = 64; edgeImg.height = 32;
			edgeImg.rgb.assign(64u * 32u * 3u, 800u);
			// Inject a 1-column BTB inversion (code 0) right at boundary x = 47 while mean stays ~775
			for (int y = 0; y < 32; ++y)
				edgeImg.Set(47, y, 0, 0, 0);
			const double meanVal = MeasureMeanLuma10(edgeImg, { 0, 0, 48, 32 }, false);
			const int minRgb = MeasureMinRgbCode10(edgeImg, { 40, 0, 48, 32 });
			const double minY = MeasureMinLumaCode10(edgeImg, { 40, 0, 48, 32 }, false);
			Assert::IsTrue(meanVal > 700.0, L"ROI mean masks a single inverted boundary column");
			Assert::AreEqual(0, minRgb, L"Per-pixel min RGB must pinpoint boundary BTB inversion");
			Assert::IsTrue(minY <= 0.5, L"Per-pixel min luma must pinpoint boundary BTB inversion");

			// Analytical negative control (DELTA-HIGH-3): exact SDR tone shape.glsl:115-162 unclamped numerator
			// on isolated 1x1 magenta (1.0, 0.0, 1.0) surrounded by WTW white (1.0956) at gamma 2.4 goes negative!
			const double surroundLin = std::pow(1.095605, 2.4);
			const double unclampedNum = AnalyticalUnclampedSdrRecoveryNumerator(
				1.0, 0.0, 1.0, surroundLin, 0.50, 1.0, 0.0, 2.0);
			Assert::IsTrue(unclampedNum < -0.01,
				L"Un-clamped SDR tone shape recovery=2.0 on isolated magenta next to WTW white must invert below 0.0");
			const std::vector<uint8_t> btbR12L = BuildSdrRecoveryBtbProbeR12L(128, 128, 16, 16, 64, 64);
			Assert::AreEqual(R12LRowBytes(128) * 128u, btbR12L.size(),
				L"BuildSdrRecoveryBtbProbeR12L must produce exact 12-bit R12L frame byte count");

			// 3. Dedicated dark-bleed probe, P210 asymmetric highlight probe, and synthetic non-identity .cube LUT.
			const std::vector<uint8_t> darkP010 = BuildDarkBorderBleedProbeP010(128, 128, 76);
			Assert::AreEqual(P010FrameBytes(128, 128), darkP010.size());
			const std::vector<uint8_t> asymP210 = BuildAsymmetricHighlightGrainP210(128, 128, 42ULL, 0, 0, 128, 112);
			Assert::AreEqual(P210FrameBytes(128, 128), asymP210.size());
			const std::string cubeLut = BuildSyntheticNonIdentityCubeLutText(17);
			Assert::IsTrue(cubeLut.find("LUT_3D_SIZE 17") != std::string::npos);
			Assert::IsTrue(cubeLut.size() > 100000u);
		}

		TEST_METHOD(Sinusoidal4kPanLooInnovationAndPhysicalBacklightModel)
		{
			// 1. DELTA-BLOCKER-4 negative control: quadratic parabolic pan has ZERO 2nd-difference LOO innovation!
			{
				const double dm1 = ParabolicPanEdgeX(3840, 15.0, 10.0, 1.2) - ParabolicPanEdgeX(3840, 14.0, 10.0, 1.2);
				const double d0 = ParabolicPanEdgeX(3840, 16.0, 10.0, 1.2) - ParabolicPanEdgeX(3840, 15.0, 10.0, 1.2);
				const double dp1 = ParabolicPanEdgeX(3840, 17.0, 10.0, 1.2) - ParabolicPanEdgeX(3840, 16.0, 10.0, 1.2);
				const double quadLoo = std::fabs(d0 - 0.5 * (dm1 + dp1));
				Assert::IsTrue(quadLoo < 1e-9, L"Quadratic pan LOO innovation must be identically 0.0 px");
			}

			// 2. DELTA-BLOCKER-4 sinusoidal pan: peak LOO innovation sits strictly inside (0.75, 1.84) px!
			const double sinLoo16 = SinusoidalPanLooInnovationPx(16);
			Assert::IsTrue(sinLoo16 > 0.75 && sinLoo16 < 1.84,
				L"Sinusoidal 4K pan LOO innovation at k=16 must sit strictly inside Pod 1 HIGH-2 (0.75, 1.84) px window");
			const int w = 640, h = 360;
			const std::vector<uint8_t> sinP010 = Build4kSinusoidalPanP010(w, h, 8, 120.0, 12.0, 24.0, 16.0);
			const CapturedImage10 sinImg = RenderP010Analytically(sinP010, w, h, ChromaSitingKind::Left, false);
			const double expectedX = SinusoidalPanEdgeX(8.0, 120.0, 12.0, 24.0, 16.0);
			const int sx = static_cast<int>(std::llround(expectedX));
			const RectInt strip{ (std::max)(0, sx - 24), (h * 900) / 2160, (std::min)(w, sx + 24), (h * 1260) / 2160 };
			const LumaCentroidResult cSin = MeasureLumaEdgeCentroidPx(sinImg, strip, false, false);
			Assert::IsTrue(cSin.valid && std::fabs(cSin.centroidPx - expectedX) <= 0.15,
				L"MeasureLumaEdgeCentroidPx must recover sinusoidal pan edge within <= 0.15 px");

			// 3. DELTA-BLOCKER-3 independent physical backlight model: synced (-84 ms lead) vs unsynced (0 ms lead)!
			const std::vector<WireLpwEvent> syncedCmds = { { 100.0, 100 }, { 1000.0 - 84.0, 255 } };
			const std::vector<WireLpwEvent> unsyncedCmds = { { 100.0, 100 }, { 1000.0, 255 } };
			const double ledSynced = EvaluatePhysicalBacklightFraction(syncedCmds, 255, 255, 1000.0, 84.0, 0.0);
			const double ledUnsynced = EvaluatePhysicalBacklightFraction(unsyncedCmds, 255, 255, 1000.0, 84.0, 0.0);
			Assert::AreEqual(1.0, ledSynced, 1e-6,
				L"Pre-sent wire LPW1 command (t_cut - 84 ms) must land at full 1.00 backlight at t_cut");
			Assert::IsTrue(std::fabs(ledUnsynced - (100.0 / 255.0)) < 1e-6 && (1.0 - ledUnsynced) > 0.40,
				L"Negative control: unsynced wire LPW1 command at t_cut must still lag at dimmed floor (> 40% error)");
		}

		TEST_METHOD(AllGeneratedUnifiedConfigsPassTargetModelSchema)
		{
			char tempDir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, tempDir);
			const std::string basePrefix = std::string(tempDir) + "vp-soak-schema-cpu-" +
				std::to_string(GetCurrentProcessId());
			const std::string hostCfgPath = basePrefix + "-host.cfg";
			const std::string vpvCfgPath = basePrefix + "-vpv.cfg";
			struct CleanupGuard {
				std::string hostP, vpvP;
				~CleanupGuard() { DeleteFileA(hostP.c_str()); DeleteFileA(vpvP.c_str()); }
			} cleanup{ hostCfgPath, vpvCfgPath };

			auto validateText = [&](const std::string& text, std::string& outErr) -> bool {
				std::string hostText, vpvText;
				std::string currentHeader, currentNorm;
				bool hostHeaderEmitted = false, vpvHeaderEmitted = false;
				std::istringstream in(text);
				std::string line;
				while (std::getline(in, line))
				{
					if (!line.empty() && line.back() == '\r')
						line.pop_back();
					const std::string trimmed = ConfigFile::Trim(line);
					if (trimmed.empty() || trimmed[0] == '#')
						continue;
					if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']')
					{
						currentHeader = trimmed;
						currentNorm = ConfigFile::NormalizeName(trimmed.substr(1, trimmed.size() - 2));
						hostHeaderEmitted = false;
						vpvHeaderEmitted = false;
						continue;
					}
					const size_t sep = trimmed.find_first_of(":=");
					bool toVpv = Vpv::SidecarConfig::IsVpvOwnedSection(currentNorm);
					if (!toVpv && sep != std::string::npos)
					{
						const std::string normKey = ConfigFile::NormalizeName(trimmed.substr(0, sep));
						const std::string rawVal = ConfigFile::Trim(trimmed.substr(sep + 1));
						toVpv = Vpv::SidecarConfig::IsVpvOwnedKey(currentNorm, normKey, rawVal);
					}
					if (toVpv)
					{
						if (!vpvHeaderEmitted && !currentHeader.empty())
						{
							vpvText += currentHeader + "\n";
							vpvHeaderEmitted = true;
						}
						vpvText += line + "\n";
					}
					else
					{
						if (!hostHeaderEmitted && !currentHeader.empty())
						{
							hostText += currentHeader + "\n";
							hostHeaderEmitted = true;
						}
						hostText += line + "\n";
					}
				}
				{
					std::ofstream out(hostCfgPath, std::ios::trunc | std::ios::binary);
					out << hostText;
				}
				ConfigFile cfg;
				if (!cfg.Load(hostCfgPath, ConfigFile::ReadPolicy::Fresh))
				{
					outErr = "ConfigFile::Load failed on host config";
					return false;
				}
				if (!MainConfigSchema::Validate(cfg, outErr))
					return false;
				RendererProfileConfig::Model model;
				if (!RendererProfileConfig::Read(cfg, model, outErr))
					return false;
				if (!model.warnings.empty())
				{
					outErr = "warning: " + model.warnings.front();
					return false;
				}
				UnifiedProfileRuntime::Runtime runtime;
				if (!runtime.Initialize(cfg, {}, outErr))
					return false;
				if (!vpvText.empty())
				{
					{
						std::ofstream out(vpvCfgPath, std::ios::trunc | std::ios::binary);
						out << vpvText;
					}
					ConfigFile vpvCfg;
					if (!vpvCfg.Load(vpvCfgPath, ConfigFile::ReadPolicy::Fresh))
					{
						outErr = "ConfigFile::Load failed on vpv sidecar config";
						return false;
					}
					if (!Vpv::SidecarConfig::ValidateVpvConfig(vpvCfg, outErr))
						return false;
				}
				return true;
			};

			std::string err;
			// 1. Validate ALL 24 DefaultModuleProbes() (both ON and OFF configurations)!
			const auto& probes = DefaultModuleProbes();
			for (const SoakModuleProbe& probe : probes)
			{
				SoakProfileSections onSec = probe.sectionsOn;
				SoakProfileSections offSec = probe.sectionsOff;
				if (probe.slotId == PipelineSlots::Id::OutputCalibrationLut)
				{
					const std::string calBlock =
						"calibration_lut_enabled: true\n"
						"calibration_lut_bt709: soak_test.cube\n"
						"calibration_lut_p3_d65: soak_test.cube\n"
						"calibration_lut_bt2020: soak_test.cube\n";
					onSec.color += calBlock;
					offSec.color += calBlock;
				}
				const std::string cap = (probe.signal == ProbeSignalKind::DvTunnelR210 &&
					probe.slotId != PipelineSlots::Id::InputCapture) ? "standard" : "gpu";
				Assert::IsTrue(validateText(onSec.Build(cap, true), err),
					(std::wstring(L"Probe ON rejected: ") + std::wstring(probe.slotName, probe.slotName + std::strlen(probe.slotName)) +
						L" -> " + std::wstring(err.begin(), err.end())).c_str());
				Assert::IsTrue(validateText(offSec.Build(cap, true), err),
					(std::wstring(L"Probe OFF rejected: ") + std::wstring(probe.slotName, probe.slotName + std::strlen(probe.slotName)) +
						L" -> " + std::wstring(err.begin(), err.end())).c_str());
			}

			// 2. Validate ALL 64 Phase 13 ChaosRunPlan::BuildConfigText() configs!
			const uint64_t seed = 0x20261127CAFEBABEULL;
			for (uint64_t run = 0; run < 64; ++run)
			{
				const ChaosRunPlan plan = GenerateChaosRunPlan(seed, run);
				const bool isDv = (plan.format == ChaosFormat::R210DvTunnel || plan.format == ChaosFormat::BgraDvTunnel);
				Assert::IsTrue(validateText(plan.BuildConfigText(isDv ? "standard" : "gpu"), err),
					(std::wstring(L"ChaosRunPlan ") + std::to_wstring(run) + L" rejected: " +
						std::wstring(err.begin(), err.end())).c_str());
			}

			// 3. Validate representative Phase 7-12 special configs (NLS, base blanking, LED queue, R12L gamma, Original w/ VP-V keys).
			{
				SoakProfileSections nlsSec = MakeProbeSec("temporal_dither: sigma_delta\n", "", "automatic_crop: true\n",
					"", "", "", "dither_need: auto\n", "",
					"[shader.nls.standard]\nwhen: $source_rate > 0\nshader_type: nls\nglsl_file: NLS.glsl\n");
				Assert::IsTrue(validateText(nlsSec.Build("gpu", true), err),
					(std::wstring(L"NLS config rejected: ") + std::wstring(err.begin(), err.end())).c_str());

				SoakProfileSections baseBlankSec = MakeProbeSec("");
				baseBlankSec.base += "blank_left: 48\nblank_bottom: 24\n";
				Assert::IsTrue(validateText(baseBlankSec.Build("gpu", true), err),
					(std::wstring(L"Base blanking config rejected: ") + std::wstring(err.begin(), err.end())).c_str());

				const std::string ledCutExtra = LoopbackBarcoProjectorSection(84, 0, 200) +
					"dmd_clip_cntr: 74\n"
					"[led_drive.default]\nenabled: true\nmode: compensate\nsoftware_first: false\n"
					"cntr_assist: true\ncntr_assist_max: 74\ncntr_pair_predict: false\nshaped_recovery: false\n"
					"gamma_boost: 2.4\nled_floor: 100\nhighlight_percentile: 90.0\n"
					"rate_min_down: 2000\nrate_max_down: 5000\nrate_min_up: 2000\nrate_max_up: 5000\nhighlight_release_ms: 0\n"
					"[vpv.camera]\ncamera_model: on\n";
				Assert::IsTrue(ledCutExtra.find("port: COM256\n") != std::string::npos,
					L"L4: LoopbackBarcoProjectorSection must use COM256 (never low COM1..COM9)");
				SoakProfileSections ledCutSec = MakeProbeSec(
					"sdr_tone_shape: knee\nsdr_knee_start: 0.99\nsdr_knee_strength: 1.0\nsdr_contrast_recovery: 2.0\n",
					"", "", "output_gamma: 2.4\n", "", "target_latency_ms: 270\nlow_latency_path: off\n",
					"", "", ledCutExtra.c_str());
				Assert::IsTrue(validateText(ledCutSec.Build("gpu", true), err),
					(std::wstring(L"LED/SDR/Queue config rejected: ") + std::wstring(err.begin(), err.end())).c_str());

				SoakProfileSections btbNoSkelSec = MakeProbeSec(
					"preserve_extended_range: on\nextended_range_more_cases: on\nfbo_float32: on\n"
					"sdr_tone_shape: knee\nsdr_knee_start: 0.50\nsdr_knee_strength: 1.0\nsdr_contrast_recovery: 2.0\n",
					"", "", "output_gamma: 2.4\n", "", "",
					"frame_analysis_store: off\n", "analysis_lane: off\n");
				Assert::IsTrue(validateText(btbNoSkelSec.Build("gpu", false), err),
					(std::wstring(L"BTB no-skeleton config rejected: ") + std::wstring(err.begin(), err.end())).c_str());
			}

			// 4. Negative controls (DELTA-BLOCKER-1 & DELTA-HIGH-4): prove every prior schema violation fails!
			const std::vector<std::pair<const char*, std::string>> badConfigs = {
				{ "dithering in input", "[general]\npersist_profile_selection: false\n[vprenderer.input.soak]\nwhen: $source_rate > 0\ndithering: off\n" },
				{ "deband in input", "[general]\npersist_profile_selection: false\n[vprenderer.input.soak]\nwhen: $source_rate > 0\ndeband: off\n" },
				{ "automatic_crop in input", "[general]\npersist_profile_selection: false\n[vprenderer.input.soak]\nwhen: $source_rate > 0\nautomatic_crop: true\n" },
				{ "calibration_lut in input", "[general]\npersist_profile_selection: false\n[vprenderer.input.soak]\nwhen: $source_rate > 0\ncalibration_lut_enabled: true\n" },
				{ "target_latency_ms in input", "[general]\npersist_profile_selection: false\n[vprenderer.input.soak]\nwhen: $source_rate > 0\ntarget_latency_ms: 120\n" },
				{ "sdr_knee_start=1.0", "[general]\npersist_profile_selection: false\n[vprenderer.input.soak]\nwhen: $source_rate > 0\nsdr_knee_start: 1.0\n" },
				{ "gamma_boost=0.15", "[general]\npersist_profile_selection: false\n[led_drive.default]\nenabled: true\ngamma_boost: 0.15\n" },
				{ "unknown_test_key in led_drive", "[general]\npersist_profile_selection: false\n[led_drive.default]\nenabled: true\nunknown_test_key: invalid\n" },
				{ "shader.nls type=single", "[general]\npersist_profile_selection: false\n[shader.nls]\ntype: single\n[shader.nls.standard]\nwhen: $source_rate > 0\nshader_type: nls\nglsl_file: NLS.glsl\n" }
			};
			for (const auto& bc : badConfigs)
			{
				Assert::IsFalse(validateText(bc.second, err),
					(std::wstring(L"Negative control unexpectedly passed schema validation: ") +
						std::wstring(bc.first, bc.first + std::strlen(bc.first))).c_str());
			}
		}

		// H6: Embedded 18-patch verification strip & P210 fade/letterbox helpers + negative controls.
		TEST_METHOD(SoakVerificationStripAndP210HelpersWithNegativeControls)
		{
			const int w = 1280, h = 720;
			std::vector<uint8_t> p010 = BuildGrainAndEdgeFrameP010(w, h, 0xABCDULL, 2.0, 1.5);
			EmbedSoakVerificationStripP010(p010, w, h);
			const CapturedImage10 cleanImg = RenderP010Analytically(p010, w, h, ChromaSitingKind::Left, false);

			const SoakStripResult ok = EvaluateSoakVerificationStrip(cleanImg, w, h, false, false);
			Assert::IsTrue(ok.valid && ok.Passed(), L"Clean embedded 18-patch P010 verification strip must pass");
			Assert::IsTrue(ok.rampSpan >= 900.0, L"Clean 10-bit ramp span should cover full [0..1023]");

			// Negative control 1 (inverted ramp): flip strip horizontally -> monotonicPassed MUST fail!
			CapturedImage10 inverted = cleanImg;
			const int patchW = (std::max)(16, (w / 64) & ~1);
			const int patchH = (std::max)(24, (h / 32) & ~1);
			const int xStart = (w / 4) & ~1;
			const int yStart = (h / 4) & ~1;
			for (int y = yStart; y < yStart + patchH; ++y)
			{
				for (int p = 0; p < kSoakStripPatches; ++p)
				{
					const uint16_t invCode = static_cast<uint16_t>((kSoakStripPatches - 1 - p) * 55);
					for (int dx = 0; dx < patchW; ++dx)
						inverted.Set(xStart + p * patchW + dx, y, invCode, invCode, invCode);
				}
			}
			const SoakStripResult invRes = EvaluateSoakVerificationStrip(inverted, w, h, false, false);
			Assert::IsFalse(invRes.Passed(), L"Negative control: inverted verification strip must fail");
			Assert::IsFalse(invRes.monotonicPassed, L"Negative control: inverted strip must fail monotonicity");

			// Negative control 2 (collapsed ramp): uniform flat grey -> monotonicPassed MUST fail (span < 350)!
			CapturedImage10 flat = cleanImg;
			for (int y = yStart; y < yStart + patchH; ++y)
				for (int x = xStart; x < xStart + kSoakStripPatches * patchW; ++x)
					flat.Set(x, y, 300, 300, 300);
			const SoakStripResult flatRes = EvaluateSoakVerificationStrip(flat, w, h, false, false);
			Assert::IsFalse(flatRes.Passed(), L"Negative control: collapsed flat strip must fail");
			Assert::IsTrue(flatRes.rampSpan < 5.0);

			// Negative control 3 (huge discontinuity cliff): step > 3*meanStep + 80 -> secantPassed MUST fail!
			CapturedImage10 cliff = cleanImg;
			for (int y = yStart; y < yStart + patchH; ++y)
			{
				for (int p = 0; p < kSoakStripPatches; ++p)
				{
					const uint16_t code = (p < 9) ? 100u : 900u;
					for (int dx = 0; dx < patchW; ++dx)
						cliff.Set(xStart + p * patchW + dx, y, code, code, code);
				}
			}
			const SoakStripResult cliffRes = EvaluateSoakVerificationStrip(cliff, w, h, false, false);
			Assert::IsFalse(cliffRes.secantPassed, L"Negative control: 800-code step cliff must fail secant check");
			// HIGH-4: With checkUniformSecant=false (PQ->SDR mode), steep monotonic curve passes while inverted still fails!
			const SoakStripResult pqModeCliff = EvaluateSoakVerificationStrip(cliff, w, h, false, false, false);
			Assert::IsTrue(pqModeCliff.Passed(), L"HIGH-4: checkUniformSecant=false permits steep monotonic PQ->SDR curve");
			Assert::IsFalse(EvaluateSoakVerificationStrip(inverted, w, h, false, false, false).Passed(),
				L"HIGH-4 negative control: inverted strip must still fail when checkUniformSecant=false");
			// HIGH-4: checkWtwAboveWhite=true passes unclipped WTW (patch 17 > patch 16) and rejects clipped WTW!
			CapturedImage10 extWtw = cleanImg;
			for (int y = yStart; y < yStart + patchH; ++y)
			{
				for (int p = 0; p < kSoakStripPatches; ++p)
				{
					const uint16_t c = static_cast<uint16_t>(SoakStripCodeForPatch(p));
					for (int dx = 0; dx < patchW; ++dx)
						extWtw.Set(xStart + p * patchW + dx, y, c, c, c);
				}
			}
			Assert::IsTrue(EvaluateSoakVerificationStrip(extWtw, w, h, false, true, true).Passed(),
				L"HIGH-4: checkWtwAboveWhite=true must pass unclipped extended-range strip (patch 17 > patch 16)");
			CapturedImage10 clippedWtw = extWtw;
			const uint16_t p16Code = static_cast<uint16_t>(SoakStripCodeForPatch(16));
			for (int y = yStart; y < yStart + patchH; ++y)
				for (int dx = 0; dx < patchW; ++dx)
					clippedWtw.Set(xStart + 17 * patchW + dx, y, p16Code, p16Code, p16Code);
			Assert::IsFalse(EvaluateSoakVerificationStrip(clippedWtw, w, h, false, true, true).btbWtwOrderPassed,
				L"HIGH-4 negative control: checkWtwAboveWhite=true must reject hard-clipped WTW patch 17");

			// P210 helpers: EmbedSoakVerificationStripP210, ApplyFadeScaleP210, ApplyLetterboxP210.
			std::vector<uint8_t> p210 = BuildGrainAndEdgeFrameP210(w, h, 0x210ULL, 0.0, 0.0, 500, 0);
			const uint16_t* yPlane = reinterpret_cast<const uint16_t*>(p210.data());
			Assert::AreEqual(uint16_t{ 500 }, static_cast<uint16_t>(yPlane[static_cast<size_t>(h / 2) * w + w / 2] >> 6));
			ApplyFadeScaleP210(p210, w, h, 0.5);
			// 64 + 0.5 * (500 - 64) = 282
			Assert::AreEqual(uint16_t{ 282 }, static_cast<uint16_t>(yPlane[static_cast<size_t>(h / 2) * w + w / 2] >> 6));
			ApplyLetterboxP210(p210, w, h, 90, 90);
			Assert::AreEqual(uint16_t{ 64 }, static_cast<uint16_t>(yPlane[10 * w + w / 2] >> 6));
			Assert::AreEqual(uint16_t{ 282 }, static_cast<uint16_t>(yPlane[static_cast<size_t>(h / 2) * w + w / 2] >> 6));
			EmbedSoakVerificationStripP210(p210, w, h);
			Assert::AreEqual(uint16_t{ static_cast<uint16_t>(SoakStripCodeForPatch(0)) },
				static_cast<uint16_t>(yPlane[static_cast<size_t>(yStart + 4) * w + xStart + 4] >> 6));
		}

		// L1, L2, L3, L5: Pure-CPU unit tests for NamedPipeLoopbackPort validation, round-trip,
		// partial-line timeout retention, DiscardInput, ERROR_PIPE_BUSY retry, and peer disconnect!
		TEST_METHOD(NamedPipeLoopbackPortValidationRoundTripBusyAndDisconnect)
		{
			struct EnvRestorer
			{
				std::string prev;
				bool hadPrev = false;
				EnvRestorer()
				{
					char buf[512] = {};
					const DWORD got = GetEnvironmentVariableA("VP_TEST_LED_LOOPBACK_PIPE", buf, static_cast<DWORD>(sizeof(buf)));
					if (got > 0 && got < sizeof(buf))
					{
						hadPrev = true;
						prev.assign(buf, got);
					}
				}
				~EnvRestorer()
				{
					SetEnvironmentVariableA("VP_TEST_LED_LOOPBACK_PIPE", hadPrev ? prev.c_str() : nullptr);
				}
			} envGuard;

			// 1. L1 negative controls: invalid prefixes, path traversal, empty suffix, and spaces MUST be rejected
			//    (falling back to Win32SerialPort, never opening arbitrary Win32 devices via path normalization!).
			const char* kBadValues[] = {
				"\\\\.\\pipe\\vp-test-x\\..\\..\\COM256",
				"\\\\.\\pipe\\other-pipe-1",
				"\\\\.\\pipe\\vp-test-",
				"\\\\.\\pipe\\vp-test-bad space",
				"\\\\.\\pipe\\vp-test-dot.name",
				"COM256"
			};
			for (const char* badVal : kBadValues)
			{
				SetEnvironmentVariableA("VP_TEST_LED_LOOPBACK_PIPE", badVal);
				std::unique_ptr<LedDrive::ISerialPort> p = LedDrive::CreateWin32SerialPort();
				Assert::IsNotNull(dynamic_cast<LedDrive::Win32SerialPort*>(p.get()),
					L"L1 negative control: invalid VP_TEST_LED_LOOPBACK_PIPE value must be rejected");
			}

			// 2. Valid pipe name selects NamedPipeLoopbackPort; test round-trip, partial timeout, DiscardInput,
			//    ERROR_PIPE_BUSY retry, and peer disconnect closing the handle!
			static std::atomic<uint64_t> s_unitSeq{ 0 };
			const std::string pipeName = "\\\\.\\pipe\\vp-test-unit-" +
				std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++s_unitSeq);
			SetEnvironmentVariableA("VP_TEST_LED_LOOPBACK_PIPE", pipeName.c_str());

			HANDLE serverPipe = CreateNamedPipeA(
				pipeName.c_str(),
				PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
				PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
				1, 4096, 4096, 50, nullptr);
			Assert::IsTrue(serverPipe != INVALID_HANDLE_VALUE, L"L5: failed to create test named pipe server");

			std::atomic_bool firstConnected{ false };
			std::atomic_bool part1Written{ false };
			std::atomic_bool noiseWritten{ false };
			std::atomic_bool serverError{ false };
			std::thread serverThread([&]() {
				// Connection #1: hold briefly so client #2 hits ERROR_PIPE_BUSY, then disconnect!
				if (ConnectNamedPipe(serverPipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED)
				{
					firstConnected = true;
					std::this_thread::sleep_for(std::chrono::milliseconds(60));
					DisconnectNamedPipe(serverPipe);
				}
				else
				{
					serverError = true;
					return;
				}
				// Connection #2 (from client #2 after ERROR_PIPE_BUSY retry): run partial-line + noise + disconnect!
				if (ConnectNamedPipe(serverPipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED)
				{
					char req[64] = {};
					DWORD got = 0;
					if (ReadFile(serverPipe, req, 7, &got, nullptr) && got == 7)
					{
						DWORD w = 0;
						const char* part1 = "%001 ";
						WriteFile(serverPipe, part1, 5, &w, nullptr);
						// MEDIUM-2: Do NOT call FlushFileBuffers(serverPipe) here — on Win32 named pipes it blocks
						// until the client reads, which would deadlock against client spinning on part1Written!
						part1Written = true;
						std::this_thread::sleep_for(std::chrono::milliseconds(80));
						const char* part2 = "ECHO 000001\r";
						WriteFile(serverPipe, part2, 12, &w, nullptr);
						// Send unsolicited noise for DiscardInput check, then wait for ping before disconnect.
						const char* noise = "STALE_NOISE\r";
						WriteFile(serverPipe, noise, 12, &w, nullptr);
						noiseWritten = true;
						char donePing[8] = {};
						DWORD got2 = 0;
						ReadFile(serverPipe, donePing, 4, &got2, nullptr);
					}
					else
					{
						serverError = true;
					}
					DisconnectNamedPipe(serverPipe);
				}
				else
				{
					serverError = true;
				}
			});
			struct ServerCleanup
			{
				HANDLE& pipe;
				std::thread& thr;
				~ServerCleanup()
				{
					if (pipe != INVALID_HANDLE_VALUE)
						CancelIoEx(pipe, nullptr);
					if (thr.joinable())
						thr.join();
					if (pipe != INVALID_HANDLE_VALUE)
					{
						CloseHandle(pipe);
						pipe = INVALID_HANDLE_VALUE;
					}
				}
			} serverCleanup{ serverPipe, serverThread };

			std::unique_ptr<LedDrive::ISerialPort> p1 = LedDrive::CreateWin32SerialPort();
			Assert::IsNull(dynamic_cast<LedDrive::Win32SerialPort*>(p1.get()),
				L"L5: valid VP_TEST_LED_LOOPBACK_PIPE must select NamedPipeLoopbackPort");
			std::string err1;
			Assert::IsTrue(p1->Open("COM256", 115200, err1), L"L5: client #1 Open failed");
			Assert::IsTrue(p1->IsOpen());

			// Wait until server holds connection #1, then open client #2 while pipe is busy -> exercises ERROR_PIPE_BUSY retry!
			for (int i = 0; i < 100 && !firstConnected.load(); ++i)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));

			std::unique_ptr<LedDrive::ISerialPort> p2 = LedDrive::CreateWin32SerialPort();
			std::string err2;
			Assert::IsTrue(p2->Open("COM256", 115200, err2),
				L"L5: client #2 Open must succeed after ERROR_PIPE_BUSY retry once client #1 disconnects");
			p1->Close();

			std::string writeErr;
			Assert::IsTrue(p2->Write(":ECHO1\r", writeErr), L"L5: client #2 Write failed");

			// Wait until partial "%001 " is flushed so ReadLine(25) deterministically buffers partial bytes & times out!
			for (int i = 0; i < 100 && !part1Written.load(); ++i)
				std::this_thread::sleep_for(std::chrono::milliseconds(2));

			std::string line;
			Assert::IsFalse(p2->ReadLine(25, line), L"L5: short timeout on partial reply must return false");
			Assert::IsTrue(p2->IsOpen(), L"L5: timeout must leave NamedPipeLoopbackPort open");
			Assert::IsTrue(line.empty(), L"L5: timed-out ReadLine must return empty line");

			// Second ReadLine receives remainder and assembles complete reply!
			Assert::IsTrue(p2->ReadLine(500, line), L"L5: second ReadLine must assemble complete reply");
			Assert::AreEqual(std::string("%001 ECHO 000001"), line, L"L5: partial-line reassembly mismatch");

			// DiscardInput drops queued unsolicited noise once flushed by server!
			for (int i = 0; i < 100 && !noiseWritten.load(); ++i)
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			p2->DiscardInput();
			Assert::IsFalse(p2->ReadLine(20, line), L"L5: DiscardInput must drain queued input");

			// Trigger server disconnect -> ReadLine must detect broken pipe and close port (IsOpen() == false)!
			Assert::IsTrue(p2->Write("BYE\r", writeErr));
			serverThread.join();
			CloseHandle(serverPipe);
			serverPipe = INVALID_HANDLE_VALUE;
			Assert::IsFalse(serverError.load(), L"L5: loopback server thread encountered unexpected I/O error");
			Assert::IsFalse(p2->ReadLine(200, line), L"L5: ReadLine after peer disconnect must return false");
			Assert::IsFalse(p2->IsOpen(), L"L5: peer disconnect must close NamedPipeLoopbackPort (IsOpen() == false)");
		}

		// P-LATENCY L1: per-sample freshness needs BOTH a renderer-counter advance and a rewritten gauge.
		TEST_METHOD(LatencyGaugeFreshnessNeedsCounterAdvanceAndGaugeRewrite)
		{
			LatencyGaugeSample s;
			s.counterAvailable = true;
			s.submissionCounter = 12;
			s.exitLatencyMs = 118.5;
			ClassifyLatencyGaugeSample(s, 10u, 110.0);
			Assert::IsTrue(s.counterAdvanced && s.gaugeRewritten && s.fresh, L"counter advanced + gauge rewritten must be fresh");

			// A render STARTED (counter moved) but is still compiling: the gauge still holds the previous submit.
			s.exitLatencyMs = 110.0;
			ClassifyLatencyGaugeSample(s, 10u, 110.0);
			Assert::IsTrue(s.counterAdvanced, L"counter moved");
			Assert::IsFalse(s.gaugeRewritten || s.fresh, L"unchanged gauge must be stale even when the counter moved");

			// Gauge changed without renderer-counter corroboration: not fresh (fail closed).
			s.submissionCounter = 10;
			s.exitLatencyMs = 118.5;
			ClassifyLatencyGaugeSample(s, 10u, 110.0);
			Assert::IsTrue(s.gaugeRewritten, L"gauge changed");
			Assert::IsFalse(s.counterAdvanced || s.fresh, L"no counter advance must be stale");

			// Counter unreadable: never fresh, whatever the gauge does.
			s.counterAvailable = false;
			s.submissionCounter = 0;
			ClassifyLatencyGaugeSample(s, 0u, 110.0);
			Assert::IsFalse(s.counterAdvanced || s.fresh, L"unavailable counter must never classify fresh");

			// A previously unreadable counter (baseline 0) that is now readable counts as advanced.
			s.counterAvailable = true;
			s.submissionCounter = 1;
			ClassifyLatencyGaugeSample(s, 0u, 0.0);
			Assert::IsTrue(s.fresh, L"first readable counter after an unreadable baseline with a rewritten gauge is fresh");
		}

		// Spec case (a): all samples fresh -> median of them; pass/fail decided only by the (unchanged) ceiling.
		TEST_METHOD(B1AllFreshSamplesMedianPassesOrFailsByCeiling)
		{
			const double ceilingMs = RateAwareMaxMedianLatencyMs(60, 1);
			Assert::AreEqual(160.0, ceilingMs, 1e-9, L"60p rate-aware ceiling (bar unchanged)");
			const std::vector<LatencyGaugeSample> samples = ClassifyLatencyReads(2u, 7874.0, {
				{ 0, 167.0, true, 12u, 110.2, 4u }, { 20, 500.0, true, 22u, 118.7, 4u }, { 40, 833.0, true, 32u, 105.3, 5u },
				{ 60, 1167.0, true, 42u, 121.9, 4u }, { 80, 1500.0, true, 52u, 112.4, 4u } });
			const LatencyGaugeVerdict pass = EvaluateLatencyGaugeSamples(samples, ceilingMs, "Unit (B1)");
			Assert::IsTrue(pass.Passed(), LatencyWide(pass.message).c_str());
			Assert::AreEqual(size_t{ 5 }, pass.freshCount);
			Assert::AreEqual(size_t{ 0 }, pass.staleCount);
			Assert::AreEqual(112.4, pass.freshMedianMs, 1e-9, L"median of the fresh samples");
			Assert::IsTrue(pass.message.empty(), L"pass carries no failure message");

			const LatencyGaugeVerdict over = EvaluateLatencyGaugeSamples(samples, 100.0, "Unit (B1)");
			Assert::IsTrue(over.kind == LatencyGaugeVerdictKind::Latency, L"same fresh samples above a 100 ms ceiling fail as latency");
			Assert::IsTrue(LatencyMessageContains(over.message, "median ExitLatencyMs=112.4"), LatencyWide(over.message).c_str());
		}

		// Spec case (b), replaying the 12-05 evidence (Phase13 seed 12186967760400 run 0): the first frame stored 7874 ms,
		// frame 2's render began (counter 1 -> 2) and compiled for ~1.6 s across all five B1 samples.
		TEST_METHOD(B1StaleRunIsStallVerdictNeverLatency)
		{
			const double ceilingMs = RateAwareMaxMedianLatencyMs(60, 1);
			const std::vector<LatencyRead> stalled = {
				{ 0, 167.0, true, 2u, 7874.0, 2u }, { 20, 500.0, true, 2u, 7874.0, 2u }, { 40, 833.0, true, 2u, 7874.0, 3u },
				{ 60, 1167.0, true, 2u, 7874.0, 3u }, { 80, 1500.0, true, 2u, 7874.0, 3u } };
			const std::vector<LatencyGaugeSample> samples = ClassifyLatencyReads(1u, 7874.0, stalled);

			// The old B1 took the raw median of these and reported a 7.9 s "latency".
			std::vector<double> raw;
			for (const LatencyRead& r : stalled)
				raw.push_back(r.gaugeMs);
			Assert::IsTrue(ComputeTimingStats(raw).p50 > ceilingMs, L"precondition: the raw gauge median exceeds the ceiling");

			const LatencyGaugeVerdict v = EvaluateLatencyGaugeSamples(samples, ceilingMs, "Phase13-Run-0 (B1)");
			Assert::IsTrue(v.kind == LatencyGaugeVerdictKind::Stall, LatencyWide(v.message).c_str());
			Assert::AreEqual(size_t{ 0 }, v.freshCount);
			Assert::AreEqual(size_t{ 5 }, v.staleCount);
			Assert::AreEqual(size_t{ 5 }, v.longestStaleRun);
			Assert::AreEqual(1500.0, v.longestStaleRunMs, 1e-9, L"run measured from the baseline to the last stale sample");
			Assert::IsTrue(v.freshLatenciesMs.empty() && v.freshMedianMs == 0.0, L"stale values never enter the median");
			Assert::IsTrue(LatencyMessageContains(v.message,
				"Phase13-Run-0 (B1) render stall in the measured window: no frame submitted for 5 consecutive samples (~1500.0 ms"),
				LatencyWide(v.message).c_str());
			Assert::IsTrue(LatencyMessageContains(v.message, "latency gauge stale"), LatencyWide(v.message).c_str());
			Assert::IsFalse(LatencyMessageContains(v.message, "median ExitLatencyMs="), L"a stall must never be reported as a latency");
			Assert::IsTrue(LatencyMessageContains(v.message, "frame=40 t=833.0ms latency=7874.0ms fresh=0 queue=3 counter=2"),
				LatencyWide(v.message).c_str());

			// Baseline race: the harness read the gauge before frame 1 stored it, so sample 0 is genuinely rewritten
			// (fresh 7874 ms) and only the remaining four are stale. Still a stall verdict, never a latency verdict.
			const LatencyGaugeVerdict race = EvaluateLatencyGaugeSamples(ClassifyLatencyReads(1u, 0.0, stalled), ceilingMs, "Phase13-Run-0 (B1)");
			Assert::IsTrue(race.kind == LatencyGaugeVerdictKind::Stall, LatencyWide(race.message).c_str());
			Assert::AreEqual(size_t{ 1 }, race.freshCount);
			Assert::AreEqual(size_t{ 4 }, race.longestStaleRun);
			Assert::AreEqual(1333.0, race.longestStaleRunMs, 1e-9, L"run measured from the last fresh sample");
			Assert::IsTrue(LatencyMessageContains(race.message, "4 consecutive samples (~1333.0 ms, frames 20..80)"), LatencyWide(race.message).c_str());
		}

		// Spec case (c) NEGATIVE CONTROL: fresh samples with a genuine 400 ms latency must still fail B1 as LATENCY.
		TEST_METHOD(B1NegativeControlFreshHighLatencyStillFailsAsLatency)
		{
			const double ceilingMs = RateAwareMaxMedianLatencyMs(60, 1);
			const std::vector<LatencyGaugeSample> samples = ClassifyLatencyReads(2u, 395.0, {
				{ 0, 167.0, true, 12u, 401.3, 24u }, { 20, 500.0, true, 22u, 398.8, 24u }, { 40, 833.0, true, 32u, 400.0, 24u },
				{ 60, 1167.0, true, 42u, 402.6, 24u }, { 80, 1500.0, true, 52u, 399.1, 24u } });
			const LatencyGaugeVerdict v = EvaluateLatencyGaugeSamples(samples, ceilingMs, "Phase13-Run-0 (B1)");
			Assert::IsTrue(v.kind == LatencyGaugeVerdictKind::Latency, LatencyWide(v.message).c_str());
			Assert::AreEqual(size_t{ 5 }, v.freshCount);
			Assert::AreEqual(400.0, v.freshMedianMs, 1e-9);
			Assert::IsTrue(LatencyMessageContains(v.message, "Phase13-Run-0 (B1): median ExitLatencyMs=400.0 ms over 5 fresh samples"),
				LatencyWide(v.message).c_str());
			Assert::IsFalse(LatencyMessageContains(v.message, "render stall"), L"real latency must not be relabelled as a stall");
		}

		// Spec case (d): one stale sample among fresh ones still fails as a stall, and its value is excluded from the median.
		TEST_METHOD(B1SingleStaleAmongFreshFailsAsStallAndIsExcludedFromMedian)
		{
			const double ceilingMs = RateAwareMaxMedianLatencyMs(60, 1);
			const std::vector<LatencyGaugeSample> samples = ClassifyLatencyReads(2u, 100.0, {
				{ 0, 167.0, true, 12u, 110.0, 4u }, { 20, 500.0, true, 22u, 120.0, 4u }, { 40, 833.0, true, 23u, 120.0, 6u },
				{ 60, 1167.0, true, 33u, 130.0, 4u }, { 80, 1500.0, true, 43u, 115.0, 4u } });
			Assert::IsFalse(samples[2].fresh, L"sample 2 repeats the previous gauge value: stale");
			const LatencyGaugeVerdict v = EvaluateLatencyGaugeSamples(samples, ceilingMs, "Phase13-Run-0 (B1)");
			Assert::IsTrue(v.kind == LatencyGaugeVerdictKind::Stall, LatencyWide(v.message).c_str());
			Assert::AreEqual(size_t{ 4 }, v.freshCount);
			Assert::AreEqual(size_t{ 1 }, v.staleCount);
			Assert::AreEqual(size_t{ 1 }, v.longestStaleRun);
			Assert::AreEqual(size_t{ 4 }, v.freshLatenciesMs.size());
			Assert::AreEqual(117.5, v.freshMedianMs, 1e-9, L"median over {110,120,130,115}; the stale 120 is excluded");
			Assert::IsTrue(LatencyMessageContains(v.message, "1 consecutive samples (~333.0 ms, frames 40..40)"), LatencyWide(v.message).c_str());
			Assert::IsTrue(LatencyMessageContains(v.message, "fresh median=117.5 ms over 4 fresh"), LatencyWide(v.message).c_str());

			// R1-B1: the stale-sample filter (FreshLatencyGaugeSamples) no longer exists; the verdict's own fresh list is the
			// only place fresh values are collected, and it excludes the stale sample.
			const std::vector<double> expectedFresh = { 110.0, 120.0, 130.0, 115.0 };
			Assert::IsTrue(v.freshLatenciesMs == expectedFresh, L"fresh list = samples 0, 1, 3, 4 in order; the stale sample is excluded");
		}

		// Fail-closed edges: an unreadable counter gets its own verdict (before any stall/latency claim); no samples fails.
		TEST_METHOD(B1CounterUnavailableAndNoSamplesFailClosed)
		{
			const double ceilingMs = RateAwareMaxMedianLatencyMs(60, 1);
			const std::vector<LatencyGaugeSample> samples = ClassifyLatencyReads(2u, 100.0, {
				{ 0, 167.0, true, 12u, 110.0, 4u }, { 20, 500.0, false, 0u, 112.0, 4u }, { 40, 833.0, true, 32u, 114.0, 4u } });
			const LatencyGaugeVerdict v = EvaluateLatencyGaugeSamples(samples, ceilingMs, "Phase13-Run-0 (B1)");
			Assert::IsTrue(v.kind == LatencyGaugeVerdictKind::CounterUnavailable, LatencyWide(v.message).c_str());
			Assert::AreEqual(size_t{ 1 }, v.unavailableCount);
			Assert::IsTrue(LatencyMessageContains(v.message, "renderer submission counter unavailable at 1 of 3 samples"), LatencyWide(v.message).c_str());
			Assert::IsFalse(LatencyMessageContains(v.message, "render stall") || LatencyMessageContains(v.message, "median ExitLatencyMs="),
				L"an unprovable sample set must not claim a stall or a latency");

			const LatencyGaugeVerdict none = EvaluateLatencyGaugeSamples({}, ceilingMs, "Phase13-Run-0 (B1)");
			Assert::IsTrue(none.kind == LatencyGaugeVerdictKind::NoSamples && !none.Passed(), L"no samples must fail closed");
			Assert::IsTrue(LatencyMessageContains(none.message, "latency unproven"), LatencyWide(none.message).c_str());
		}

		// SW-HARNESS item 1 (audit S07 S8): the Phase 13 static-twin bar follows the enabled features' stated maxima.
		// Fails on the old fixed bar (active within 0.30x..2.50x of the twin + 20 codes): it accepted 155 and 700 codes
		// against a 500-code twin with every feature off, which this test requires to fail.
		TEST_METHOD(StaticTwinBarIsDerivedFromTheEnabledFeatures)
		{
			const double black = 64.0, white = 940.0, twin = 500.0;
			const double x = (twin - black) / (white - black);
			const ChaosFeatureVector allOff;

			const StaticTwinLumaBar off = DeriveStaticTwinLumaBar(twin, black, white, allOff, 1.0);
			Assert::IsTrue(off.valid);
			Assert::AreEqual(twin - kStaticTwinToleranceCodes, off.minCode, 1e-9, L"all off: twin - tolerance");
			Assert::AreEqual(twin + kStaticTwinToleranceCodes, off.maxCode, 1e-9, L"all off: twin + tolerance");
			Assert::IsTrue(off.Contains(twin) && off.Contains(twin + 2.9) && off.Contains(twin - 2.9));
			// Negative controls: a 4-code shift with nothing enabled, a collapse and a blow-up the old bar accepted.
			Assert::IsFalse(off.Contains(twin + 4.0), L"all off: +4 codes is outside the rounding/dither tolerance");
			Assert::IsFalse(off.Contains(155.0), L"old bar accepted 0.31x (a collapse)");
			Assert::IsFalse(off.Contains(700.0), L"old bar accepted 1.4x (a blow-up)");

			ChaosFeatureVector tone;
			tone.sdrToneShape = true;
			const StaticTwinLumaBar knee = DeriveStaticTwinLumaBar(twin, black, white, tone, 1.0);
			// Knee: x_out in [k x, x], k = sdr_knee_start the plan writes.
			Assert::AreEqual(black + kChaosSdrKneeStart * x * (white - black) - kStaticTwinToleranceCodes, knee.minCode, 1e-9);
			Assert::AreEqual(twin + kStaticTwinToleranceCodes, knee.maxCode, 1e-9, L"the knee never brightens");
			Assert::IsTrue(knee.Contains(440.0));
			Assert::IsFalse(knee.Contains(420.0), L"below k x: more than the knee can take");
			Assert::IsFalse(knee.Contains(505.0), L"the knee never lifts the mean");

			ChaosFeatureVector app;
			app.appearanceOn = true;
			const StaticTwinLumaBar cam = DeriveStaticTwinLumaBar(twin, black, white, app, 1.0);
			// E = 1 + 0.70 x (0.69 / 0.525 - 1) = 1 + 0.70 x 0.3142857 = 1.22 (CIE average / dark surround c).
			Assert::AreEqual(1.22, cam.exponent, 1e-9);
			const double camLow = black + std::pow(x, 1.22) * (white - black) - kStaticTwinToleranceCodes;
			const double camHigh = black + std::pow(x, 1.0 / 1.22) * (white - black) + kStaticTwinToleranceCodes;
			Assert::AreEqual(camLow, cam.minCode, 1e-9);
			Assert::AreEqual(camHigh, cam.maxCode, 1e-9);
			Assert::IsFalse(cam.Contains(camLow - 1.0) || cam.Contains(camHigh + 1.0), L"just outside the surround exponent");

			ChaosFeatureVector led;
			led.ledDrive = true;
			const StaticTwinLumaBar ledFloorBound = DeriveStaticTwinLumaBar(twin, black, white, led, 1.3);
			// G <= led_ceiling / led_floor = 255 / 120 = 2.125 (above the reported 1.3); code factor G^(1/2).
			Assert::AreEqual(std::sqrt(2.125), ledFloorBound.gainHighCode, 1e-9);
			Assert::AreEqual(1.0, ledFloorBound.gainLowCode, 1e-9, L"a gain >= 1 never darkens");
			const StaticTwinLumaBar ledReported = DeriveStaticTwinLumaBar(twin, black, white, led, 2.5);
			Assert::AreEqual(std::sqrt(2.5), ledReported.gainHighCode, 1e-9, L"a larger reported gain widens the bar");
			const StaticTwinLumaBar ledBelowOne = DeriveStaticTwinLumaBar(twin, black, white, led, 0.8);
			Assert::AreEqual(std::sqrt(0.8), ledBelowOne.gainLowCode, 1e-9);
			Assert::IsTrue(ledFloorBound.maxCode < white + kStaticTwinToleranceCodes + 1e-9, L"never above white");

			// The bar uses the same values the plan writes.
			ChaosRunPlan plan;
			plan.features.appearanceOn = true;
			plan.features.sdrToneShape = true;
			plan.features.ledDrive = true;
			const std::string text = plan.BuildConfigText("gpu");
			std::ostringstream strength, knee2;
			strength << std::fixed << std::setprecision(2) << kChaosAppearanceStrength;
			knee2 << std::fixed << std::setprecision(2) << kChaosSdrKneeStart;
			Assert::IsTrue(text.find("appearance_strength: " + strength.str() + "\n") != std::string::npos);
			Assert::IsTrue(text.find("sdr_knee_start: " + knee2.str() + "\n") != std::string::npos);
			Assert::IsTrue(text.find("led_floor: " + std::to_string(kChaosLedFloor) + "\n") != std::string::npos);
			Assert::IsTrue(text.find("led_ceiling") == std::string::npos, L"led_ceiling stays at its default (255)");

			// A twin that is itself black is not a reference: fail closed.
			const StaticTwinLumaBar dead = DeriveStaticTwinLumaBar(black + 1.0, black, white, allOff, 1.0);
			Assert::IsFalse(dead.valid);
			Assert::IsFalse(dead.Contains(black + 1.0));
		}

		// SW-HARNESS item 2 (audit S07 S9): Phase 12a/12b budgets follow the source frame period, not a card label.
		// Fails on the old fixed 8.0/13.5/16.0 + 2.5/6.0/10.0 ms: those do not scale with the rate (the 24p and
		// 119.88p checks below) and do not equal the period-derived values at 59.94.
		TEST_METHOD(FramePeriodBudgetIsDerivedFromTheSourceRate)
		{
			const FramePeriodTimingBudget b60 = DeriveFramePeriodTimingBudget(60000, 1001);
			const double t60 = 1001.0 / 60.0;   // 16.6833 ms
			Assert::AreEqual(t60, b60.periodMs, 1e-9);
			Assert::AreEqual(t60, b60.gpuP99, 1e-9);
			Assert::AreEqual(0.85 * t60, b60.gpuP95, 1e-9);
			Assert::AreEqual(0.85 * t60 / 1.30, b60.gpuP50, 1e-9);
			Assert::AreEqual(0.15 * t60, b60.cpuP50, 1e-9);
			Assert::AreEqual(t60 - 0.85 * t60 / 1.30, b60.cpuP95, 1e-9);
			Assert::AreEqual(0.85 * t60, b60.cpuP99, 1e-9);
			Assert::IsTrue(b60.gpuP50 < b60.gpuP95 && b60.gpuP95 < b60.gpuP99, L"percentile budgets are ordered");
			Assert::IsTrue(b60.cpuP50 < b60.cpuP95 && b60.cpuP95 < b60.cpuP99, L"percentile budgets are ordered");

			// General, not fixed: 23.976 gets 2.5x the 59.94 budget, 119.88 half of it.
			const FramePeriodTimingBudget b24 = DeriveFramePeriodTimingBudget(24000, 1001);
			const FramePeriodTimingBudget b120 = DeriveFramePeriodTimingBudget(120000, 1001);
			Assert::AreEqual(2.5 * b60.gpuP50, b24.gpuP50, 1e-9);
			Assert::AreEqual(0.5 * b60.gpuP99, b120.gpuP99, 1e-9);
			Assert::IsTrue(20.0 <= b24.gpuP99, L"a 20 ms render fits a 23.976 period (the fixed 16.0 failed it)");
			Assert::IsFalse(16.0 <= b120.gpuP99, L"a 16 ms render is a late frame at 119.88 (the fixed 16.0 passed it)");
			Assert::IsFalse(17.0 <= b60.gpuP99, L"17 ms is longer than a 59.94 period");

			const FramePeriodTimingBudget none = DeriveFramePeriodTimingBudget(0, 1001);
			Assert::AreEqual(0.0, none.gpuP99, 0.0, L"no rate: no budget, every sample fails");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyQueueLatencyToleranceTightensFromLegacyBound)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyQueueLatencyToleranceTightensFromLegacyBound)
		{
			const double t24 = 1000.0 * 1001.0 / 24000.0;
			const double t60 = 1000.0 * 1001.0 / 60000.0;
			const double t120 = 1000.0 * 1001.0 / 120000.0;
			Assert::AreEqual(22.6833333333, SteadyQueueLatencyToleranceMs(t60), 1e-6);
			Assert::IsTrue(SteadyQueueLatencyToleranceMs(t60) < 1.5 * t60 + 8.0,
				L"tightened bound must be strictly tighter than legacy 1.5*tFrameMs + 8.0");
			Assert::IsTrue(SteadyQueueLatencyToleranceMs(t120) < SteadyQueueLatencyToleranceMs(t60) &&
				SteadyQueueLatencyToleranceMs(t60) < SteadyQueueLatencyToleranceMs(t24),
				L"tolerance scales monotonically with frame period");
		}

		// ---------------------------------------------------------------------------------------------------------
		// P-LATENCY rework (R1-B1): every soak latency window (Phases 10a, 10b, 11 ON/OFF, 12a A1/A2, 12b B1/B2, Phase 13
		// canonical) fails on ANY stale sample as a render stall; nothing is filtered. On 151bf3f0f these windows went
		// through RequireFreshLatencySamples, which dropped stale samples and passed with minFresh fresh ones left.
		// ---------------------------------------------------------------------------------------------------------

		// The phase table: one window per consumer, labels distinct, minSamples = 151bf3f0f's minFresh per phase (unchanged).
		TEST_METHOD(SoakLatencyWindowsCoverEveryPhaseWithUnchangedSampleNeeds)
		{
			struct Expected { const char* phase; size_t minSamples; };
			const std::vector<Expected> expected = {
				{ "Phase 10a dither_need cycle", 1u }, { "Phase 10a post-flip Original", 1u }, { "Phase 10b latency drift", 3u },
				{ "Phase 11 InputQueueTiming ON", 1u }, { "Phase 11 InputQueueTiming OFF", 1u }, { "Phase 12a A1", 3u },
				{ "Phase 12a A2", 1u }, { "Phase 12b B1", 10u }, { "Phase 12b B2", 1u }, { "Phase 13 B1 canonical", 1u } };
			Assert::AreEqual(expected.size(), kSoakLatencyWindows.size(), L"one window spec per latency consumer");
			std::set<std::string> labels;
			for (size_t i = 0; i < expected.size(); ++i)
			{
				const LatencyWindowSpec& spec = kSoakLatencyWindows[i];
				Assert::AreEqual(std::string(expected[i].phase), std::string(spec.phase));
				Assert::AreEqual(expected[i].minSamples, spec.minSamples, LatencyWide(spec.phase).c_str());
				Assert::IsTrue(labels.insert(spec.phase).second, L"phase labels must be distinct");
			}
			Assert::AreEqual(std::string("Phase 12b B1 [leg]"), LatencyWindowLabel(kLatencyWindowPhase12bB1, "leg"));
			Assert::AreEqual(std::string("Phase 12b B1"), LatencyWindowLabel(kLatencyWindowPhase12bB1, ""));
		}

		// (a) All fresh: the window passes untouched (all samples returned to the phase's own bar); with a finite
		// ceiling it passes or fails by that ceiling only.
		TEST_METHOD(LatencyWindowAllFreshPassesUnfilteredOrFailsByCeiling)
		{
			const double ceilingMs = RateAwareMaxMedianLatencyMs(60, 1);
			for (const LatencyWindowSpec& spec : kSoakLatencyWindows)
			{
				const size_t n = spec.minSamples + 2u;
				const std::vector<LatencyGaugeSample> samples = ClassifyWindow(FreshWindowReads(n, 110.0));
				const LatencyGaugeVerdict open = EvaluateLatencyWindow(samples, spec, "leg", std::numeric_limits<double>::infinity());
				Assert::IsTrue(open.Passed(), LatencyWide(open.message).c_str());
				Assert::AreEqual(n, open.freshCount, LatencyWide(spec.phase).c_str());
				Assert::AreEqual(n, open.freshLatenciesMs.size(), L"a passing window keeps every sample");
				Assert::IsTrue(open.message.empty(), L"pass carries no failure message");

				const LatencyGaugeVerdict under = EvaluateLatencyWindow(samples, spec, "leg", ceilingMs);
				Assert::IsTrue(under.Passed(), LatencyWide(under.message).c_str());
				const LatencyGaugeVerdict over = EvaluateLatencyWindow(samples, spec, "leg", 100.0);
				Assert::IsTrue(over.kind == LatencyGaugeVerdictKind::Latency, LatencyWide(over.message).c_str());
				Assert::IsTrue(LatencyMessageStartsWith(over.message, LatencyWindowLabel(spec, "leg") + ": median ExitLatencyMs="),
					LatencyWide(over.message).c_str());
			}
		}

		// (b) NEGATIVE CONTROL: a genuine 400 ms latency on fresh samples is a LATENCY verdict for every phase, never a
		// stall; with the phase's relative bar (+infinity here) the stall detector stays quiet on it.
		TEST_METHOD(LatencyWindowNegativeControlFresh400MsIsLatencyNotStall)
		{
			const double ceilingMs = RateAwareMaxMedianLatencyMs(60, 1);
			for (const LatencyWindowSpec& spec : kSoakLatencyWindows)
			{
				const std::vector<LatencyGaugeSample> samples = ClassifyWindow(FreshWindowReads(spec.minSamples + 2u, 400.0));
				const LatencyGaugeVerdict v = EvaluateLatencyWindow(samples, spec, "leg", ceilingMs);
				Assert::IsTrue(v.kind == LatencyGaugeVerdictKind::Latency, LatencyWide(v.message).c_str());
				Assert::IsTrue(v.freshMedianMs >= 400.0 && v.freshMedianMs <= 403.1, LatencyWide(v.message).c_str());
				Assert::IsFalse(LatencyMessageContains(v.message, "render stall"), L"real latency must not be relabelled as a stall");
				const LatencyGaugeVerdict open = EvaluateLatencyWindow(samples, spec, "leg", std::numeric_limits<double>::infinity());
				Assert::IsTrue(open.Passed(), L"fresh high latency is for the phase's own bar, not a stall");
			}
		}

		// (c) One stale sample (first, middle or last; counter stuck or gauge not rewritten) fails EVERY phase window as
		// a render stall, even though at least minSamples fresh samples remain, i.e. a window 151bf3f0f passed.
		TEST_METHOD(LatencyWindowOneStaleSampleFailsAsStallForEveryPhase)
		{
			for (const LatencyWindowSpec& spec : kSoakLatencyWindows)
			{
				const size_t n = spec.minSamples + 2u;
				for (const size_t k : { size_t{ 0 }, n / 2u, n - 1u })
				{
					for (const bool counterStuck : { true, false })
					{
						std::vector<LatencyRead> reads = FreshWindowReads(n, 110.0);
						MakeReadStale(reads, k, counterStuck);
						const std::vector<LatencyGaugeSample> samples = ClassifyWindow(reads);
						Assert::IsFalse(samples[k].fresh, L"premise: injected sample is stale");
						const LatencyGaugeVerdict v =
							EvaluateLatencyWindow(samples, spec, "leg", std::numeric_limits<double>::infinity());
						Assert::AreEqual(n - 1u, v.freshCount, LatencyWide(v.message).c_str());
						Assert::IsTrue(v.freshCount >= spec.minSamples,
							L"premise: enough fresh samples remain (151bf3f0f's RequireFreshLatencySamples passed this window)");
						Assert::IsTrue(v.kind == LatencyGaugeVerdictKind::Stall, LatencyWide(v.message).c_str());
						Assert::IsFalse(v.Passed(), LatencyWide(spec.phase).c_str());
						const std::string prefix = LatencyWindowLabel(spec, "leg") +
							" render stall in the measured window: no frame submitted for 1 consecutive samples (~";
						Assert::IsTrue(LatencyMessageStartsWith(v.message, prefix), LatencyWide(v.message).c_str());
						const std::string run = std::to_string(static_cast<int>(k) * 20);
						Assert::IsTrue(LatencyMessageContains(v.message, (" ms, frames " + run + ".." + run + ")").c_str()),
							LatencyWide(v.message).c_str());
						const std::string staleRow = "frame=" + std::to_string(static_cast<int>(k) * 20) + " t=";
						const size_t row = v.message.find(staleRow);
						Assert::IsTrue(row != std::string::npos, LatencyWide(v.message).c_str());
						Assert::IsTrue(v.message.find("fresh=0", row) != std::string::npos, L"per-sample list marks the stale sample");
						Assert::IsFalse(LatencyMessageContains(v.message, "median ExitLatencyMs="), L"a stall is never a latency value");
					}
				}
			}
		}

		// (d) The stale value never enters the fresh median or the fresh list, in any phase window.
		TEST_METHOD(LatencyWindowStaleValueNeverEntersTheMedian)
		{
			for (const LatencyWindowSpec& spec : kSoakLatencyWindows)
			{
				const size_t n = spec.minSamples + 2u;
				std::vector<LatencyRead> reads = FreshWindowReads(n, 110.0);
				MakeReadStale(reads, n / 2u, true);
				const LatencyGaugeVerdict v =
					EvaluateLatencyWindow(ClassifyWindow(reads), spec, "leg", RateAwareMaxMedianLatencyMs(60, 1));
				Assert::IsTrue(v.kind == LatencyGaugeVerdictKind::Stall, LatencyWide(v.message).c_str());
				for (const double ms : v.freshLatenciesMs)
					Assert::IsTrue(ms < 9999.0, L"the stale 9999 ms gauge must not be in the fresh list");
				Assert::IsTrue(v.freshMedianMs < 120.0, LatencyWide(v.message).c_str());
			}
		}

		// Fail closed: no samples, an unreadable counter and too few (all-fresh) samples never pass any phase window.
		TEST_METHOD(LatencyWindowFailsClosedWithoutEvidence)
		{
			for (const LatencyWindowSpec& spec : kSoakLatencyWindows)
			{
				const LatencyGaugeVerdict none = EvaluateLatencyWindow({}, spec, "leg", std::numeric_limits<double>::infinity());
				Assert::IsTrue(none.kind == LatencyGaugeVerdictKind::NoSamples, LatencyWide(none.message).c_str());

				std::vector<LatencyRead> reads = FreshWindowReads(spec.minSamples + 2u, 110.0);
				reads[1].counterAvailable = false;
				const LatencyGaugeVerdict blind =
					EvaluateLatencyWindow(ClassifyWindow(reads), spec, "leg", std::numeric_limits<double>::infinity());
				Assert::IsTrue(blind.kind == LatencyGaugeVerdictKind::CounterUnavailable, LatencyWide(blind.message).c_str());

				if (spec.minSamples > 1u)
				{
					const std::vector<LatencyGaugeSample> few = ClassifyWindow(FreshWindowReads(spec.minSamples - 1u, 110.0));
					const LatencyGaugeVerdict v = EvaluateLatencyWindow(few, spec, "leg", std::numeric_limits<double>::infinity());
					Assert::IsTrue(v.kind == LatencyGaugeVerdictKind::TooFewSamples && !v.Passed(), LatencyWide(v.message).c_str());
					Assert::IsTrue(LatencyMessageContains(v.message, ("(need " + std::to_string(spec.minSamples) + ")").c_str()),
						LatencyWide(v.message).c_str());
				}
			}
		}

		// Structure guard: every ExitLatencyMs sample consumer in the soak sources goes through the stall-free window
		// (or the Phase 13 per-run B1 EvaluateLegLatency); emptiness/size checks are the only other permitted reads, and
		// the stale-dropping helpers are gone. 151bf3f0f's sources hold ten RequireFreshLatencySamples consumers.
		TEST_METHOD(EverySoakLatencyConsumerUsesTheStallFreeWindow)
		{
			const std::vector<std::string> windowNames = {
				"kLatencyWindowPhase10aCycle", "kLatencyWindowPhase10aPostFlipOriginal", "kLatencyWindowPhase10bDrift",
				"kLatencyWindowPhase11QueueTimingOn", "kLatencyWindowPhase11QueueTimingOff", "kLatencyWindowPhase12aA1",
				"kLatencyWindowPhase12aA2", "kLatencyWindowPhase12bB1", "kLatencyWindowPhase12bB2", "kLatencyWindowPhase13Canonical" };
			size_t windowCalls = 0;
			size_t perRunB1Calls = 0;
			std::string allSources;
			for (const char* fileName : { "VirtualHdmiExhaustiveSoakTests.cpp", "VirtualHdmiSoakTests.cpp" })
			{
				const std::string text = ReadHarnessSource(fileName);
				Assert::IsFalse(text.empty(), LatencyWide(std::string("source not found next to this file: ") + fileName).c_str());
				allSources += text;
				std::istringstream lines(text);
				std::string line;
				int lineNo = 0;
				while (std::getline(lines, line))
				{
					++lineNo;
					const size_t code = line.find_first_not_of(" \t");
					if (code == std::string::npos || line.compare(code, 2, "//") == 0 || line.find("latencySamples") == std::string::npos)
						continue;
					if (line.find("RequireStallFreeLatencyWindow(") != std::string::npos)
						++windowCalls;
					else if (line.find("EvaluateLegLatency(") != std::string::npos)
						++perRunB1Calls;
					else
					{
						const bool countOnly = line.find("latencySamples.empty()") != std::string::npos ||
							line.find("latencySamples.size()") != std::string::npos;
						Assert::IsTrue(countOnly, LatencyWide(std::string(fileName) + ":" + std::to_string(lineNo) +
							" reads latency samples outside the stall-free window: " + line).c_str());
					}
				}
			}
			Assert::AreEqual(size_t{ 10 }, windowCalls, L"ten latency windows go through RequireStallFreeLatencyWindow");
			Assert::AreEqual(size_t{ 2 }, perRunB1Calls, L"Phase 13 L2 compile-failure B1 diagnostic + Phase 13 per-run B1 ceiling verdict");
			Assert::IsTrue(allSources.find("RequireFreshLatencySamples") == std::string::npos, L"stale-dropping helper must not be used");
			Assert::IsTrue(allSources.find("FreshLatencyGaugeSamples") == std::string::npos, L"stale filter must not be used");
			for (const std::string& name : windowNames)
				Assert::IsTrue(allSources.find(name) != std::string::npos, LatencyWide(name + " is not used by any soak phase").c_str());
		}

		// R5-M1: pins the BODY of SoakCommon::RequireStallFreeLatencyWindow. A source rule, not a call: the helper lives in
		// VirtualHdmiSoakCommon.h (renderer/Logger dependencies, compiled into the GPU soak TU) and its failure path is a
		// CppUnitTest Assert, which records the failure in the framework before unwinding, so a CPU test cannot catch it
		// and still pass. The const-reference signature plus `return samples;` is the source form of "returns the caller's
		// own object". Negative controls: each forbidden edit applied to the REAL body text must be rejected.
		TEST_METHOD(StallFreeLatencyWindowBodyAssertsAndNeverFilters)
		{
			const StallFreeWindowSource real = ExtractStallFreeWindowSource(ReadHarnessSource("VirtualHdmiSoakCommon.h"));
			Assert::IsFalse(real.body.empty(), L"RequireStallFreeLatencyWindow body not found in VirtualHdmiSoakCommon.h");
			const std::string defect = StallFreeWindowDefect(real);
			Assert::IsTrue(defect.empty(), LatencyWide("RequireStallFreeLatencyWindow: " + defect + "\nbody:" + real.body).c_str());

			const std::string assertStmt = "Assert::IsTrue(v.Passed(), WideOf(v.message).c_str());";
			Assert::IsTrue(real.body.find(assertStmt) != std::string::npos, L"premise: mutations below edit the real Assert");
			struct Mutation { const char* what; StallFreeWindowSource src; };
			const std::vector<Mutation> mutations = {
				{ "log only, Assert removed", { real.signature, ReplaceOnce(real.body, assertStmt, "") } },
				{ "Assert skipped on a stall", { real.signature, ReplaceOnce(real.body, assertStmt,
					"if (v.kind != SoakInvariants::LatencyGaugeVerdictKind::Stall)\n\t\t\t" + assertStmt) } },
				{ "Assert weakened", { real.signature, ReplaceOnce(real.body, "Assert::IsTrue(v.Passed(),",
					"Assert::IsTrue(v.Passed() || v.freshCount > 0u,") } },
				{ "returns a filtered subset", { real.signature, ReplaceOnce(real.body, "return samples;",
					"return SoakInvariants::FreshLatencyGaugeSamples(samples);") } },
				{ "filters before returning", { real.signature, ReplaceOnce(real.body, "return samples;",
					"static std::vector<LatencySample> kept;\n\t\tfor (const LatencySample& s : samples)\n\t\t\tif (s.fresh)\n"
					"\t\t\t\tkept.push_back(s);\n\t\treturn kept;") } },
				{ "early return before the Assert", { real.signature, ReplaceOnce(real.body, assertStmt,
					"if (v.kind == SoakInvariants::LatencyGaugeVerdictKind::Stall)\n\t\t\treturn samples;\n\t\t" + assertStmt) } },
				{ "verdict over another window", { real.signature, ReplaceOnce(real.body, "EvaluateLatencyWindow(samples,",
					"EvaluateLatencyWindow(std::vector<LatencySample>{},") } },
				{ "returns by value", { ReplaceOnce(real.signature, "inline const std::vector<LatencySample>& Require",
					"inline std::vector<LatencySample> Require"), real.body } },
			};
			for (const Mutation& m : mutations)
			{
				Assert::IsTrue(m.src.body != real.body || m.src.signature != real.signature,
					LatencyWide(std::string("mutation did not apply: ") + m.what).c_str());
				Assert::IsFalse(StallFreeWindowDefect(m.src).empty(),
					LatencyWide(std::string("negative control accepted: ") + m.what).c_str());
			}
		}

		// TD-13: Verify ScanLegLog detects production "dither need" headings (single-entry, multi-entry after "; ",
		// and "Fallbacks cleared") instead of the dead "dither_need" substring.
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedFallbackFlapDetectorCountsEngageAndClearTransitions)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedFallbackFlapDetectorCountsEngageAndClearTransitions)
		{
			const FallbackCatalog::Decision ditherDec = FallbackCatalog::DitherNeed(true, "dither shader missing");
			Assert::IsTrue(ditherDec.engaged, L"DitherNeed(true, ...) must produce an engaged decision");
			Assert::AreEqual(std::string("dither need"), ditherDec.id, L"production fallback ID uses a space");

			FallbackStatus::Entry ditherEntry{ ditherDec.id, ditherDec.reason };
			FallbackStatus::Entry otherEntry{ "output scaling", "libplacebo main scaler alone" };

			const std::string unrelatedHeading = FallbackStatus::Format({ otherEntry });
			const std::string singleHeading = FallbackStatus::Format({ ditherEntry });
			const std::string multiHeading = FallbackStatus::Format({ otherEntry, ditherEntry });
			const std::string clearedLine = "Fallbacks cleared";

			// Unrelated fallbacks: 0 transitions.
			const SoakCommon::LegLogScan unrelatedScan = SoakCommon::ScanLegLog({ unrelatedHeading, clearedLine }, 0);
			Assert::AreEqual(0, unrelatedScan.exactTokens.ditherNeedFallbackTransitions,
				L"unrelated fallback headings must record 0 dither-need transitions");

			// Steady single engage (repeated without clearing): 1 transition.
			const SoakCommon::LegLogScan steadyScan = SoakCommon::ScanLegLog({ singleHeading, multiHeading }, 0);
			Assert::AreEqual(1, steadyScan.exactTokens.ditherNeedFallbackTransitions,
				L"steady dither-need engagement across single and multi-entry headings must record 1 transition");

			// Same-input negative control: 3 engage/clear flap cycles = 6 transitions.
			const std::vector<std::string> flapLog = {
				singleHeading,
				clearedLine,
				multiHeading,
				unrelatedHeading,
				singleHeading,
				clearedLine,
			};
			const SoakCommon::LegLogScan flapScan = SoakCommon::ScanLegLog(flapLog, 0);
			Assert::AreEqual(6, flapScan.exactTokens.ditherNeedFallbackTransitions,
				L"3 engage/clear flap cycles must record 6 dither-need transitions");
		}

		// TD-14: Verify ComputeLegPresented requires real GPU progress when allowOccluded is true.
		BEGIN_TEST_METHOD_ATTRIBUTE(ComputeLegPresentedRequiresRenderProgressWhenOccluded)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ComputeLegPresentedRequiresRenderProgressWhenOccluded)
		{
			// Direct live presentation passes regardless of occluded flag.
			Assert::IsTrue(SoakCommon::ComputeLegPresented(true, false, 0, 0),
				L"HasPresentedLiveFrame() == true must always report presented");
			// Occluded positive control: GPU rendered frames and frames were submitted.
			Assert::IsTrue(SoakCommon::ComputeLegPresented(false, true, 12, 120),
				L"occluded leg with real GPU progress (seq=12, sent=120) must report presented");
			// Same-flag broken-renderer negative controls: zero GPU seq or zero submitted frames must fail.
			Assert::IsFalse(SoakCommon::ComputeLegPresented(false, true, 0, 120),
				L"occluded leg with finalGpuSourceSeq == 0 must NOT report presented");
			Assert::IsFalse(SoakCommon::ComputeLegPresented(false, true, 0, 0),
				L"occluded leg with zero GPU progress and zero submitted frames must NOT report presented");
			Assert::IsFalse(SoakCommon::ComputeLegPresented(false, true, 12, 0),
				L"occluded leg with zero submitted frames must NOT report presented");
			Assert::IsFalse(SoakCommon::ComputeLegPresented(false, false, 12, 120),
				L"non-occluded leg with HasPresentedLiveFrame() == false must NOT report presented");
		}
	};
}
