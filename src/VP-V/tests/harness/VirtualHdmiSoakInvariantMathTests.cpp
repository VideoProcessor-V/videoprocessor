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
#include <VP-V/tests/harness/VirtualHdmiSoakInvariants.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <set>
#include <string>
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
			Assert::IsTrue(gm.sigmaCb > 1.0 && gm.sigmaCr > 1.0, L"High-pass grain estimator must recover synthetic chroma grain");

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
			const std::string cfgPath = std::string(tempDir) + "vp-soak-schema-cpu-" +
				std::to_string(GetCurrentProcessId()) + ".cfg";
			struct CleanupGuard {
				std::string p;
				~CleanupGuard() { DeleteFileA(p.c_str()); }
			} cleanup{ cfgPath };

			auto validateText = [&](const std::string& text, std::string& outErr) -> bool {
				{
					std::ofstream out(cfgPath, std::ios::trunc);
					out << text;
				}
				ConfigFile cfg;
				if (!cfg.Load(cfgPath))
				{
					outErr = "ConfigFile::Load failed";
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
	};
}
