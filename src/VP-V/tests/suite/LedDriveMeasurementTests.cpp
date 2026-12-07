#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_measure/LedLookahead.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>
#include <VP-V/modules/drive/led_measure/ReadbackRing.h>

#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/LedDriveTestSupport.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <random>
#include <thread>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace LedDrive;

namespace
{
	// A uniform picture at `code`, with `brightBlocks` of the blocks at `bright`.
	RawMeasurement Uniform(double code, uint32_t blocks = 1000, uint32_t brightBlocks = 0,
		int bright = 235)
	{
		RawMeasurement raw{};
		const uint32_t plain = blocks - brightBlocks;
		raw.histogram[static_cast<int>(code)] += plain;
		raw.histogram[bright] += brightBlocks;
		raw.blocks = blocks;
		raw.sum = static_cast<uint32_t>(code * SUM_SCALE * plain + bright * SUM_SCALE * brightBlocks);
		raw.maximum = static_cast<uint32_t>((brightBlocks > 0 ? bright : code) * SUM_SCALE);
		return raw;
	}

	// Bug hunt 2: a limited-range 10-bit P010 frame (luma codes 64-940) for
	// the raw-frame measurement; code(x, y) gives the 8-bit-equivalent
	// limited code (16-235) of each pixel.
	struct P010Frame
	{
		std::vector<uint16_t> planes;
		VpvAnalysisLumaSource luma;
		template <typename Code>
		P010Frame(int width, int height, Code code)
		{
			planes.assign(static_cast<size_t>(width) * height * 3 / 2, static_cast<uint16_t>(512 << 6));
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < width; ++x)
				{
					const double y10 = 64.0 + (code(x, y) - 16.0) * 876.0 / 219.0;
					planes[static_cast<size_t>(y) * width + x] = static_cast<uint16_t>(std::lround(y10) << 6);
				}
			luma.data = reinterpret_cast<const uint8_t*>(planes.data());
			luma.dataBytes = planes.size() * 2;
			luma.width = width;
			luma.height = height;
			luma.rowBytes = luma.chromaRowBytes = static_cast<size_t>(width) * 2;
			luma.format = AnalysisLumaFormat::P010;
			luma.encoding = VideoFrameEncoding::V210;
			luma.colorspace = ColorSpace::REC_709;
		}
	};

	RawMeasurement MeasureP010(const P010Frame& frame, const RawMeasureOptions& options)
	{
		RawMeasurement raw;
		const QueuedFrameStatistics::PictureRect rect{ 0, 0, frame.luma.width, frame.luma.height };
		Assert::IsTrue(MeasureRawFrame(frame.luma, rect, IdentityRawTransfer(), raw, -1, &options));
		return raw;
	}

	double Peak(const RawMeasurement& raw) { return static_cast<double>(raw.maximum) / SUM_SCALE; }
	double Apl(const RawMeasurement& raw) { return static_cast<double>(raw.sum) / SUM_SCALE / raw.blocks; }

	bool WaitFor(const std::function<bool()>& condition, int timeoutMs = 10000)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
		while (std::chrono::steady_clock::now() < deadline)
		{
			if (condition()) return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return condition();
	}

	LedDriveConfig FastScript()
	{
		LedDriveConfig config;
		config.enabled = true;
		config.mode = Mode::Script;
		config.tickMs = 50;
		// script_pacing (the default) with near-zero screenshot and echo
		// times: the paced loop runs, quiet loops in 10 ms.
		config.scriptMeasureMs = 10;
		config.scriptEchoMs = 0;
		return config;
	}

	ProjectorConfig FastProjector()
	{
		ProjectorConfig config;
		config.protocol = "barco_ascii";
		config.ackTimeoutMs = 60;
		config.minCommandGapMs = 0;
		config.readBack = true;
		return config;
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(LedDriveMeasurementTests)
	{
	public:
		TEST_METHOD(MeasurementFollowsTheTrustedActivePicture)
		{
			// Scope picture inside a 1920x1080 16:9 raster, all of it displayed.
			const auto scope = ActivePictureRect(true, 0, 138, 1920, 942, 0, 0, 1920, 1080);
			Assert::AreEqual(0.0, scope.x0, 1e-9);
			Assert::AreEqual(1.0, scope.x1, 1e-9);
			Assert::AreEqual(138.0 / 1080.0, scope.y0, 1e-9);
			Assert::AreEqual(942.0 / 1080.0, scope.y1, 1e-9);
			// Relative to a displayed crop.
			const auto cropped = ActivePictureRect(true, 240, 0, 1680, 1080, 240, 0, 1680, 1080);
			Assert::AreEqual(0.0, cropped.x0, 1e-9);
			Assert::AreEqual(1.0, cropped.x1, 1e-9);
			// No trusted picture, or a sliver: measure everything.
			for (const auto rect : { ActivePictureRect(false, 0, 138, 1920, 942, 0, 0, 1920, 1080),
				ActivePictureRect(true, 0, 500, 1920, 520, 0, 0, 1920, 1080),
				ActivePictureRect(true, 0, 0, 0, 0, 0, 0, 1920, 1080) })
			{
				Assert::AreEqual(0.0, rect.x0, 1e-9);
				Assert::AreEqual(1.0, rect.y1, 1e-9);
			}
		}

		TEST_METHOD(StatisticsAreInTheScriptsCodeUnits)
		{
			StatsBuilder builder{ LedDriveConfig() };
			const FrameStats grey = builder.Build(Uniform(60.0));
			Assert::AreEqual(60.0, grey.apl, 1e-9);
			Assert::AreEqual(60.0, grey.highlight, 1e-9);
			Assert::AreEqual(0.0, grey.highlightArea, 1e-9);
			Assert::AreEqual(1000u, grey.blocks);

			// 1% of blocks at white: above the 99.5th percentile, so the highlight
			// statistic sees them; 0.2% would not.
			const FrameStats lamp = builder.Build(Uniform(30.0, 1000, 10));
			Assert::AreEqual(235.0, lamp.highlight, 1e-9);
			Assert::AreEqual(0.01, lamp.highlightArea, 1e-9);
			Assert::AreEqual((30.0 * 990 + 235.0 * 10) / 1000.0, lamp.apl, 1e-6);
			const FrameStats speck = builder.Build(Uniform(30.0, 1000, 2));
			Assert::AreEqual(30.0, speck.highlight, 1e-9);
			Assert::AreEqual(235.0, speck.maximum, 1e-9,
				L"A 0.2% lamp is missed by the percentile but is the block maximum (script mode)");

			uint32_t histogram[256] = {};
			histogram[16] = 500;
			histogram[100] = 495;
			histogram[200] = 5;
			Assert::AreEqual(100.0, HistogramPercentile(histogram, 1000, 99.5), 1e-9);
			Assert::AreEqual(200.0, HistogramPercentile(histogram, 1000, 99.6), 1e-9);
			Assert::AreEqual(16.0, HistogramPercentile(histogram, 0, 99.5), 1e-9);
		}

		// FIX-LED-CUT-U7: the cut is the shared U7 scene judge's verdict for the frame's source sequence, whatever the block change
		// (the private mean-difference > cut_threshold law is deleted); fades are still steady APL declines measured here.
		TEST_METHOD(CutsAreTheSharedSceneVerdictAndFadesAreSteadyDeclines)
		{
			LedDriveConfig config;
			StatsBuilder builder(config);
			SceneVerdicts verdicts;
			verdicts.Cut(3).Cut(5);
			builder.SetSceneReader(verdicts.Reader());
			Assert::IsFalse(builder.Build(Uniform(100.0), 0.0, 0.0, 1).cut, L"No previous frame: the judge says no cut");
			Assert::IsFalse(builder.Build(Uniform(110.0), 0.0, 0.0, 2).cut, L"The judge says no cut: no cut");
			Assert::IsTrue(builder.Build(Uniform(30.0), 0.0, 0.0, 3).cut, L"The judge says cut: a cut");
			Assert::AreEqual<uint64_t>(3, builder.SceneFromRecord(), L"Every frame's cut came from the shared judge");
			// Independent of the block change: an 80-code change the judge calls no cut is no cut, a 10-code change it calls a
			// cut is a cut (the old law would have said the opposite of both).
			Assert::IsFalse(builder.Build(Uniform(110.0), 0.0, 0.0, 4).cut, L"80 codes, judge no cut: no cut");
			Assert::IsTrue(builder.Build(Uniform(100.0), 0.0, 0.0, 5).cut, L"10 codes, judge cut: a cut");
			Assert::AreEqual<uint64_t>(0, builder.SceneMissing(), L"No frame without a verdict");
			Assert::IsTrue(builder.LastSceneFromRecord());

			// O#2 L1: fade is also the shared U7 verdict (private APL-slope fade detection is deleted).
			for (double fps : { 24.0, 60.0 })
			{
				const double step = 1000.0 / fps;
				const int frames = static_cast<int>(std::ceil(config.fadeMs / step - 1e-9));
				StatsBuilder fading(config);
				SceneVerdicts fadeVerdicts;
				const uint64_t fadeSeq = static_cast<uint64_t>(frames + 1);
				fadeVerdicts.Fade(fadeSeq, 0.75f);
				fading.SetSceneVerdictReader(fadeVerdicts.VerdictReader());
				double apl = 120.0;
				FrameStats stats;
				for (int frame = 0; frame < frames; ++frame)
				{
					stats = fading.Build(Uniform(apl), frame * step, step, static_cast<uint64_t>(frame + 1));
					Assert::IsFalse(stats.fade, L"Private APL decline without U7 fade must not set stats.fade");
					apl -= 2.0 * 24.0 / fps;   // 48 APL per second (would have tripped the deleted private detector)
				}
				stats = fading.Build(Uniform(apl), frames * step, step, fadeSeq);
				Assert::IsTrue(stats.fade, L"Shared U7 fade verdict sets stats.fade");
				Assert::AreEqual(0.75f, stats.fadeKeep, 1e-6f, L"Shared U7 fadeKeep propagates to FrameStats");
				stats = fading.Build(Uniform(apl), (frames + 1) * step, step, fadeSeq + 1);
				Assert::IsFalse(stats.fade, L"A non-fade U7 verdict ends the fade");

				StatsBuilder slow(config);
				SceneVerdicts driftVerdicts;
				slow.SetSceneVerdictReader(driftVerdicts.VerdictReader());
				apl = 120.0;
				for (int frame = 0; frame <= frames + 2; ++frame)
				{
					stats = slow.Build(Uniform(apl), frame * step, step, static_cast<uint64_t>(frame + 1));
					apl -= 6.0 / fps;   // 6 APL per second: drift, U7 fade=false
				}
				Assert::IsFalse(stats.fade, L"Drift without U7 fade is not a fade");
			}
		}

		// Bug hunt 31 (hard-coded rates): fade_frames / fade_min_step are SOURCE frames, converted at
		// the measured source period, not at a fixed 24 Hz. Unmeasured: the 24p values as before.
		// Without the frame keys nothing changes.
		TEST_METHOD(FrameBasedFadeKeysFollowTheMeasuredRate)
		{
			LedDriveConfig config;
			config.fadeFrames = 6;
			config.fadeMinStepPerFrame = 0.5;
			config.fadeMs = 250;          // what the reader stores for an unmeasured source (6 at 24p)
			config.fadeMinSlope = 12.0;
			Assert::AreEqual(250.0, config.EffectiveFadeMs(0.0), 1e-9, L"unmeasured: as before");
			Assert::AreEqual(12.0, config.EffectiveFadeMinSlope(0.0), 1e-9);
			Assert::AreEqual(6000.0 / 24.0, config.EffectiveFadeMs(1000.0 / 24.0), 1e-9, L"24p: identical");
			Assert::AreEqual(12.0, config.EffectiveFadeMinSlope(1000.0 / 24.0), 1e-9);
			Assert::AreEqual(100.0, config.EffectiveFadeMs(1000.0 / 60.0), 1e-9, L"60p: six frames are 100 ms");
			Assert::AreEqual(30.0, config.EffectiveFadeMinSlope(1000.0 / 60.0), 1e-9);
			LedDriveConfig timed;
			Assert::AreEqual(static_cast<double>(timed.fadeMs), timed.EffectiveFadeMs(1000.0 / 60.0), 1e-9, L"no frame keys: fade_ms");
			Assert::AreEqual(timed.fadeMinSlope, timed.EffectiveFadeMinSlope(1000.0 / 60.0), 1e-9);

			// O#2 L1: StatsBuilder consumes the shared U7 fade verdict rather than private APL decline.
			const double step = 1000.0 / 60.0;
			StatsBuilder fading(config);
			SceneVerdicts fadeVerdicts;
			fadeVerdicts.Fade(7);
			fading.SetSceneVerdictReader(fadeVerdicts.VerdictReader());
			double apl = 120.0;
			FrameStats stats;
			for (int frame = 0; frame < 6; ++frame)
			{
				stats = fading.Build(Uniform(apl), frame * step, step, static_cast<uint64_t>(frame + 1));
				Assert::IsFalse(stats.fade);
				apl -= 1.0;   // 60 APL per second without U7 fade: stays false
			}
			stats = fading.Build(Uniform(apl), 6 * step, step, 7);
			Assert::IsTrue(stats.fade, L"shared U7 fade verdict at frame 7");
		}

		// Step 7b: script mode is the script - real LPW1 and CNTR, VP's picture
		// untouched (script_smoothing off), CNTR 50 at start and exit.
		TEST_METHOD(ScriptModeSendsTheScriptsLightAndContrast)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->contrast = 50;
			{
				TestClock clock;
				LedDriveModule module(FastProjector(), FastScript(),
					[projector] { return std::make_unique<FakePort>(projector); }, clock);
				Bind(clock, module, projector);
				module.Start();
				Assert::IsTrue(WaitFor([&] { return module.DrivingProjector(); }));
				Assert::IsTrue(WaitFor([&]
					{
						const auto writes = projector->Writes();
						return projector->light == 255 &&
							std::find(writes.begin(), writes.end(), std::string(":CNTR50\r")) != writes.end();
					}), L"LPW1 255 and CNTR 50 at start (even though the projector was at 50), as the script did");
				for (int frame = 0; frame < 5; ++frame)
				{
					module.SubmitMeasurement(Uniform(10.0));
					module.BeginFrame(static_cast<uint64_t>(frame + 1));
					Assert::IsTrue(clock.Run(1000.0 / 60.0, 5.0));
				}
				Assert::IsTrue(clock.RunUntil([&] { return projector->light < 240; }), L"Dark scene dims the LED");
				Assert::IsTrue(clock.RunUntil([&] { return projector->contrast > 51; }, 5000),
					L"Dark scene raises the projector's real CNTR");
				module.BeginFrame(6);
				Assert::IsFalse(module.CurrentGain().active, L"script_smoothing off: VP's picture untouched");
				Assert::AreEqual(1.0, module.CurrentGain().gain, 1e-12);
			}
			Assert::AreEqual(120, projector->light, L"Stopping restores pre-VP light (SCO-D-6)");
			Assert::AreEqual(50, projector->contrast, L"and the contrast to 50");
		}

		// Audit stage7-step7ab, Should fix 6: a live switch from script to
		// compensate puts CNTR back to 50 before compensate does anything; the
		// rest of the script's tick is not sent.
		TEST_METHOD(SwitchFromScriptToCompensateResetsContrastFirst)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->contrast = 50;
			const ProjectorConfig port = FastProjector();
			TestClock clock;
			LedDriveModule module(port, FastScript(),
				[projector] { return std::make_unique<FakePort>(projector); }, clock);
			module.SetSceneReaderForTesting(NoSceneCuts());   // FIX-LED-CUT-U7: the U7 verdict per sequence (uniform frames: no cut)
			Bind(clock, module, projector);
			module.Start();
			Assert::IsTrue(WaitFor([&] { return module.DrivingProjector() && projector->light == 255; }));
			for (int frame = 0; frame < 5; ++frame)
				module.SubmitMeasurement(Uniform(10.0));
			Assert::IsTrue(clock.RunUntil([&] { return projector->contrast >= 53; }, 5000), L"the script raised CNTR");

			LedDriveConfig compensate = FastScript();
			compensate.mode = Mode::Compensate;
			const size_t before = projector->Writes().size();
			Assert::IsTrue(module.Reconfigure(port, compensate));
			auto resetSeen = [&]
			{
				const auto writes = projector->Writes();
				return std::find(writes.begin() + static_cast<std::ptrdiff_t>(std::min(before, writes.size())),
					writes.end(), std::string(":CNTR50\r")) != writes.end();
			};
			bool compensated = false;
			for (uint64_t frame = 1; frame <= 200 && !compensated; ++frame)
			{
				module.SubmitMeasurement(Uniform(10.0), frame);
				const bool reset = resetSeen();
				const CompensationGain gain = module.BeginFrame(frame);
				if (!reset)
					Assert::IsFalse(gain.active, L"compensate touched the picture before CNTR was back at 50");
				compensated = reset && gain.active;
				Assert::IsTrue(clock.Run(10.0, 5.0));
			}
			Assert::IsTrue(compensated, L"compensate starts once CNTR is back at 50");
			const auto writes = projector->Writes();
			const auto reset = std::find(writes.begin() + static_cast<std::ptrdiff_t>(before), writes.end(),
				std::string(":CNTR50\r"));
			Assert::IsTrue(reset != writes.end());
			Assert::IsTrue(reset - (writes.begin() + static_cast<std::ptrdiff_t>(before)) <= 1,
				L"at most the command already in flight goes out before the reset");
			Assert::AreEqual(50, projector->contrast);
			module.Stop();
		}

		TEST_METHOD(ScriptSmoothingBridgesTheRealContrastSteps)
		{
			auto projector = std::make_shared<FakeProjector>();
			LedDriveConfig config = FastScript();
			config.scriptSmoothing = true;
			{
				TestClock clock;
				LedDriveModule module(FastProjector(), config,
					[projector] { return std::make_unique<FakePort>(projector); }, clock);
				Bind(clock, module, projector);
				module.Start();
				Assert::IsTrue(WaitFor([&] { return module.DrivingProjector() && projector->light == 255; }));
				module.SubmitMeasurement(Uniform(10.0));
				bool bridged = false;
				// Frames every 4 ms on the clock, for up to 5 s.
				for (uint64_t frame = 1; frame <= 1250 && projector->contrast < 54; ++frame)
				{
					module.SubmitMeasurement(Uniform(10.0));
					const CompensationGain gain = module.BeginFrame(frame);
					Assert::IsTrue(clock.Run(4.0, 4.0));
					if (!gain.active) continue;
					Assert::IsTrue(gain.domain == GainDomain::Encoded);
					Assert::IsTrue(gain.gain <= 1.0 + 1e-12, L"Never brighter than the projector's own CNTR");
					bridged = bridged || gain.gain < 1.0 - 1e-6;
				}
				Assert::IsTrue(projector->contrast >= 54, L"The script raised the real CNTR");
				Assert::IsTrue(bridged, L"VP's gain bridged the steps");
			}
			Assert::AreEqual(50, projector->contrast);
		}

		TEST_METHOD(LogOnlyNeverOpensAPortOrTouchesThePicture)
		{
			int ports = 0;
			LedDriveConfig config = FastScript();
			config.mode = Mode::LogOnly;
			TestClock clock;
			LedDriveModule module(FastProjector(), config,
				[&ports] { ++ports; return std::unique_ptr<ISerialPort>(); }, clock);
			module.Start();
			for (int frame = 0; frame < 5; ++frame)
				module.SubmitMeasurement(Uniform(10.0));
			Assert::IsTrue(clock.RunUntil([&] { return module.Ticks() >= 5; }));
			Assert::IsFalse(module.DrivingProjector());
			Assert::IsFalse(module.CurrentGain().active);
			Assert::AreEqual(1.0, module.CurrentGain().gain, 1e-12);
			Assert::IsTrue(module.ProjectorStatus().lastLight < 255, L"The dry run still logs the levels");
			module.Stop();
			Assert::AreEqual(0, ports);
		}

		// ---- Bug hunt 2 (owner 2026-10-17): the peak from every pixel, the picture only ----

		// The script's box: screen / 854 x screen / 480 at any resolution, tiling
		// the measured picture exactly, never under a pixel.
		TEST_METHOD(PeakBoxesAreTheScriptsShareOfTheScreen)
		{
			const PeakGrid uhd = AreaPeakGrid(3840, 2160, 3840, 2160);
			Assert::AreEqual(854, uhd.boxesX);
			Assert::AreEqual(480, uhd.boxesY);
			Assert::AreEqual(3840.0 / 854.0, uhd.boxW, 1e-9);
			Assert::AreEqual(4.5, uhd.boxH, 1e-9);
			const PeakGrid hd = AreaPeakGrid(1920, 1080, 1920, 1080);
			Assert::AreEqual(854, hd.boxesX);
			Assert::AreEqual(480, hd.boxesY);
			// A scope picture on a 16:9 screen: the same box, fewer rows.
			const PeakGrid scope = AreaPeakGrid(3840, 1608, 3840, 2160);
			Assert::AreEqual(854, scope.boxesX);
			Assert::AreEqual(357, scope.boxesY);
			Assert::AreEqual(1608.0 / 357.0, scope.boxH, 1e-9);
			// A picture half the screen wide has half the boxes.
			const PeakGrid half = AreaPeakGrid(1920, 1080, 3840, 2160);
			Assert::AreEqual(427, half.boxesX);
			Assert::AreEqual(240, half.boxesY);
			// Below the script's resolution a box is one pixel.
			const PeakGrid tiny = AreaPeakGrid(64, 64, 64, 64);
			Assert::AreEqual(64, tiny.boxesX);
			Assert::AreEqual(1.0, tiny.boxW, 1e-9);
		}

		// The area mean is cv2 INTER_AREA's: fractional pixels at a box's edge
		// count by their share.
		TEST_METHOD(PeakIsTheMaximumOfAnAreaAveragedDownscale)
		{
			// Five pixels, boxes of 2.5: box 0 = (0 + 1 + 0.5 x 0) / 2.5 = 0.4.
			const double row[5] = { 0.0, 1.0, 0.0, 0.0, 0.0 };
			auto value = [&](int x, int, double& v) { v = row[x]; return true; };
			const double peak = AreaAveragedMaximum(value, 0, 0, 5, 1, 2.5 * SCRIPT_PEAK_GRID_W, SCRIPT_PEAK_GRID_H);
			Assert::AreEqual(16.0 + 219.0 * 0.4, peak, 1e-9);
			// The middle pixel is shared: (0.5 x 1 + 2 x 0.25) / 2.5 for a 0.25 neighbour.
			const double shared[5] = { 0.0, 0.0, 1.0, 0.25, 0.25 };
			auto sharedValue = [&](int x, int, double& v) { v = shared[x]; return true; };
			Assert::AreEqual(16.0 + 219.0 * (0.5 + 0.5) / 2.5,
				AreaAveragedMaximum(sharedValue, 0, 0, 5, 1, 2.5 * SCRIPT_PEAK_GRID_W, SCRIPT_PEAK_GRID_H), 1e-9);
			// Nothing to measure.
			Assert::AreEqual(-1.0, AreaAveragedMaximum(value, 0, 0, 0, 1, 1.0, 1.0));
		}

		// A small specular between the old sample points: the sparse grid
		// (one 3x3 block every 20 pixels at 1920 wide) misses it; with every
		// pixel counting it is the peak, at its area mean.
		TEST_METHOD(FullCoveragePeakFindsASpecularBetweenTheSamplePoints)
		{
			// Dark picture (code 40), a 6x6 white specular at 8..13 - the first
			// block reads 0..2, the next starts at 20.
			const P010Frame frame(1920, 1080, [](int x, int y)
				{ return x >= 8 && x < 14 && y >= 8 && y < 14 ? 235.0 : 40.0; });
			RawMeasureOptions sparse;
			sparse.peakFullCoverage = false;
			const RawMeasurement before = MeasureP010(frame, sparse);
			Assert::AreEqual(40.0, Peak(before), 0.1, L"The sparse grid misses the specular");
			RawMeasureOptions full;   // the default: on, every pixel
			const RawMeasurement after = MeasureP010(frame, full);
			Assert::IsTrue(Peak(after) >= 215.0, (L"The specular is the script's highlight: " +
				std::to_wstring(Peak(after))).c_str());
			// The script's own number: the 2.25-pixel boxes inside the specular are white.
			Assert::AreEqual(235.0, Peak(after), 0.5);
			// Only the peak changes: APL and the blocks are the sparse grid's.
			Assert::AreEqual(before.sum, after.sum);
			Assert::AreEqual(before.blocks, after.blocks);
			// Through the statistics, the script's highlight test sees it.
			LedDriveConfig config;
			config.mode = Mode::Script;
			StatsBuilder builder(config);
			Assert::IsTrue(builder.Build(after).maximum >= config.scriptHighlightCode);
			// At 4K every pixel counts too: a 5x5 specular (boxes of 4.5 pixels)
			// is the peak, at the script's own area mean.
			auto speck = [](int x, int y) { return x >= 1203 && x < 1208 && y >= 701 && y < 706 ? 235.0 : 40.0; };
			const P010Frame uhd(3840, 2160, speck);
			const double uhdPeak = Peak(MeasureP010(uhd, RawMeasureOptions()));
			auto value = [&](int x, int y, double& v) { v = (speck(x, y) - 16.0) / 219.0; return true; };
			const double script = AreaAveragedMaximum(value, 0, 0, 3840, 2160, 3840, 2160);
			Assert::IsTrue(script > 140.0, std::to_wstring(script).c_str());
			Assert::AreEqual(script, uhdPeak, 0.25, L"The look-ahead finds a 5-pixel specular at 4K");
		}

		// The scale is unchanged: the peak is in the same limited-range codes as
		// the APL (madVR's limited levels in Windows' full range: the script's
		// screenshot read the same numbers).
		TEST_METHOD(FullCoveragePeakKeepsTheBrightnessScale)
		{
			const P010Frame grey(960, 540, [](int, int) { return 125.5; });
			RawMeasureOptions full;
			RawMeasureOptions sparse;
			sparse.peakFullCoverage = false;
			const RawMeasurement a = MeasureP010(grey, full), b = MeasureP010(grey, sparse);
			// (Within the raw transfer table's step: 125.5 reads entry 512 of 1024.)
			Assert::AreEqual(125.5, Peak(a), 0.25);
			Assert::AreEqual(Peak(b), Peak(a), 0.01);
			Assert::AreEqual(Apl(a), Peak(a), 0.01);
			StatsBuilder builder{ LedDriveConfig() };
			Assert::AreEqual(Peak(a), builder.Build(a).maximum, 1e-9);
		}

		// Hunt 2 (look-ahead cost): the row-at-a-time peak (FullCoveragePeak) is
		// AreaAveragedMaximum at every pixel through the same per-pixel mapping,
		// for every format the row reader decodes, odd sizes and rectangles,
		// screens other than the frame, masks, and full and limited range.
		TEST_METHOD(FullCoveragePeakMatchesTheReferenceAtEveryPixel)
		{
			std::mt19937 random(20261017);
			RawTransfer transfer(RAW_TRANSFER_SIZE);
			for (int i = 0; i < RAW_TRANSFER_SIZE; ++i)
				transfer[i] = static_cast<float>(std::pow(i / 1023.0, 1.7) * 1.02 - 0.01);   // past both ends
			struct Case { AnalysisLumaFormat format; VideoFrameEncoding encoding; bool fullRange; uint8_t align; };
			const Case cases[] = {
				{ AnalysisLumaFormat::P010, VideoFrameEncoding::V210, false, 0 },
				{ AnalysisLumaFormat::P010, VideoFrameEncoding::V210, true, 0 },
				{ AnalysisLumaFormat::P210, VideoFrameEncoding::V210, false, 0 },
				{ AnalysisLumaFormat::P210, VideoFrameEncoding::V210, true, 0 },
				{ AnalysisLumaFormat::DecodedDolbyVision422, VideoFrameEncoding::V210, true, 0 },
				{ AnalysisLumaFormat::NativeYuv422, VideoFrameEncoding::UYVY, false, 0 },
				{ AnalysisLumaFormat::NativeYuv422, VideoFrameEncoding::HDYC, true, 0 },
				{ AnalysisLumaFormat::NativeYuv422, VideoFrameEncoding::V210, false, 0 },
				{ AnalysisLumaFormat::NativeRgb, VideoFrameEncoding::R210, false, 0 },
				{ AnalysisLumaFormat::NativeRgb, VideoFrameEncoding::BGRA_8BIT, false, 0 },
				{ AnalysisLumaFormat::NativeRgb, VideoFrameEncoding::ARGB_8BIT, false, 0 },
				{ AnalysisLumaFormat::NativeRgb, VideoFrameEncoding::R10b, false, 0 },
				{ AnalysisLumaFormat::NativeRgb, VideoFrameEncoding::R10l, false, 0 },
				{ AnalysisLumaFormat::NativeRgb, VideoFrameEncoding::R12B, false, 0 },
				{ AnalysisLumaFormat::NativeRgb, VideoFrameEncoding::R12L, false, 0 },
				{ AnalysisLumaFormat::SdrTunnelRgb, VideoFrameEncoding::R210, false, 1 },
				{ Vpv::AnalysisLuma::kPackedDolbyVision422, VideoFrameEncoding::R210, false, 2 },
			};
			struct Size { int width, height; double screenW, screenH; };
			const Size sizes[] = { { 64, 36, 0, 0 }, { 1000, 562, 0, 0 }, { 856, 482, 1920, 1080 },
				{ 2000, 1126, 3840, 2160 }, { 128, 72, 4000, 30 } };
			int checked = 0;
			for (const Case& c : cases)
				for (const Size& size : sizes)
				{
					VpvAnalysisLumaSource luma;
					luma.width = size.width;
					luma.height = size.height;
					luma.format = c.format;
					luma.encoding = c.encoding;
					// Each colour space's luma weights in turn.
					luma.colorspace = (checked / 3) % 3 == 0 ? ColorSpace::REC_709 :
						((checked / 3) % 3 == 1 ? ColorSpace::BT_2020 : ColorSpace::REC_601_625);
					luma.fullRangeYuv = c.fullRange;
					luma.rgbBitAlignment = c.align;
					size_t bytes = 0;
					switch (c.format)
					{
					case AnalysisLumaFormat::P010:
					case AnalysisLumaFormat::P210:
					case AnalysisLumaFormat::DecodedDolbyVision422:
						luma.rowBytes = luma.chromaRowBytes = static_cast<size_t>(size.width) * 2 + 64;
						bytes = luma.rowBytes * size.height * 2;
						break;
					case AnalysisLumaFormat::NativeYuv422:
						luma.rowBytes = c.encoding == VideoFrameEncoding::V210 ?
							(static_cast<size_t>(size.width) + 5) / 6 * 16 : static_cast<size_t>(size.width) * 2;
						bytes = luma.rowBytes * size.height;
						break;
					default:
						luma.rowBytes = c.encoding == VideoFrameEncoding::R12L || c.encoding == VideoFrameEncoding::R12B ?
							static_cast<size_t>(size.width) * 36 / 8 : static_cast<size_t>(size.width) * 4;
						bytes = luma.rowBytes * size.height;
						break;
					}
					std::vector<uint8_t> data(bytes);
					// Noise with bright patches of a few pixels (speculars).
					for (uint8_t& b : data) b = static_cast<uint8_t>(random() & 0x7f);
					for (int patch = 0; patch < 20; ++patch)
					{
						const size_t row = random() % size.height, at = random() % (luma.rowBytes - 32);
						for (int dy = 0; dy < 5 && row + dy < static_cast<size_t>(size.height); ++dy)
							std::memset(&data[(row + dy) * luma.rowBytes + at], 0xfe, 24);
					}
					luma.data = data.data();
					luma.dataBytes = data.size();
					Assert::IsTrue(luma.IsValid(), L"a valid frame");
					// The row reader is Sample()'s luma.
					std::vector<uint16_t> row(size.width);
					for (int y : { 0, size.height / 2 + 1, size.height - 1 })
					{
						Assert::IsTrue(luma.SampleLumaRow(0, y, size.width, row.data()));
						for (int x = 0; x < size.width; ++x)
						{
							AnalysisLumaSample sample;
							Assert::IsTrue(luma.Sample(x, y, sample));
							if (sample.luma != row[x])
								Assert::Fail((L"row reader differs, format " + std::to_wstring(static_cast<int>(c.format)) +
									L" at " + std::to_wstring(x) + L"," + std::to_wstring(y)).c_str());
						}
						if (const uint16_t* lanes = luma.LumaPlaneRow(y))
							for (int x = 0; x < size.width; ++x)
								Assert::AreEqual(static_cast<int>(row[x]), static_cast<int>(luma.PlaneLuma(lanes[x] >> 6)));
					}
					for (int trial = 0; trial < 3; ++trial)
					{
						const int range = trial - 1;
						const LumaValueTable table = PeakValueTable(luma, transfer, range);
						int left = 0, top = 0, right = size.width, bottom = size.height;
						if (trial > 0)
						{
							left = static_cast<int>(random() % 7);
							top = static_cast<int>(random() % 5);
							right = size.width - static_cast<int>(random() % 9);
							bottom = size.height - static_cast<int>(random() % 3);
						}
						PixelRect masks[MAX_MASK_RECTS];
						int maskCount = trial == 2 ? 3 : (trial == 1 ? 1 : 0);
						for (int m = 0; m < maskCount; ++m)
						{
							const double x0 = (random() % 1000) / 1000.0 * size.width - 3.3;
							const double y0 = (random() % 1000) / 1000.0 * size.height - 1.7;
							masks[m] = { x0, y0, x0 + 1.25 + (random() % 400) / 1000.0 * size.width,
								y0 + 0.75 + (random() % 300) / 1000.0 * size.height };
						}
						if (maskCount == 3) masks[2] = { masks[0].x0 + 2.5, masks[0].y0 + 0.5, masks[0].x1 + 9.0, masks[0].y1 };
						auto value = [&](int x, int y, double& v)
						{
							AnalysisLumaSample sample;
							if (!luma.Sample(x, y, sample)) return false;
							v = table[sample.luma];
							return true;
						};
						const double reference = AreaAveragedMaximum(value, left, top, right, bottom,
							size.screenW > 0 ? size.screenW : size.width, size.screenH > 0 ? size.screenH : size.height,
							masks, maskCount);
						const double fast = FullCoveragePeak(luma, left, top, right, bottom, table,
							size.screenW > 0 ? size.screenW : size.width, size.screenH > 0 ? size.screenH : size.height,
							masks, maskCount);
						const std::wstring message = std::wstring(L"format ") +
							std::to_wstring(static_cast<int>(c.format)) + L"/" + std::to_wstring(static_cast<int>(c.encoding)) +
							L" full " + std::to_wstring(c.fullRange) + L" " + std::to_wstring(size.width) + L"x" +
							std::to_wstring(size.height) + L" trial " + std::to_wstring(trial) + L": reference " +
							std::to_wstring(reference) + L", fast " + std::to_wstring(fast);
						Assert::AreEqual(reference, fast, 1e-3, message.c_str());
						Assert::IsTrue(reference > 16.0, message.c_str());
						++checked;
					}
				}
			Assert::AreEqual(static_cast<int>(std::size(cases) * std::size(sizes) * 3), checked);
			// A frame with every box masked has no peak, as the reference.
			const P010Frame frame(64, 36, [](int, int) { return 100.0; });
			const PixelRect all{ -1.0, -1.0, 100.0, 100.0 };
			Assert::AreEqual(-1.0, FullCoveragePeak(frame.luma, 0, 0, 64, 36,
				PeakValueTable(frame.luma, IdentityRawTransfer(), -1), 64, 36, &all, 1));
		}

		// The accumulator gives the reference with rows read in place (shift 6,
		// batched without copies) and decoded codes (shift 0, copied), with
		// masked rows.
		TEST_METHOD(AreaPeakAccumulatorMatchesTheReference)
		{
			std::mt19937 random(7);
			std::vector<float> table(1024);
			for (int i = 0; i < 1024; ++i) table[i] = static_cast<float>(std::pow(i / 1023.0, 2.2));
			struct Size { int width, height; double screenW, screenH; };
			for (const Size size : { Size{ 3840, 2160, 3840, 2160 }, Size{ 1237, 611, 1920, 1080 }, Size{ 37, 23, 37, 23 } })
				for (int shift : { 0, 6 })
				{
					std::vector<uint16_t> lanes(static_cast<size_t>(size.width) * size.height);
					for (uint16_t& lane : lanes) lane = static_cast<uint16_t>((random() % 1024) << shift);
					for (int s = 0; s < 30; ++s)   // small speculars
					{
						const int x0 = random() % (size.width - 5), y0 = random() % (size.height - 5);
						for (int y = y0; y < y0 + 5; ++y)
							for (int x = x0; x < x0 + 5; ++x) lanes[static_cast<size_t>(y) * size.width + x] = static_cast<uint16_t>(1023 << shift);
					}
					const PixelRect mask{ size.width * 0.2 + 0.3, size.height * 0.7 - 0.6, size.width * 0.8, size.height * 0.9 };
					for (int masked = 0; masked < 2; ++masked)
					{
						auto value = [&](int x, int y, double& v) { v = table[lanes[static_cast<size_t>(y) * size.width + x] >> shift]; return true; };
						const double reference = AreaAveragedMaximum(value, 0, 0, size.width, size.height,
							size.screenW, size.screenH, &mask, masked);
						for (int inPlace = 0; inPlace < 2; ++inPlace)
						{
							AreaPeakAccumulator accumulator(size.width, size.height, size.screenW, size.screenH);
							std::vector<uint16_t> transient(size.width);
							for (int y = 0; y < size.height; ++y)
							{
								AreaPeakAccumulator::Span span{ 0, 0 };
								int count = 0;
								if (masked && y + 0.5 >= mask.y0 && y + 0.5 < mask.y1)
								{
									span = { static_cast<int>(std::ceil(mask.x0 - 0.5)), static_cast<int>(std::ceil(mask.x1 - 0.5)) };
									count = 1;
								}
								const uint16_t* row = &lanes[static_cast<size_t>(y) * size.width];
								if (!inPlace)
								{
									// A reused buffer, overwritten after each row.
									std::copy(row, row + size.width, transient.begin());
									row = transient.data();
								}
								accumulator.AddRow(row, shift, table.data(), &span, count, inPlace == 1);
								if (!inPlace) std::fill(transient.begin(), transient.end(), static_cast<uint16_t>(0));
							}
							const double fast = accumulator.Result();
							const std::wstring message = std::to_wstring(size.width) + L"x" + std::to_wstring(size.height) +
								L" shift " + std::to_wstring(shift) + L" masked " + std::to_wstring(masked) + L" in place " +
								std::to_wstring(inPlace) + L": reference " + std::to_wstring(reference) + L", fast " + std::to_wstring(fast);
							Assert::AreEqual(reference, fast, 1e-3, message.c_str());
						}
					}
				}
		}

		// The row reader returns exactly Sample()'s luma for each format.
		TEST_METHOD(SampleLumaRowIsSamplesLuma)
		{
			const P010Frame frame(96, 20, [](int x, int y) { return 16.0 + (x * 3 + y * 7) % 220; });
			VpvAnalysisLumaSource luma = frame.luma;
			for (int full = 0; full < 2; ++full)
			{
				luma.fullRangeYuv = full == 1;
				std::vector<uint16_t> row(40);
				Assert::IsTrue(luma.SampleLumaRow(17, 9, 40, row.data()));
				for (int i = 0; i < 40; ++i)
				{
					AnalysisLumaSample sample;
					Assert::IsTrue(luma.Sample(17 + i, 9, sample));
					Assert::AreEqual(static_cast<int>(sample.luma), static_cast<int>(row[i]));
				}
			}
			std::vector<uint16_t> row(100);
			Assert::IsFalse(luma.SampleLumaRow(0, 9, 97, row.data()), L"past the right edge");
			Assert::IsFalse(luma.SampleLumaRow(0, 20, 4, row.data()), L"past the bottom");
			Assert::IsFalse(luma.SampleLumaRow(-1, 0, 4, row.data()));
		}

		// The look-ahead measures each queued frame once on the render loop: the
		// full-coverage peak reads every pixel of a 4K frame in a few
		// milliseconds on one core (target 2-3 ms in x64 Release on the owner's
		// laptop; the bound here is loose for slow CI machines, the measured
		// numbers are logged).
		// P7-10 (05-#16): 4K wall-clock timing benchmark runs in dedicated Bench lane (RequireOrSkip Kind::Bench).
		BEGIN_TEST_METHOD_ATTRIBUTE(LookaheadPeakCostAt4K)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LookaheadPeakCostAt4K)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "LookaheadPeakCostAt4K",
				HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1"))
				return;
			auto time = [](const std::function<void()>& run)
			{
				double fastest = 1e9;
				for (int i = 0; i < 7; ++i)
				{
					const auto start = std::chrono::steady_clock::now();
					run();
					fastest = std::min(fastest, std::chrono::duration<double, std::milli>(
						std::chrono::steady_clock::now() - start).count());
				}
				return fastest;
			};
			const LumaValueTable table = PeakValueTable(P010Frame(2, 2, [](int, int) { return 16.0; }).luma,
				IdentityRawTransfer(), -1);
			double peak = 0.0;
			const P010Frame uhd(3840, 2160, [](int x, int y) { return 40.0 + ((x * 7 + y * 13) % 150); });
			const double uhdMs = time([&] { peak = FullCoveragePeak(uhd.luma, 0, 0, 3840, 2160, table, 3840, 2160, nullptr, 0); });
			Assert::IsTrue(peak > 16.0);
			PixelRect subtitle{ 900.0, 1800.0, 2900.0, 1960.0 };
			const double maskedMs = time([&] { peak = FullCoveragePeak(uhd.luma, 0, 0, 3840, 2160, table, 3840, 2160, &subtitle, 1); });
			const P010Frame hd(1920, 1080, [](int x, int y) { return 40.0 + ((x * 7 + y * 13) % 150); });
			const double hdMs = time([&] { peak = FullCoveragePeak(hd.luma, 0, 0, 1920, 1080, table, 1920, 1080, nullptr, 0); });
			RawMeasureOptions on, off;
			off.peakFullCoverage = false;
			const double sparseMs = time([&] { MeasureP010(uhd, off); });
			const double frameMs = time([&] { MeasureP010(uhd, on); });
			// The per-pixel decode (packed RGB) for comparison.
			std::vector<uint8_t> rgb(static_cast<size_t>(3840) * 2160 * 4, 0x55);
			VpvAnalysisLumaSource r210;
			r210.data = rgb.data();
			r210.dataBytes = rgb.size();
			r210.width = 3840;
			r210.height = 2160;
			r210.rowBytes = 3840 * 4;
			r210.format = AnalysisLumaFormat::NativeRgb;
			r210.encoding = VideoFrameEncoding::R210;
			const double rgbMs = time([&] { peak = FullCoveragePeak(r210, 0, 0, 3840, 2160, table, 3840, 2160, nullptr, 0); });
			std::vector<uint16_t> row(3840);
			const double rgbDecodeMs = time([&] { for (int y = 0; y < 2160; ++y) r210.SampleLumaRow(0, y, 3840, row.data()); });
			const std::wstring message = L"full-coverage peak: 4K P010 " + std::to_wstring(uhdMs) +
				L" ms (subtitle masked " + std::to_wstring(maskedMs) + L" ms), 1080p P010 " + std::to_wstring(hdMs) +
				L" ms, 4K r210 " + std::to_wstring(rgbMs) + L" ms (its row decode " + std::to_wstring(rgbDecodeMs) + L" ms); whole 4K raw measurement " +
				std::to_wstring(frameMs) + L" ms (sparse grid alone " + std::to_wstring(sparseMs) + L" ms)";
			Logger::WriteMessage(message.c_str());
			// Derived budget (P7-10): < half of a 60 Hz frame period (0.5 * 1000.0 / 60.0 = 8.333 ms) on one core.
			constexpr double kHalfFramePeriod60Ms = 0.5 * (1000.0 / 60.0);
			Assert::IsTrue(uhdMs < kHalfFramePeriod60Ms, message.c_str());
			Assert::IsTrue(maskedMs < kHalfFramePeriod60Ms, message.c_str());
		}

		// A detected subtitle is left out of every statistic; with no
		// detection nothing is masked.
		TEST_METHOD(SubtitleBoxIsMaskedAndNoDetectionMeasuresEverything)
		{
			// Dark picture, white subtitle text rows 900..960, columns 600..1320.
			const P010Frame frame(1920, 1080, [](int x, int y)
				{ return x >= 600 && x < 1320 && y >= 900 && y < 960 ? 235.0 : 40.0; });
			RawMeasureOptions none;
			const RawMeasurement open = MeasureP010(frame, none);
			Assert::AreEqual(235.0, Peak(open), 0.5, L"Unmasked (no detection), the subtitle is measured");
			Assert::IsTrue(Apl(open) > 41.0);
			RawMeasureOptions masked = none;
			masked.masks[0] = { 590.0, 890.0, 1330.0, 970.0 };
			masked.maskCount = 1;
			const RawMeasurement picture = MeasureP010(frame, masked);
			Assert::AreEqual(40.0, Peak(picture), 0.1, L"The masked subtitle is not the peak");
			Assert::AreEqual(40.0, Apl(picture), 0.1, L"nor in the APL");
			Assert::IsTrue(picture.blocks < open.blocks, L"Its blocks are left out");
			uint32_t bright = 0, histTotal = 0;
			for (int code = 0; code < HISTOGRAM_BINS; ++code)
			{
				histTotal += picture.histogram[code];
				if (code >= 200) bright += picture.histogram[code];
			}
			Assert::AreEqual(0u, bright, L"nor in the histogram (compensate's highlight)");
			Assert::AreEqual(picture.blocks, histTotal, L"The histogram counts the same blocks");
			// The sparse peak (led_peak_full_coverage off) is masked as well.
			RawMeasureOptions sparseMasked = masked;
			sparseMasked.peakFullCoverage = false;
			Assert::AreEqual(40.0, Peak(MeasureP010(frame, sparseMasked)), 0.1);
			// A box at least half masked is skipped; a mask in a source crop maps
			// by relative position, and one outside the crop is empty.
			const MeasurementRect inCrop = SourceRectInCrop(600, 900, 1320, 960, 0, 0, 1920, 1080);
			Assert::AreEqual(600.0 / 1920.0, inCrop.x0, 1e-9);
			Assert::AreEqual(960.0 / 1080.0, inCrop.y1, 1e-9);
			Assert::IsTrue(Empty(SourceRectInCrop(0, 0, 100, 100, 200, 200, 1920, 1080)));
			Assert::IsTrue(Empty(SourceRectInCrop(10, 10, 10, 20, 0, 0, 1920, 1080)));
		}

		TEST_METHOD(UnavailablePortDegradesToADryRun)
		{
			auto projector = std::make_shared<FakeProjector>();
			projector->openFails = true;
			TestClock clock;
			LedDriveModule module(FastProjector(), FastScript(),
				[projector] { return std::make_unique<FakePort>(projector); }, clock);
			Bind(clock, module, projector);
			module.Start();
			for (int frame = 0; frame < 5; ++frame)
				module.SubmitMeasurement(Uniform(10.0));
			Assert::IsTrue(clock.RunUntil([&] { return module.Ticks() >= 5; }));
			Assert::IsFalse(module.DrivingProjector());
			Assert::IsFalse(module.CurrentGain().active, L"Without the LED dimming, no compensating gain");
			module.Stop();
			Assert::IsTrue(projector->Writes().empty());
		}

		// Module findings 2026-10-24 part 3 item 1: the measurement readback schedule never waits:
		// slots are claimed in turn, a full ring drops the frame, results come out in frame order and
		// only when ready, and a result pending too long is reported as late (visibly).
		TEST_METHOD(ReadbackRingNeverWaitsAndKeepsFrameOrder)
		{
			ReadbackRing ring(4, 3);
			bool ready[4] = {};
			auto isReady = [&](int slot) { return ready[slot]; };
			Assert::AreEqual(0, ring.Claim(1));
			Assert::AreEqual(1, ring.Claim(2));
			Assert::AreEqual(2, ring.Claim(3));
			Assert::AreEqual(3, ring.Claim(4));
			Assert::AreEqual(-1, ring.Claim(5), L"every slot unread: the frame is dropped, never waited for");
			Assert::AreEqual(1ull, static_cast<unsigned long long>(ring.Dropped()));
			// Slot 1 ready before slot 0: nothing is handed out (frame order).
			ready[1] = true;
			Assert::IsTrue(ring.Collect(2, isReady).empty());
			ready[0] = true;
			const std::vector<int> first = ring.Collect(2, isReady);
			Assert::AreEqual(size_t(2), first.size());
			Assert::AreEqual(0, first[0]);
			Assert::AreEqual(1, first[1]);
			for (int slot : first) ring.Release(slot);
			Assert::AreEqual(2, ring.Pending());
			Assert::AreEqual(0, ring.Claim(6), L"freed slots are reused in turn");
			Assert::AreEqual(1, ring.Claim(7));
		}

		TEST_METHOD(ReadbackRingReportsLateResultsOnce)
		{
			ReadbackRing ring(4, 3);
			auto never = [](int) { return false; };
			auto always = [](int) { return true; };
			Assert::AreEqual(0, ring.Claim(10));
			Assert::IsTrue(ring.Collect(11, never).empty());
			Assert::IsFalse(ring.RunningLate(), L"one frame old: not late yet");
			Assert::AreEqual(std::string(), ring.Note());
			ring.Collect(13, never);
			Assert::IsTrue(ring.RunningLate(), L"3 frames old: late");
			ring.Collect(14, never);
			Assert::AreEqual(1ull, static_cast<unsigned long long>(ring.LateResults()), L"counted once per result");
			Assert::IsTrue(ring.Note().find("late") != std::string::npos);
			for (int slot : ring.Collect(15, always)) ring.Release(slot);
			Assert::IsFalse(ring.RunningLate());
			Assert::AreEqual(std::string(), ring.Note(), L"in time again: no note");
			// Drops are reported once, then cleared.
			ReadbackRing single(1, 3);
			Assert::AreEqual(0, single.Claim(1));
			Assert::AreEqual(-1, single.Claim(2));
			Assert::IsTrue(single.Note().find("not measured") != std::string::npos);
			Assert::AreEqual(std::string(), single.Note());
			single.Reset();
			Assert::AreEqual(0, single.Pending());
			Assert::AreEqual(0, single.Claim(3));
		}
	};
}
